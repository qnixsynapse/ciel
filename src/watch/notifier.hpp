#pragma once

#include "watch/feedback.hpp"
#include "watch/rotating_log.hpp"
#include "watch/triage.hpp"
#include "watch/watch_config.hpp"

#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_set>
#include <utility>
#include <vector>

namespace ciel::watch {

class AgentEventDispatcher;

struct NotificationAction {
    std::string id;    // e.g. "open", "mute", "dismiss", "approve", "retry"
    std::string label; // e.g. "Open in Ciel", "Mute similar", "Dismiss"
};

struct NotificationPayload {
    std::string title;
    std::string body;
    std::string urgency = "normal"; // "low", "normal", "critical"
    std::string icon = "ciel-studio";
    std::string source;
    std::string thread_id;
    std::string event_text;
    std::vector<NotificationAction> actions;
};

using ActionCallback = std::function<void(const std::string& action_id, const NotificationPayload& payload)>;

/// Pluggable notification delivery interface (notify-send in production, recording sink in tests).
class INotifySink {
public:
    virtual ~INotifySink() = default;
    virtual bool send(const NotificationPayload& payload, ActionCallback on_action) = 0;
};

/// Delivers interactive desktop notifications via `notify-send` (`--action`) without shell interpolation.
class SystemNotifySink final : public INotifySink {
public:
    explicit SystemNotifySink(std::string app_name = "Ciel");
    bool send(const NotificationPayload& payload, ActionCallback on_action) override;

private:
    std::string app_name_;
};

/// Persists deferred events and aggregates them into morning-brief style digests.
class DigestBatcher {
public:
    DigestBatcher(std::string queue_path, std::string state_path, std::vector<std::string> digest_times = {});

    void add(const TriagedEvent& item);
    [[nodiscard]] size_t pending_count() const;
    [[nodiscard]] std::vector<TriagedEvent> pending_items() const;

    [[nodiscard]] bool is_digest_due(int64_t now_epoch, const WatchConfig& cfg);

    /// Formats and clears pending deferred events into a single digest NotificationPayload.
    /// Returns std::nullopt if there are no pending events.
    [[nodiscard]] std::optional<NotificationPayload> flush_digest(
        int64_t now_epoch,
        const std::vector<std::string>& digest_times = {}
    );

private:
    void load_locked();
    void save_queue_locked() const;
    void save_state_locked() const;

    std::string queue_path_;
    std::string state_path_;
    std::vector<TriagedEvent> items_;
    int64_t last_digest_slot_ = 0;
    int64_t last_digest_epoch_ = 0;
    mutable std::mutex mutex_;
};

/// Size-capped JSONL outbox bridging proactive `[SYSTEM EVENT]` messages from ciel-watch to ciel / ciel-studio.
struct OutboxEventRecord {
    std::string id;
    int64_t ts = 0;
    std::string source;
    std::string action;
    std::string thread_id;
    std::string text;
};

class SystemEventOutbox {
public:
    explicit SystemEventOutbox(std::string path, size_t max_bytes = 512 * 1024, int max_rotations = 2);

    [[nodiscard]] static std::string format_event_text(const WatchEvent& ev, const TriageDecision& decision);

    bool publish(const WatchEvent& ev, const TriageDecision& decision, std::string* out_id = nullptr);
    bool publish_raw(
        std::string source,
        std::string action,
        std::string text,
        std::string thread_id = "",
        std::string* out_id = nullptr
    );

    /// Reads unseen outbox records starting after persisted byte offset in `cursor_path`.
    [[nodiscard]] static std::vector<OutboxEventRecord> poll_unseen(
        const std::string& outbox_path,
        const std::string& cursor_path
    );

    static bool mark_handled(const std::string& state_path, const std::string& event_id);
    [[nodiscard]] static std::unordered_set<std::string> load_handled_ids(const std::string& state_path);

private:
    RotatingLog log_;
    uint64_t seq_ = 0;
    mutable std::mutex mutex_;
};

/// High-level delivery coordinator: routes InterruptNow -> toast, DeferToDigest -> DigestBatcher,
/// Act -> SystemEventOutbox (+ optional toast), and handles interactive notification action callbacks.
class Notifier {
public:
    Notifier(
        WatchConfig cfg,
        std::unique_ptr<INotifySink> sink,
        DigestBatcher* digest_batcher,
        SystemEventOutbox* outbox,
        FeedbackManager* feedback,
        RotatingLog* daemon_log = nullptr
    );

    void update_config(const WatchConfig& cfg);
    void set_agent_dispatcher(AgentEventDispatcher* dispatcher) noexcept { agent_dispatcher_ = dispatcher; }
    [[nodiscard]] INotifySink* sink() noexcept { return sink_.get(); }
    void deliver(const TriagedEvent& item, int64_t now_epoch = 0);
    bool flush_digest_if_due(int64_t now_epoch, bool force = false);
    void handle_notification_action(const std::string& action_id, const NotificationPayload& payload);

    static void launch_studio(const std::string& studio_cmd, const std::string& thread_id = "");

private:
    [[nodiscard]] NotificationPayload build_toast_payload(const TriagedEvent& item) const;
    [[nodiscard]] bool should_toast_event(const TriagedEvent& item) const;

    WatchConfig cfg_;
    std::unique_ptr<INotifySink> sink_;
    DigestBatcher* digest_batcher_ = nullptr;
    SystemEventOutbox* outbox_ = nullptr;
    FeedbackManager* feedback_ = nullptr;
    RotatingLog* daemon_log_ = nullptr;
    AgentEventDispatcher* agent_dispatcher_ = nullptr;
};

} // namespace ciel::watch
