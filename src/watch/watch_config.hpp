#pragma once

#include <cstddef>
#include <string>
#include <vector>

namespace ciel::watch {

enum class InterruptMode {
    Instant,
    Digest
};

enum class TriageMode {
    RulesOnly,
    Hybrid,
    SmallModel
};

struct CustomLogWatchConfig {
    std::string id;
    bool enabled = true;
    std::string source = "log";
    std::string path;
    std::string pattern;              // string/regex condition (empty = all new lines)
    std::string match_mode = "contains"; // "contains" | "icase" | "regex"
    std::string severity = "warn";
    int debounce_sec = 30;
    bool start_from_end = true;       // avoid replaying old log history on new monitor
    std::string prompt;               // optional agent instruction attached on match
    std::string model;                // optional per-monitor model override for agent delivery
};

struct WebhookRouteConfig {
    std::string id;
    bool enabled = true;
    std::string path;                 // e.g. "/hooks/deploy"
    std::string source = "webhook";
    std::string secret;               // optional Bearer / X-Webhook-Secret
    std::string severity = "info";
    int debounce_sec = 5;
    std::string prompt;               // optional agent instruction attached on hit
    std::string model;                // optional per-webhook model override for agent delivery
};

struct WatchConfig {
    bool enabled = true;
    int poll_interval_ms = 2000;
    int default_debounce_sec = 30;

    // Interrupt & digest policy
    InterruptMode interrupt_mode = InterruptMode::Instant;
    bool quiet_hours_enabled = false;
    std::string quiet_hours_start = "22:00";
    std::string quiet_hours_end = "07:00";
    bool quiet_hours_allow_critical = true;
    std::vector<std::string> digest_times = {"08:30", "18:00"};
    int digest_interval_sec = 0; // 0 = scheduled digest_times only

    // Triage configuration (small model stubbed/configurable; never runs inference when queue empty)
    TriageMode triage_mode = TriageMode::Hybrid;
    bool triage_model_enabled = false; // false = use built-in stub/heuristic (no GPU/inference execution)
    std::string triage_llama_url = "http://127.0.0.1:8912";
    std::string triage_model = "";
    int triage_timeout_ms = 5000;

    // Autonomous agent event delivery
    bool agent_delivery_enabled = true;
    std::string agent_llama_url = "";
    std::string agent_model = "";
    int max_concurrent_agent_threads = 2;
    int agent_delivery_dedup_sec = 60;
    // Queued system events only drain autonomously after the model has been idle
    // for at least this many seconds (0 = drain immediately). Prevents a backlog
    // accumulated while unloaded from flushing right after a model load.
    int agent_drain_idle_sec = 1200;
    int agent_max_tool_iterations = 16;

    // When false, triaged events route only to the agent/outbox without desktop
    // toasts. Reminder toasts always fire regardless of this flag.
    bool event_toast_enabled = false;

    // Source adapter configuration (no hardcoded system watchers by default;
    // agent configures custom log monitors, webhooks, and calendar entries).
    bool reminders_enabled = true;
    std::string reminders_path; // empty = $XDG_DATA_HOME/ciel/reminders.json
    bool calendar_enabled = true;
    std::string calendar_path;  // empty = $XDG_DATA_HOME/ciel/calendar.json
    bool journal_enabled = false;
    std::vector<std::string> journal_units;
    bool systemd_units_enabled = false;
    std::vector<std::string> systemd_watch_units;
    bool engine_health_enabled = false;
    std::string engine_health_url;
    int engine_poll_sec = 15;
    bool jobs_enabled = true;
    std::string jobs_registry_dir; // empty = $XDG_DATA_HOME/ciel/jobs
    std::vector<CustomLogWatchConfig> custom_log_files;

    // Inbound HTTP webhook listener (loopback by default)
    bool webhook_enabled = false;
    std::string webhook_host = "127.0.0.1";
    int webhook_port = 8940;
    std::vector<WebhookRouteConfig> webhooks;

    // Storage & size-capped logs
    std::string data_dir;            // empty = $XDG_DATA_HOME/ciel/watch
    std::string memory_dir;          // empty = $XDG_DATA_HOME/ciel/memories
    std::string config_path;         // empty = $XDG_CONFIG_HOME/ciel/watch.json
    size_t max_log_bytes = 512 * 1024;
    int max_log_rotations = 3;
    std::string notify_app_name = "Ciel";
    std::string studio_command = "ciel-studio";

    [[nodiscard]] std::string resolved_data_dir() const;
    [[nodiscard]] std::string resolved_config_path() const;
    [[nodiscard]] std::string resolved_reminders_path() const;
    [[nodiscard]] std::string resolved_calendar_path() const;
    [[nodiscard]] std::string resolved_jobs_registry_dir() const;
    [[nodiscard]] std::string resolved_memory_dir() const;
    [[nodiscard]] std::string queue_path() const;
    [[nodiscard]] std::string digest_queue_path() const;
    [[nodiscard]] std::string digest_state_path() const;
    [[nodiscard]] std::string audit_log_path() const;
    [[nodiscard]] std::string daemon_log_path() const;
    [[nodiscard]] std::string suppression_rules_path() const;
    [[nodiscard]] std::string outbox_events_path() const;
    [[nodiscard]] std::string handled_events_path() const;
    [[nodiscard]] std::string state_dir() const;
};

[[nodiscard]] std::string default_watch_config_path();
[[nodiscard]] std::string default_watch_data_dir();
[[nodiscard]] std::string default_reminders_path();
[[nodiscard]] std::string default_calendar_path();
[[nodiscard]] const char* interrupt_mode_to_string(InterruptMode mode) noexcept;
[[nodiscard]] InterruptMode interrupt_mode_from_string(const std::string& raw) noexcept;
[[nodiscard]] const char* triage_mode_to_string(TriageMode mode) noexcept;
[[nodiscard]] TriageMode triage_mode_from_string(const std::string& raw) noexcept;

bool load_watch_config(WatchConfig& cfg, const std::string& path = "");
bool save_watch_config(const WatchConfig& cfg, const std::string& path = "");

} // namespace ciel::watch
