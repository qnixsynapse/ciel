#include "watch/watch_daemon.hpp"

#include <chrono>
#include <thread>

namespace ciel::watch {

namespace {

int64_t current_epoch_sec() {
    return std::chrono::duration_cast<std::chrono::seconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
}

} // namespace

WatchDaemon::WatchDaemon(
    WatchConfig cfg,
    std::unique_ptr<INotifySink> notify_sink,
    std::unique_ptr<ITriageModelBackend> triage_backend,
    std::vector<std::unique_ptr<ISourceAdapter>> custom_sources,
    bool use_default_sources,
    std::unique_ptr<IAgentDeliveryBackend> agent_backend
)
    : cfg_(std::move(cfg))
    , daemon_log_(cfg_.daemon_log_path(), cfg_.max_log_bytes, cfg_.max_log_rotations)
    , audit_log_(cfg_.audit_log_path(), cfg_.max_log_bytes, cfg_.max_log_rotations)
    , queue_(cfg_.queue_path(), cfg_.default_debounce_sec)
    , feedback_(cfg_.suppression_rules_path(), cfg_.resolved_memory_dir())
    , digest_batcher_(cfg_.digest_queue_path(), cfg_.digest_state_path())
    , outbox_(cfg_.outbox_events_path(), cfg_.max_log_bytes, cfg_.max_log_rotations)
    , triage_(cfg_, &feedback_, &audit_log_, std::move(triage_backend))
    , notifier_(cfg_, std::move(notify_sink), &digest_batcher_, &outbox_, &feedback_, &daemon_log_)
    , agent_dispatcher_(
          cfg_,
          std::move(agent_backend),
          &outbox_,
          notifier_.sink(),
          &daemon_log_,
          [this](const std::string& act, const NotificationPayload& p) {
              notifier_.handle_notification_action(act, p);
          }
      ) {
    notifier_.set_agent_dispatcher(&agent_dispatcher_);
    if (use_default_sources) {
        sources_ = build_default_sources(cfg_);
    }
    for (auto& s : custom_sources) {
        if (s) sources_.push_back(std::move(s));
    }
    for (const auto& cl : cfg_.custom_log_files) {
        if (!cl.source.empty()) {
            queue_.set_source_debounce_sec(cl.source, cl.debounce_sec);
        }
    }
}

void WatchDaemon::set_state_observer(StateObserver obs) {
    state_observer_ = std::move(obs);
}

void WatchDaemon::publish_state(TrayState st, const std::string& detail, StatusNotifierTray* tray) {
    if (tray) {
        tray->set_state(st, detail);
    }
    if (state_observer_) {
        state_observer_(st, detail);
    }
}

bool WatchDaemon::submit_event(WatchEvent ev) {
    return queue_.push(std::move(ev));
}

bool WatchDaemon::flush_digest_now(int64_t now_epoch) {
    if (now_epoch <= 0) now_epoch = current_epoch_sec();
    return notifier_.flush_digest_if_due(now_epoch, /*force=*/true);
}

WatchStepReport WatchDaemon::run_once(int64_t now_epoch) {
    if (now_epoch <= 0) now_epoch = current_epoch_sec();
    WatchStepReport report;

    if (!cfg_.enabled) {
        return report;
    }

    publish_state(TrayState::Listening, "Polling configured event sources");

    std::vector<WatchEvent> polled;
    for (auto& src : sources_) {
        if (!src) continue;
        src->poll(now_epoch, polled);
    }
    report.polled_events = polled.size();

    for (auto& ev : polled) {
        if (queue_.push(std::move(ev))) {
            ++report.queued_events;
        }
    }

    const uint64_t calls_before = triage_.model_calls_count();
    const uint64_t dispatched_before = agent_dispatcher_.dispatched_count();
    const uint64_t suppressed_before =
        agent_dispatcher_.suppressed_self_count() +
        agent_dispatcher_.suppressed_dedup_count();
    auto pending = queue_.drain();
    if (!pending.empty()) {
        publish_state(
            TrayState::Thinking,
            "Triaging " + std::to_string(pending.size()) + " queued event(s)"
        );
        auto triaged = triage_.triage_batch(pending, now_epoch);
        report.triaged_events = triaged.size();
        for (const auto& item : triaged) {
            switch (item.decision.action) {
                case TriageAction::Ignore:
                    ++report.ignored_count;
                    break;
                case TriageAction::DeferToDigest:
                    ++report.deferred_count;
                    break;
                case TriageAction::InterruptNow:
                    ++report.interrupt_count;
                    alert_until_epoch_ = std::max(alert_until_epoch_, now_epoch + 15);
                    break;
                case TriageAction::Act:
                    ++report.act_count;
                    alert_until_epoch_ = std::max(alert_until_epoch_, now_epoch + 15);
                    break;
            }
            notifier_.deliver(item, now_epoch);
        }
    }
    report.model_calls = triage_.model_calls_count() - calls_before;
    report.agent_dispatched_count = static_cast<size_t>(agent_dispatcher_.dispatched_count() - dispatched_before);
    const uint64_t suppressed_after =
        agent_dispatcher_.suppressed_self_count() +
        agent_dispatcher_.suppressed_dedup_count();
    report.agent_suppressed_count = static_cast<size_t>(suppressed_after - suppressed_before);

    if (notifier_.flush_digest_if_due(now_epoch, /*force=*/false)) {
        report.digest_flushed = true;
    }

    if (now_epoch < alert_until_epoch_) {
        publish_state(
            TrayState::Alert,
            "Recent alert · digest pending: " + std::to_string(digest_batcher_.pending_count())
        );
    } else if (digest_batcher_.pending_count() > 0) {
        publish_state(
            TrayState::Idle,
            "Idle · digest pending: " + std::to_string(digest_batcher_.pending_count())
        );
    } else {
        publish_state(TrayState::Idle, "Idle · watching " + std::to_string(sources_.size()) + " sources");
    }

    return report;
}

void WatchDaemon::run_loop(std::atomic<bool>& stop_flag, StatusNotifierTray* tray) {
    daemon_log_.append_line("[" + format_epoch_iso(current_epoch_sec()) + "] ciel-watch daemon started");
    if (tray) {
        set_state_observer([tray](TrayState st, const std::string& detail) {
            tray->set_state(st, detail);
        });
    }

    while (!stop_flag.load()) {
        (void)run_once(current_epoch_sec());
        const int sleep_ms = std::max(200, cfg_.poll_interval_ms);
        const int step_ms = 200;
        for (int waited = 0; waited < sleep_ms && !stop_flag.load(); waited += step_ms) {
            std::this_thread::sleep_for(std::chrono::milliseconds(std::min(step_ms, sleep_ms - waited)));
        }
    }

    daemon_log_.append_line("[" + format_epoch_iso(current_epoch_sec()) + "] ciel-watch daemon stopping");
}

} // namespace ciel::watch
