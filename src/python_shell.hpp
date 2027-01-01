#pragma once

#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <nlohmann/json.hpp>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include "job_sandbox.hpp"

namespace ciel {

// Caps on emitted per-file diff payloads. The GUI renders diffs line-by-line and
// session diffs accumulate across turns, so unbounded diffs stall the UI thread.
// added_lines/removed_lines counts always stay accurate; truncated diffs carry a
// notice line instead of the omitted text.
inline constexpr size_t kMaxDiffLines = 600;         // lines emitted per file diff
inline constexpr size_t kMaxSessionDiffChars = 256 * 1024; // accumulated text per file

struct FileDiff {
    std::string path;
    std::string diff;
    bool is_new = false;
    bool is_deleted = false;
    bool is_binary = false;
    bool is_outside_workspace = false;
    int added_lines = 0;
    int removed_lines = 0;
};

struct ShellResult {
    bool ok = false;
    bool backgrounded = false;
    bool oom_killed = false;
    int bg_job_id = 0;
    int bg_pid = -1;
    std::string bg_log_path;
    std::string output;
    std::string error;
    std::vector<std::string> images; // data:image/...;base64,... URIs
    std::vector<FileDiff> file_diffs;
};

inline constexpr size_t kMaxJobRingLines = 1000;

struct BgJobSnapshot {
    int id = 0;
    std::string task_description;
    std::string command;
    std::string status; // "running", "done", "error", "killed"
    bool ok = false;
    bool oom_killed = false;
    std::string termination_reason;
    double elapsed_seconds = 0.0; // total wall time from submission (foreground + background)
    double bg_seconds = 0.0;      // time spent backgrounded only (from detach)
    int64_t submitted_epoch = 0;
    int64_t detached_epoch = 0;
    int64_t ended_epoch = 0;
    size_t total_lines = 0;
    std::string log_path; // /tmp log file path for backgrounded job (>1000 lines)
    std::vector<std::string> lines; // live ring buffer (up to 1000 lines)
};

[[nodiscard]] std::string format_bg_job_completion_event(const BgJobSnapshot& job);
[[nodiscard]] std::string format_bg_job_watchdog_event(const BgJobSnapshot& job, const std::string& message);
[[nodiscard]] std::string resolve_jobs_registry_dir(const std::string& override_dir = "");
[[nodiscard]] std::string format_jobs_registry_listing(const std::string& registry_dir, int64_t now_epoch = -1);
[[nodiscard]] std::string format_non_interactive_bg_jobs_summary(const std::vector<BgJobSnapshot>& jobs);

enum class OutsideWorkspaceScope {
    Call,
    Thread
};

struct OutsideWorkspaceDecision {
    bool approved = false;
    OutsideWorkspaceScope scope = OutsideWorkspaceScope::Call;
};

class PythonShell {
public:
    explicit PythonShell(std::string venv_dir = "");
    ~PythonShell();

    PythonShell(const PythonShell&) = delete;
    PythonShell& operator=(const PythonShell&) = delete;

    // Ensures venv exists and worker is ready. Returns empty string on success, error message on failure.
    std::string initialize();

    // Executes Python code (also supports leading `!cmd` shell lines for pip/etc.)
    // Streams stdout/stderr chunks to `on_output` in realtime.
    // If timeout_seconds >= 0 and execution exceeds timeout_seconds, detaches the running worker
    // as a background job and returns with result.backgrounded == true.
    ShellResult execute(
        const std::string& command,
        const std::function<void(const std::string& chunk)>& on_output,
        const std::function<bool()>& should_cancel = nullptr,
        double timeout_seconds = -1.0,
        const std::string& task_description = ""
    );

    using ConfirmOutsideWorkspaceCallback = std::function<OutsideWorkspaceDecision(
        const std::string& action,
        const std::string& path,
        const std::string& workspace
    )>;
    using MemoryRequestCallback = std::function<nlohmann::json(const nlohmann::json& request)>;
    // Background ACP helper RPCs (helper_spawn / helper_steer / helpers_monitor /
    // helper_stop); returns the response JSON written back to the worker.
    using HelperRpcCallback = std::function<nlohmann::json(const nlohmann::json& request)>;

    void set_bg_callbacks(
        std::function<void(const BgJobSnapshot& job)> on_job_done,
        std::function<void()> on_jobs_changed = nullptr,
        std::function<void(const BgJobSnapshot& job, const std::string& message)> on_job_notice = nullptr
    );

