#pragma once

#include "config.hpp"
#include "watch/notifier.hpp"
#include "watch/rotating_log.hpp"
#include "watch/triage.hpp"
#include "watch/watch_config.hpp"

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace ciel::watch {

struct ActiveAgentSession {
    bool active = false;
    bool server_slot_busy = false;
    bool has_outbox_client = false;
    bool server_healthy = false;
    std::string thread_id;
    std::string client;
    std::optional<int> idle_slot_id;
};

struct AgentTurnResult {
    bool ok = false;
    std::string thread_id;
    std::string response_summary;
    std::string error;
};

[[nodiscard]] bool should_deliver_to_agent(const TriagedEvent& item) noexcept;
[[nodiscard]] bool is_self_generated_event(
    const WatchEvent& ev,
    const WatchConfig& cfg,
    long self_pid = 0
) noexcept;

class IAgentDeliveryBackend {
public:
    virtual ~IAgentDeliveryBackend() = default;

    [[nodiscard]] virtual ActiveAgentSession probe_session(const WatchConfig& cfg) = 0;

    [[nodiscard]] virtual bool append_to_active_thread(
        const WatchConfig& cfg,
        const ActiveAgentSession& session,
        const TriagedEvent& item,
        const std::string& formatted_event
    ) = 0;

    [[nodiscard]] virtual AgentTurnResult run_new_thread_turn(
        const WatchConfig& cfg,
        const TriagedEvent& item,
        const std::string& formatted_event,
        const std::atomic<bool>& cancel_flag,
        const std::function<void(std::function<void()>)>& register_cancel = nullptr
    ) = 0;
};

class CielAgentDeliveryBackend final : public IAgentDeliveryBackend {
public:
    using SettingsLoader = std::function<bool(ciel::Config&)>;

    CielAgentDeliveryBackend() = default;
    explicit CielAgentDeliveryBackend(ciel::Config base_config);
    explicit CielAgentDeliveryBackend(SettingsLoader settings_loader);

    [[nodiscard]] ActiveAgentSession probe_session(const WatchConfig& cfg) override;

    [[nodiscard]] bool append_to_active_thread(
        const WatchConfig& cfg,
        const ActiveAgentSession& session,
        const TriagedEvent& item,
        const std::string& formatted_event
    ) override;

    [[nodiscard]] AgentTurnResult run_new_thread_turn(
        const WatchConfig& cfg,
        const TriagedEvent& item,
        const std::string& formatted_event,
        const std::atomic<bool>& cancel_flag,
        const std::function<void(std::function<void()>)>& register_cancel = nullptr
    ) override;

private:
    [[nodiscard]] ciel::Config load_effective_settings() const;

    std::optional<ciel::Config> injected_config_;
    SettingsLoader settings_loader_;
};

enum class AgentSubmitResult {
    Dispatched,
    IgnoredPolicy,
    SuppressedSelf,
    SuppressedDedup,
    ConcurrencyLimited
};

/// Non-blocking, bounded async dispatcher that delivers warranting watch events
/// to an active agent thread or spawns a new autonomous agent thread.
class AgentEventDispatcher {
public:
    AgentEventDispatcher(
        WatchConfig cfg,
        std::unique_ptr<IAgentDeliveryBackend> backend = nullptr,
        SystemEventOutbox* outbox = nullptr,
        INotifySink* notify_sink = nullptr,
        RotatingLog* daemon_log = nullptr,
        ActionCallback notify_action_cb = nullptr
    );
    ~AgentEventDispatcher();

    AgentEventDispatcher(const AgentEventDispatcher&) = delete;
    AgentEventDispatcher& operator=(const AgentEventDispatcher&) = delete;

    void update_config(const WatchConfig& cfg);

    AgentSubmitResult submit(
        const TriagedEvent& item,
        std::string outbox_id = "",
        int64_t now_epoch = 0
    );

    bool wait_for_idle(int timeout_ms = 5000);
    void stop();

    [[nodiscard]] uint64_t dispatched_count() const noexcept { return dispatched_count_.load(); }
    [[nodiscard]] uint64_t active_worker_count() const noexcept { return active_workers_.load(); }
    [[nodiscard]] uint64_t suppressed_self_count() const noexcept { return suppressed_self_count_.load(); }
    [[nodiscard]] uint64_t suppressed_dedup_count() const noexcept { return suppressed_dedup_count_.load(); }
    [[nodiscard]] uint64_t concurrency_limited_count() const noexcept { return concurrency_limited_count_.load(); }
    [[nodiscard]] uint64_t active_thread_deliveries() const noexcept { return active_thread_deliveries_.load(); }
    [[nodiscard]] uint64_t autonomous_thread_launches() const noexcept { return autonomous_thread_launches_.load(); }
    [[nodiscard]] uint64_t fallback_count() const noexcept { return fallback_count_.load(); }

private:
    struct WorkerEntry {
        std::thread thread;
        std::atomic<bool> done{false};
        std::mutex cancel_mu;
        std::function<void()> cancel_fn;
    };

    [[nodiscard]] std::string delivery_key(const WatchEvent& ev) const;
    void reap_finished_workers_locked();
    void execute_delivery(
        std::shared_ptr<WorkerEntry> entry,
        WatchConfig cfg,
        TriagedEvent item,
        std::string outbox_id,
        std::string dedup_key,
        int64_t now_epoch
    );
    void degrade_to_outbox(const WatchConfig& cfg, const TriagedEvent& item, const std::string& outbox_id, const std::string& reason);

    mutable std::mutex mu_;
    WatchConfig cfg_;
    std::unique_ptr<IAgentDeliveryBackend> backend_;
    SystemEventOutbox* outbox_ = nullptr;
    INotifySink* notify_sink_ = nullptr;
    RotatingLog* daemon_log_ = nullptr;
    ActionCallback notify_action_cb_;

    std::unordered_map<std::string, int64_t> recent_deliveries_;
    std::unordered_set<std::string> in_flight_keys_;
    std::vector<std::shared_ptr<WorkerEntry>> workers_;
    std::condition_variable idle_cv_;

    std::atomic<bool> stop_requested_{false};
    std::atomic<uint64_t> active_workers_{0};
    std::atomic<uint64_t> dispatched_count_{0};
    std::atomic<uint64_t> suppressed_self_count_{0};
    std::atomic<uint64_t> suppressed_dedup_count_{0};
    std::atomic<uint64_t> concurrency_limited_count_{0};
    std::atomic<uint64_t> active_thread_deliveries_{0};
    std::atomic<uint64_t> autonomous_thread_launches_{0};
    std::atomic<uint64_t> fallback_count_{0};
};

} // namespace ciel::watch
