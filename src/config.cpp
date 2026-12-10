#include "config.hpp"

#include <cstdlib>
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

} // namespace

std::string default_settings_path() {
    const char* xdg = std::getenv("XDG_CONFIG_HOME");
    fs::path base;
    if (xdg && *xdg) {
        base = fs::path(xdg);
    } else {
        const char* home = std::getenv("HOME");
        base = home ? (fs::path(home) / ".config") : fs::temp_directory_path();
    }
    return (base / "ciel" / "settings.json").string();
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
        if (j.contains("api_key") && j["api_key"].is_string()) {
            cfg.api_key = j["api_key"].get<std::string>();
        }
        if (j.contains("model") && j["model"].is_string()) {
            cfg.model = j["model"].get<std::string>();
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
        if (j.contains("bg_job_stall_min") && j["bg_job_stall_min"].is_number_integer()) {
            cfg.bg_job_stall_min = j["bg_job_stall_min"].get<int>();
        }
        if (j.contains("bg_job_max_runtime_sec") && j["bg_job_max_runtime_sec"].is_number_integer()) {
            cfg.bg_job_max_runtime_sec = j["bg_job_max_runtime_sec"].get<int>();
        }
        if (j.contains("bg_job_auto_kill") && j["bg_job_auto_kill"].is_boolean()) {
            cfg.bg_job_auto_kill = j["bg_job_auto_kill"].get<bool>();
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
        j["model"] = cfg.model;
        j["reasoning_effort"] = cfg.reasoning_effort;
        j["auto_dream_enabled"] = cfg.auto_dream_enabled;
        j["dream_times"] = cfg.dream_times;
        j["hide_sidebar_by_default"] = cfg.hide_sidebar_by_default;
        j["bg_job_stall_min"] = cfg.bg_job_stall_min;
        j["bg_job_max_runtime_sec"] = cfg.bg_job_max_runtime_sec;
        j["bg_job_auto_kill"] = cfg.bg_job_auto_kill;

        std::ofstream ofs(target, std::ios::trunc);
        if (!ofs.is_open()) {
            return false;
        }
        ofs << j.dump(2) << "\n";
        return ofs.good();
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

} // namespace ciel
