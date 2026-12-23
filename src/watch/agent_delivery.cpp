#include "watch/agent_delivery.hpp"

#include "agent.hpp"
#include "config.hpp"
#include "http_client.hpp"
#include "memory.hpp"
#include "provider/llama-provider.hpp"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <filesystem>
#include <unistd.h>

namespace ciel::watch {

namespace fs = std::filesystem;

namespace {

int64_t current_epoch_sec() {
    return std::chrono::duration_cast<std::chrono::seconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
}

std::string normalize_key_text(std::string_view sv) {
    std::string out;
    out.reserve(std::min<size_t>(sv.size(), 96));
    bool prev_ws = false;
    for (char ch : sv) {
        if (out.size() >= 96) break;
        const unsigned char uch = static_cast<unsigned char>(ch);
        if (std::isspace(uch)) {
            if (!prev_ws && !out.empty()) {
                out.push_back(' ');
                prev_ws = true;
            }
        } else {
            out.push_back(static_cast<char>(std::tolower(uch)));
            prev_ws = false;
        }
    }
    if (!out.empty() && out.back() == ' ') out.pop_back();
    return out;
}

std::string resolve_agent_base_url(const WatchConfig& cfg, const ciel::Config& settings_cfg) {
    if (!cfg.agent_llama_url.empty()) {
        return cfg.agent_llama_url;
    }
    return ciel::Agent::resolve_endpoint_url(settings_cfg);
}

std::string truncate_summary(std::string s, size_t max_chars = 240) {
    for (char& ch : s) {
        if (ch == '\n' || ch == '\r' || ch == '\t') {
            ch = ' ';
        }
    }
    if (s.size() > max_chars) {
        return s.substr(0, max_chars - 3) + "...";
    }
    return s;
}

} // namespace

bool should_deliver_to_agent(const TriagedEvent& item) noexcept {
    return item.decision.action == TriageAction::Act ||
           item.decision.action == TriageAction::InterruptNow;
}

bool is_self_generated_event(
    const WatchEvent& ev,
    const WatchConfig& cfg,
    long self_pid
) noexcept {
    if (ev.metadata.is_object()) {
        if (ev.metadata.value("from_watch_agent", false) ||
            ev.metadata.value("agent_originated", false)) {
            return true;
        }
        if (ev.source == "jobs" && ev.metadata.contains("harness_pid") &&
            ev.metadata["harness_pid"].is_number_integer()) {
            const long pid = self_pid > 0 ? self_pid : static_cast<long>(::getpid());
            if (ev.metadata["harness_pid"].get<long>() == pid) {
                return true;
            }
        }
        if (ev.source == "systemd" || ev.source == "journal") {
            const std::string unit = ev.metadata.value("unit", "");
            if (unit == "ciel-watch.service" || unit == "ciel-watch") {
                return true;
            }
        }
        if (ev.metadata.contains("log_path") && ev.metadata["log_path"].is_string()) {
            const std::string lp = ev.metadata["log_path"].get<std::string>();
            if (!lp.empty() &&
                (lp == cfg.daemon_log_path() ||
                 lp == cfg.audit_log_path() ||
                 lp == cfg.outbox_events_path())) {
                return true;
            }
        }
    }

    if (ev.source == "watch_agent" || ev.source == "agent" || ev.source == "system_event") {
        return true;
    }
    if (ev.text.find("[SYSTEM EVENT]") != std::string::npos ||
        ev.text.find("[watch-agent]") != std::string::npos) {
        return true;
    }
    return false;
}

// ---------------------------------------------------------------------------
// CielAgentDeliveryBackend
// ---------------------------------------------------------------------------

CielAgentDeliveryBackend::CielAgentDeliveryBackend(ciel::Config base_config)
    : injected_config_(std::move(base_config)) {}

CielAgentDeliveryBackend::CielAgentDeliveryBackend(SettingsLoader settings_loader)
    : settings_loader_(std::move(settings_loader)) {}

ciel::Config CielAgentDeliveryBackend::load_effective_settings() const {
    if (injected_config_.has_value()) {
        return *injected_config_;
    }
    ciel::Config cfg;
    // Treat Config::llama_url's 127.0.0.1:8912 struct default as a bootstrap
    // convenience only; delivery must not silently target a live local router
    // when no endpoint was explicitly configured.
    cfg.llama_url.clear();
    if (settings_loader_) {
        (void)settings_loader_(cfg);
    } else {
        (void)ciel::load_settings(cfg);
    }
    return cfg;
}

ActiveAgentSession CielAgentDeliveryBackend::probe_session(const WatchConfig& cfg) {
    ActiveAgentSession result;
    ciel::MemoryStore store(cfg.resolved_memory_dir());
    const auto sessions = store.list_active_sessions(true);

    bool has_watch_agent_only = false;
    for (const auto& s : sessions) {
        if (s.client == "watch_agent") {
            has_watch_agent_only = true;
            continue;
        }
        result.active = true;
        result.thread_id = s.thread_id;
        result.client = s.client;
        result.has_outbox_client = s.outbox_capable;
        has_watch_agent_only = false;
        break;
    }

    const ciel::Config settings_cfg = load_effective_settings();
    const std::string base_url = resolve_agent_base_url(cfg, settings_cfg);
    const std::string model = !cfg.agent_model.empty() ? cfg.agent_model : settings_cfg.model;

    if (!base_url.empty()) {
        ciel::HttpClient http;
        if (!settings_cfg.api_key.empty()) {
            http.set_bearer_token(settings_cfg.api_key);
        }
        ciel::LlamaProvider provider(base_url);
        const auto sp = provider.probe_server_slots(http, model, 1500);
        result.server_healthy = sp.healthy;
        result.server_slot_busy = sp.any_busy;
        result.idle_slot_id = sp.idle_slot_id;
    }

    if (!result.active && result.server_slot_busy && !has_watch_agent_only) {
        result.active = true;
        const auto threads = store.list_threads();
        if (!threads.empty()) {
            result.thread_id = threads.front().id;
        }
    }
    return result;
}

bool CielAgentDeliveryBackend::append_to_active_thread(
    const WatchConfig& cfg,
    const ActiveAgentSession& session,
    const TriagedEvent& /*item*/,
    const std::string& formatted_event
) {
    if (session.has_outbox_client && session.client == "studio") {
        return true;
    }
    if (session.thread_id.empty()) {
        return false;
    }

    ciel::MemoryStore store(cfg.resolved_memory_dir());
    const bool enqueued = store.enqueue_thread_system_event(session.thread_id, formatted_event);
    if (!session.has_outbox_client) {
        const auto msg = ciel::Agent::build_system_event_message(formatted_event, true);
        (void)store.append_thread_system_message(session.thread_id, msg);
    }
    return enqueued;
}

AgentTurnResult CielAgentDeliveryBackend::run_new_thread_turn(
    const WatchConfig& cfg,
    const TriagedEvent& item,
    const std::string& formatted_event,
    const std::atomic<bool>& cancel_flag,
    const std::function<void(std::function<void()>)>& register_cancel
) {
    AgentTurnResult res;
    if (cancel_flag.load()) {
        res.error = "Cancelled before start";
        return res;
    }

    ciel::Config agent_cfg = load_effective_settings();
    agent_cfg.memory_dir = cfg.resolved_memory_dir();
    agent_cfg.jobs_registry_dir = cfg.resolved_jobs_registry_dir();
    const std::string pinned_url = resolve_agent_base_url(cfg, agent_cfg);
    // Delivery pins one explicit endpoint: write it to both fields so no
    // provider-mode resolution (remote_url priority) can redirect it elsewhere.
    agent_cfg.llama_url = pinned_url;
    agent_cfg.remote_url = pinned_url;
    const std::string event_model = item.event.metadata.is_object()
        ? item.event.metadata.value("model", std::string{})
        : std::string{};
    if (!event_model.empty()) {
        agent_cfg.model = event_model;
    } else if (!cfg.agent_model.empty()) {
        agent_cfg.model = cfg.agent_model;
    }
    agent_cfg.max_tool_iterations = std::max(1, cfg.agent_max_tool_iterations);

    if (agent_cfg.llama_url.empty()) {
        res.error = "No inference server URL configured";
        return res;
    }

    if (agent_cfg.provider == "llama" || agent_cfg.provider == "llama-remote" || agent_cfg.provider.empty()) {
        ciel::HttpClient http;
        if (!agent_cfg.api_key.empty()) {
            http.set_bearer_token(agent_cfg.api_key);
        }
        ciel::LlamaProvider provider(agent_cfg.llama_url);
        const auto sp = provider.probe_server_slots(http, agent_cfg.model, 1500);
        if (!sp.healthy) {
            res.error = sp.reachable
                ? "Inference server is not ready"
                : "Inference server unreachable";
            return res;
        }
    }

    std::string prose_acc;
    std::string error_acc;
    bool had_error = false;
    ciel::AgentCallbacks cbs;
    cbs.on_prose_delta = [&](const std::string& delta) {
        prose_acc += delta;
    };
    cbs.on_error = [&](const std::string& err) {
        had_error = true;
        error_acc = err;
    };

    ciel::Agent agent(agent_cfg, cbs);
    if (register_cancel) {
        register_cancel([&agent]() { agent.request_cancel(); });
    }
    if (cancel_flag.load()) {
        res.error = "Cancelled";
        return res;
    }

    agent.initialize();
    if (agent.active_model().empty()) {
        res.error = "No loaded model available for autonomous turn";
        return res;
    }

    struct SessionGuard {
        ciel::Agent& agent;
        explicit SessionGuard(ciel::Agent& a) : agent(a) {
            agent.register_session("watch_agent", true, false);
        }
        ~SessionGuard() {
            agent.unregister_session("watch_agent");
        }
    } session_guard(agent);

    agent.run_system_event(formatted_event);

    res.thread_id = agent.current_thread_id();
    res.ok = !had_error && !agent.is_cancelled();
    if (res.ok) {
        agent.schedule_idle_slot_save();
        (void)agent.wait_for_idle_slot_save(2000);
    }
    res.response_summary = truncate_summary(prose_acc);
    res.error = error_acc;
    return res;
}

// ---------------------------------------------------------------------------
// AgentEventDispatcher
// ---------------------------------------------------------------------------

AgentEventDispatcher::AgentEventDispatcher(
    WatchConfig cfg,
    std::unique_ptr<IAgentDeliveryBackend> backend,
    SystemEventOutbox* outbox,
    INotifySink* notify_sink,
    RotatingLog* daemon_log,
    ActionCallback notify_action_cb
)
    : cfg_(std::move(cfg))
    , backend_(backend ? std::move(backend) : std::make_unique<CielAgentDeliveryBackend>())
    , outbox_(outbox)
    , notify_sink_(notify_sink)
    , daemon_log_(daemon_log)
    , notify_action_cb_(std::move(notify_action_cb)) {}

AgentEventDispatcher::~AgentEventDispatcher() {
    stop();
}

void AgentEventDispatcher::update_config(const WatchConfig& cfg) {
    std::lock_guard<std::mutex> lock(mu_);
    cfg_ = cfg;
}

void AgentEventDispatcher::stop() {
    stop_requested_.store(true);
    std::vector<std::shared_ptr<WorkerEntry>> to_join;
    {
        std::lock_guard<std::mutex> lock(mu_);
        for (auto& w : workers_) {
            std::lock_guard<std::mutex> clock(w->cancel_mu);
            if (w->cancel_fn) {
                w->cancel_fn();
            }
        }
        to_join.swap(workers_);
    }
    for (auto& w : to_join) {
        if (w && w->thread.joinable()) {
            w->thread.join();
        }
    }
}

bool AgentEventDispatcher::wait_for_idle(int timeout_ms) {
    std::unique_lock<std::mutex> lock(mu_);
    const bool ok = idle_cv_.wait_for(
        lock,
        std::chrono::milliseconds(std::max(0, timeout_ms)),
        [this]() { return active_workers_.load() == 0; }
    );
    if (ok) {
        reap_finished_workers_locked();
    }
    return ok;
}

std::string AgentEventDispatcher::delivery_key(const WatchEvent& ev) const {
    if (!ev.dedup_key.empty()) {
        return ev.source + "::" + ev.dedup_key;
    }
    return ev.source + "::" + normalize_key_text(ev.text);
}

void AgentEventDispatcher::reap_finished_workers_locked() {
    for (auto it = workers_.begin(); it != workers_.end();) {
        if (*it && (*it)->done.load()) {
            if ((*it)->thread.joinable()) {
                (*it)->thread.join();
            }
            it = workers_.erase(it);
        } else {
            ++it;
        }
    }
}

AgentSubmitResult AgentEventDispatcher::submit(
    const TriagedEvent& item,
    std::string outbox_id,
    int64_t now_epoch
) {
    if (now_epoch <= 0) {
        now_epoch = current_epoch_sec();
    }

    WatchConfig cfg_snap;
    {
        std::lock_guard<std::mutex> lock(mu_);
        cfg_snap = cfg_;
    }

    if (!cfg_snap.agent_delivery_enabled || !should_deliver_to_agent(item)) {
        return AgentSubmitResult::IgnoredPolicy;
    }
    if (stop_requested_.load()) {
        return AgentSubmitResult::IgnoredPolicy;
    }
    if (is_self_generated_event(item.event, cfg_snap)) {
        suppressed_self_count_.fetch_add(1);
        return AgentSubmitResult::SuppressedSelf;
    }

    const std::string key = delivery_key(item.event);
    std::shared_ptr<WorkerEntry> entry;
    {
        std::lock_guard<std::mutex> lock(mu_);
        reap_finished_workers_locked();

        if (in_flight_keys_.find(key) != in_flight_keys_.end()) {
            suppressed_dedup_count_.fetch_add(1);
            return AgentSubmitResult::SuppressedDedup;
        }
        if (cfg_snap.agent_delivery_dedup_sec > 0) {
            auto it = recent_deliveries_.find(key);
            if (it != recent_deliveries_.end() &&
                (now_epoch - it->second) >= 0 &&
                (now_epoch - it->second) < cfg_snap.agent_delivery_dedup_sec) {
                suppressed_dedup_count_.fetch_add(1);
                return AgentSubmitResult::SuppressedDedup;
            }
        }

        const uint64_t limit = static_cast<uint64_t>(std::max(1, cfg_snap.max_concurrent_agent_threads));
        if (active_workers_.load() >= limit) {
            concurrency_limited_count_.fetch_add(1);
            degrade_to_outbox(cfg_snap, item, outbox_id, "concurrency limit reached");
            return AgentSubmitResult::ConcurrencyLimited;
        }

        for (auto it = recent_deliveries_.begin(); it != recent_deliveries_.end();) {
            if (now_epoch > it->second && (now_epoch - it->second) > 3600) {
                it = recent_deliveries_.erase(it);
            } else {
                ++it;
            }
        }
        in_flight_keys_.insert(key);
        recent_deliveries_[key] = now_epoch;
        active_workers_.fetch_add(1);
        dispatched_count_.fetch_add(1);

        entry = std::make_shared<WorkerEntry>();
        workers_.push_back(entry);
        entry->thread = std::thread(
            &AgentEventDispatcher::execute_delivery,
            this,
            entry,
            std::move(cfg_snap),
            item,
            std::move(outbox_id),
            key,
            now_epoch
        );
    }

    return AgentSubmitResult::Dispatched;
}

void AgentEventDispatcher::degrade_to_outbox(
    const WatchConfig& cfg,
    const TriagedEvent& item,
    const std::string& outbox_id,
    const std::string& reason
) {
    fallback_count_.fetch_add(1);
    if (outbox_ && outbox_id.empty()) {
        (void)outbox_->publish(item.event, item.decision);
    }
    if (daemon_log_) {
        daemon_log_->append_line(
            "[" + format_epoch_iso(current_epoch_sec()) + "] Agent delivery degraded to outbox/toast (" +
            reason + "): " + item.event.source
        );
    }
    (void)cfg;
}

void AgentEventDispatcher::execute_delivery(
    std::shared_ptr<WorkerEntry> entry,
    WatchConfig cfg,
    TriagedEvent item,
    std::string outbox_id,
    std::string dedup_key,
    int64_t /*now_epoch*/
) {
    const std::string formatted = SystemEventOutbox::format_event_text(item.event, item.decision);
    bool handled_without_studio_outbox = false;

    const ActiveAgentSession session = backend_->probe_session(cfg);
    if (session.active) {
        if (session.has_outbox_client && session.client == "studio") {
            if (outbox_ && outbox_id.empty()) {
                WatchEvent ev_copy = item.event;
                if (!session.thread_id.empty()) {
                    ev_copy.metadata["thread_id"] = session.thread_id;
                }
                (void)outbox_->publish(ev_copy, item.decision);
            }
            active_thread_deliveries_.fetch_add(1);
            if (daemon_log_) {
                daemon_log_->append_line(
                    "[" + format_epoch_iso(current_epoch_sec()) + "] Delivered watch event to active studio session" +
                    (session.thread_id.empty() ? "" : (" (" + session.thread_id + ")"))
                );
            }
        } else if (backend_->append_to_active_thread(cfg, session, item, formatted)) {
            handled_without_studio_outbox = true;
            active_thread_deliveries_.fetch_add(1);
            if (daemon_log_) {
                daemon_log_->append_line(
                    "[" + format_epoch_iso(current_epoch_sec()) + "] Appended watch event to active thread " +
                    session.thread_id
                );
            }
        } else if (session.idle_slot_id.has_value()) {
            auto reg_cancel = [entry](std::function<void()> fn) {
                std::lock_guard<std::mutex> lock(entry->cancel_mu);
                entry->cancel_fn = std::move(fn);
            };
            const AgentTurnResult res = backend_->run_new_thread_turn(
                cfg, item, formatted, stop_requested_, reg_cancel);
            if (res.ok) {
                handled_without_studio_outbox = true;
                autonomous_thread_launches_.fetch_add(1);
                if (daemon_log_) {
                    daemon_log_->append_line(
                        "[" + format_epoch_iso(current_epoch_sec()) + "] Autonomous watch thread " +
                        res.thread_id + " handled event"
                    );
                }
            } else {
                degrade_to_outbox(cfg, item, outbox_id, res.error.empty() ? "turn failed" : res.error);
            }
        } else {
            degrade_to_outbox(cfg, item, outbox_id, "active session without thread_id or idle slot");
        }
    } else {
        auto reg_cancel = [entry](std::function<void()> fn) {
            std::lock_guard<std::mutex> lock(entry->cancel_mu);
            entry->cancel_fn = std::move(fn);
        };
        const AgentTurnResult res = backend_->run_new_thread_turn(
            cfg, item, formatted, stop_requested_, reg_cancel);
        if (res.ok) {
            handled_without_studio_outbox = true;
            autonomous_thread_launches_.fetch_add(1);
            if (daemon_log_) {
                daemon_log_->append_line(
                    "[" + format_epoch_iso(current_epoch_sec()) + "] Autonomous watch thread " +
                    res.thread_id + " handled event"
                );
            }
            if (notify_sink_) {
                const std::string src = item.event.source.empty() ? std::string("System") : item.event.source;
                NotificationPayload p;
                p.title = "Ciel: " + src;
                p.body = res.response_summary.empty()
                    ? ("Completed background check for " + src)
                    : res.response_summary;
                p.urgency = (item.event.severity_hint == SeverityHint::Critical) ? "critical" : "normal";
                p.source = item.event.source;
                p.thread_id = res.thread_id;
                p.event_text = item.event.text;
                p.actions = {{"open", "Open in Ciel"}, {"dismiss", "Dismiss"}};
                (void)notify_sink_->send(p, notify_action_cb_);
            }
        } else {
            degrade_to_outbox(cfg, item, outbox_id, res.error.empty() ? "autonomous delivery failed" : res.error);
        }
    }

    if (handled_without_studio_outbox && !outbox_id.empty()) {
        (void)SystemEventOutbox::mark_handled(cfg.handled_events_path(), outbox_id);
    }

    {
        std::lock_guard<std::mutex> lock(mu_);
        in_flight_keys_.erase(dedup_key);
    }
    entry->done.store(true);
    active_workers_.fetch_sub(1);
    idle_cv_.notify_all();
}

} // namespace ciel::watch
