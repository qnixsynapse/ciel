#include "python_shell.hpp"
#include "python_worker_script.hpp"

#include <algorithm>
#include <chrono>
#include <csignal>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <nlohmann/json.hpp>
#include <poll.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
#include <unordered_set>
#include <vector>

namespace ciel {

using json = nlohmann::json;
namespace fs = std::filesystem;

namespace {


std::string default_venv_dir() {
    const char* xdg = std::getenv("XDG_DATA_HOME");
    fs::path base;
    if (xdg && *xdg) {
        base = fs::path(xdg);
    } else {
        const char* home = std::getenv("HOME");
        base = home ? (fs::path(home) / ".local" / "share") : fs::temp_directory_path();
    }
    return (base / "ciel" / "venv").string();
}

void set_nonblocking(int fd) {
    int flags = fcntl(fd, F_GETFL, 0);
    if (flags >= 0) {
        fcntl(fd, F_SETFL, flags | O_NONBLOCK);
    }
}

void set_cloexec(int fd) {
    int flags = fcntl(fd, F_GETFD, 0);
    if (flags >= 0) {
        fcntl(fd, F_SETFD, flags | FD_CLOEXEC);
    }
}

void write_all_fd(int fd, const char* data, size_t len) {
    size_t off = 0;
    while (off < len) {
        ssize_t n = write(fd, data + off, len - off);
        if (n > 0) {
            off += static_cast<size_t>(n);
        } else if (n < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)) {
            continue;
        } else {
            break;
        }
    }
}

std::string sh_single_quote(const std::string& s) {
    std::string out = "'";
    for (char c : s) {
        if (c == '\'') {
            out += "'\\''";
        } else {
            out += c;
        }
    }
    out += "'";
    return out;
}

std::string merge_colon_paths(const std::string& primary, const std::string& secondary) {
    std::string result;
    std::unordered_set<std::string> seen;
    auto append_list = [&](const std::string& list) {
        size_t start = 0;
        while (start <= list.size()) {
            size_t end = list.find(':', start);
            std::string entry = (end == std::string::npos)
                ? list.substr(start)
                : list.substr(start, end - start);
            if (!entry.empty() && seen.insert(entry).second) {
                if (!result.empty()) result += ':';
                result += entry;
            }
            if (end == std::string::npos) break;
            start = end + 1;
        }
    };
    append_list(primary);
    append_list(secondary);
    return result;
}

const std::vector<std::pair<std::string, std::string>>& get_os_shell_env(const std::string& py_bin) {
    static std::once_flag once;
    static std::vector<std::pair<std::string, std::string>> cached;
    std::call_once(once, [&]() {
        std::string shell = "/bin/sh";
        const char* sh_env = std::getenv("SHELL");
        if (sh_env && *sh_env && access(sh_env, X_OK) == 0) {
            shell = sh_env;
        } else if (access("/bin/bash", X_OK) == 0) {
            shell = "/bin/bash";
        }

        int out_pipe[2]{-1, -1};
        if (pipe(out_pipe) != 0) {
            return;
        }

        pid_t pid = fork();
        if (pid < 0) {
            close(out_pipe[0]);
            close(out_pipe[1]);
            return;
        }
        if (pid == 0) {
            setsid();
            int devnull = open("/dev/null", O_RDWR);
            if (devnull >= 0) {
                dup2(devnull, STDIN_FILENO);
                dup2(devnull, STDERR_FILENO);
                if (devnull > STDERR_FILENO) close(devnull);
            }
            dup2(out_pipe[1], STDOUT_FILENO);
            close(out_pipe[0]);
            close(out_pipe[1]);
            std::string cmd = sh_single_quote(py_bin) +
                " -c 'import os,json; print(\"__CIEL_ENV__\"+json.dumps(dict(os.environ)))'";
            execl(shell.c_str(), shell.c_str(), "-ilc", cmd.c_str(), nullptr);
            _exit(127);
        }

        close(out_pipe[1]);
        set_nonblocking(out_pipe[0]);

        std::string stdout_buf;
        char buf[4096];
        auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(5000);
        bool timed_out = false;
        while (true) {
            auto now = std::chrono::steady_clock::now();
            if (now >= deadline) {
                timed_out = true;
                break;
            }
            int rem_ms = static_cast<int>(
                std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count()
            );
            struct pollfd pfd{out_pipe[0], POLLIN | POLLHUP, 0};
            int pr = poll(&pfd, 1, rem_ms);
            if (pr < 0) {
                if (errno == EINTR) continue;
                break;
            }
            if (pr == 0) {
                timed_out = true;
                break;
            }
            ssize_t n = read(out_pipe[0], buf, sizeof(buf));
            if (n > 0) {
                stdout_buf.append(buf, static_cast<size_t>(n));
            } else if (n == 0) {
                break;
            } else if (errno != EINTR && errno != EAGAIN && errno != EWOULDBLOCK) {
                break;
            }
        }
        close(out_pipe[0]);
        if (timed_out) {
            kill(-pid, SIGKILL);
        }
        int st = 0;
        waitpid(pid, &st, 0);

        const std::string marker = "__CIEL_ENV__";
        size_t pos = stdout_buf.rfind(marker);
        if (pos == std::string::npos) {
            return;
        }
        size_t json_start = pos + marker.size();
        size_t json_end = stdout_buf.find('\n', json_start);
        std::string json_str = (json_end == std::string::npos)
            ? stdout_buf.substr(json_start)
            : stdout_buf.substr(json_start, json_end - json_start);
        if (!json_str.empty() && json_str.back() == '\r') {
            json_str.pop_back();
        }
        auto parsed = json::parse(json_str, nullptr, false);
        if (!parsed.is_object()) {
            return;
        }
        for (auto it = parsed.begin(); it != parsed.end(); ++it) {
            if (it.value().is_string()) {
                cached.emplace_back(it.key(), it.value().get<std::string>());
            }
        }
    });
    return cached;
}

constexpr size_t kMaxFinishedJobs = 100;

// Maps a steady_clock time point to unix epoch seconds using anchors captured at construction.
int64_t steady_epoch_sec(
    std::chrono::steady_clock::time_point tp,
    const std::chrono::steady_clock::time_point& anchor_tp,
    const std::chrono::system_clock::time_point& anchor_sys_tp) {
    auto base = std::chrono::duration_cast<std::chrono::seconds>(anchor_sys_tp.time_since_epoch()).count();
    auto delta = std::chrono::duration_cast<std::chrono::seconds>(tp - anchor_tp).count();
    return static_cast<int64_t>(base + delta);
}

} // namespace

struct PythonShell::BgJob {
    int id = 0;
    std::string task_description;
    std::string command;
    std::string status = "running"; // "running", "done", "error", "killed"
    bool ok = false;
    bool oom_killed = false;
    std::string termination_reason;
    std::chrono::steady_clock::time_point submitted_tp;
    std::chrono::steady_clock::time_point started_at; // detach time
    std::chrono::steady_clock::time_point ended_at;
    bool finished = false;

    int pid = -1;
    int out_fd = -1;
    int ctrl_fd = -1;
    std::string ctrl_buf;
    JobSandbox sandbox;

    std::deque<std::string> line_ring;
    std::string partial_line;
    size_t completed_lines = 0;
    std::string log_path;
    int log_fd = -1;

    void ensure_log_opened() {
        if (log_fd >= 0) return;
        std::string path = "/tmp/ciel-job-" + std::to_string(id) + "-" + std::to_string(getpid()) + ".log";
        int fd = open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (fd >= 0) {
            set_cloexec(fd);
            log_fd = fd;
            log_path = path;
            for (const auto& line : line_ring) {
                write_all_fd(fd, line.data(), line.size());
                write_all_fd(fd, "\n", 1);
            }
            if (!partial_line.empty()) {
                write_all_fd(fd, partial_line.data(), partial_line.size());
            }
        }
    }

    void append_output(const std::string& chunk) {
        if (chunk.empty()) return;
        bool wrote_to_log = false;
        if (log_fd >= 0) {
            write_all_fd(log_fd, chunk.data(), chunk.size());
            wrote_to_log = true;
        }
        size_t spill_from = chunk.size();
        for (size_t i = 0; i < chunk.size(); ++i) {
            char ch = chunk[i];
            if (ch == '\r') continue;
            if (ch == '\n') {
                line_ring.push_back(std::move(partial_line));
                partial_line.clear();
                ++completed_lines;
                if (log_fd < 0 && completed_lines > kMaxJobRingLines) {
                    ensure_log_opened();
                    spill_from = i + 1;
                }
                if (line_ring.size() > kMaxJobRingLines) {
                    line_ring.pop_front();
                }
            } else {
                partial_line.push_back(ch);
                if (log_fd < 0 && (completed_lines + 1) > kMaxJobRingLines) {
                    ensure_log_opened();
                    spill_from = i + 1;
                }
            }
        }
        if (!wrote_to_log && log_fd >= 0 && spill_from < chunk.size()) {
            write_all_fd(log_fd, chunk.data() + spill_from, chunk.size() - spill_from);
        }
    }

