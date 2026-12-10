#pragma once

#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace ciel {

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
    int bg_job_id = 0;
    int bg_pid = -1;
    std::string bg_log_path;
    std::string output;
    std::string error;
    std::vector<std::string> images; // data:image/...;base64,... URIs
    std::vector<FileDiff> file_diffs;
};

struct BgJobSnapshot {
    int id = 0;
    std::string task_description;
    std::string command;
    std::string status; // "running", "done", "error", "killed"
    bool ok = false;
    double elapsed_seconds = 0.0;
    size_t total_lines = 0;
    std::string log_path; // /tmp log file path for backgrounded job
    std::vector<std::string> lines; // live ring buffer (up to 1000 lines)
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

    using ConfirmOutsideWorkspaceCallback = std::function<bool(
        const std::string& action,
        const std::string& path,
        const std::string& workspace
    )>;

    void set_bg_callbacks(
        std::function<void(const BgJobSnapshot& job)> on_job_done,
        std::function<void()> on_jobs_changed = nullptr
    );
    void set_confirm_outside_workspace_callback(ConfirmOutsideWorkspaceCallback cb);
    std::vector<BgJobSnapshot> list_jobs() const;
    bool kill_job(int job_id);
    int running_job_count() const;

    const std::string& venv_dir() const { return venv_dir_; }
    std::string workspace_dir() const;
    bool set_working_directory(const std::string& dir);
    void shutdown();

private:
    struct BgJob;

    bool ensure_venv(std::string& err);
    bool start_worker(std::string& err);
    void stop_worker();

    void ensure_watcher_started();
    void stop_watcher();
    void notify_watcher();
    void watcher_loop();
    int detach_current_worker_as_job(
        const std::string& command,
        const std::string& task_description,
        const std::string& initial_output,
        int* out_pid = nullptr,
        std::string* out_log_path = nullptr
    );

    std::string venv_dir_;
    std::string workspace_dir_;
    std::mutex mutex_;
    mutable std::mutex confirm_mutex_;
    ConfirmOutsideWorkspaceCallback confirm_outside_workspace_cb_;
    int pid_ = -1;
    int stdin_fd_ = -1;
    int out_fd_ = -1;
    int ctrl_fd_ = -1;

    mutable std::mutex jobs_mutex_;
    std::vector<std::unique_ptr<BgJob>> jobs_;
    int next_job_id_ = 1;
    int wake_pipe_[2]{-1, -1};
    std::thread watcher_thread_;
    bool watcher_stop_ = false;
    std::function<void(const BgJobSnapshot& job)> on_job_done_;
    std::function<void()> on_jobs_changed_;
};

} // namespace ciel
