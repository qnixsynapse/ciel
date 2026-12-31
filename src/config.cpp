#include "config.hpp"

#include <chrono>
#include <cstdlib>
#include <algorithm>
#include <array>
#include <filesystem>
#include <fstream>
#include <nlohmann/json.hpp>

namespace ciel {

namespace fs = std::filesystem;

namespace {

std::string resolve_settings_path(const Config& cfg, const std::string& path) {
    if (!path.empty()) return path;
    if (!cfg.settings_path.empty()) return cfg.settings_path;
    return default_settings_path();
}

std::string trim_ws(std::string_view sv) {
    const size_t first = sv.find_first_not_of(" \t\r\n");
    if (first == std::string_view::npos) return {};
    const size_t last = sv.find_last_not_of(" \t\r\n");
    return std::string(sv.substr(first, last - first + 1));
}

bool is_valid_quick_ask_position(const std::string& value) {
    static const std::array<const char*, 7> kAllowed{
        "center", "top-center", "top-left", "top-right",
        "bottom-center", "bottom-left", "bottom-right"};
    for (const char* pos : kAllowed) {
        if (value == pos) {
            return true;
        }
    }
    return false;
}

bool write_json_atomic(const fs::path& p, const nlohmann::json& j) {
    std::error_code sym_ec;
    fs::path write_target = p;
    if (fs::is_symlink(p, sym_ec)) {
        fs::path resolved = fs::canonical(p, sym_ec);
        if (!sym_ec) {
            write_target = std::move(resolved);
        }
    }
    const auto nonce = std::chrono::steady_clock::now().time_since_epoch().count();
    const fs::path tmp_path(write_target.string() + ".tmp." + std::to_string(nonce));
    {
        std::ofstream ofs(tmp_path, std::ios::trunc);
        if (!ofs.is_open()) {
            return false;
        }
        ofs << j.dump(2) << "\n";
        ofs.flush();
        if (!ofs.good()) {
            std::error_code rm_ec;
            fs::remove(tmp_path, rm_ec);
            return false;
        }
    }
    std::error_code ren_ec;
    fs::rename(tmp_path, write_target, ren_ec);
    if (ren_ec) {
        std::error_code rm_ec;
        fs::remove(tmp_path, rm_ec);
        return false;
    }
    return true;
}

} // namespace

bool UserProfile::empty() const noexcept {
    auto has_non_ws = [](const std::string& s) {
        return s.find_first_not_of(" \t\r\n") != std::string::npos;
    };
    return !has_non_ws(name) && !has_non_ws(pronouns) &&
           !has_non_ws(interests) && !has_non_ws(extra_info);
}

std::string default_config_dir() {
    const char* xdg = std::getenv("XDG_CONFIG_HOME");
    fs::path base;
    if (xdg && *xdg) {
        base = fs::path(xdg);
    } else {
        const char* home = std::getenv("HOME");
        base = home ? (fs::path(home) / ".config") : fs::temp_directory_path();
    }
    return (base / "ciel").string();
}

std::string default_settings_path() {
    return (fs::path(default_config_dir()) / "settings.json").string();
}

std::string default_cli_settings_path() {
    return (fs::path(default_config_dir()) / "cli_settings.json").string();
}

std::string default_user_profile_path() {
    return (fs::path(default_config_dir()) / "user_profile.json").string();
}

std::string default_onboarding_flag_path() {
    return (fs::path(default_config_dir()) / "onboarding_complete").string();
}

std::string default_memory_dir() {
    const char* xdg = std::getenv("XDG_DATA_HOME");
    fs::path base;
    if (xdg && *xdg) {
        base = fs::path(xdg);
    } else {
        const char* home = std::getenv("HOME");
        base = home ? (fs::path(home) / ".local" / "share") : fs::temp_directory_path();
    }
    return (base / "ciel" / "memories").string();
}

bool load_settings(Config& cfg, const std::string& path) {
    std::string target = resolve_settings_path(cfg, path);
    std::ifstream ifs(target);
    if (!ifs.is_open()) {
        return false;
    }
    try {
        nlohmann::json j = nlohmann::json::parse(ifs);
        if (!j.is_object()) return false;
        if (j.contains("provider") && j["provider"].is_string() && !j["provider"].get<std::string>().empty()) {
            cfg.provider = j["provider"].get<std::string>();
        }
        if (j.contains("llama_url") && j["llama_url"].is_string()) {
            std::string url = trim_ws(j["llama_url"].get<std::string>());
            if (!url.empty()) {
                cfg.llama_url = std::move(url);
            }
        }
        if (j.contains("context_length") && j["context_length"].is_number_integer()) {
            cfg.context_length = std::max(0, j["context_length"].get<int>());
        }
        if (j.contains("remote_url") && j["remote_url"].is_string()) {
            cfg.remote_url = trim_ws(j["remote_url"].get<std::string>());
        }
        if (j.contains("remote_api_key") && j["remote_api_key"].is_string()) {
            cfg.remote_api_key = j["remote_api_key"].get<std::string>();
        }
        if (j.contains("remote_context_length") && j["remote_context_length"].is_number_integer()) {
            cfg.remote_context_length = std::max(0, j["remote_context_length"].get<int>());
        }
        if (!j.contains("remote_url")) {
            // One-time migration: pre-split configs used a single endpoint field set for both engines.
            // Only seed from values actually present in the file, never from struct defaults.
            if (j.contains("llama_url")) {
                cfg.remote_url = cfg.llama_url;
            }
            if (j.contains("api_key")) {
                cfg.remote_api_key = cfg.api_key;
            }
            if (j.contains("context_length")) {
                cfg.remote_context_length = cfg.context_length;
            }
        }
        if (j.contains("idle_compact_sec") && j["idle_compact_sec"].is_number_integer()) {
            cfg.idle_compact_sec = std::max(0, j["idle_compact_sec"].get<int>());
        }
        if (j.contains("compact_threshold") && j["compact_threshold"].is_number()) {
            cfg.compact_threshold = std::clamp(j["compact_threshold"].get<double>(), 0.1, 0.95);
        }
        if (j.contains("auto_compact_threshold") && j["auto_compact_threshold"].is_number()) {
            cfg.auto_compact_threshold = std::clamp(j["auto_compact_threshold"].get<double>(), 0.2, 0.99);
        }
        if (j.contains("api_key") && j["api_key"].is_string()) {
            cfg.api_key = j["api_key"].get<std::string>();
        }
        if (j.contains("model") && j["model"].is_string()) {
            cfg.model = j["model"].get<std::string>();
        }
        if (j.contains("sampler_temperature") && j["sampler_temperature"].is_number()) {
            cfg.sampler_temperature = std::clamp(j["sampler_temperature"].get<double>(), 0.0, 2.0);
        }
        if (j.contains("sampler_top_p") && j["sampler_top_p"].is_number()) {
            cfg.sampler_top_p = std::clamp(j["sampler_top_p"].get<double>(), 0.0, 1.0);
        }
        if (j.contains("sampler_top_k") && j["sampler_top_k"].is_number_integer()) {
            cfg.sampler_top_k = std::max(0, j["sampler_top_k"].get<int>());
        }
        if (j.contains("sampler_min_p") && j["sampler_min_p"].is_number()) {
            cfg.sampler_min_p = std::clamp(j["sampler_min_p"].get<double>(), 0.0, 1.0);
        }
        if (j.contains("sampler_repeat_penalty") && j["sampler_repeat_penalty"].is_number()) {
            cfg.sampler_repeat_penalty = std::clamp(j["sampler_repeat_penalty"].get<double>(), 0.5, 2.0);
        }
        if (j.contains("reasoning_effort") && j["reasoning_effort"].is_string()) {
            cfg.reasoning_effort = j["reasoning_effort"].get<std::string>();
        }
        if (j.contains("auto_dream_enabled") && j["auto_dream_enabled"].is_boolean()) {
            cfg.auto_dream_enabled = j["auto_dream_enabled"].get<bool>();
        }
        if (j.contains("hide_sidebar_by_default") && j["hide_sidebar_by_default"].is_boolean()) {
            cfg.hide_sidebar_by_default = j["hide_sidebar_by_default"].get<bool>();
        }
        if (j.contains("run_watch_daemon") && j["run_watch_daemon"].is_boolean()) {
            cfg.run_watch_daemon = j["run_watch_daemon"].get<bool>();
        }
        if (j.contains("web_server_enabled") && j["web_server_enabled"].is_boolean()) {
            cfg.web_server_enabled = j["web_server_enabled"].get<bool>();
        }
        if (j.contains("web_server_port") && j["web_server_port"].is_number_integer()) {
            const int port = j["web_server_port"].get<int>();
            if (port >= 1 && port <= 65535) {
                cfg.web_server_port = port;
            }
        }
        if (j.contains("web_server_pin") && j["web_server_pin"].is_string()) {
            cfg.web_server_pin = trim_ws(j["web_server_pin"].get<std::string>());
        }
        if (j.contains("quick_ask_enabled") && j["quick_ask_enabled"].is_boolean()) {
            cfg.quick_ask_enabled = j["quick_ask_enabled"].get<bool>();
        }
        if (j.contains("quick_ask_shortcut") && j["quick_ask_shortcut"].is_string()) {
            const std::string shortcut = trim_ws(j["quick_ask_shortcut"].get<std::string>());
            if (!shortcut.empty()) {
                cfg.quick_ask_shortcut = shortcut;
            }
        }
        if (j.contains("quick_ask_auto_attach_screen") && j["quick_ask_auto_attach_screen"].is_boolean()) {
            cfg.quick_ask_auto_attach_screen = j["quick_ask_auto_attach_screen"].get<bool>();
        }
        if (j.contains("quick_ask_pinned") && j["quick_ask_pinned"].is_boolean()) {
            cfg.quick_ask_pinned = j["quick_ask_pinned"].get<bool>();
        }
        if (j.contains("quick_ask_position") && j["quick_ask_position"].is_string()) {
            const std::string position = trim_ws(j["quick_ask_position"].get<std::string>());
            if (is_valid_quick_ask_position(position)) {
                cfg.quick_ask_position = position;
            }
        }
        if (j.contains("bg_job_stall_min") && j["bg_job_stall_min"].is_number_integer()) {
            cfg.bg_job_stall_min = j["bg_job_stall_min"].get<int>();
        }
        if (j.contains("bg_job_max_runtime_sec") && j["bg_job_max_runtime_sec"].is_number_integer()) {
            cfg.bg_job_max_runtime_sec = j["bg_job_max_runtime_sec"].get<int>();
        }
        if (j.contains("bg_job_auto_kill") && j["bg_job_auto_kill"].is_boolean()) {
            cfg.bg_job_auto_kill = j["bg_job_auto_kill"].get<bool>();
        }
        if (j.contains("python_job_memory_mb") && j["python_job_memory_mb"].is_number_integer()) {
            cfg.python_job_memory_mb = j["python_job_memory_mb"].get<int>();
        }
        if (j.contains("python_job_tasks_max") && j["python_job_tasks_max"].is_number_integer()) {
            cfg.python_job_tasks_max = j["python_job_tasks_max"].get<int>();
        }
        if (j.contains("slot_save_enabled") && j["slot_save_enabled"].is_boolean()) {
            cfg.slot_save_enabled = j["slot_save_enabled"].get<bool>();
        }
        if (j.contains("slot_save_path") && j["slot_save_path"].is_string()) {
            cfg.slot_save_path = trim_ws(j["slot_save_path"].get<std::string>());
        }
        if (j.contains("slot_save_min_tokens") && j["slot_save_min_tokens"].is_number_integer()) {
            cfg.slot_save_min_tokens = std::max(0, j["slot_save_min_tokens"].get<int>());
        }
        if (j.contains("threads_archive_after_days") && j["threads_archive_after_days"].is_number_integer()) {
            cfg.threads_archive_after_days = std::max(0, j["threads_archive_after_days"].get<int>());
        }
        if (j.contains("threads_delete_below_messages") && j["threads_delete_below_messages"].is_number_integer()) {
            cfg.threads_delete_below_messages = std::max(0, j["threads_delete_below_messages"].get<int>());
        }
        if (j.contains("dream_times") && j["dream_times"].is_array()) {
            std::vector<std::string> times;
            for (const auto& item : j["dream_times"]) {
                if (item.is_string() && !item.get<std::string>().empty()) {
                    times.push_back(item.get<std::string>());
                }
            }
            if (!times.empty()) {
                cfg.dream_times = std::move(times);
            }
        }
        if (j.contains("toolsets") && j["toolsets"].is_array()) {
            std::vector<ToolsetConfig> loaded_toolsets;
            for (const auto& item : j["toolsets"]) {
                ToolsetConfig ts;
                if (toolset_config_from_json(item, ts)) {
                    loaded_toolsets.push_back(std::move(ts));
                }
            }
            cfg.toolsets = std::move(loaded_toolsets);
        }
        if (j.contains("acp_agents") && j["acp_agents"].is_array()) {
            std::vector<AcpAgentProfile> loaded_agents;
            for (const auto& item : j["acp_agents"]) {
                AcpAgentProfile profile;
                if (acp_agent_profile_from_json(item, profile)) {
                    loaded_agents.push_back(std::move(profile));
                }
            }
            cfg.acp_agents = std::move(loaded_agents);
        }
        return true;
    } catch (...) {
        return false;
    }
}

bool save_settings(const Config& cfg, const std::string& path) {
    std::string target = resolve_settings_path(cfg, path);
    try {
        fs::path p(target);
        if (p.has_parent_path()) {
            fs::create_directories(p.parent_path());
        }
        nlohmann::json j = nlohmann::json::object();
        {
            std::ifstream ifs(target);
            if (ifs.is_open()) {
                try {
                    auto existing = nlohmann::json::parse(ifs);
                    if (existing.is_object()) {
                        j = std::move(existing);
                    }
                } catch (...) {}
            }
        }
        j["provider"] = cfg.provider;
        j["llama_url"] = cfg.llama_url;
        j["api_key"] = cfg.api_key;
        j["context_length"] = cfg.context_length;
        j["remote_url"] = cfg.remote_url;
        j["remote_api_key"] = cfg.remote_api_key;
        j["remote_context_length"] = cfg.remote_context_length;
        j["idle_compact_sec"] = cfg.idle_compact_sec;
        j["compact_threshold"] = cfg.compact_threshold;
        j["auto_compact_threshold"] = cfg.auto_compact_threshold;
        j["model"] = cfg.model;
        j["sampler_temperature"] = cfg.sampler_temperature;
        j["sampler_top_p"] = cfg.sampler_top_p;
        j["sampler_top_k"] = cfg.sampler_top_k;
        j["sampler_min_p"] = cfg.sampler_min_p;
        j["sampler_repeat_penalty"] = cfg.sampler_repeat_penalty;
        j["reasoning_effort"] = cfg.reasoning_effort;
        j["auto_dream_enabled"] = cfg.auto_dream_enabled;
        j["dream_times"] = cfg.dream_times;
        if (!cfg.toolsets.empty()) {
            nlohmann::json ts_arr = nlohmann::json::array();
            for (const auto& ts : cfg.toolsets) {
                ts_arr.push_back(toolset_config_to_json(ts));
            }
            j["toolsets"] = std::move(ts_arr);
        }
        // Always written (even when empty) so profile removals persist; load
        // stays guarded by j.contains("acp_agents").
        {
            nlohmann::json acp_arr = nlohmann::json::array();
            for (const auto& agent : cfg.acp_agents) {
                acp_arr.push_back(acp_agent_profile_to_json(agent));
            }
            j["acp_agents"] = std::move(acp_arr);
        }
        j["hide_sidebar_by_default"] = cfg.hide_sidebar_by_default;
        j["run_watch_daemon"] = cfg.run_watch_daemon;
        j["web_server_enabled"] = cfg.web_server_enabled;
        j["web_server_port"] = cfg.web_server_port;
        j["web_server_pin"] = cfg.web_server_pin;
        j["quick_ask_enabled"] = cfg.quick_ask_enabled;
        j["quick_ask_shortcut"] = cfg.quick_ask_shortcut;
        j["quick_ask_auto_attach_screen"] = cfg.quick_ask_auto_attach_screen;
        j["quick_ask_pinned"] = cfg.quick_ask_pinned;
        j["quick_ask_position"] = cfg.quick_ask_position;
        j["bg_job_stall_min"] = cfg.bg_job_stall_min;
        j["bg_job_max_runtime_sec"] = cfg.bg_job_max_runtime_sec;
        j["bg_job_auto_kill"] = cfg.bg_job_auto_kill;
        j["python_job_memory_mb"] = cfg.python_job_memory_mb;
        j["python_job_tasks_max"] = cfg.python_job_tasks_max;
        j["slot_save_enabled"] = cfg.slot_save_enabled;
        j["slot_save_path"] = cfg.slot_save_path;
        j["slot_save_min_tokens"] = cfg.slot_save_min_tokens;
        j["threads_archive_after_days"] = cfg.threads_archive_after_days;
        j["threads_delete_below_messages"] = cfg.threads_delete_below_messages;

        return write_json_atomic(p, j);
    } catch (...) {
        return false;
    }
}

std::optional<fs::file_time_type> settings_mtime(const Config& cfg, const std::string& path) {
    std::string target = resolve_settings_path(cfg, path);
    std::error_code ec;
    auto tp = fs::last_write_time(target, ec);
    if (ec) {
        return std::nullopt;
    }
    return tp;
}

bool load_user_profile(UserProfile& profile, const std::string& path) {
    const std::string target = path.empty() ? default_user_profile_path() : path;
    std::ifstream ifs(target);
    if (!ifs.is_open()) {
        return false;
    }
    try {
        nlohmann::json j = nlohmann::json::parse(ifs);
        if (!j.is_object()) return false;
        UserProfile parsed;
        if (j.contains("name") && j["name"].is_string()) {
            parsed.name = trim_ws(j["name"].get<std::string>());
        }
        if (j.contains("pronouns") && j["pronouns"].is_string()) {
            parsed.pronouns = trim_ws(j["pronouns"].get<std::string>());
        }
        if (j.contains("interests") && j["interests"].is_string()) {
            parsed.interests = trim_ws(j["interests"].get<std::string>());
        }
        if (j.contains("extra_info") && j["extra_info"].is_string()) {
            parsed.extra_info = trim_ws(j["extra_info"].get<std::string>());
        } else if (j.contains("extra_information") && j["extra_information"].is_string()) {
            parsed.extra_info = trim_ws(j["extra_information"].get<std::string>());
        }
        profile = std::move(parsed);
        return true;
    } catch (...) {
        return false;
    }
}

bool save_user_profile(const UserProfile& profile, const std::string& path) {
    const std::string target = path.empty() ? default_user_profile_path() : path;
    try {
        fs::path p(target);
        if (p.has_parent_path()) {
            fs::create_directories(p.parent_path());
        }
        nlohmann::json j = nlohmann::json::object();
        {
            std::ifstream ifs(target);
            if (ifs.is_open()) {
                try {
                    auto existing = nlohmann::json::parse(ifs);
                    if (existing.is_object()) {
                        j = std::move(existing);
                    }
                } catch (...) {}
            }
        }
        j["name"] = trim_ws(profile.name);
        j["pronouns"] = trim_ws(profile.pronouns);
        j["interests"] = trim_ws(profile.interests);
        j["extra_info"] = trim_ws(profile.extra_info);

        return write_json_atomic(p, j);
    } catch (...) {
        return false;
    }
}

bool mark_onboarding_complete(const std::string& flag_path) {
    const std::string target = flag_path.empty() ? default_onboarding_flag_path() : flag_path;
    try {
        fs::path p(target);
        if (p.has_parent_path()) {
            fs::create_directories(p.parent_path());
        }
        std::ofstream ofs(target, std::ios::trunc);
        if (!ofs.is_open()) {
            return false;
        }
        ofs << "completed\n";
        return ofs.good();
    } catch (...) {
        return false;
    }
}

OnboardingState check_and_migrate_onboarding(
    const std::string& flag_path,
    const std::string& settings_path
) {
    const std::string target_flag = flag_path.empty() ? default_onboarding_flag_path() : flag_path;
    const std::string target_settings = settings_path.empty() ? default_settings_path() : settings_path;
    std::error_code ec;
    if (fs::exists(target_flag, ec)) {
        return OnboardingState::Completed;
    }
    if (fs::exists(target_settings, ec)) {
        (void)mark_onboarding_complete(target_flag);
        return OnboardingState::LegacyMigrated;
    }
    return OnboardingState::NeedsOnboarding;
}

std::string parse_ciel_thread_uri(std::string_view input) {
    std::string s = trim_ws(input);
    if (s.rfind("ciel://", 0) != 0) {
        return {};
    }
    std::string rest = s.substr(7);
    if (rest.rfind("thread/", 0) == 0) {
        rest = rest.substr(7);
    }
    const size_t qpos = rest.find_first_of("?#");
    if (qpos != std::string::npos) {
        rest = rest.substr(0, qpos);
    }
    while (!rest.empty() && rest.back() == '/') {
        rest.pop_back();
    }
    return trim_ws(rest);
}

} // namespace ciel