    BgJobSnapshot snapshot(
        const std::chrono::steady_clock::time_point& anchor_tp,
        const std::chrono::system_clock::time_point& anchor_sys_tp) const {
        BgJobSnapshot snap;
        snap.id = id;
        snap.task_description = task_description;
        snap.command = command;
        snap.status = status;
        snap.ok = ok;
        snap.oom_killed = oom_killed;
        snap.termination_reason = termination_reason;
        auto end_tp = finished ? ended_at : std::chrono::steady_clock::now();
        snap.elapsed_seconds = std::chrono::duration<double>(end_tp - submitted_tp).count();
        snap.bg_seconds = std::chrono::duration<double>(end_tp - started_at).count();
        snap.submitted_epoch = steady_epoch_sec(submitted_tp, anchor_tp, anchor_sys_tp);
        snap.detached_epoch = steady_epoch_sec(started_at, anchor_tp, anchor_sys_tp);
        snap.ended_epoch = finished ? steady_epoch_sec(ended_at, anchor_tp, anchor_sys_tp) : 0;
        snap.total_lines = completed_lines + (partial_line.empty() ? 0 : 1);
        snap.log_path = log_path;
        snap.lines.assign(line_ring.begin(), line_ring.end());
        if (!partial_line.empty()) {
            snap.lines.push_back(partial_line);
        }
        return snap;
    }
};

std::string format_bg_job_completion_event(const BgJobSnapshot& job) {
    int fg_sec = static_cast<int>(job.elapsed_seconds) - static_cast<int>(job.bg_seconds);
    if (fg_sec < 0) fg_sec = 0;
    std::string ev = "Background Python job #" + std::to_string(job.id) +
        " (" + job.task_description + ") finished with status=" + job.status;
    if (!job.termination_reason.empty()) {
        ev += " [" + job.termination_reason + "]";
    } else if (job.oom_killed) {
        ev += " [cgroup OOM: memory limit exceeded]";
    }
    ev += " in " + std::to_string(static_cast<int>(job.elapsed_seconds)) + "s total (" +
        std::to_string(fg_sec) + "s foreground, " +
        std::to_string(static_cast<int>(job.bg_seconds)) + "s backgrounded, " +
        std::to_string(job.total_lines) + " lines).";

    const size_t effective_lines = std::max(job.total_lines, job.lines.size());
    const bool inline_full = (effective_lines <= kMaxJobRingLines) && job.log_path.empty();
    if (inline_full) {
        if (job.lines.empty()) {
            ev += "\n(no output)";
        } else {
            ev += "\nFull output:\n";
            for (const auto& line : job.lines) {
                ev += line + "\n";
            }
        }
        return ev;
    }

    if (!job.log_path.empty()) {
        ev += "\nFull output log: " + job.log_path;
    }
    if (!job.lines.empty()) {
        const size_t start = job.lines.size() > 25 ? (job.lines.size() - 25) : 0;
        ev += "\nOutput tail:\n";
        for (size_t i = start; i < job.lines.size(); ++i) {
            ev += job.lines[i] + "\n";
        }
    } else {
        ev += "\n(no output)";
    }
    return ev;
}

std::string format_bg_job_watchdog_event(const BgJobSnapshot& job, const std::string& message) {
    return "⚠ Watchdog notice (background Python job #" + std::to_string(job.id) + "): " + message;
}

std::string resolve_jobs_registry_dir(const std::string& override_dir) {
    if (!override_dir.empty()) {
        return override_dir;
    }
    const char* xdg = std::getenv("XDG_DATA_HOME");
    fs::path base;
    if (xdg && *xdg) {
        base = fs::path(xdg);
    } else {
        const char* home = std::getenv("HOME");
        base = home ? (fs::path(home) / ".local" / "share") : fs::temp_directory_path();
    }
    return (base / "ciel" / "jobs").string();
}

std::string format_jobs_registry_listing(const std::string& registry_dir, int64_t now_epoch) {
    std::error_code ec;
    if (registry_dir.empty() || !fs::is_directory(registry_dir, ec)) {
        return "No background jobs in registry (" + registry_dir + ").\n";
    }
    if (now_epoch < 0) {
        now_epoch = std::chrono::duration_cast<std::chrono::seconds>(
            std::chrono::system_clock::now().time_since_epoch()).count();
    }

    struct RegistryEntry {
        int id = 0;
        std::string status;
        std::string task;
        int64_t elapsed_sec = 0;
        int64_t bg_sec = 0;
        size_t total_lines = 0;
        std::string log_path;
    };
    struct HarnessGroup {
        int harness_pid = 0;
        std::vector<RegistryEntry> jobs;
    };

    std::vector<HarnessGroup> groups;
    for (const auto& entry : fs::directory_iterator(registry_dir, ec)) {
        if (ec || !entry.is_regular_file()) continue;
        std::string name = entry.path().filename().string();
        if (name.size() < 6 || name.compare(name.size() - 5, 5, ".json") != 0) continue;

        std::ifstream ifs(entry.path());
        if (!ifs.is_open()) continue;
        json j;
        try {
            j = json::parse(ifs);
        } catch (...) {
            continue;
        }
        if (!j.is_object() || !j.contains("jobs") || !j["jobs"].is_array()) continue;

        HarnessGroup grp;
        grp.harness_pid = j.value("harness_pid", 0);
        for (const auto& r : j["jobs"]) {
            if (!r.is_object()) continue;
            RegistryEntry re;
            re.id = r.value("id", 0);
            re.status = r.value("status", "unknown");
            std::string raw_task = r.value("task", "");
            for (char c : raw_task) {
                re.task.push_back((c == '\n' || c == '\r' || c == '\t') ? ' ' : c);
            }
            if (re.task.empty()) re.task = "(untitled)";
            int64_t submitted = r.value("submitted_epoch", int64_t{0});
            int64_t detached = r.value("detached_epoch", int64_t{0});
            int64_t ended = r.value("ended_epoch", int64_t{0});
            int64_t end_ref = ended > 0 ? ended : now_epoch;
            re.elapsed_sec = (submitted > 0 && end_ref >= submitted) ? (end_ref - submitted) : 0;
            re.bg_sec = (detached > 0 && end_ref >= detached) ? (end_ref - detached) : 0;
            re.total_lines = r.value("total_lines", size_t{0});
            re.log_path = r.value("log_path", "");
            grp.jobs.push_back(std::move(re));
        }
        if (!grp.jobs.empty()) {
            std::sort(grp.jobs.begin(), grp.jobs.end(), [](const RegistryEntry& a, const RegistryEntry& b) {
                return a.id < b.id;
            });
            groups.push_back(std::move(grp));
        }
    }

    if (groups.empty()) {
        return "No background jobs in registry (" + registry_dir + ").\n";
    }

    std::sort(groups.begin(), groups.end(), [](const HarnessGroup& a, const HarnessGroup& b) {
        return a.harness_pid < b.harness_pid;
    });

    std::ostringstream oss;
    for (const auto& grp : groups) {
        oss << "Harness PID " << grp.harness_pid << " (" << grp.jobs.size()
            << (grp.jobs.size() == 1 ? " job" : " jobs") << "):\n";
        for (const auto& job : grp.jobs) {
            oss << "  #" << job.id
                << " [" << job.status << "] "
                << job.elapsed_sec << "s (" << job.bg_sec << "s bg)"
                << " · " << job.total_lines << "L"
                << " · log: " << (job.log_path.empty() ? "(in-memory)" : job.log_path)
                << " · " << job.task << "\n";
        }
    }
    return oss.str();
}

std::string format_non_interactive_bg_jobs_summary(const std::vector<BgJobSnapshot>& jobs) {
    if (jobs.empty()) return "";
    std::ostringstream oss;
    for (const auto& job : jobs) {
        std::string task = job.task_description.empty() ? "Background Python job" : job.task_description;
        if (job.status == "running") {
            oss << "└ Detached background job #" << job.id << " (" << task << ") is still running"
                << "; exiting one-shot mode will terminate its process group (SIGTERM/SIGKILL via PythonShell::shutdown, marked \"killed\" in registry; any ungracefully orphaned jobs are likewise killed on next ciel startup)";
            if (!job.log_path.empty()) {
                oss << " · log: " << job.log_path;
            }
            oss << "\n";
        } else {
            oss << "└ Detached background job #" << job.id << " (" << task << ") finished with status="
                << job.status << " in " << static_cast<int>(job.elapsed_seconds) << "s total ("
                << static_cast<int>(job.bg_seconds) << "s bg, " << job.total_lines << "L)";
            if (!job.log_path.empty()) {
                oss << " · log: " << job.log_path;
            }
            oss << "\n";
        }
    }
    return oss.str();
}