    // Watchdog limits for background jobs (checked periodically by the watcher thread).
    // stall_min: notify once if a job stays in uninterruptible sleep (D state) this long (0 = off).
    // max_runtime_sec: notify once (and optionally auto-kill if auto_kill) after this much background time (0 = off).
    void set_watchdog_limits(int stall_min, int max_runtime_sec, bool auto_kill);

    // Per-worker cgroup/OS resource limits (applied to newly started Python workers).
    void set_resource_limits(const JobResourceLimits& limits);
    [[nodiscard]] JobResourceLimits resource_limits() const;

    // Directory holding per-harness job registry JSON files. Defaults to
    // $XDG_DATA_HOME/ciel/jobs (or ~/.local/share/ciel/jobs). Must be set before initialize().
    void set_jobs_registry_dir(std::string dir);
    void set_confirm_outside_workspace_callback(ConfirmOutsideWorkspaceCallback cb);
    void set_memory_callback(MemoryRequestCallback cb);
    void set_helper_callback(HelperRpcCallback cb);
    std::vector<BgJobSnapshot> list_jobs() const;
    bool kill_job(int job_id);
    int running_job_count() const;

    const std::string& venv_dir() const { return venv_dir_; }
    std::string workspace_dir() const;
    bool set_working_directory(const std::string& dir);
    bool clear_thread_outside_approvals();
    void shutdown();

private:
    struct BgJob;

    bool ensure_venv(std::string& err);
    bool start_worker(std::string& err);
    void stop_worker();
    bool send_worker_control(const std::string& req_line);

    void ensure_watcher_started();
    void stop_watcher();
    void notify_watcher();
    void watcher_loop();
    void recover_orphaned_jobs();
    void prune_stale_registry_files();
    std::string registry_file_path() const;
    void persist_registry_locked();
    void cap_finished_jobs_locked();
    int detach_current_worker_as_job(
        const std::string& command,
        const std::string& task_description,
        const std::string& initial_output,
        std::chrono::steady_clock::time_point submitted_tp,
        int* out_pid = nullptr,
        std::string* out_log_path = nullptr
    );
    struct SpawnBgJobResult {
        bool ok = false;
        std::string error;
        BgJobSnapshot snapshot;
        int pid = -1;
    };
    SpawnBgJobResult spawn_bg_job(
        const std::vector<std::string>& argv,
        const std::string& shell_cmd,
        bool use_shell,
        const std::string& task_description,
        const std::string& cwd,
        const std::vector<std::pair<std::string, std::string>>& env_vars,
        bool has_env
    );

    std::string venv_dir_;
    std::string workspace_dir_;
    std::string jobs_registry_dir_;
    int64_t bg_job_stall_min_ = 10;
    int64_t bg_job_max_runtime_sec_ = 0;
    bool bg_job_auto_kill_ = false;
    std::chrono::steady_clock::time_point construction_tp_;
    std::chrono::system_clock::time_point construction_sys_tp_;
    std::mutex mutex_;
    mutable std::mutex confirm_mutex_;
    ConfirmOutsideWorkspaceCallback confirm_outside_workspace_cb_;
    MemoryRequestCallback memory_cb_;
    HelperRpcCallback helper_cb_;
    int pid_ = -1;
    int stdin_fd_ = -1;
    int out_fd_ = -1;
    int ctrl_fd_ = -1;
    JobResourceLimits resource_limits_{};
    JobSandbox worker_sandbox_{};

    mutable std::mutex jobs_mutex_;
    std::vector<std::unique_ptr<BgJob>> jobs_;
    int next_job_id_ = 1;
    int wake_pipe_[2]{-1, -1};
    std::thread watcher_thread_;
    bool watcher_stop_ = false;
    std::function<void(const BgJobSnapshot& job)> on_job_done_;
    std::function<void()> on_jobs_changed_;
    std::function<void(const BgJobSnapshot& job, const std::string& message)> on_job_notice_;

    // Watchdog state per job id (guarded by jobs_mutex_)
    struct WatchState {
        std::chrono::steady_clock::time_point d_since{};
        bool in_d = false;
        bool stall_notified = false;
        bool runtime_notified = false;
    };
    std::unordered_map<int, WatchState> watch_state_;
    std::chrono::steady_clock::time_point last_watchdog_check_{};
};

} // namespace ciel
