#pragma once

#include "watch/agent_delivery.hpp"
#include "watch/feedback.hpp"
#include "watch/notifier.hpp"
#include "watch/rotating_log.hpp"
#include "watch/sources.hpp"
#include "watch/tray_sni.hpp"
#include "watch/triage.hpp"
#include "watch/watch_config.hpp"
#include "watch/watch_event.hpp"
#include "watch/webhook_server.hpp"

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace ciel::watch {

struct DaemonPidInfo {
    int64_t pid = 0;
    int64_t parent_pid = 0;
    int64_t start_time = 0;
};

enum class DaemonSpawnAction {
    SpawnFresh,
    AdoptExisting,
    KillOrphanAndSpawn
};

struct DaemonSpawnDecision {
    DaemonSpawnAction action = DaemonSpawnAction::SpawnFresh;
    int64_t existing_pid = 0;
    int64_t recorded_parent_pid = 0;
};

using PidAliveFn = std::function<bool(int64_t pid)>;

[[nodiscard]] std::string daemon_pidfile_path(const WatchConfig& cfg);
[[nodiscard]] std::string default_daemon_pidfile_path();
[[nodiscard]] std::optional<DaemonPidInfo> parse_daemon_pidfile(std::string_view content);
[[nodiscard]] std::optional<DaemonPidInfo> read_daemon_pidfile(const std::string& path);
bool write_daemon_pidfile(const std::string& path, const DaemonPidInfo& info);
bool remove_daemon_pidfile_if_owned(const std::string& path, int64_t expected_pid);
[[nodiscard]] bool is_process_alive(int64_t pid);
bool terminate_process_with_escalation(int64_t pid, int sigterm_wait_ms = 2000, int sigkill_wait_ms = 500);

[[nodiscard]] DaemonSpawnDecision decide_daemon_spawn(
    const std::optional<DaemonPidInfo>& pid_info,
    int64_t self_pid,
    const PidAliveFn& is_alive = {}
);

struct WatchStepReport {
    size_t polled_events = 0;
    size_t queued_events = 0;
    size_t triaged_events = 0;
    size_t ignored_count = 0;
    size_t deferred_count = 0;
    size_t interrupt_count = 0;
    size_t act_count = 0;
    bool digest_flushed = false;
    uint64_t model_calls = 0;
    size_t agent_dispatched_count = 0;
    size_t agent_suppressed_count = 0;
};

/// Orchestrates dumb sources -> debounced queue -> triage -> policy -> delivery -> SNI tray state.
class WatchDaemon {
public:
    using StateObserver = std::function<void(TrayState state, const std::string& detail)>;

    explicit WatchDaemon(
        WatchConfig cfg,
        std::unique_ptr<INotifySink> notify_sink = nullptr,
        std::unique_ptr<ITriageModelBackend> triage_backend = nullptr,
        std::vector<std::unique_ptr<ISourceAdapter>> custom_sources = {},
        bool use_default_sources = true,
        std::unique_ptr<IAgentDeliveryBackend> agent_backend = nullptr
    );

    void set_state_observer(StateObserver obs);

    /// Runs one poll -> debounce -> triage -> deliver -> digest-check cycle.
    WatchStepReport run_once(int64_t now_epoch = 0);

    /// Runs the resident daemon loop until `stop_flag` becomes true or parent process exits.
    void run_loop(std::atomic<bool>& stop_flag, StatusNotifierTray* tray = nullptr, int64_t expected_ppid = 0);

    /// Injects an external event directly into the debounced queue.
    bool submit_event(WatchEvent ev);

    /// Flushes pending digest immediately.
    bool flush_digest_now(int64_t now_epoch = 0);

    [[nodiscard]] const WatchConfig& config() const noexcept { return cfg_; }
    [[nodiscard]] DebouncedEventQueue& queue() noexcept { return queue_; }
    [[nodiscard]] DigestBatcher& digest_batcher() noexcept { return digest_batcher_; }
    [[nodiscard]] FeedbackManager& feedback() noexcept { return feedback_; }
    [[nodiscard]] TriageEngine& triage_engine() noexcept { return triage_; }
    [[nodiscard]] RotatingLog& audit_log() noexcept { return audit_log_; }
    [[nodiscard]] RotatingLog& daemon_log() noexcept { return daemon_log_; }
    [[nodiscard]] AgentEventDispatcher& agent_dispatcher() noexcept { return agent_dispatcher_; }
    [[nodiscard]] WebhookServer* webhook_server() noexcept { return webhook_server_.get(); }
    bool wait_for_agent_delivery(int timeout_ms = 5000) { return agent_dispatcher_.wait_for_idle(timeout_ms); }

private:
    void publish_state(TrayState st, const std::string& detail, StatusNotifierTray* tray = nullptr);
    void apply_source_debounces();
    void sync_webhook_server();
    void reload_config_if_changed();
    void record_config_stamp();

    WatchConfig cfg_;
    bool use_default_sources_ = true;
    int64_t config_mtime_ns_ = 0;
    uintmax_t config_file_size_ = 0;
    bool config_stamp_valid_ = false;
    RotatingLog daemon_log_;
    RotatingLog audit_log_;
    DebouncedEventQueue queue_;
    FeedbackManager feedback_;
    DigestBatcher digest_batcher_;
    SystemEventOutbox outbox_;
    TriageEngine triage_;
    Notifier notifier_;
    AgentEventDispatcher agent_dispatcher_;
    std::unique_ptr<WebhookServer> webhook_server_;
    std::vector<std::unique_ptr<ISourceAdapter>> default_sources_;
    std::vector<std::unique_ptr<ISourceAdapter>> custom_sources_;
    StateObserver state_observer_;
    int64_t alert_until_epoch_ = 0;
};

} // namespace ciel::watch