PythonShell::PythonShell(std::string venv_dir)
    : venv_dir_(venv_dir.empty() ? default_venv_dir() : std::move(venv_dir)),
      construction_tp_(std::chrono::steady_clock::now()),
      construction_sys_tp_(std::chrono::system_clock::now()) {}

PythonShell::~PythonShell() {
    shutdown();
}

std::string PythonShell::initialize() {
    std::lock_guard<std::mutex> lock(mutex_);
    std::string err;
    if (!ensure_venv(err)) {
        return err;
    }
    {
        std::error_code ec;
        fs::create_directories(fs::path(registry_file_path()).parent_path(), ec);
    }
    recover_orphaned_jobs();
    if (pid_ < 0 && !start_worker(err)) {
        return err;
    }
    return "";
}

bool PythonShell::ensure_venv(std::string& err) {
    fs::path py_bin = fs::path(venv_dir_) / "bin" / "python";
    if (fs::exists(py_bin)) {
        return true;
    }
    std::error_code ec;
    fs::create_directories(fs::path(venv_dir_).parent_path(), ec);
    if (ec) {
        err = "Failed to create venv parent directory: " + ec.message();
        return false;
    }

    pid_t pid = fork();
    if (pid < 0) {
        err = "fork() failed creating venv";
        return false;
    }
    if (pid == 0) {
        int devnull = open("/dev/null", O_RDWR);
        if (devnull >= 0) {
            dup2(devnull, STDOUT_FILENO);
            dup2(devnull, STDERR_FILENO);
            close(devnull);
        }
        execlp("python3", "python3", "-m", "venv", venv_dir_.c_str(), nullptr);
        _exit(127);
    }
    int status = 0;
    waitpid(pid, &status, 0);
    if (!WIFEXITED(status) || WEXITSTATUS(status) != 0 || !fs::exists(py_bin)) {
        err = "Failed to create Python venv at " + venv_dir_;
        return false;
    }
    return true;
}

bool PythonShell::start_worker(std::string& err) {
    stop_worker();

    int in_pipe[2]{-1, -1};
    int out_pipe[2]{-1, -1};
    int ctrl_pipe[2]{-1, -1};
    int sync_pipe[2]{-1, -1};

    if (pipe(in_pipe) != 0 || pipe(out_pipe) != 0 || pipe(ctrl_pipe) != 0 || pipe(sync_pipe) != 0) {
        err = "pipe() failed";
        for (int fd : {in_pipe[0], in_pipe[1], out_pipe[0], out_pipe[1], ctrl_pipe[0], ctrl_pipe[1], sync_pipe[0], sync_pipe[1]}) {
            if (fd >= 0) close(fd);
        }
        return false;
    }

    std::string bin_dir = (fs::path(venv_dir_) / "bin").string();
    std::string py_bin = (fs::path(bin_dir) / "python").string();
    const auto& os_shell_env = get_os_shell_env(py_bin);

    // Resolve in the parent: registry_file_path() is keyed on the harness PID,
    // but getpid() inside the forked child returns the worker PID.
    const std::string jobs_registry_path = registry_file_path();

    pid_t pid = fork();
    if (pid < 0) {
        err = "fork() failed starting Python worker";
        for (int fd : {in_pipe[0], in_pipe[1], out_pipe[0], out_pipe[1], ctrl_pipe[0], ctrl_pipe[1], sync_pipe[0], sync_pipe[1]}) {
            close(fd);
        }
        return false;
    }

    if (pid == 0) {
        setpgid(0, 0);
        // Wait until parent finishes attaching this PID to its isolated cgroup scope
        // (or closes sync_pipe[1] on fallback) before exec'ing Python.
        close(sync_pipe[1]);
        char sync_byte = 0;
        while (read(sync_pipe[0], &sync_byte, 1) < 0 && errno == EINTR) {}
        close(sync_pipe[0]);
        // Move source fds above 3 so dup2 onto 0..3 never clobbers another source fd,
        // and only close fds > 3 afterwards so fd 3 (ctrl_fd) stays open.
        auto move_above_3 = [](int fd) {
            if (fd > 3) return fd;
            int nfd = fcntl(fd, F_DUPFD, 4);
            return nfd >= 0 ? nfd : fd;
        };
        int in_r = move_above_3(in_pipe[0]);
        int out_w = move_above_3(out_pipe[1]);
        int ctrl_w = move_above_3(ctrl_pipe[1]);

        dup2(in_r, STDIN_FILENO);
        dup2(out_w, STDOUT_FILENO);
        dup2(out_w, STDERR_FILENO);
        dup2(ctrl_w, 3);

        if (in_r != in_pipe[0]) close(in_r);
        if (out_w != out_pipe[1]) close(out_w);
        if (ctrl_w != ctrl_pipe[1]) close(ctrl_w);
        for (int fd : {in_pipe[0], in_pipe[1], out_pipe[0], out_pipe[1], ctrl_pipe[0], ctrl_pipe[1]}) {
            if (fd > 3) close(fd);
        }

        std::string shell_path;
        for (const auto& [k, v] : os_shell_env) {
            if (k == "PATH") {
                shell_path = v;
                continue;
            }
            if (k == "VIRTUAL_ENV" || k == "PYTHONUNBUFFERED" || k == "CIEL_WORKSPACE_ROOT" ||
                k == "MPLBACKEND" || k == "SHLVL" || k == "_" || k == "PWD" ||
                k == "OLDPWD" || k == "PS1" || k == "PROMPT_COMMAND") {
                continue;
            }
            const char* cur = std::getenv(k.c_str());
            if (cur == nullptr || *cur == '\0') {
                setenv(k.c_str(), v.c_str(), 1);
            }
        }

        setenv("VIRTUAL_ENV", venv_dir_.c_str(), 1);
        const char* old_path = std::getenv("PATH");
        std::string base_path = merge_colon_paths(old_path ? old_path : "", shell_path);
        std::string new_path = merge_colon_paths(bin_dir, base_path);
        setenv("PATH", new_path.c_str(), 1);
        setenv("PYTHONUNBUFFERED", "1", 1);
        setenv("CIEL_JOBS_REGISTRY", jobs_registry_path.c_str(), 1);
        if (!workspace_dir_.empty()) {
            if (chdir(workspace_dir_.c_str()) == 0) {
                setenv("CIEL_WORKSPACE_ROOT", workspace_dir_.c_str(), 1);
            }
        } else {
            unsetenv("CIEL_WORKSPACE_ROOT");
        }

        execl(py_bin.c_str(), py_bin.c_str(), "-u", "-c", kWorkerScript, nullptr);
        _exit(127);
    }

    close(sync_pipe[0]);
    JobResourceLimits limits_copy;
    {
        std::lock_guard<std::mutex> lock(jobs_mutex_);
        limits_copy = resource_limits_;
    }
    (void)worker_sandbox_.attach_pid(pid, limits_copy, "python_shell worker");
    close(sync_pipe[1]);

    close(in_pipe[0]);
    close(out_pipe[1]);
    close(ctrl_pipe[1]);

    set_nonblocking(out_pipe[0]);
    set_nonblocking(ctrl_pipe[0]);
    set_cloexec(in_pipe[1]);
    set_cloexec(out_pipe[0]);
    set_cloexec(ctrl_pipe[0]);

    pid_ = pid;
    stdin_fd_ = in_pipe[1];
    out_fd_ = out_pipe[0];
    ctrl_fd_ = ctrl_pipe[0];
    return true;
}

void PythonShell::stop_worker() {
    if (stdin_fd_ >= 0) { close(stdin_fd_); stdin_fd_ = -1; }
    if (out_fd_ >= 0) { close(out_fd_); out_fd_ = -1; }
    if (ctrl_fd_ >= 0) { close(ctrl_fd_); ctrl_fd_ = -1; }
    if (pid_ > 0) {
        worker_sandbox_.terminate_tree(pid_);
        pid_ = -1;
    }
    worker_sandbox_.reset();
}

void PythonShell::set_resource_limits(const JobResourceLimits& limits) {
    std::lock_guard<std::mutex> lock(jobs_mutex_);
    resource_limits_ = limits;
}

