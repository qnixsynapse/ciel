#pragma once

#include <cstdint>
#include <limits>
#include <string>

namespace ciel {

inline constexpr uint64_t kJobMemoryUnlimited = (std::numeric_limits<uint64_t>::max)();

struct JobResourceLimits {
    // 0 = auto (20% of available physical RAM, clamped);
    // kJobMemoryUnlimited = no cgroup memory cap.
    uint64_t memory_max_bytes = 0;
    // 0 = disable swap for isolated jobs so runaway allocations trigger cgroup OOM cleanly
    // instead of thrashing the host.
    uint64_t memory_swap_max_bytes = 0;
    // 0 = no tasks cap.
    uint64_t tasks_max = 256;
};

// Computes the default per-job memory cap as 20% of available physical RAM (min 512 MiB).
[[nodiscard]] uint64_t default_job_memory_limit_bytes();

// Formats a byte count into a compact human-readable string (e.g., "64 MiB", "8.0 GiB").
[[nodiscard]] std::string format_bytes_human(uint64_t bytes);

// Cross-platform handle for isolating a spawned worker process tree and enforcing
// per-job resource limits.
//
// - Linux: places the child PID into an unprivileged systemd --user transient .scope
//   (cgroup v2) via sd-bus with MemoryMax, MemorySwapMax, TasksMax, and OOMPolicy=kill.
//   Falls back gracefully to POSIX process groups (setpgid) when systemd --user is absent.
// - Future Windows: Job Objects (CreateJobObjectW / AssignProcessToJobObject).
// - Future macOS: setrlimit + libproc descendant tracking.
class JobSandbox {
public:
    JobSandbox() = default;
    ~JobSandbox();

    JobSandbox(const JobSandbox&) = delete;
    JobSandbox& operator=(const JobSandbox&) = delete;
    JobSandbox(JobSandbox&& other) noexcept;
    JobSandbox& operator=(JobSandbox&& other) noexcept;

    // Attaches `pid` to a newly created isolated cgroup/job container.
    // Returns true if cgroup/OS-level isolation was established; false if falling back
    // to basic process-group isolation.
    bool attach_pid(int pid, const JobResourceLimits& limits, const std::string& label);

    // Checks whether the isolated container experienced an OOM kill (latched once true).
    [[nodiscard]] bool check_oom_killed();

    // Terminates the entire process tree inside the sandbox (including any escaped
    // descendants that called setsid/setpgid), falling back to kill(-pid, ...).
    void terminate_tree(int pid);

    void reset();

    [[nodiscard]] bool active() const { return active_; }
    [[nodiscard]] bool oom_killed() const { return oom_killed_; }
    [[nodiscard]] const std::string& unit_name() const { return unit_name_; }
    [[nodiscard]] const std::string& cgroup_path() const { return cgroup_path_; }
    [[nodiscard]] uint64_t memory_max_bytes() const { return effective_memory_max_bytes_; }

private:
    bool active_ = false;
    bool oom_killed_ = false;
    std::string unit_name_;
    std::string cgroup_path_;
    uint64_t effective_memory_max_bytes_ = 0;
    int events_fd_ = -1;
};

} // namespace ciel
