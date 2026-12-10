#pragma once

#include <filesystem>
#include <optional>
#include <string>
#include <vector>

namespace ciel {

struct Config {
    std::string llama_url = "http://127.0.0.1:8912";
    std::string provider = "llama"; // "llama" (llama.cpp) or "openai"
    std::string api_key = "";       // optional Bearer token (or CIEL_API_KEY / OPENAI_API_KEY)
    std::string memory_dir = ""; // empty = $XDG_DATA_HOME/ciel/memories
    bool auto_dream_enabled = true;
    std::vector<std::string> dream_times = {"03:00"}; // HH:MM local time
    std::string model = "";
    std::string reasoning_effort = ""; // empty = server default; e.g. none, minimal, low, medium, high, xhigh, max
    std::string settings_path = "";    // empty = $XDG_CONFIG_HOME/ciel/settings.json
    std::string venv_dir = "";
    int context_length = 0;       // 0 = auto-detect from llama-server
    int idle_compact_sec = 120;   // idle seconds before checking >50% compaction (2 min)
    int idle_event_sec = 0;       // 0 = disabled; idle seconds before emitting a proactive system event
    bool hide_sidebar_by_default = false; // studio UI: start with the left sidebar hidden
    double compact_threshold = 0.50;
    double auto_compact_threshold = 0.80;
    int max_tool_iterations = 0; // <= 0 means unlimited (bounded only by context/tokens & cancel)
    int max_request_retries = 10;
    int retry_base_sec = 3;
    std::string jobs_registry_dir = ""; // empty = $XDG_DATA_HOME/ciel/jobs (not persisted to settings)
    int bg_job_stall_min = 10;      // notify once when a bg job stays in D state this many minutes (0 = off)
    int bg_job_max_runtime_sec = 0; // notify once when a bg job exceeds this background runtime (0 = off)
    bool bg_job_auto_kill = false;  // auto-kill jobs exceeding bg_job_max_runtime_sec instead of notifying
};

std::string default_settings_path();
std::string default_memory_dir();
bool load_settings(Config& cfg, const std::string& path = "");
bool save_settings(const Config& cfg, const std::string& path = "");
[[nodiscard]] std::optional<std::filesystem::file_time_type> settings_mtime(
    const Config& cfg = {}, const std::string& path = "");

} // namespace ciel