JobResourceLimits PythonShell::resource_limits() const {
    std::lock_guard<std::mutex> lock(jobs_mutex_);
    return resource_limits_;
}

std::string PythonShell::workspace_dir() const {
    std::lock_guard<std::mutex> lock(confirm_mutex_);
    if (!workspace_dir_.empty()) {
        return workspace_dir_;
    }
    std::error_code ec;
    auto cwd = fs::current_path(ec);
    return ec ? std::string() : cwd.string();
}

void PythonShell::set_confirm_outside_workspace_callback(ConfirmOutsideWorkspaceCallback cb) {
    std::lock_guard<std::mutex> lock(confirm_mutex_);
    confirm_outside_workspace_cb_ = std::move(cb);
}

void PythonShell::set_memory_callback(MemoryRequestCallback cb) {
    std::lock_guard<std::mutex> lock(confirm_mutex_);
    memory_cb_ = std::move(cb);
}

void PythonShell::set_helper_callback(HelperRpcCallback cb) {
    std::lock_guard<std::mutex> lock(confirm_mutex_);
    helper_cb_ = std::move(cb);
}

bool PythonShell::send_worker_control(const std::string& req_line) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (pid_ <= 0 || stdin_fd_ < 0 || ctrl_fd_ < 0) {
        return true;
    }
    size_t written = 0;
    while (written < req_line.size()) {
        ssize_t n = write(stdin_fd_, req_line.data() + written, req_line.size() - written);
        if (n <= 0) return false;
        written += static_cast<size_t>(n);
    }
    std::string ack_buf;
    char buf[512];
    auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (std::chrono::steady_clock::now() < deadline) {
        struct pollfd pfd{ctrl_fd_, POLLIN, 0};
        int pr = poll(&pfd, 1, 50);
        if (pr > 0 && (pfd.revents & POLLIN)) {
            ssize_t n = read(ctrl_fd_, buf, sizeof(buf));
            if (n > 0) {
                ack_buf.append(buf, static_cast<size_t>(n));
                size_t nl = ack_buf.find('\n');
                if (nl != std::string::npos) {
                    try {
                        auto j = json::parse(ack_buf.substr(0, nl));
                        return j.value("ok", false);
                    } catch (...) {
                        return false;
                    }
                }
            }
        }
    }
    return false;
}

bool PythonShell::set_working_directory(const std::string& dir) {
    if (dir.empty()) return false;
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    std::filesystem::current_path(dir, ec);
    if (ec) return false;
    fs::path abs_dir = fs::weakly_canonical(dir, ec);
    if (ec) abs_dir = fs::absolute(dir, ec);
    {
        std::lock_guard<std::mutex> lock(confirm_mutex_);
        workspace_dir_ = abs_dir.empty() ? dir : abs_dir.string();
    }
    return send_worker_control(json({{"set_workspace", workspace_dir()}}).dump() + "\n");
}

bool PythonShell::clear_thread_outside_approvals() {
    return send_worker_control(json({{"clear_thread_approvals", true}}).dump() + "\n");
}

void PythonShell::shutdown() {
    stop_watcher();
    std::lock_guard<std::mutex> lock(mutex_);
    stop_worker();
    std::lock_guard<std::mutex> jlock(jobs_mutex_);
    for (auto& job : jobs_) {
        if (job->pid > 0) {
            int status = 0;
            pid_t wp = waitpid(job->pid, &status, WNOHANG);
            if (wp == 0) {
                kill(-job->pid, SIGTERM);
                usleep(50000);
                wp = waitpid(job->pid, &status, WNOHANG);
                if (wp == 0) {
                    kill(-job->pid, SIGKILL);
                    waitpid(job->pid, &status, 0);
                }
            }
            job->pid = -1;
            if (!job->finished) {
                job->finished = true;
                job->status = "killed";
                job->ended_at = std::chrono::steady_clock::now();
            }
        }
        if (job->out_fd >= 0) { close(job->out_fd); job->out_fd = -1; }
        if (job->ctrl_fd >= 0) { close(job->ctrl_fd); job->ctrl_fd = -1; }
        if (job->log_fd >= 0) { close(job->log_fd); job->log_fd = -1; }
    }
    if (!jobs_.empty()) {
        persist_registry_locked();
    }
}

void PythonShell::set_bg_callbacks(
    std::function<void(const BgJobSnapshot& job)> on_job_done,
    std::function<void()> on_jobs_changed,
    std::function<void(const BgJobSnapshot& job, const std::string& message)> on_job_notice
) {
    std::lock_guard<std::mutex> lock(jobs_mutex_);
    on_job_done_ = std::move(on_job_done);
    on_jobs_changed_ = std::move(on_jobs_changed);
    on_job_notice_ = std::move(on_job_notice);
}

void PythonShell::set_watchdog_limits(int stall_min, int max_runtime_sec, bool auto_kill) {
    std::lock_guard<std::mutex> lock(jobs_mutex_);
    bg_job_stall_min_ = stall_min;
    bg_job_max_runtime_sec_ = max_runtime_sec;
    bg_job_auto_kill_ = auto_kill;
}

void PythonShell::set_jobs_registry_dir(std::string dir) {
    jobs_registry_dir_ = std::move(dir);
}

std::vector<BgJobSnapshot> PythonShell::list_jobs() const {
    std::lock_guard<std::mutex> lock(jobs_mutex_);
    std::vector<BgJobSnapshot> out;
    out.reserve(jobs_.size());
    for (const auto& job : jobs_) {
        out.push_back(job->snapshot(construction_tp_, construction_sys_tp_));
    }
    return out;
}

int PythonShell::running_job_count() const {
    std::lock_guard<std::mutex> lock(jobs_mutex_);
    int cnt = 0;
    for (const auto& job : jobs_) {
        if (!job->finished) ++cnt;
    }
    return cnt;
}

bool PythonShell::kill_job(int job_id) {
    std::function<void()> changed_cb;
    bool killed = false;
    {
        std::lock_guard<std::mutex> lock(jobs_mutex_);
        for (auto& job : jobs_) {
            if (job->id == job_id && !job->finished) {
                if (job->pid > 0) {
                    job->sandbox.terminate_tree(job->pid);
                    job->pid = -1;
                }
                job->sandbox.reset();
                if (job->out_fd >= 0) { close(job->out_fd); job->out_fd = -1; }
                if (job->ctrl_fd >= 0) { close(job->ctrl_fd); job->ctrl_fd = -1; }
                if (job->log_fd >= 0) { close(job->log_fd); job->log_fd = -1; }
                job->finished = true;
                job->ok = false;
                job->status = "killed";
                job->ended_at = std::chrono::steady_clock::now();
                persist_registry_locked();
                killed = true;
                changed_cb = on_jobs_changed_;
                break;
            }
        }
    }
    if (killed) {
        notify_watcher();
        if (changed_cb) changed_cb();
    }
    return killed;
}

void PythonShell::ensure_watcher_started() {
    std::lock_guard<std::mutex> lock(jobs_mutex_);
    if (watcher_thread_.joinable()) return;
    if (pipe(wake_pipe_) == 0) {
        set_nonblocking(wake_pipe_[0]);
        set_nonblocking(wake_pipe_[1]);
        set_cloexec(wake_pipe_[0]);
        set_cloexec(wake_pipe_[1]);
    }
    watcher_stop_ = false;
    watcher_thread_ = std::thread([this]() { watcher_loop(); });
}

void PythonShell::stop_watcher() {
    {
        std::lock_guard<std::mutex> lock(jobs_mutex_);
        if (!watcher_thread_.joinable()) return;
        watcher_stop_ = true;
    }
    notify_watcher();
    if (watcher_thread_.joinable()) {
        watcher_thread_.join();
    }
    std::lock_guard<std::mutex> lock(jobs_mutex_);
    for (int i = 0; i < 2; ++i) {
        if (wake_pipe_[i] >= 0) {
            close(wake_pipe_[i]);
            wake_pipe_[i] = -1;
        }
    }
}

void PythonShell::notify_watcher() {
    if (wake_pipe_[1] >= 0) {
        char b = 1;
        ssize_t r = write(wake_pipe_[1], &b, 1);
        (void)r;
    }
}

std::string PythonShell::registry_file_path() const {
    const std::string dir = resolve_jobs_registry_dir(jobs_registry_dir_);
    return (fs::path(dir) / (std::to_string(static_cast<long>(getpid())) + ".json")).string();
}

