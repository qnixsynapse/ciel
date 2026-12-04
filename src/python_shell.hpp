#pragma once

#include <functional>
#include <mutex>
#include <string>
#include <vector>

namespace ciel {

struct FileDiff {
    std::string path;
    std::string diff;
    bool is_new = false;
    bool is_deleted = false;
    bool is_binary = false;
    int added_lines = 0;
    int removed_lines = 0;
};

struct ShellResult {
    bool ok = false;
    std::string output;
    std::string error;
    std::vector<std::string> images; // data:image/...;base64,... URIs
    std::vector<FileDiff> file_diffs;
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
    ShellResult execute(
        const std::string& command,
        const std::function<void(const std::string& chunk)>& on_output,
        const std::function<bool()>& should_cancel = nullptr
    );

    const std::string& venv_dir() const { return venv_dir_; }
    void shutdown();

private:
    bool ensure_venv(std::string& err);
    bool start_worker(std::string& err);
    void stop_worker();

    std::string venv_dir_;
    std::mutex mutex_;
    int pid_ = -1;
    int stdin_fd_ = -1;
    int out_fd_ = -1;
    int ctrl_fd_ = -1;
};

} // namespace ciel
