#pragma once

#include <filesystem>
#include <optional>
#include <string>
#include <vector>

#include "acp_protocol.hpp"
#include "toolset_config.hpp"

namespace ciel {

struct Config {
    std::string llama_url = "http://127.0.0.1:8912";
    std::string provider = "openai"; // "openai" (remote OpenAI-compatible API), "llama-remote", or legacy "llama"
    std::string api_key = "";       // optional Bearer token (or CIEL_API_KEY / OPENAI_API_KEY)
    std::string memory_dir = ""; // empty = $XDG_DATA_HOME/ciel/memories
    bool auto_dream_enabled = true;
    std::vector<std::string> dream_times = {"03:00"}; // HH:MM local time
    std::string model = "";
    double sampler_temperature = 0.7;
    double sampler_top_p = 0.9;
    int sampler_top_k = 40;
    double sampler_min_p = 0.05;
    double sampler_repeat_penalty = 1.05;
    std::string reasoning_effort = ""; // empty = server default; e.g. none, minimal, low, medium, high, xhigh, max
    std::string settings_path = "";    // empty = $XDG_CONFIG_HOME/ciel/settings.json
    std::string user_profile_path = ""; // empty = $XDG_CONFIG_HOME/ciel/user_profile.json (not persisted to settings)
    std::string venv_dir = "";
    int context_length = 0;       // 0 = auto-detect from llama-server
    std::string remote_url = "";        // external endpoint for "openai"/"llama-remote" modes (empty = fall back to llama_url)
    std::string remote_api_key = "";    // bearer key for the external endpoint (empty = fall back to api_key)
    int remote_context_length = 0;      // explicit ctx override for external endpoints, 0 = auto-detect
    int idle_compact_sec = 120;   // idle seconds before checking >50% compaction (2 min)
    int idle_event_sec = 0;       // 0 = disabled; idle seconds before emitting a proactive system event
    bool hide_sidebar_by_default = false; // studio UI: start with the left sidebar hidden
    bool run_watch_daemon = false;        // studio UI: manage `ciel-watch run` child daemon
    bool web_server_enabled = false;      // studio UI: expose LAN remote web UI (default disabled)
    int web_server_port = 8920;           // studio UI: HTTP port for LAN remote web UI
    std::string web_server_pin = "";      // studio UI: PIN required to access LAN remote web UI
    bool quick_ask_enabled = true;        // studio UI: enable global Quick Ask popup shortcut
    std::string quick_ask_shortcut = "Meta+Shift+Space"; // studio UI: preferred global shortcut
    bool quick_ask_auto_attach_screen = false; // studio UI: capture screen automatically on popup open
    bool quick_ask_pinned = false;        // studio UI: keep Quick Ask popup open/pinned when clicking other apps
    std::string quick_ask_position = "center"; // studio UI: popup position ("center", "top-center", "top-left", "top-right", "bottom-center", "bottom-left", "bottom-right")
    double compact_threshold = 0.50;
    double auto_compact_threshold = 0.80;
    int max_tool_iterations = 0; // <= 0 means unlimited (bounded only by context/tokens & cancel)
    int max_request_retries = 10;
    int retry_base_sec = 3;
    std::string jobs_registry_dir = ""; // empty = $XDG_DATA_HOME/ciel/jobs (not persisted to settings)
    int bg_job_stall_min = 10;      // notify once when a bg job stays in D state this many minutes (0 = off)
    int bg_job_max_runtime_sec = 0; // notify once when a bg job exceeds this background runtime (0 = off)
    bool bg_job_auto_kill = false;  // auto-kill jobs exceeding bg_job_max_runtime_sec instead of notifying
    int python_job_memory_mb = 0;   // cgroup MemoryMax per python worker in MiB (0 = auto 40% RAM, -1 = unlimited)
    int python_job_tasks_max = 256; // cgroup TasksMax per python worker (<= 0 = unlimited)
    // Slot KV save/restore on idle/resume. Requires llama-server started with `--slot-save-path DIR`.
    bool slot_save_enabled = true;
    std::string slot_save_path = ""; // optional local path override matching server --slot-save-path DIR
    int slot_save_min_tokens = 2048; // minimum context tokens before saving slot state on idle (0 = always save)
    int threads_archive_after_days = 90;   // threads inactive longer than this get archived (0 = disabled)
    int threads_delete_below_messages = 4; // expired threads with fewer messages are deleted instead of archived (0 = never delete)
    std::vector<ToolsetConfig> toolsets;   // remote MCP toolsets (default mode: on_demand)
    std::vector<AcpAgentProfile> acp_agents; // external ACP agents launchable from Studio
};

struct UserProfile {
    std::string name;
    std::string pronouns;
    std::string interests;
    std::string extra_info;

    [[nodiscard]] bool empty() const noexcept;
};

enum class OnboardingState {
    Completed,
    LegacyMigrated,
    NeedsOnboarding
};

[[nodiscard]] std::string default_config_dir();
std::string default_settings_path();
[[nodiscard]] std::string default_cli_settings_path();
[[nodiscard]] std::string default_user_profile_path();
[[nodiscard]] std::string default_onboarding_flag_path();
std::string default_memory_dir();
bool load_settings(Config& cfg, const std::string& path = "");
bool save_settings(const Config& cfg, const std::string& path = "");
[[nodiscard]] std::optional<std::filesystem::file_time_type> settings_mtime(
    const Config& cfg = {}, const std::string& path = "");
bool load_user_profile(UserProfile& profile, const std::string& path = "");
bool save_user_profile(const UserProfile& profile, const std::string& path = "");
[[nodiscard]] bool mark_onboarding_complete(const std::string& flag_path = "");
[[nodiscard]] OnboardingState check_and_migrate_onboarding(
    const std::string& flag_path = "",
    const std::string& settings_path = "");
[[nodiscard]] std::string parse_ciel_thread_uri(std::string_view input);

} // namespace ciel