void PythonShell::persist_registry_locked() {
    // Caller must hold jobs_mutex_. Atomic tmp+rename write of this harness's job registry.
    std::string path = registry_file_path();
    std::error_code ec;
    fs::path p(path);
    if (p.has_parent_path()) {
        fs::create_directories(p.parent_path(), ec);
    }
    json j;
    j["harness_pid"] = static_cast<long>(getpid());
    j["updated"] = steady_epoch_sec(std::chrono::steady_clock::now(), construction_tp_, construction_sys_tp_);
    j["jobs"] = json::array();
    for (const auto& job : jobs_) {
        json r;
        r["id"] = job->id;
        r["task"] = job->task_description;
        r["command"] = job->command;
        r["status"] = job->status;
        r["ok"] = job->ok;
        r["submitted_epoch"] = steady_epoch_sec(job->submitted_tp, construction_tp_, construction_sys_tp_);
        r["detached_epoch"] = steady_epoch_sec(job->started_at, construction_tp_, construction_sys_tp_);
        r["ended_epoch"] = job->finished
            ? steady_epoch_sec(job->ended_at, construction_tp_, construction_sys_tp_)
            : 0;
        r["pid"] = job->pid > 0 ? job->pid : 0;
        r["pgid"] = job->pid > 0 ? job->pid : 0;
        r["log_path"] = job->log_path;
        r["total_lines"] = job->completed_lines + (job->partial_line.empty() ? 0 : 1);
        if (job->log_path.empty()) {
            json lines_arr = json::array();
            for (const auto& line : job->line_ring) {
                lines_arr.push_back(line);
            }
            if (!job->partial_line.empty()) {
                lines_arr.push_back(job->partial_line);
            }
            r["lines"] = std::move(lines_arr);
        }
        j["jobs"].push_back(std::move(r));
    }
    std::string tmp = path + ".tmp." + std::to_string(static_cast<long>(getpid()));
    {
        std::ofstream ofs(tmp, std::ios::trunc);
        if (!ofs.is_open()) return;
        ofs << j.dump(2, ' ', false, json::error_handler_t::replace) << "\n";
        ofs.flush();
    }
    fs::rename(tmp, path, ec);
    if (ec) {
        std::error_code ec2;
        fs::remove(tmp, ec2);
    }
}

void PythonShell::recover_orphaned_jobs() {
    // Called from initialize(): scan registry files of other (dead) harness instances,
    // kill any still-running job process groups they owned, mark them killed, and
    // prune files whose jobs all finished or that are very old.
    std::string own_path = registry_file_path();
    std::error_code ec;
    fs::path dir(fs::path(own_path).parent_path());
    std::string own_name = fs::path(own_path).filename().string();
    if (!fs::is_directory(dir, ec)) return;
    int64_t now_epoch = std::chrono::duration_cast<std::chrono::seconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
    for (const auto& entry : fs::directory_iterator(dir, ec)) {
        if (ec || !entry.is_regular_file()) continue;
        std::string name = entry.path().filename().string();
        if (name == own_name || name.size() < 6 || name.compare(name.size() - 5, 5, ".json") != 0) continue;
        json j;
        {
            std::ifstream ifs(entry.path());
            try {
                j = json::parse(ifs);
            } catch (...) {
                continue;
            }
        }
        if (!j.is_object()) continue;
        int harness_pid = j.value("harness_pid", 0);
        if (harness_pid > 0 && fs::exists(fs::path("/proc") / std::to_string(harness_pid), ec)) {
            continue; // live harness still owns this registry
        }
        bool changed = false;
        bool any_running = false;
        if (j.contains("jobs") && j["jobs"].is_array()) {
            for (auto& r : j["jobs"]) {
                if (!r.is_object()) continue;
                if (r.value("status", "") != "running") continue;
                any_running = true;
                int pid = r.value("pid", 0);
                if (pid > 0 && fs::exists(fs::path("/proc") / std::to_string(pid), ec)) {
                    ::kill(-pid, SIGTERM);
                    usleep(50000);
                    if (fs::exists(fs::path("/proc") / std::to_string(pid), ec)) {
                        ::kill(-pid, SIGKILL);
                    }
                }
                r["status"] = "killed";
                r["ok"] = false;
                r["ended_epoch"] = now_epoch;
                changed = true;
            }
        }
        if (changed) {
            std::string tmp = entry.path().string() + ".tmp";
            {
                std::ofstream ofs(tmp, std::ios::trunc);
                ofs << j.dump(2) << "\n";
            }
            fs::rename(tmp, entry.path(), ec);
        }
        if (!any_running) {
            std::error_code rec;
            fs::remove(entry.path(), rec);
            continue;
        }
        auto mtime = fs::last_write_time(entry.path(), ec);
        if (!ec) {
            auto age = fs::file_time_type::clock::now() - mtime;
            if (age > std::chrono::hours(24 * 30)) {
                std::error_code rec;
                fs::remove(entry.path(), rec);
            }
        }
    }
}

void PythonShell::cap_finished_jobs_locked() {
    size_t finished_cnt = 0;
    for (const auto& j : jobs_) {
        if (j->finished) ++finished_cnt;
    }
    if (finished_cnt > kMaxFinishedJobs) {
        size_t to_remove = finished_cnt - kMaxFinishedJobs;
        std::vector<std::unique_ptr<BgJob>> kept;
        kept.reserve(jobs_.size());
        for (auto& j : jobs_) {
            if (j->finished && to_remove > 0) {
                --to_remove;
                continue;
            }
            kept.push_back(std::move(j));
        }
        jobs_ = std::move(kept);
    }
}

int PythonShell::detach_current_worker_as_job(
    const std::string& command,
    const std::string& task_description,
    const std::string& initial_output,
    std::chrono::steady_clock::time_point submitted_tp,
    int* out_pid,
    std::string* out_log_path
) {
    ensure_watcher_started();
    if (stdin_fd_ >= 0) {
        close(stdin_fd_);
        stdin_fd_ = -1;
    }
    int job_id = 0;
    std::function<void()> changed_cb;
    {
        std::lock_guard<std::mutex> lock(jobs_mutex_);
        auto job = std::make_unique<BgJob>();
        job_id = next_job_id_++;
        job->id = job_id;
        job->task_description = task_description.empty() ? "Background Python job" : task_description;
        job->command = command;
        job->submitted_tp = submitted_tp;
        job->started_at = std::chrono::steady_clock::now();
        job->pid = pid_;
        job->out_fd = out_fd_;
        job->ctrl_fd = ctrl_fd_;
        job->sandbox = std::move(worker_sandbox_);
        job->append_output(initial_output);
        if (out_pid) *out_pid = job->pid;
        if (out_log_path) *out_log_path = job->log_path;
        jobs_.push_back(std::move(job));
        cap_finished_jobs_locked();
        persist_registry_locked();
        changed_cb = on_jobs_changed_;
    }
    pid_ = -1;
    out_fd_ = -1;
    ctrl_fd_ = -1;
    notify_watcher();
    if (changed_cb) changed_cb();
    return job_id;
}

