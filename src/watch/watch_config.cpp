#include "watch/watch_config.hpp"

#include "config.hpp"
#include "python_shell.hpp"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <nlohmann/json.hpp>

namespace ciel::watch {

namespace fs = std::filesystem;

namespace {

std::string xdg_data_base() {
    const char* xdg = std::getenv("XDG_DATA_HOME");
    if (xdg && *xdg) {
        return std::string(xdg);
    }
    const char* home = std::getenv("HOME");
    if (home && *home) {
        return (fs::path(home) / ".local" / "share").string();
    }
    return fs::temp_directory_path().string();
}

std::string to_lower_copy(std::string s) {
    for (char& ch : s) {
        ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    }
    return s;
}

} // namespace

std::string default_watch_config_path() {
    return (fs::path(ciel::default_config_dir()) / "watch.json").string();
}

std::string default_watch_data_dir() {
    return (fs::path(xdg_data_base()) / "ciel" / "watch").string();
}

std::string default_reminders_path() {
    return (fs::path(xdg_data_base()) / "ciel" / "reminders.json").string();
}

std::string default_calendar_path() {
    return (fs::path(xdg_data_base()) / "ciel" / "calendar.json").string();
}

const char* interrupt_mode_to_string(InterruptMode mode) noexcept {
    switch (mode) {
        case InterruptMode::Instant: return "instant";
        case InterruptMode::Digest: return "digest";
    }
    return "instant";
}

InterruptMode interrupt_mode_from_string(const std::string& raw) noexcept {
    if (to_lower_copy(raw) == "digest") return InterruptMode::Digest;
    return InterruptMode::Instant;
}

const char* triage_mode_to_string(TriageMode mode) noexcept {
    switch (mode) {
        case TriageMode::RulesOnly: return "rules_only";
        case TriageMode::Hybrid: return "hybrid";
        case TriageMode::SmallModel: return "small_model";
    }
    return "hybrid";
}

TriageMode triage_mode_from_string(const std::string& raw) noexcept {
    const std::string lower = to_lower_copy(raw);
    if (lower == "rules_only" || lower == "rules") return TriageMode::RulesOnly;
    if (lower == "small_model" || lower == "model") return TriageMode::SmallModel;
    return TriageMode::Hybrid;
}

std::string WatchConfig::resolved_data_dir() const {
    return data_dir.empty() ? default_watch_data_dir() : data_dir;
}

std::string WatchConfig::resolved_config_path() const {
    return config_path.empty() ? default_watch_config_path() : config_path;
}

std::string WatchConfig::resolved_reminders_path() const {
    return reminders_path.empty() ? default_reminders_path() : reminders_path;
}

std::string WatchConfig::resolved_calendar_path() const {
    return calendar_path.empty() ? default_calendar_path() : calendar_path;
}

std::string WatchConfig::resolved_jobs_registry_dir() const {
    return ciel::resolve_jobs_registry_dir(jobs_registry_dir);
}

std::string WatchConfig::resolved_memory_dir() const {
    return memory_dir.empty() ? ciel::default_memory_dir() : memory_dir;
}

std::string WatchConfig::queue_path() const {
    return (fs::path(resolved_data_dir()) / "events_queue.json").string();
}

std::string WatchConfig::digest_queue_path() const {
    return (fs::path(resolved_data_dir()) / "digest_queue.json").string();
}

std::string WatchConfig::digest_state_path() const {
    return (fs::path(resolved_data_dir()) / "digest_state.json").string();
}

std::string WatchConfig::audit_log_path() const {
    return (fs::path(resolved_data_dir()) / "triage_audit.jsonl").string();
}

std::string WatchConfig::daemon_log_path() const {
    return (fs::path(resolved_data_dir()) / "logs" / "ciel-watch.log").string();
}

std::string WatchConfig::suppression_rules_path() const {
    return (fs::path(resolved_data_dir()) / "suppression_rules.json").string();
}

std::string WatchConfig::outbox_events_path() const {
    return (fs::path(resolved_data_dir()) / "system_events_outbox.jsonl").string();
}

std::string WatchConfig::handled_events_path() const {
    return (fs::path(state_dir()) / "handled_outbox_events.json").string();
}

std::string WatchConfig::state_dir() const {
    return (fs::path(resolved_data_dir()) / "state").string();
}

bool load_watch_config(WatchConfig& cfg, const std::string& path) {
    const std::string target = !path.empty() ? path
        : (!cfg.config_path.empty() ? cfg.config_path : default_watch_config_path());
    std::ifstream ifs(target);
    if (!ifs.is_open()) return false;
    try {
        nlohmann::json j = nlohmann::json::parse(ifs);
        if (!j.is_object()) return false;

        if (j.contains("enabled") && j["enabled"].is_boolean()) {
            cfg.enabled = j["enabled"].get<bool>();
        }
        if (j.contains("poll_interval_ms") && j["poll_interval_ms"].is_number_integer()) {
            cfg.poll_interval_ms = std::max(200, j["poll_interval_ms"].get<int>());
        }
        if (j.contains("default_debounce_sec") && j["default_debounce_sec"].is_number_integer()) {
            cfg.default_debounce_sec = std::max(0, j["default_debounce_sec"].get<int>());
        }
        if (j.contains("interrupt_mode") && j["interrupt_mode"].is_string()) {
            cfg.interrupt_mode = interrupt_mode_from_string(j["interrupt_mode"].get<std::string>());
        }
        if (j.contains("quiet_hours_enabled") && j["quiet_hours_enabled"].is_boolean()) {
            cfg.quiet_hours_enabled = j["quiet_hours_enabled"].get<bool>();
        }
        if (j.contains("quiet_hours_start") && j["quiet_hours_start"].is_string()) {
            cfg.quiet_hours_start = j["quiet_hours_start"].get<std::string>();
        }
        if (j.contains("quiet_hours_end") && j["quiet_hours_end"].is_string()) {
            cfg.quiet_hours_end = j["quiet_hours_end"].get<std::string>();
        }
        if (j.contains("quiet_hours_allow_critical") && j["quiet_hours_allow_critical"].is_boolean()) {
            cfg.quiet_hours_allow_critical = j["quiet_hours_allow_critical"].get<bool>();
        }
        if (j.contains("digest_times") && j["digest_times"].is_array()) {
            std::vector<std::string> times;
            for (const auto& t : j["digest_times"]) {
                if (t.is_string() && !t.get<std::string>().empty()) {
                    times.push_back(t.get<std::string>());
                }
            }
            if (!times.empty()) cfg.digest_times = std::move(times);
        }
        if (j.contains("digest_interval_sec") && j["digest_interval_sec"].is_number_integer()) {
            cfg.digest_interval_sec = std::max(0, j["digest_interval_sec"].get<int>());
        }
        if (j.contains("triage_mode") && j["triage_mode"].is_string()) {
            cfg.triage_mode = triage_mode_from_string(j["triage_mode"].get<std::string>());
        }
        if (j.contains("triage_model_enabled") && j["triage_model_enabled"].is_boolean()) {
            cfg.triage_model_enabled = j["triage_model_enabled"].get<bool>();
        }
        if (j.contains("triage_llama_url") && j["triage_llama_url"].is_string()) {
            cfg.triage_llama_url = j["triage_llama_url"].get<std::string>();
        }
        if (j.contains("triage_model") && j["triage_model"].is_string()) {
            cfg.triage_model = j["triage_model"].get<std::string>();
        }
        if (j.contains("triage_timeout_ms") && j["triage_timeout_ms"].is_number_integer()) {
            cfg.triage_timeout_ms = std::max(500, j["triage_timeout_ms"].get<int>());
        }
        if (j.contains("agent_delivery_enabled") && j["agent_delivery_enabled"].is_boolean()) {
            cfg.agent_delivery_enabled = j["agent_delivery_enabled"].get<bool>();
        }
        if (j.contains("agent_llama_url") && j["agent_llama_url"].is_string()) {
            cfg.agent_llama_url = j["agent_llama_url"].get<std::string>();
        }
        if (j.contains("agent_model") && j["agent_model"].is_string()) {
            cfg.agent_model = j["agent_model"].get<std::string>();
        }
        if (j.contains("max_concurrent_agent_threads") && j["max_concurrent_agent_threads"].is_number_integer()) {
            cfg.max_concurrent_agent_threads = std::max(1, j["max_concurrent_agent_threads"].get<int>());
        }
        if (j.contains("agent_delivery_dedup_sec") && j["agent_delivery_dedup_sec"].is_number_integer()) {
            cfg.agent_delivery_dedup_sec = std::max(0, j["agent_delivery_dedup_sec"].get<int>());
        }
        if (j.contains("agent_drain_idle_sec") && j["agent_drain_idle_sec"].is_number_integer()) {
            cfg.agent_drain_idle_sec = std::max(0, j["agent_drain_idle_sec"].get<int>());
        }
        if (j.contains("agent_max_tool_iterations") && j["agent_max_tool_iterations"].is_number_integer()) {
            cfg.agent_max_tool_iterations = std::max(1, j["agent_max_tool_iterations"].get<int>());
        }
        if (j.contains("event_toast_enabled") && j["event_toast_enabled"].is_boolean()) {
            cfg.event_toast_enabled = j["event_toast_enabled"].get<bool>();
        }
        if (j.contains("reminders_enabled") && j["reminders_enabled"].is_boolean()) {
            cfg.reminders_enabled = j["reminders_enabled"].get<bool>();
        }
        if (j.contains("reminders_path") && j["reminders_path"].is_string()) {
            cfg.reminders_path = j["reminders_path"].get<std::string>();
        }
        if (j.contains("calendar_enabled") && j["calendar_enabled"].is_boolean()) {
            cfg.calendar_enabled = j["calendar_enabled"].get<bool>();
        }
        if (j.contains("calendar_path") && j["calendar_path"].is_string()) {
            cfg.calendar_path = j["calendar_path"].get<std::string>();
        }
        if (j.contains("journal_enabled") && j["journal_enabled"].is_boolean()) {
            cfg.journal_enabled = j["journal_enabled"].get<bool>();
        }
        if (j.contains("journal_units") && j["journal_units"].is_array()) {
            cfg.journal_units.clear();
            for (const auto& u : j["journal_units"]) {
                if (u.is_string() && !u.get<std::string>().empty()) {
                    cfg.journal_units.push_back(u.get<std::string>());
                }
            }
        }
        if (j.contains("systemd_units_enabled") && j["systemd_units_enabled"].is_boolean()) {
            cfg.systemd_units_enabled = j["systemd_units_enabled"].get<bool>();
        }
        if (j.contains("systemd_watch_units") && j["systemd_watch_units"].is_array()) {
            cfg.systemd_watch_units.clear();
            for (const auto& u : j["systemd_watch_units"]) {
                if (u.is_string() && !u.get<std::string>().empty()) {
                    cfg.systemd_watch_units.push_back(u.get<std::string>());
                }
            }
        }
        if (j.contains("engine_health_enabled") && j["engine_health_enabled"].is_boolean()) {
            cfg.engine_health_enabled = j["engine_health_enabled"].get<bool>();
        }
        if (j.contains("engine_health_url") && j["engine_health_url"].is_string()) {
            cfg.engine_health_url = j["engine_health_url"].get<std::string>();
        }
        if (j.contains("engine_poll_sec") && j["engine_poll_sec"].is_number_integer()) {
            cfg.engine_poll_sec = std::max(1, j["engine_poll_sec"].get<int>());
        }
        if (j.contains("jobs_enabled") && j["jobs_enabled"].is_boolean()) {
            cfg.jobs_enabled = j["jobs_enabled"].get<bool>();
        }
        if (j.contains("jobs_registry_dir") && j["jobs_registry_dir"].is_string()) {
            cfg.jobs_registry_dir = j["jobs_registry_dir"].get<std::string>();
        }
        if (j.contains("custom_log_files") && j["custom_log_files"].is_array()) {
            cfg.custom_log_files.clear();
            for (const auto& item : j["custom_log_files"]) {
                if (!item.is_object()) continue;
                CustomLogWatchConfig cl;
                cl.id = item.value("id", "");
                cl.enabled = item.value("enabled", true);
                cl.source = item.value("source", "log");
                cl.path = item.value("path", "");
                cl.pattern = item.value("pattern", "");
                cl.match_mode = item.value("match_mode", "contains");
                cl.severity = item.value("severity", "warn");
                cl.debounce_sec = std::max(0, item.value("debounce_sec", 30));
                cl.start_from_end = item.value("start_from_end", true);
                cl.prompt = item.value("prompt", "");
                cl.model = item.value("model", "");
                if (!cl.path.empty()) {
                    cfg.custom_log_files.push_back(std::move(cl));
                }
            }
        }
        if (j.contains("webhook_enabled") && j["webhook_enabled"].is_boolean()) {
            cfg.webhook_enabled = j["webhook_enabled"].get<bool>();
        }
        if (j.contains("webhook_host") && j["webhook_host"].is_string()) {
            cfg.webhook_host = j["webhook_host"].get<std::string>();
        }
        if (j.contains("webhook_port") && j["webhook_port"].is_number_integer()) {
            cfg.webhook_port = std::clamp(j["webhook_port"].get<int>(), 1, 65535);
        }
        if (j.contains("webhooks") && j["webhooks"].is_array()) {
            cfg.webhooks.clear();
            for (const auto& item : j["webhooks"]) {
                if (!item.is_object()) continue;
                WebhookRouteConfig wh;
                wh.id = item.value("id", "");
                wh.enabled = item.value("enabled", true);
                wh.path = item.value("path", "");
                if (!wh.path.empty() && wh.path[0] != '/') {
                    wh.path = "/" + wh.path;
                }
                wh.source = item.value("source", "webhook");
                wh.secret = item.value("secret", "");
                wh.severity = item.value("severity", "info");
                wh.debounce_sec = std::max(0, item.value("debounce_sec", 5));
                wh.prompt = item.value("prompt", "");
                wh.model = item.value("model", "");
                if (!wh.path.empty()) {
                    cfg.webhooks.push_back(std::move(wh));
                }
            }
        }
        if (j.contains("data_dir") && j["data_dir"].is_string()) {
            cfg.data_dir = j["data_dir"].get<std::string>();
        }
        if (j.contains("memory_dir") && j["memory_dir"].is_string()) {
            cfg.memory_dir = j["memory_dir"].get<std::string>();
        }
        if (j.contains("max_log_bytes") && j["max_log_bytes"].is_number_unsigned()) {
            cfg.max_log_bytes = std::max<size_t>(4096, j["max_log_bytes"].get<size_t>());
        }
        if (j.contains("max_log_rotations") && j["max_log_rotations"].is_number_integer()) {
            cfg.max_log_rotations = std::max(0, j["max_log_rotations"].get<int>());
        }
        if (j.contains("notify_app_name") && j["notify_app_name"].is_string()) {
            cfg.notify_app_name = j["notify_app_name"].get<std::string>();
        }
        if (j.contains("studio_command") && j["studio_command"].is_string()) {
            cfg.studio_command = j["studio_command"].get<std::string>();
        }
        return true;
    } catch (...) {
        return false;
    }
}

bool save_watch_config(const WatchConfig& cfg, const std::string& path) {
    const std::string target = !path.empty() ? path
        : (!cfg.config_path.empty() ? cfg.config_path : default_watch_config_path());
    try {
        fs::path p(target);
        if (p.has_parent_path()) {
            std::error_code ec;
            fs::create_directories(p.parent_path(), ec);
        }
        nlohmann::json custom_logs = nlohmann::json::array();
        for (const auto& cl : cfg.custom_log_files) {
            custom_logs.push_back({
                {"id", cl.id},
                {"enabled", cl.enabled},
                {"source", cl.source},
                {"path", cl.path},
                {"pattern", cl.pattern},
                {"match_mode", cl.match_mode},
                {"severity", cl.severity},
                {"debounce_sec", cl.debounce_sec},
                {"start_from_end", cl.start_from_end},
                {"prompt", cl.prompt},
                {"model", cl.model}
            });
        }
        nlohmann::json webhooks = nlohmann::json::array();
        for (const auto& wh : cfg.webhooks) {
            webhooks.push_back({
                {"id", wh.id},
                {"enabled", wh.enabled},
                {"path", wh.path},
                {"source", wh.source},
                {"secret", wh.secret},
                {"severity", wh.severity},
                {"debounce_sec", wh.debounce_sec},
                {"prompt", wh.prompt},
                {"model", wh.model}
            });
        }
        nlohmann::json j = {
            {"enabled", cfg.enabled},
            {"poll_interval_ms", cfg.poll_interval_ms},
            {"default_debounce_sec", cfg.default_debounce_sec},
            {"interrupt_mode", interrupt_mode_to_string(cfg.interrupt_mode)},
            {"quiet_hours_enabled", cfg.quiet_hours_enabled},
            {"quiet_hours_start", cfg.quiet_hours_start},
            {"quiet_hours_end", cfg.quiet_hours_end},
            {"quiet_hours_allow_critical", cfg.quiet_hours_allow_critical},
            {"digest_times", cfg.digest_times},
            {"digest_interval_sec", cfg.digest_interval_sec},
            {"triage_mode", triage_mode_to_string(cfg.triage_mode)},
            {"triage_model_enabled", cfg.triage_model_enabled},
            {"triage_llama_url", cfg.triage_llama_url},
            {"triage_model", cfg.triage_model},
            {"triage_timeout_ms", cfg.triage_timeout_ms},
            {"agent_delivery_enabled", cfg.agent_delivery_enabled},
            {"agent_llama_url", cfg.agent_llama_url},
            {"agent_model", cfg.agent_model},
            {"max_concurrent_agent_threads", cfg.max_concurrent_agent_threads},
            {"agent_delivery_dedup_sec", cfg.agent_delivery_dedup_sec},
            {"agent_drain_idle_sec", cfg.agent_drain_idle_sec},
            {"agent_max_tool_iterations", cfg.agent_max_tool_iterations},
            {"event_toast_enabled", cfg.event_toast_enabled},
            {"reminders_enabled", cfg.reminders_enabled},
            {"reminders_path", cfg.reminders_path},
            {"calendar_enabled", cfg.calendar_enabled},
            {"calendar_path", cfg.calendar_path},
            {"journal_enabled", cfg.journal_enabled},
            {"journal_units", cfg.journal_units},
            {"systemd_units_enabled", cfg.systemd_units_enabled},
            {"systemd_watch_units", cfg.systemd_watch_units},
            {"engine_health_enabled", cfg.engine_health_enabled},
            {"engine_health_url", cfg.engine_health_url},
            {"engine_poll_sec", cfg.engine_poll_sec},
            {"jobs_enabled", cfg.jobs_enabled},
            {"jobs_registry_dir", cfg.jobs_registry_dir},
            {"custom_log_files", std::move(custom_logs)},
            {"webhook_enabled", cfg.webhook_enabled},
            {"webhook_host", cfg.webhook_host},
            {"webhook_port", cfg.webhook_port},
            {"webhooks", std::move(webhooks)},
            {"data_dir", cfg.data_dir},
            {"memory_dir", cfg.memory_dir},
            {"max_log_bytes", cfg.max_log_bytes},
            {"max_log_rotations", cfg.max_log_rotations},
            {"notify_app_name", cfg.notify_app_name},
            {"studio_command", cfg.studio_command}
        };
        const std::string tmp = target + ".tmp";
        {
            std::ofstream ofs(tmp, std::ios::binary | std::ios::trunc);
            if (!ofs.is_open()) return false;
            ofs << j.dump(2) << "\n";
            ofs.flush();
            if (!ofs.good()) return false;
        }
        std::error_code ec;
        fs::rename(tmp, target, ec);
        if (ec) {
            fs::remove(tmp, ec);
            return false;
        }
        return true;
    } catch (...) {
        return false;
    }
}

} // namespace ciel::watch
