#pragma once

#include "http_client.hpp"
#include "watch/watch_config.hpp"
#include "watch/watch_event.hpp"

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace ciel::watch {

/// Dumb event source interface: emits structured WatchEvents with no salience judgment.
class ISourceAdapter {
public:
    virtual ~ISourceAdapter() = default;
    [[nodiscard]] virtual std::string name() const = 0;
    virtual void poll(int64_t now_epoch, std::vector<WatchEvent>& out_events) = 0;
};

/// Watches ~/.local/share/ciel/reminders.json for due pending reminders or newly-fired reminders.
class RemindersSource final : public ISourceAdapter {
public:
    RemindersSource(std::string reminders_path, std::string state_path, bool mark_due_fired = true);

    [[nodiscard]] std::string name() const override { return "reminders"; }
    void poll(int64_t now_epoch, std::vector<WatchEvent>& out_events) override;

private:
    void load_seen();
    void save_seen() const;

    std::string reminders_path_;
    std::string state_path_;
    bool mark_due_fired_;
    bool state_initialized_ = false;
    std::unordered_set<std::string> seen_fired_ids_;
};

/// Watches ~/.local/share/ciel/calendar.json for scheduled events with reminders and recurrence.
class CalendarSource final : public ISourceAdapter {
public:
    CalendarSource(std::string calendar_path, std::string state_path);

    [[nodiscard]] std::string name() const override { return "calendar"; }
    void poll(int64_t now_epoch, std::vector<WatchEvent>& out_events) override;

private:
    void load_seen();
    void save_seen() const;

    std::string calendar_path_;
    std::string state_path_;
    std::unordered_set<std::string> seen_occurrence_keys_;
};

/// Watches $XDG_DATA_HOME/ciel/jobs/*.json for background job completions/failures.
class JobsSource final : public ISourceAdapter {
public:
    JobsSource(std::string jobs_dir, std::string state_path);

    [[nodiscard]] std::string name() const override { return "jobs"; }
    void poll(int64_t now_epoch, std::vector<WatchEvent>& out_events) override;

private:
    void load_seen();
    void save_seen() const;

    std::string jobs_dir_;
    std::string state_path_;
    bool state_initialized_ = false;
    std::unordered_set<std::string> seen_terminal_keys_;
};

/// Watches systemd user failed units / watched units and user journal error entries.
class JournalSystemdSource final : public ISourceAdapter {
public:
    using CommandRunner = std::function<bool(const std::string& cmd, std::string& out_stdout)>;

    JournalSystemdSource(
        bool watch_journal,
        bool watch_systemd_units,
        std::vector<std::string> watch_units,
        std::vector<std::string> journal_units,
        std::string state_path,
        CommandRunner runner = nullptr
    );

    [[nodiscard]] std::string name() const override { return "journal_systemd"; }
    void poll(int64_t now_epoch, std::vector<WatchEvent>& out_events) override;
    [[nodiscard]] static std::string current_boot_id();

private:
    void load_state();
    void save_state() const;

    bool watch_journal_;
    bool watch_systemd_units_;
    std::vector<std::string> watch_units_;
    std::vector<std::string> journal_units_;
    std::string state_path_;
    CommandRunner runner_;
    std::string journal_cursor_;
    std::unordered_set<std::string> last_failed_units_;
    std::unordered_map<std::string, std::string> last_unit_states_;
};

/// Watches llama-server / inference engine HTTP health endpoint (state transitions only, no inference).
class EngineHealthSource final : public ISourceAdapter {
public:
    using HealthProbe = std::function<bool(const std::string& url, std::string& out_detail)>;

    EngineHealthSource(
        std::string health_url,
        int poll_interval_sec = 15,
        HealthProbe probe = nullptr
    );

    [[nodiscard]] std::string name() const override { return "engine"; }
    void poll(int64_t now_epoch, std::vector<WatchEvent>& out_events) override;

private:
    enum class HealthState { Unknown, Up, Down };

    std::string health_url_;
    int poll_interval_sec_;
    HealthProbe probe_;
    ciel::HttpClient http_;
    int64_t last_poll_epoch_ = 0;
    HealthState state_ = HealthState::Unknown;
};

/// Tails a log file from persisted offset with truncation/rotation handling and optional pattern filter.
class FileLogSource final : public ISourceAdapter {
public:
    FileLogSource(CustomLogWatchConfig cfg, std::string state_path);

    [[nodiscard]] std::string name() const override { return cfg_.source; }
    void poll(int64_t now_epoch, std::vector<WatchEvent>& out_events) override;

private:
    void load_offset();
    void save_offset() const;

    CustomLogWatchConfig cfg_;
    std::string state_path_;
    uint64_t last_inode_ = 0;
    uint64_t last_offset_ = 0;
    bool offset_loaded_ = false;
};

/// Builds the configured set of default source adapters for a WatchConfig.
[[nodiscard]] std::vector<std::unique_ptr<ISourceAdapter>> build_default_sources(const WatchConfig& cfg);

} // namespace ciel::watch