PythonShell::SpawnBgJobResult PythonShell::spawn_bg_job(
    const std::vector<std::string>& argv,
    const std::string& shell_cmd,
    bool use_shell,
    const std::string& task_description,
    const std::string& cwd,
    const std::vector<std::pair<std::string, std::string>>& env_vars,
    bool has_env
) {
    SpawnBgJobResult res;
    if (use_shell) {
        if (shell_cmd.empty()) {
            res.error = "Empty shell command";
            return res;
        }
    } else if (argv.empty() || argv[0].empty()) {
        res.error = "Empty command argv";
        return res;
    }

    if (!cwd.empty()) {
        std::error_code ec;
        if (!fs::is_directory(cwd, ec)) {
            res.error = "Working directory does not exist: " + cwd;
            return res;
        }
    }

    ensure_watcher_started();

    int out_pipe[2]{-1, -1};
    int sync_pipe[2]{-1, -1};
    if (pipe(out_pipe) != 0 || pipe(sync_pipe) != 0) {
        res.error = "pipe() failed spawning background job";
        for (int fd : {out_pipe[0], out_pipe[1], sync_pipe[0], sync_pipe[1]}) {
            if (fd >= 0) close(fd);
        }
        return res;
    }

    pid_t pid = fork();
    if (pid < 0) {
        res.error = std::string("fork() failed spawning background job: ") + std::strerror(errno);
        for (int fd : {out_pipe[0], out_pipe[1], sync_pipe[0], sync_pipe[1]}) {
            close(fd);
        }
        return res;
    }

    if (pid == 0) {
        setpgid(0, 0);
        close(sync_pipe[1]);
        char sync_byte = 0;
        while (read(sync_pipe[0], &sync_byte, 1) < 0 && errno == EINTR) {}
        close(sync_pipe[0]);

        int devnull = open("/dev/null", O_RDONLY);
        if (devnull >= 0) {
            dup2(devnull, STDIN_FILENO);
            if (devnull > STDERR_FILENO) close(devnull);
        }
        dup2(out_pipe[1], STDOUT_FILENO);
        dup2(out_pipe[1], STDERR_FILENO);
        close(out_pipe[0]);
        if (out_pipe[1] > STDERR_FILENO) close(out_pipe[1]);

        if (!cwd.empty() && chdir(cwd.c_str()) != 0) {
            const char* err_msg = std::strerror(errno);
            std::string full = "chdir(" + cwd + ") failed: " + (err_msg ? err_msg : "error") + "\n";
            write_all_fd(STDERR_FILENO, full.data(), full.size());
            _exit(127);
        }

        if (has_env) {
            clearenv();
            for (const auto& [k, v] : env_vars) {
                setenv(k.c_str(), v.c_str(), 1);
            }
        }

        if (use_shell) {
            execl("/bin/sh", "sh", "-c", shell_cmd.c_str(), nullptr);
        } else {
            std::vector<char*> arg_ptrs;
            arg_ptrs.reserve(argv.size() + 1);
            for (const auto& a : argv) {
                arg_ptrs.push_back(const_cast<char*>(a.c_str()));
            }
            arg_ptrs.push_back(nullptr);
            execvp(arg_ptrs[0], arg_ptrs.data());
        }
        const char* err_msg = std::strerror(errno);
        std::string full = "exec failed: " + std::string(err_msg ? err_msg : "error") + "\n";
        write_all_fd(STDERR_FILENO, full.data(), full.size());
        _exit(127);
    }

    close(sync_pipe[0]);
    JobResourceLimits limits_copy;
    {
        std::lock_guard<std::mutex> lock(jobs_mutex_);
        limits_copy = resource_limits_;
    }
    JobSandbox sandbox;
    (void)sandbox.attach_pid(pid, limits_copy, "python_shell spawned job");
    close(sync_pipe[1]);

    close(out_pipe[1]);
    set_nonblocking(out_pipe[0]);
    set_cloexec(out_pipe[0]);

    std::string cmd_display;
    if (use_shell) {
        cmd_display = shell_cmd;
    } else {
        for (size_t i = 0; i < argv.size(); ++i) {
            if (i > 0) cmd_display += ' ';
            cmd_display += argv[i];
        }
    }

    const auto now = std::chrono::steady_clock::now();
    std::function<void()> changed_cb;
    {
        std::lock_guard<std::mutex> lock(jobs_mutex_);
        auto job = std::make_unique<BgJob>();
        job->id = next_job_id_++;
        job->task_description = task_description.empty()
            ? (cmd_display.empty() ? "Background command" : cmd_display)
            : task_description;
        job->command = cmd_display;
        job->submitted_tp = now;
        job->started_at = now;
        job->pid = pid;
        job->out_fd = out_pipe[0];
        job->ctrl_fd = -1;
        job->sandbox = std::move(sandbox);
        res.snapshot = job->snapshot(construction_tp_, construction_sys_tp_);
        res.pid = pid;
        jobs_.push_back(std::move(job));
        cap_finished_jobs_locked();
        persist_registry_locked();
        changed_cb = on_jobs_changed_;
    }
    notify_watcher();
    if (changed_cb) changed_cb();
    res.ok = true;
    return res;
}

