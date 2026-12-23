#include "watch/watch_daemon.hpp"

#include <cerrno>
#include <chrono>
#include <csignal>
#include <filesystem>
#include <fstream>
#include <nlohmann/json.hpp>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>

namespace ciel::watch {

namespace fs = std::filesystem;

namespace {

int64_t current_epoch_sec() {
    return std::chrono::duration_cast<std::chrono::seconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
}

struct PidfileCleanupGuard {
    std::string path;
    int64_t owner_pid = 0;

    ~PidfileCleanupGuard() {
        if (path.empty() || owner_pid <= 0) return;
        const FileLock lock(path + ".lock");
        (void)remove_daemon_pidfile_if_owned(path, owner_pid);
    }
};

} // namespace

std::string daemon_pidfile_path(const WatchConfig& cfg) {
    return (fs::path(cfg.resolved_data_dir()) / "daemon.pid").string();
}

std::string default_daemon_pidfile_path() {
    WatchConfig cfg;
    (void)load_watch_config(cfg);
    return daemon_pidfile_path(cfg);
}

std::optional<DaemonPidInfo> parse_daemon_pidfile(std::string_view content) {
    if (content.empty()) return std::nullopt;
    try {
        const nlohmann::json j = nlohmann::json::parse(content);
        if (!j.is_object()) return std::nullopt;
        DaemonPidInfo info;
        if (!j.contains("pid") || !j["pid"].is_number_integer()) return std::nullopt;
        info.pid = j["pid"].get<int64_t>();
        if (info.pid <= 0) return std::nullopt;
        if (j.contains("parent_pid") && j["parent_pid"].is_number_integer()) {
            info.parent_pid = j["parent_pid"].get<int64_t>();
        }
        if (j.contains("start_time") && j["start_time"].is_number_integer()) {
            info.start_time = j["start_time"].get<int64_t>();
        }
        return info;
    } catch (...) {
        return std::nullopt;
    }
}

std::optional<DaemonPidInfo> read_daemon_pidfile(const std::string& path) {
    if (path.empty()) return std::nullopt;
    std::ifstream ifs(path);
    if (!ifs.is_open()) return std::nullopt;
    const std::string content((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
    return parse_daemon_pidfile(content);
}

bool write_daemon_pidfile(const std::string& path, const DaemonPidInfo& info) {
    if (path.empty() || info.pid <= 0) return false;
    try {
        const fs::path p(path);
        if (p.has_parent_path()) {
            std::error_code ec;
            fs::create_directories(p.parent_path(), ec);
        }
        const nlohmann::json j = {
            {"pid", info.pid},
            {"parent_pid", info.parent_pid},
            {"start_time", info.start_time}
        };
        const std::string tmp = path + ".tmp." + std::to_string(static_cast<int64_t>(::getpid()));
        {
            std::ofstream ofs(tmp, std::ios::binary | std::ios::trunc);
            if (!ofs.is_open()) return false;
            ofs << j.dump() << "\n";
            ofs.flush();
            if (!ofs.good()) return false;
        }
        std::error_code ec;
        fs::rename(tmp, p, ec);
        if (ec) {
            fs::remove(tmp, ec);
            return false;
        }
        return true;
    } catch (...) {
        return false;
    }
}

bool remove_daemon_pidfile_if_owned(const std::string& path, int64_t expected_pid) {
    if (path.empty() || expected_pid <= 0) return false;
    const auto info = read_daemon_pidfile(path);
    if (!info.has_value() || info->pid != expected_pid) {
        return false;
    }
    std::error_code ec;
    return fs::remove(path, ec);
}

bool is_process_alive(int64_t pid) {
    if (pid <= 0) return false;
    const pid_t p = static_cast<pid_t>(pid);
    if (static_cast<int64_t>(p) != pid) return false;
    if (::kill(p, 0) != 0 && errno != EPERM) {
        return false;
    }
    const std::string stat_path = "/proc/" + std::to_string(pid) + "/stat";
    errno = 0;
    std::ifstream ifs(stat_path);
    if (ifs.is_open()) {
        std::string line;
        if (std::getline(ifs, line)) {
            const size_t rparen = line.rfind(')');
            if (rparen != std::string::npos && rparen + 2 < line.size()) {
                const char state = line[rparen + 2];
                if (state == 'Z' || state == 'X') {
                    return false;
                }
            }
        }
    } else if (errno == ENOENT) {
        std::error_code ec;
        if (fs::exists("/proc/self", ec)) {
            return false;
        }
    }
    return true;
}

bool terminate_process_with_escalation(int64_t pid, int sigterm_wait_ms, int sigkill_wait_ms) {
    if (!is_process_alive(pid)) return true;
    const pid_t p = static_cast<pid_t>(pid);
    if (::kill(p, SIGTERM) != 0) {
        return errno == ESRCH;
    }

    auto wait_until_dead = [p](int wait_ms) -> bool {
        const auto deadline = std::chrono::steady_clock::now() +
            std::chrono::milliseconds(std::max(0, wait_ms));
        for (;;) {
            int status = 0;
            (void)::waitpid(p, &status, WNOHANG);
            if (!is_process_alive(static_cast<int64_t>(p))) {
                return true;
            }
            if (std::chrono::steady_clock::now() >= deadline) {
                return false;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(25));
        }
    };

    if (wait_until_dead(sigterm_wait_ms)) {
        return true;
    }
    if (::kill(p, SIGKILL) != 0) {
        return errno == ESRCH;
    }
    return wait_until_dead(sigkill_wait_ms);
}

DaemonSpawnDecision decide_daemon_spawn(
    const std::optional<DaemonPidInfo>& pid_info,
    int64_t self_pid,
    const PidAliveFn& is_alive
) {
    if (!pid_info.has_value() || pid_info->pid <= 0 || pid_info->pid == self_pid) {
        return {};
    }
    const auto alive_fn = is_alive ? is_alive : PidAliveFn(is_process_alive);
    if (!alive_fn(pid_info->pid)) {
        return {DaemonSpawnAction::SpawnFresh, pid_info->pid, pid_info->parent_pid};
    }
    if (pid_info->parent_pid > 0 && alive_fn(pid_info->parent_pid)) {
        return {DaemonSpawnAction::AdoptExisting, pid_info->pid, pid_info->parent_pid};
    }
    return {DaemonSpawnAction::KillOrphanAndSpawn, pid_info->pid, pid_info->parent_pid};
}

WatchDaemon::WatchDaemon(
    WatchConfig cfg,
    std::unique_ptr<INotifySink> notify_sink,
    std::unique_ptr<ITriageModelBackend> triage_backend,
    std::vector<std::unique_ptr<ISourceAdapter>> custom_sources,
    bool use_default_sources,
    std::unique_ptr<IAgentDeliveryBackend> agent_backend
)
    : cfg_(std::move(cfg))
    , use_default_sources_(use_default_sources)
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
    if (use_default_sources_) {
        default_sources_ = build_default_sources(cfg_);
    }
    for (auto& s : custom_sources) {
        if (s) custom_sources_.push_back(std::move(s));
    }
    apply_source_debounces();
    record_config_stamp();
    sync_webhook_server();
}

void WatchDaemon::apply_source_debounces() {
    for (const auto& cl : cfg_.custom_log_files) {
        if (!cl.source.empty()) {
            queue_.set_source_debounce_sec(cl.source, cl.debounce_sec);
        }
    }
    for (const auto& wh : cfg_.webhooks) {
        if (!wh.source.empty()) {
            queue_.set_source_debounce_sec(wh.source, wh.debounce_sec);
        }
    }
}

void WatchDaemon::record_config_stamp() {
    const std::string path = cfg_.resolved_config_path();
    std::error_code ec;
    if (path.empty() || !fs::exists(path, ec)) {
        config_stamp_valid_ = false;
        config_mtime_ns_ = 0;
        config_file_size_ = 0;
        return;
    }
    const auto ftime = fs::last_write_time(path, ec);
    if (ec) {
        config_stamp_valid_ = false;
        return;
    }
    config_mtime_ns_ = std::chrono::duration_cast<std::chrono::nanoseconds>(
        ftime.time_since_epoch()).count();
    config_file_size_ = fs::file_size(path, ec);
    config_stamp_valid_ = !ec;
}

void WatchDaemon::sync_webhook_server() {
    const bool want_running = cfg_.webhook_enabled && use_default_sources_;
    if (!want_running) {
        if (webhook_server_) {
            webhook_server_->stop();
        }
        return;
    }
    if (!webhook_server_) {
        webhook_server_ = std::make_unique<WebhookServer>([this](WatchEvent ev) {
            (void)submit_event(std::move(ev));
        });
    }
    std::string err;
    if (!webhook_server_->start_or_update(cfg_.webhook_host, cfg_.webhook_port, cfg_.webhooks, &err)) {
        daemon_log_.append_line(
            "[" + format_epoch_iso(current_epoch_sec()) + "] webhook server error: " + err
        );
    }
}

void WatchDaemon::reload_config_if_changed() {
    if (!use_default_sources_) return;
    const std::string path = cfg_.resolved_config_path();
    if (path.empty()) return;

    std::error_code ec;
    if (!fs::exists(path, ec)) return;
    const auto ftime = fs::last_write_time(path, ec);
    if (ec) return;
    const int64_t mtime_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
        ftime.time_since_epoch()).count();
    const uintmax_t fsize = fs::file_size(path, ec);
    if (ec) return;

    if (config_stamp_valid_ && mtime_ns == config_mtime_ns_ && fsize == config_file_size_) {
        return;
    }

    WatchConfig next_cfg = cfg_;
    next_cfg.config_path = path;
    if (!load_watch_config(next_cfg, path)) {
        return;
    }
    cfg_ = std::move(next_cfg);
    config_mtime_ns_ = mtime_ns;
    config_file_size_ = fsize;
    config_stamp_valid_ = true;

    default_sources_ = build_default_sources(cfg_);
    queue_.set_default_debounce_sec(cfg_.default_debounce_sec);
    apply_source_debounces();
    notifier_.update_config(cfg_);
    sync_webhook_server();
    daemon_log_.append_line(
        "[" + format_epoch_iso(current_epoch_sec()) + "] reloaded watch config (" +
        std::to_string(cfg_.custom_log_files.size()) + " log monitor(s), " +
        std::to_string(cfg_.webhooks.size()) + " webhook(s))"
    );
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

    reload_config_if_changed();
    if (!cfg_.enabled) {
        return report;
    }

    publish_state(TrayState::Listening, "Polling configured event sources");

    std::vector<WatchEvent> polled;
    for (auto& src : default_sources_) {
        if (!src) continue;
        src->poll(now_epoch, polled);
    }
    for (auto& src : custom_sources_) {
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
        const size_t total_sources = default_sources_.size() + custom_sources_.size();
        publish_state(TrayState::Idle, "Idle · watching " + std::to_string(total_sources) + " sources");
    }

    return report;
}

void WatchDaemon::run_loop(
    std::atomic<bool>& stop_flag,
    StatusNotifierTray* tray,
    int64_t expected_ppid
) {
    const int64_t self_pid = static_cast<int64_t>(::getpid());
    const int64_t initial_ppid = (expected_ppid > 0)
        ? expected_ppid
        : static_cast<int64_t>(::getppid());
    auto parent_died = [initial_ppid]() {
        return static_cast<int64_t>(::getppid()) != initial_ppid;
    };

    if (stop_flag.load() || parent_died()) {
        return;
    }

    const std::string pidfile = daemon_pidfile_path(cfg_);
    {
        const FileLock lock(pidfile + ".lock");
        (void)write_daemon_pidfile(pidfile, DaemonPidInfo{self_pid, initial_ppid, current_epoch_sec()});
    }
    const PidfileCleanupGuard pidfile_guard{pidfile, self_pid};

    daemon_log_.append_line("[" + format_epoch_iso(current_epoch_sec()) + "] ciel-watch daemon started");
    if (tray) {
        set_state_observer([tray](TrayState st, const std::string& detail) {
            tray->set_state(st, detail);
        });
    }

    while (!stop_flag.load() && !parent_died()) {
        (void)run_once(current_epoch_sec());
        const int sleep_ms = std::max(200, cfg_.poll_interval_ms);
        const int step_ms = 200;
        for (int waited = 0; waited < sleep_ms && !stop_flag.load() && !parent_died(); waited += step_ms) {
            std::this_thread::sleep_for(std::chrono::milliseconds(std::min(step_ms, sleep_ms - waited)));
        }
    }

    const std::string reason = parent_died() ? " (parent exited)" : "";
    daemon_log_.append_line("[" + format_epoch_iso(current_epoch_sec()) + "] ciel-watch daemon stopping" + reason);
}

} // namespace ciel::watch
