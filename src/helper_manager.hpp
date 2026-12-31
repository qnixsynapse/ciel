#pragma once

// Background ACP helpers: spawn ACP-capable CLI agents as background
// subprocesses ("helpers"), stream their session/update notifications, steer
// in-flight turns on the same ACP session, take monitoring snapshots with log
// tails, and clean up processes deterministically. Qt-free; built on
// acp_protocol (JSON-RPC 2.0 over newline-delimited stdio).

#include "acp_protocol.hpp"

#include <chrono>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <nlohmann/json.hpp>
#include <string>
#include <thread>
#include <vector>

namespace ciel {

inline constexpr size_t kMaxHelperRingLines = 1000;

struct HelperSnapshot {
    int id = 0;
    int pid = -1;
    std::string agent_name; // profile name or "ciel"
    std::string task;       // human-readable description
    std::string prompt;     // initial prompt
    std::string cwd;
    std::string session_id;
    std::string status;     // "starting", "running", "steering", "done", "failed", "cancelled"
    std::string last_thought; // truncated latest reasoning snippet
    std::string last_tool;    // latest tool_call title/status
    std::string last_message; // tail of agent_message_chunk prose
    std::string error;
    std::string log_path;   // persistent log file under the helpers dir
    double elapsed_seconds = 0.0;
    size_t total_events = 0;
    bool ok = false;
    bool pending_steer = false;
};

[[nodiscard]] nlohmann::json helper_snapshot_to_json(const HelperSnapshot& snap,
                                                     const std::vector<std::string>& tail = {});

// Concise completion event, matching the format_bg_job_completion_event pattern.
[[nodiscard]] std::string format_helper_completion_event(const HelperSnapshot& snap);

class HelperManager {
public:
    struct SpawnRequest {
        std::string prompt;
        std::string agent; // profile name/id; empty or "ciel" = local `ciel --acp`
        std::string task;
        std::string cwd;
        std::string model;
        std::map<std::string, std::string> env;
    };

    struct OpResult {
        bool ok = false;
        std::string error;
        HelperSnapshot snapshot;
    };

    HelperManager();
    ~HelperManager();

    HelperManager(const HelperManager&) = delete;
    HelperManager& operator=(const HelperManager&) = delete;

    // External agent profiles (config.acp_agents); looked up by name or id at spawn.
    void set_agents(std::vector<AcpAgentProfile> agents);

    // Directory for helper log files. Empty = $XDG_DATA_HOME/ciel/helpers
    // (fallback ~/.local/share/ciel/helpers).
    void set_helpers_dir(std::string dir);
    [[nodiscard]] std::string helpers_dir() const;

    void set_callbacks(
        std::function<void(const HelperSnapshot& snap)> on_helper_done = nullptr,
        std::function<void(const std::vector<HelperSnapshot>& snaps)> on_helpers_changed = nullptr,
        std::function<void(const HelperSnapshot& snap, const std::string& message)> on_helper_notice = nullptr
    );

    // Spawns a helper in the background (handshake + first turn run in the
    // child's reader thread); returns immediately with the starting snapshot.
    OpResult spawn(const SpawnRequest& req);

    // Redirects a helper on the same ACP session.
    // mode "cancel_and_reprompt" (default): cancel the in-flight prompt, then
    // immediately prompt with `message`. mode "queue": run `message` right
    // after the current turn finishes. If the helper is idle, prompts at once.
    OpResult steer(int helper_id, const std::string& message, const std::string& mode = "cancel_and_reprompt");

    // Cancels the active turn, closes stdin, and terminates the process.
    OpResult stop(int helper_id);

    std::vector<HelperSnapshot> list(bool include_finished = true) const;
    bool get(int helper_id, HelperSnapshot& out, std::vector<std::string>* tail_out = nullptr) const;

    // Dispatches one helper RPC request (helper_spawn / helper_steer /
    // helpers_monitor / helper_stop) and returns the response JSON.
    nlohmann::json handle_rpc(const nlohmann::json& request);

private:
    struct Helper;
    using HelperPtr = std::shared_ptr<Helper>;

    void reader_loop(HelperPtr helper);
    void handle_line(HelperPtr helper, const std::string& line);
    void handle_update(HelperPtr helper, const nlohmann::json& update);
    void handle_permission_request(HelperPtr helper, const nlohmann::json& msg);
    void handle_response_message(HelperPtr helper, const nlohmann::json& msg);
    // State-only finalization; caller must hold mutex_. Returns true when it
    // actually transitioned the helper, with the resulting snapshot in `out`.
    bool finalize_locked(HelperPtr helper, const std::string& status, bool ok,
                         const std::string& error, HelperSnapshot& out);
    void fire_done_callbacks(const HelperSnapshot& snap);
    void send_next_prompt_locked(HelperPtr helper);
    bool send_locked(HelperPtr helper, const nlohmann::json& message);
    void log_line(HelperPtr helper, const std::string& line);
    HelperSnapshot make_snapshot_locked(const Helper& helper) const;
    HelperPtr find_locked(int helper_id) const;
    std::vector<HelperPtr> stop_all();

    mutable std::mutex mutex_;
    std::map<int, HelperPtr> helpers_;
    int next_helper_id_ = 1;
    std::vector<AcpAgentProfile> agents_;
    std::string helpers_dir_;
    bool shutting_down_ = false;

    std::function<void(const HelperSnapshot&)> on_helper_done_;
    std::function<void(const std::vector<HelperSnapshot>&)> on_helpers_changed_;
    std::function<void(const HelperSnapshot&, const std::string&)> on_helper_notice_;
};

} // namespace ciel