void PythonShell::watcher_loop() {
    char buf[4096];
    while (true) {
        std::vector<struct pollfd> pfds;
        struct FdTarget {
            int job_id = 0;
            bool is_ctrl = false;
        };
        std::vector<FdTarget> targets;
        int wake_r = -1;
        {
            std::lock_guard<std::mutex> lock(jobs_mutex_);
            if (watcher_stop_) break;
            wake_r = wake_pipe_[0];
            if (wake_r >= 0) {
                pfds.push_back({wake_r, POLLIN, 0});
                targets.push_back({0, false});
            }
            for (const auto& job : jobs_) {
                if (job->finished) continue;
                if (job->out_fd >= 0) {
                    pfds.push_back({job->out_fd, POLLIN, 0});
                    targets.push_back({job->id, false});
                }
                if (job->ctrl_fd >= 0) {
                    pfds.push_back({job->ctrl_fd, POLLIN, 0});
                    targets.push_back({job->id, true});
                }
            }
        }

        if (pfds.empty()) {
            usleep(50000);
            continue;
        }

        int pr = poll(pfds.data(), static_cast<nfds_t>(pfds.size()), 200);
        if (pr < 0) {
            if (errno == EINTR) continue;
            break;
        }

        if (wake_r >= 0 && (pfds[0].revents & POLLIN)) {
            while (read(wake_r, buf, sizeof(buf)) > 0) {}
        }

        std::vector<BgJobSnapshot> newly_done;
        std::vector<std::pair<BgJobSnapshot, std::string>> pending_notices;
        bool any_output = false;
        bool need_registry_persist = false;
        std::function<void(const BgJobSnapshot&)> done_cb;
        std::function<void()> changed_cb;
        std::function<void(const BgJobSnapshot&, const std::string&)> notice_cb;
        {
            std::lock_guard<std::mutex> lock(jobs_mutex_);
            if (watcher_stop_) break;
            done_cb = on_job_done_;
            changed_cb = on_jobs_changed_;
            notice_cb = on_job_notice_;

            auto find_job = [&](int id) -> BgJob* {
                for (auto& j : jobs_) {
                    if (j->id == id) return j.get();
                }
                return nullptr;
            };

            auto finalize_job_locked = [&](BgJob* job, bool wait_briefly, bool use_exit_status) {
                while (job->out_fd >= 0) {
                    ssize_t n = read(job->out_fd, buf, sizeof(buf));
                    if (n > 0) {
                        job->append_output(std::string(buf, static_cast<size_t>(n)));
                        any_output = true;
                    } else {
                        break;
                    }
                }

                bool oom_killed = job->sandbox.check_oom_killed();
                bool signaled_kill = oom_killed;
                bool proc_ok = false;
                if (job->pid > 0) {
                    int st = 0;
                    pid_t wp = waitpid(job->pid, &st, WNOHANG);
                    if (wp == 0 && wait_briefly) {
                        for (int retry = 0; retry < 25 && wp == 0; ++retry) {
                            usleep(2000);
                            wp = waitpid(job->pid, &st, WNOHANG);
                        }
                    }
                    if (wp == 0 && use_exit_status) {
                        // Process closed stdout/stderr but is still running; wait for actual exit.
                        return;
                    }
                    if (wp > 0) {
                        if (WIFEXITED(st)) {
                            proc_ok = (WEXITSTATUS(st) == 0);
                        } else if (WIFSIGNALED(st)) {
                            int sig = WTERMSIG(st);
                            if (sig == SIGTERM || sig == SIGKILL) {
                                signaled_kill = true;
                                if (sig == SIGKILL && !oom_killed) {
                                    oom_killed = job->sandbox.check_oom_killed();
                                }
                            }
                        }
                    }
                    if (wp > 0 || (wp < 0 && errno == ECHILD)) {
                        job->pid = -1;
                    }
                }

                if (job->out_fd >= 0) { close(job->out_fd); job->out_fd = -1; }
                if (job->ctrl_fd >= 0) { close(job->ctrl_fd); job->ctrl_fd = -1; }
                if (job->log_fd >= 0) { close(job->log_fd); job->log_fd = -1; }

                if (oom_killed) {
                    job->oom_killed = true;
                    const uint64_t lim = job->sandbox.memory_max_bytes();
                    job->termination_reason = "cgroup OOM: memory limit exceeded";
                    if (lim > 0 && lim != kJobMemoryUnlimited) {
                        job->termination_reason += " (" + format_bytes_human(lim) + ")";
                    }
                    signaled_kill = true;
                }
                job->sandbox.reset();
                job->finished = true;
                if (use_exit_status) {
                    job->ok = signaled_kill ? false : proc_ok;
                } else if (signaled_kill) {
                    job->ok = false;
                }
                job->status = signaled_kill ? "killed" : (job->ok ? "done" : "error");
                job->ended_at = std::chrono::steady_clock::now();
                persist_registry_locked();
                newly_done.push_back(job->snapshot(construction_tp_, construction_sys_tp_));
            };

            for (size_t i = (wake_r >= 0 ? 1 : 0); i < pfds.size(); ++i) {
                if (pfds[i].revents == 0) continue;
                BgJob* job = find_job(targets[i].job_id);
                if (!job || job->finished) continue;

                if (!targets[i].is_ctrl) {
                    if (pfds[i].revents & (POLLIN | POLLHUP)) {
                        while (job->out_fd >= 0) {
                            ssize_t n = read(job->out_fd, buf, sizeof(buf));
                            if (n > 0) {
                                bool had_log = !job->log_path.empty();
                                job->append_output(std::string(buf, static_cast<size_t>(n)));
                                if (!had_log || job->log_path.empty()) {
                                    need_registry_persist = true;
                                }
                                any_output = true;
                            } else {
                                break;
                            }
                        }
                    }
                    if (pfds[i].revents & (POLLHUP | POLLERR)) {
                        if (job->out_fd >= 0) { close(job->out_fd); job->out_fd = -1; }
                        if (job->ctrl_fd < 0) {
                            finalize_job_locked(job, true, true);
                        }
                    }
                } else {
                    bool ctrl_done = false;
                    if (pfds[i].revents & POLLIN) {
                        // Workers may emit control *requests* (spawn_bg_job,
                        // confirm_outside_workspace, memory_request) instead of a
                        // completion payload. Ignore those: the detached worker
                        // sees stdin closed and fails cleanly in-job (#14).
                        while (job->ctrl_fd >= 0 && !ctrl_done) {
                            ssize_t n = read(job->ctrl_fd, buf, sizeof(buf));
                            if (n <= 0) break;
                            job->ctrl_buf.append(buf, static_cast<size_t>(n));
                            size_t nl;
                            while ((nl = job->ctrl_buf.find('\n')) != std::string::npos) {
                                std::string line = job->ctrl_buf.substr(0, nl);
                                job->ctrl_buf.erase(0, nl + 1);
                                try {
                                    auto j = json::parse(line);
                                    std::string type = j.value("type", "");
                                    if (type == "confirm_outside_workspace" ||
                                        type == "spawn_bg_job" ||
                                        type == "memory_request") {
                                        continue;
                                    }
                                    job->ok = j.value("ok", false);
                                } catch (...) {
                                    job->ok = false;
                                }
                                ctrl_done = true;
                                break;
                            }
                        }
                    }
                    if (ctrl_done || (pfds[i].revents & (POLLHUP | POLLERR))) {
                        finalize_job_locked(job, !ctrl_done, false);
                    }
                }
            }
            // Check any spawned jobs (ctrl_fd < 0) whose out_fd already closed
            for (auto& job : jobs_) {
                if (!job->finished && job->ctrl_fd < 0 && job->out_fd < 0) {
                    finalize_job_locked(job.get(), false, true);
                }
            }
            // Reap any finished jobs that exited slightly after writing ctrl_fd
            for (auto& job : jobs_) {
                if (job->finished && job->pid > 0) {
                    int st = 0;
                    pid_t wp = waitpid(job->pid, &st, WNOHANG);
                    if (wp > 0 || (wp < 0 && errno == ECHILD)) {
                        job->pid = -1;
                    }
                }
            }

            // Periodic watchdog (~every 15s): D-state stall detection and background
            // runtime limits. Notifications fire at most once per job.
            auto now_tp = std::chrono::steady_clock::now();
            if (now_tp - last_watchdog_check_ >= std::chrono::seconds(15)) {
                last_watchdog_check_ = now_tp;
                for (auto& job : jobs_) {
                    if (job->finished || job->pid <= 0) continue;
                    WatchState& ws = watch_state_[job->id];
                    char state = 0;
                    {
                        std::ifstream statf(std::string("/proc/") + std::to_string(job->pid) + "/stat");
                        if (statf.is_open()) {
                            std::string statline;
                            std::getline(statf, statline);
                            size_t rp = statline.rfind(')');
                            if (rp != std::string::npos && rp + 2 < statline.size()) {
                                state = statline[rp + 2];
                            }
                        }
                    }
                    if (state == 0) continue; // process gone; pipe events will finalize it
                    if (state == 'D') {
                        if (bg_job_stall_min_ > 0 && !ws.stall_notified) {
                            if (!ws.in_d) {
                                ws.in_d = true;
                                ws.d_since = now_tp;
                            }
                            double d_min = std::chrono::duration<double>(now_tp - ws.d_since).count() / 60.0;
                            if (d_min >= static_cast<double>(bg_job_stall_min_)) {
                                ws.stall_notified = true;
                                if (notice_cb) {
                                    pending_notices.emplace_back(
                                        job->snapshot(construction_tp_, construction_sys_tp_),
                                        "Job #" + std::to_string(job->id) + " ('" + job->task_description +
                                        "') has been in uninterruptible sleep (state D) for ~" +
                                        std::to_string(static_cast<int>(d_min)) +
                                        " min; it may be stuck on I/O. Inspect with jobs.get(id)/jobs.tail(id) or stop it with jobs.kill(id)."
                                    );
                                }
                            }
                        }
                    } else {
                        ws.in_d = false;
                    }
                    if (bg_job_max_runtime_sec_ > 0 && !ws.runtime_notified) {
                        double bg_sec = std::chrono::duration<double>(now_tp - job->started_at).count();
                        if (bg_sec >= static_cast<double>(bg_job_max_runtime_sec_)) {
                            ws.runtime_notified = true;
                            if (bg_job_auto_kill_) {
                                job->sandbox.terminate_tree(job->pid);
                                job->sandbox.reset();
                                bool sig_kill = true;
                                if (job->out_fd >= 0) { close(job->out_fd); job->out_fd = -1; }
                                if (job->ctrl_fd >= 0) { close(job->ctrl_fd); job->ctrl_fd = -1; }
                                if (job->log_fd >= 0) { close(job->log_fd); job->log_fd = -1; }
                                job->pid = -1;
                                job->finished = true;
                                job->ok = false;
                                job->status = sig_kill ? "killed" : "error";
                                job->ended_at = now_tp;
                                persist_registry_locked();
                                newly_done.push_back(job->snapshot(construction_tp_, construction_sys_tp_));
                            } else if (notice_cb) {
                                pending_notices.emplace_back(
                                    job->snapshot(construction_tp_, construction_sys_tp_),
                                    "Job #" + std::to_string(job->id) + " ('" + job->task_description +
                                    "') has been running in background for " +
                                    std::to_string(static_cast<int>(bg_sec)) + "s, exceeding the configured limit of " +
                                    std::to_string(bg_job_max_runtime_sec_) + "s."
                                );
                            }
                        }
                    }
                }
            }
            if (need_registry_persist && newly_done.empty()) {
                persist_registry_locked();
            }
        }

        if ((any_output || !newly_done.empty()) && changed_cb) {
            changed_cb();
        }
        if (notice_cb) {
            for (const auto& [snap, msg] : pending_notices) {
                notice_cb(snap, msg);
            }
        }
        if (done_cb) {
            for (const auto& snap : newly_done) {
                done_cb(snap);
            }
        }
    }
}

