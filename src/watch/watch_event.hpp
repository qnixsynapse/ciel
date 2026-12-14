#pragma once

#include <cstdint>
#include <mutex>
#include <nlohmann/json.hpp>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace ciel::watch {

enum class SeverityHint {
    Info,
    Warn,
    Error,
    Critical
};

[[nodiscard]] const char* severity_to_string(SeverityHint sev) noexcept;
[[nodiscard]] SeverityHint severity_from_string(std::string_view raw) noexcept;
[[nodiscard]] std::string format_epoch_iso(int64_t epoch_sec);
[[nodiscard]] int64_t parse_iso_timestamp_epoch(std::string_view iso);

/// Structured dumb event emitted by source adapters: {source, severity_hint, text, ts}.
struct WatchEvent {
    std::string id;
    std::string source;
    SeverityHint severity_hint = SeverityHint::Info;
    std::string text;
    int64_t ts = 0;
    std::string dedup_key;
    nlohmann::json metadata = nlohmann::json::object();
    int collapsed_count = 1;
};

void to_json(nlohmann::json& j, const WatchEvent& ev);
void from_json(const nlohmann::json& j, WatchEvent& ev);

/// Exclusive cross-process advisory lock on a sidecar ".lock" file.
/// Degrades gracefully to a no-op if the lock cannot be acquired.
class FileLock {
public:
    explicit FileLock(std::string path);
    ~FileLock();
    FileLock(const FileLock&) = delete;
    FileLock& operator=(const FileLock&) = delete;

private:
    int fd_ = -1;
};

/// Persistent, thread-safe event queue with adapter-level debounce/coalescing.
class DebouncedEventQueue {
public:
    explicit DebouncedEventQueue(std::string persist_path = "", int default_debounce_sec = 30);

    /// Enqueues an event. Returns true if a new entry was queued or coalesced into an existing
    /// queued entry; returns false if suppressed by an active post-drain cooldown window.
    bool push(WatchEvent ev);

    /// Drains all currently queued events in FIFO order and updates persistence.
    [[nodiscard]] std::vector<WatchEvent> drain();

    /// Returns a snapshot of queued events without removing them.
    [[nodiscard]] std::vector<WatchEvent> snapshot() const;

    [[nodiscard]] size_t size() const;
    [[nodiscard]] bool empty() const;
    [[nodiscard]] size_t suppressed_duplicates() const;

    void set_default_debounce_sec(int sec);
    void set_source_debounce_sec(const std::string& source, int sec);
    void clear();

private:
    struct DebounceRecord {
        int64_t last_emit_ts = 0;
        std::string last_queued_id;
    };

    [[nodiscard]] int debounce_for_locked(const std::string& source) const;
    [[nodiscard]] std::string lock_path() const;
    [[nodiscard]] std::string effective_key_locked(const WatchEvent& ev) const;
    void load_locked();
    void save_locked() const;

    std::string persist_path_;
    int default_debounce_sec_ = 30;
    std::unordered_map<std::string, int> source_debounce_sec_;
    std::vector<WatchEvent> queue_;
    std::unordered_map<std::string, DebounceRecord> recent_keys_;
    uint64_t seq_ = 0;
    int64_t latest_ts_ = 0;
    size_t suppressed_duplicates_ = 0;
    mutable std::mutex mutex_;
};

} // namespace ciel::watch