ShellResult PythonShell::execute(
    const std::string& command,
    const std::function<void(const std::string& chunk)>& on_output,
    const std::function<bool()>& should_cancel,
    double timeout_seconds,
    const std::string& task_description
) {
    std::lock_guard<std::mutex> lock(mutex_);
    ShellResult result;

    std::string err;
    if (!ensure_venv(err)) {
        result.error = err;
        return result;
    }
    if (pid_ < 0 && !start_worker(err)) {
        result.error = err;
        return result;
    }

    // Check if worker is still alive
    int st = 0;
    if (waitpid(pid_, &st, WNOHANG) != 0) {
        pid_ = -1;
        if (!start_worker(err)) {
            result.error = err;
            return result;
        }
    }

    std::string req_line = json({{"code", command}}).dump() + "\n";
    size_t written = 0;
    while (written < req_line.size()) {
        ssize_t n = write(stdin_fd_, req_line.data() + written, req_line.size() - written);
        if (n <= 0) {
            // Worker died; respawn once
            if (!start_worker(err)) {
                result.error = err;
                return result;
            }
            written = 0;
            n = write(stdin_fd_, req_line.data(), req_line.size());
            if (n <= 0) {
                result.error = "Failed to write command to Python worker";
                return result;
            }
        }
        written += static_cast<size_t>(n);
    }

    std::string ctrl_buf;
    bool done = false;
    bool sent_sigint = false;
    char buf[4096];
    auto start_time = std::chrono::steady_clock::now();

    auto drain_out = [&]() {
        while (true) {
            ssize_t n = read(out_fd_, buf, sizeof(buf));
            if (n > 0) {
                std::string chunk(buf, static_cast<size_t>(n));
                result.output.append(chunk);
                if (on_output) {
                    on_output(chunk);
                }
            } else {
                break;
            }
        }
    };

    auto try_read_ctrl = [&]() -> bool {
        while (true) {
            ssize_t n = read(ctrl_fd_, buf, sizeof(buf));
            if (n > 0) {
                ctrl_buf.append(buf, static_cast<size_t>(n));
                while (true) {
                    size_t nl = ctrl_buf.find('\n');
                    if (nl == std::string::npos) break;
                    std::string line = ctrl_buf.substr(0, nl);
                    ctrl_buf.erase(0, nl + 1);
                    try {
                        auto j = json::parse(line);
                        if (j.value("type", "") == "confirm_outside_workspace") {
                            std::string action = j.value("action", "modify");
                            std::string path = j.value("path", "");
                            std::string workspace = j.value("workspace", "");
                            ConfirmOutsideWorkspaceCallback cb;
                            {
                                std::lock_guard<std::mutex> lock(confirm_mutex_);
                                cb = confirm_outside_workspace_cb_;
                            }
                            auto pause_start = std::chrono::steady_clock::now();
                            OutsideWorkspaceDecision decision = cb ? cb(action, path, workspace) : OutsideWorkspaceDecision{};
                            auto pause_end = std::chrono::steady_clock::now();
                            start_time += (pause_end - pause_start);

                            const char* scope_str =
                                (decision.scope == OutsideWorkspaceScope::Thread) ? "thread" : "call";
                            std::string resp_line = json({
                                {"approved", decision.approved},
                                {"scope", scope_str}
                            }).dump() + "\n";
                            size_t resp_written = 0;
                            while (resp_written < resp_line.size()) {
                                ssize_t wn = write(stdin_fd_, resp_line.data() + resp_written,
                                                   resp_line.size() - resp_written);
                                if (wn <= 0) break;
                                resp_written += static_cast<size_t>(wn);
                            }
                            continue;
                        }
                        if (j.value("type", "") == "spawn_bg_job") {
                            bool use_shell = j.value("shell", true);
                            std::string shell_cmd;
                            std::vector<std::string> argv;
                            if (use_shell) {
                                if (j.contains("cmd") && j["cmd"].is_string()) {
                                    shell_cmd = j["cmd"].get<std::string>();
                                }
                            } else if (j.contains("cmd") && j["cmd"].is_array()) {
                                for (const auto& item : j["cmd"]) {
                                    if (item.is_string()) {
                                        argv.push_back(item.get<std::string>());
                                    }
                                }
                            }
                            std::string task = j.value("task", "");
                            std::string cwd = j.value("cwd", "");
                            std::vector<std::pair<std::string, std::string>> env_vars;
                            bool has_env = false;
                            if (j.contains("env") && j["env"].is_object()) {
                                has_env = true;
                                for (auto it = j["env"].begin(); it != j["env"].end(); ++it) {
                                    if (it.value().is_string()) {
                                        env_vars.emplace_back(it.key(), it.value().get<std::string>());
                                    }
                                }
                            }
                            SpawnBgJobResult sp = spawn_bg_job(argv, shell_cmd, use_shell, task, cwd, env_vars, has_env);
                            json resp;
                            resp["ok"] = sp.ok;
                            if (sp.ok) {
                                resp["job"] = {
                                    {"id", sp.snapshot.id},
                                    {"task", sp.snapshot.task_description},
                                    {"command", sp.snapshot.command},
                                    {"status", sp.snapshot.status},
                                    {"ok", sp.snapshot.ok},
                                    {"pid", sp.pid},
                                    {"pgid", sp.pid},
                                    {"log_path", sp.snapshot.log_path},
                                    {"submitted_epoch", sp.snapshot.submitted_epoch},
                                    {"detached_epoch", sp.snapshot.detached_epoch},
                                    {"ended_epoch", sp.snapshot.ended_epoch},
                                    {"total_lines", sp.snapshot.total_lines},
                                    {"live", true}
                                };
                            } else {
                                resp["error"] = sp.error;
                            }
                            std::string resp_line = resp.dump() + "\n";
                            write_all_fd(stdin_fd_, resp_line.data(), resp_line.size());
                            continue;
                        }
                        if (j.value("type", "") == "memory_request") {
                            MemoryRequestCallback cb;
                            {
                                std::lock_guard<std::mutex> lock(confirm_mutex_);
                                cb = memory_cb_;
                            }
                            json resp = cb
                                ? cb(j)
                                : json{{"ok", false}, {"error", "memory service is not configured"}};
                            std::string resp_line = resp.dump(-1, ' ', false, json::error_handler_t::replace) + "\n";
                            write_all_fd(stdin_fd_, resp_line.data(), resp_line.size());
                            continue;
                        }
                        {
                            const std::string ctrl_type = j.value("type", "");
                            if (ctrl_type == "helper_spawn" || ctrl_type == "helper_steer" ||
                                ctrl_type == "helpers_monitor" || ctrl_type == "helper_stop") {
                                HelperRpcCallback cb;
                                {
                                    std::lock_guard<std::mutex> lock(confirm_mutex_);
                                    cb = helper_cb_;
                                }
                                json resp = cb
                                    ? cb(j)
                                    : json{{"ok", false}, {"error", "helper manager is not configured"}};
                                std::string resp_line = resp.dump(-1, ' ', false, json::error_handler_t::replace) + "\n";
                                write_all_fd(stdin_fd_, resp_line.data(), resp_line.size());
                                continue;
                            }
                        }
                        result.ok = j.value("ok", false);
                        if (j.contains("images") && j["images"].is_array()) {
                            for (const auto& img : j["images"]) {
                                if (img.is_string()) {
                                    result.images.push_back(img.get<std::string>());
                                }
                            }
                        }
                        if (j.contains("file_diffs") && j["file_diffs"].is_array()) {
                            for (const auto& fd_json : j["file_diffs"]) {
                                if (!fd_json.is_object()) continue;
                                FileDiff fd;
                                fd.path = fd_json.value("path", "");
                                fd.diff = fd_json.value("diff", "");
                                fd.is_new = fd_json.value("is_new", false);
                                fd.is_deleted = fd_json.value("is_deleted", false);
                                fd.is_binary = fd_json.value("is_binary", false);
                                fd.is_outside_workspace = fd_json.value("is_outside_workspace", false);
                                fd.added_lines = fd_json.value("added", 0);
                                fd.removed_lines = fd_json.value("removed", 0);
                                if (!fd.path.empty()) {
                                    result.file_diffs.push_back(std::move(fd));
                                }
                            }
                        }
                    } catch (...) {
                        result.ok = false;
                    }
                    return true;
                }
            } else {
                break;
            }
        }
        return false;
    };

    if (timeout_seconds == 0.0) {
        drain_out();
        if (try_read_ctrl()) {
            drain_out();
            return result;
        }
        result.bg_job_id = detach_current_worker_as_job(
            command, task_description, result.output, start_time, &result.bg_pid, &result.bg_log_path);
        result.backgrounded = true;
        result.ok = true;
        return result;
    }

    while (!done) {
        if (should_cancel && should_cancel() && !sent_sigint) {
            kill(-pid_, SIGINT);
            sent_sigint = true;
        }

        if (timeout_seconds > 0.0) {
            double elapsed = std::chrono::duration<double>(std::chrono::steady_clock::now() - start_time).count();
            if (elapsed >= timeout_seconds) {
                drain_out();
                if (try_read_ctrl()) {
                    done = true;
                    break;
                }
                result.bg_job_id = detach_current_worker_as_job(
                    command, task_description, result.output, start_time, &result.bg_pid, &result.bg_log_path);
                result.backgrounded = true;
                result.ok = true;
                return result;
            }
        }

        struct pollfd fds[2];
        fds[0].fd = out_fd_;
        fds[0].events = POLLIN;
        fds[1].fd = ctrl_fd_;
        fds[1].events = POLLIN;

        int pr = poll(fds, 2, 50);
        if (pr < 0) {
            if (errno == EINTR) continue;
            break;
        }

        if (fds[0].revents & (POLLIN | POLLHUP)) {
            drain_out();
        }
        if (fds[1].revents & POLLIN) {
            if (try_read_ctrl()) {
                done = true;
            }
        }
        if ((fds[1].revents & POLLHUP) && !done) {
            drain_out();
            result.ok = false;
            if (worker_sandbox_.check_oom_killed()) {
                result.oom_killed = true;
                const uint64_t lim = worker_sandbox_.memory_max_bytes();
                result.error = "Python worker killed by cgroup OOM (memory limit exceeded";
                if (lim > 0 && lim != kJobMemoryUnlimited) {
                    result.error += ": " + format_bytes_human(lim);
                }
                result.error += ")";
            } else {
                result.error = "Python worker exited unexpectedly";
            }
            stop_worker();
            break;
        }
    }

    // Final drain to capture any trailing stdout/stderr flushed right before ctrl write
    drain_out();
    return result;
}

} // namespace ciel
