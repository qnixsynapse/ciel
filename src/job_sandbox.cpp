#include "job_sandbox.hpp"

#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <fstream>
#include <signal.h>
#include <sstream>
#include <sys/stat.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>

#ifdef CIEL_HAVE_SDBUS
#include <systemd/sd-bus.h>
#endif

namespace ciel {

namespace {

std::atomic<uint64_t> g_unit_seq{1};

uint64_t resolve_effective_memory_limit(const JobResourceLimits& limits) {
    if (limits.memory_max_bytes == kJobMemoryUnlimited) {
        return kJobMemoryUnlimited;
    }
    if (limits.memory_max_bytes > 0) {
        return limits.memory_max_bytes;
    }
    return default_job_memory_limit_bytes();
}

#ifdef __linux__
std::string read_proc_cgroup_v2_relpath(int pid) {
    std::ifstream f("/proc/" + std::to_string(pid) + "/cgroup");
    if (!f.is_open()) return {};
    std::string line;
    while (std::getline(f, line)) {
        // cgroup v2 unified hierarchy line starts with "0::"
        if (line.rfind("0::", 0) == 0) {
            return line.substr(3);
        }
    }
    return {};
}

bool parse_memory_events_oom(const std::string& content) {
    std::istringstream iss(content);
    std::string key;
    uint64_t val = 0;
    while (iss >> key >> val) {
        if ((key == "oom_kill" || key == "oom_group_kill" || key == "oom") && val > 0) {
            return true;
        }
    }
    return false;
}

bool read_fd_oom_events(int fd) {
    if (fd < 0) return false;
    if (lseek(fd, 0, SEEK_SET) < 0) return false;
    char buf[1024];
    ssize_t n = read(fd, buf, sizeof(buf) - 1);
    if (n <= 0) return false;
    buf[n] = '\0';
    return parse_memory_events_oom(std::string(buf, static_cast<size_t>(n)));
}

bool read_path_oom_events(const std::string& cgroup_path) {
    if (cgroup_path.empty()) return false;
    std::ifstream f(cgroup_path + "/memory.events");
    if (!f.is_open()) return false;
    std::string content((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    return parse_memory_events_oom(content);
}
#endif

#ifdef CIEL_HAVE_SDBUS
int append_sv_string(sd_bus_message* m, const char* key, const char* val) {
    int r = sd_bus_message_open_container(m, 'r', "sv");
    if (r < 0) return r;
    r = sd_bus_message_append(m, "s", key);
    if (r < 0) return r;
    r = sd_bus_message_open_container(m, 'v', "s");
    if (r < 0) return r;
    r = sd_bus_message_append(m, "s", val);
    if (r < 0) return r;
    r = sd_bus_message_close_container(m);
    if (r < 0) return r;
    return sd_bus_message_close_container(m);
}

int append_sv_bool(sd_bus_message* m, const char* key, int val) {
    int r = sd_bus_message_open_container(m, 'r', "sv");
    if (r < 0) return r;
    r = sd_bus_message_append(m, "s", key);
    if (r < 0) return r;
    r = sd_bus_message_open_container(m, 'v', "b");
    if (r < 0) return r;
    r = sd_bus_message_append(m, "b", val);
    if (r < 0) return r;
    r = sd_bus_message_close_container(m);
    if (r < 0) return r;
    return sd_bus_message_close_container(m);
}

int append_sv_u32(sd_bus_message* m, const char* key, uint32_t val) {
    int r = sd_bus_message_open_container(m, 'r', "sv");
    if (r < 0) return r;
    r = sd_bus_message_append(m, "s", key);
    if (r < 0) return r;
    r = sd_bus_message_open_container(m, 'v', "u");
    if (r < 0) return r;
    r = sd_bus_message_append(m, "u", val);
    if (r < 0) return r;
    r = sd_bus_message_close_container(m);
    if (r < 0) return r;
    return sd_bus_message_close_container(m);
}

int append_sv_u64(sd_bus_message* m, const char* key, uint64_t val) {
    int r = sd_bus_message_open_container(m, 'r', "sv");
    if (r < 0) return r;
    r = sd_bus_message_append(m, "s", key);
    if (r < 0) return r;
    r = sd_bus_message_open_container(m, 'v', "t");
    if (r < 0) return r;
    r = sd_bus_message_append(m, "t", val);
    if (r < 0) return r;
    r = sd_bus_message_close_container(m);
    if (r < 0) return r;
    return sd_bus_message_close_container(m);
}

int append_sv_pids(sd_bus_message* m, uint32_t pid) {
    int r = sd_bus_message_open_container(m, 'r', "sv");
    if (r < 0) return r;
    r = sd_bus_message_append(m, "s", "PIDs");
    if (r < 0) return r;
    r = sd_bus_message_open_container(m, 'v', "au");
    if (r < 0) return r;
    r = sd_bus_message_open_container(m, 'a', "u");
    if (r < 0) return r;
    r = sd_bus_message_append(m, "u", pid);
    if (r < 0) return r;
    r = sd_bus_message_close_container(m);
    if (r < 0) return r;
    r = sd_bus_message_close_container(m);
    if (r < 0) return r;
    return sd_bus_message_close_container(m);
}

bool query_systemd_scope_oom(const std::string& unit_name) {
    if (unit_name.empty()) return false;
    sd_bus* bus = nullptr;
    if (sd_bus_open_user(&bus) < 0 || !bus) return false;

    sd_bus_error err = SD_BUS_ERROR_NULL;
    sd_bus_message* path_reply = nullptr;
    int r = sd_bus_call_method(
        bus,
        "org.freedesktop.systemd1",
        "/org/freedesktop/systemd1",
        "org.freedesktop.systemd1.Manager",
        "GetUnit",
        &err,
        &path_reply,
        "s",
        unit_name.c_str());

    bool is_oom = false;
    if (r >= 0 && path_reply) {
        const char* unit_path = nullptr;
        if (sd_bus_message_read(path_reply, "o", &unit_path) >= 0 && unit_path) {
            char* result_str = nullptr;
            sd_bus_error prop_err = SD_BUS_ERROR_NULL;
            if (sd_bus_get_property_string(
                    bus,
                    "org.freedesktop.systemd1",
                    unit_path,
                    "org.freedesktop.systemd1.Scope",
                    "Result",
                    &prop_err,
                    &result_str) >= 0 &&
                result_str) {
                is_oom = (std::strcmp(result_str, "oom-kill") == 0);
                std::free(result_str);
            }
            sd_bus_error_free(&prop_err);
        }
    }
    if (path_reply) sd_bus_message_unref(path_reply);
    sd_bus_error_free(&err);
    sd_bus_unref(bus);
    return is_oom;
}
#endif

} // namespace

uint64_t read_mem_available_bytes() {
#ifdef __linux__
    std::ifstream f("/proc/meminfo");
    if (!f.is_open()) return 0;
    std::string line;
    while (std::getline(f, line)) {
        if (line.rfind("MemAvailable:", 0) == 0) {
            std::istringstream iss(line.substr(13));
            uint64_t value_kb = 0;
            if (iss >> value_kb) {
                return value_kb * 1024ULL;
            }
            return 0;
        }
    }
#endif
    return 0;
}

uint64_t default_job_memory_limit_bytes() {
    constexpr uint64_t kMinBytes = 512ULL * 1024ULL * 1024ULL;
    const uint64_t avail = read_mem_available_bytes();
    if (avail > 0) {
        const uint64_t limit = (avail * 20ULL) / 100ULL;
        return limit < kMinBytes ? kMinBytes : limit;
    }
    long pages = sysconf(_SC_PHYS_PAGES);
    long page_size = sysconf(_SC_PAGESIZE);
    if (pages <= 0 || page_size <= 0) {
        return 2ULL * 1024ULL * 1024ULL * 1024ULL;
    }
    const uint64_t total = static_cast<uint64_t>(pages) * static_cast<uint64_t>(page_size);
    const uint64_t limit = (total * 20ULL) / 100ULL;
    return limit < kMinBytes ? kMinBytes : limit;
}

std::string format_bytes_human(uint64_t bytes) {
    if (bytes == kJobMemoryUnlimited) return "unlimited";
    constexpr uint64_t kGiB = 1024ULL * 1024ULL * 1024ULL;
    constexpr uint64_t kMiB = 1024ULL * 1024ULL;
    char buf[64];
    if (bytes >= kGiB) {
        std::snprintf(buf, sizeof(buf), "%.1f GiB", static_cast<double>(bytes) / static_cast<double>(kGiB));
    } else if (bytes >= kMiB) {
        std::snprintf(buf, sizeof(buf), "%llu MiB", static_cast<unsigned long long>(bytes / kMiB));
    } else {
        std::snprintf(buf, sizeof(buf), "%llu B", static_cast<unsigned long long>(bytes));
    }
    return std::string(buf);
}

JobSandbox::~JobSandbox() {
    reset();
}

JobSandbox::JobSandbox(JobSandbox&& other) noexcept
    : active_(other.active_),
      oom_killed_(other.oom_killed_),
      unit_name_(std::move(other.unit_name_)),
      cgroup_path_(std::move(other.cgroup_path_)),
      effective_memory_max_bytes_(other.effective_memory_max_bytes_),
      events_fd_(other.events_fd_) {
    other.active_ = false;
    other.oom_killed_ = false;
    other.effective_memory_max_bytes_ = 0;
    other.events_fd_ = -1;
}

JobSandbox& JobSandbox::operator=(JobSandbox&& other) noexcept {
    if (this != &other) {
        reset();
        active_ = other.active_;
        oom_killed_ = other.oom_killed_;
        unit_name_ = std::move(other.unit_name_);
        cgroup_path_ = std::move(other.cgroup_path_);
        effective_memory_max_bytes_ = other.effective_memory_max_bytes_;
        events_fd_ = other.events_fd_;
        other.active_ = false;
        other.oom_killed_ = false;
        other.effective_memory_max_bytes_ = 0;
        other.events_fd_ = -1;
    }
    return *this;
}

void JobSandbox::reset() {
    if (events_fd_ >= 0) {
        close(events_fd_);
        events_fd_ = -1;
    }
    active_ = false;
    oom_killed_ = false;
    unit_name_.clear();
    cgroup_path_.clear();
    effective_memory_max_bytes_ = 0;
}

bool JobSandbox::attach_pid(int pid, const JobResourceLimits& limits, const std::string& label) {
    reset();
    if (pid <= 0) return false;

    const uint64_t mem_max = resolve_effective_memory_limit(limits);

#if defined(__linux__) && defined(CIEL_HAVE_SDBUS)
    // Require cgroup v2 unified hierarchy for MemoryMax/OOMPolicy/memory.events.
    struct stat st{};
    if (stat("/sys/fs/cgroup/cgroup.controllers", &st) != 0) {
        return false;
    }

    sd_bus* bus = nullptr;
    if (sd_bus_open_user(&bus) < 0 || !bus) {
        return false;
    }

    const uint64_t seq = g_unit_seq.fetch_add(1, std::memory_order_relaxed);
    std::string unit = "ciel-py-" + std::to_string(getpid()) + "-" + std::to_string(seq) + ".scope";
    std::string desc = "Ciel Python job" + (label.empty() ? "" : ": " + label);

    sd_bus_message* m = nullptr;
    int r = sd_bus_message_new_method_call(
        bus,
        &m,
        "org.freedesktop.systemd1",
        "/org/freedesktop/systemd1",
        "org.freedesktop.systemd1.Manager",
        "StartTransientUnit");
    if (r < 0 || !m) {
        sd_bus_unref(bus);
        return false;
    }

    r = sd_bus_message_append(m, "ss", unit.c_str(), "fail");
    if (r >= 0) r = sd_bus_message_open_container(m, 'a', "(sv)");
    if (r >= 0) r = append_sv_string(m, "Description", desc.c_str());
    if (r >= 0) r = append_sv_pids(m, static_cast<uint32_t>(pid));
    if (r >= 0) r = append_sv_string(m, "CollectMode", "inactive-or-failed");
    if (r >= 0) r = append_sv_string(m, "OOMPolicy", "kill");
    if (r >= 0) r = append_sv_bool(m, "MemoryAccounting", 1);
    if (r >= 0) r = append_sv_bool(m, "TasksAccounting", 1);
    if (r >= 0 && mem_max != kJobMemoryUnlimited && mem_max > 0) {
        const uint64_t mem_high = (mem_max * 85ULL) / 100ULL;
        constexpr uint32_t kOomdPressureLimit50Pct =
            static_cast<uint32_t>((static_cast<uint64_t>(std::numeric_limits<uint32_t>::max()) * 50ULL) / 100ULL);
        r = append_sv_u64(m, "MemoryMax", mem_max);
        if (r >= 0 && mem_high > 0) r = append_sv_u64(m, "MemoryHigh", mem_high);
        if (r >= 0) r = append_sv_u64(m, "MemorySwapMax", limits.memory_swap_max_bytes);
        if (r >= 0) r = append_sv_string(m, "ManagedOOMMemoryPressure", "kill");
        if (r >= 0) r = append_sv_u32(m, "ManagedOOMMemoryPressureLimit", kOomdPressureLimit50Pct);
    }
    if (r >= 0 && limits.tasks_max > 0) {
        r = append_sv_u64(m, "TasksMax", limits.tasks_max);
    }
    if (r >= 0) r = sd_bus_message_close_container(m);
    if (r >= 0) r = sd_bus_message_open_container(m, 'a', "(sa(sv))");
    if (r >= 0) r = sd_bus_message_close_container(m);

    sd_bus_error err = SD_BUS_ERROR_NULL;
    sd_bus_message* reply = nullptr;
    if (r >= 0) {
        r = sd_bus_call(bus, m, 0, &err, &reply);
    }
    if (reply) sd_bus_message_unref(reply);
    sd_bus_error_free(&err);
    sd_bus_message_unref(m);
    sd_bus_unref(bus);

    if (r < 0) {
        return false;
    }

    // StartTransientUnit queues the transient scope job; wait briefly until /proc/<pid>/cgroup
    // reflects the new scope so the worker is inside the cgroup before executing user code.
    std::string cgroup_rel;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(400);
    while (std::chrono::steady_clock::now() < deadline) {
        std::string rel = read_proc_cgroup_v2_relpath(pid);
        if (!rel.empty() && rel.find(unit) != std::string::npos) {
            cgroup_rel = std::move(rel);
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }

    if (cgroup_rel.empty()) {
        // Fallback: even if we raced past exit, record unit name.
        unit_name_ = std::move(unit);
        effective_memory_max_bytes_ = mem_max;
        active_ = true;
        return true;
    }

    unit_name_ = std::move(unit);
    cgroup_path_ = "/sys/fs/cgroup" + cgroup_rel;
    effective_memory_max_bytes_ = mem_max;
    active_ = true;

    std::string events_path = cgroup_path_ + "/memory.events";
    events_fd_ = open(events_path.c_str(), O_RDONLY | O_CLOEXEC);
    return true;
#else
    (void)limits;
    (void)label;
    return false;
#endif
}

bool JobSandbox::check_oom_killed() {
    if (oom_killed_) return true;
    if (!active_) return false;

#ifdef __linux__
    if (read_fd_oom_events(events_fd_) || read_path_oom_events(cgroup_path_)) {
        oom_killed_ = true;
        return true;
    }
#ifdef CIEL_HAVE_SDBUS
    if (query_systemd_scope_oom(unit_name_)) {
        oom_killed_ = true;
        return true;
    }
#endif
#endif
    return false;
}

void JobSandbox::terminate_tree(int pid) {
#ifdef __linux__
    // Prefer atomic cgroup.kill (Linux 5.14+) so even setsid() descendants cannot escape.
    if (active_ && !cgroup_path_.empty()) {
        std::string kill_path = cgroup_path_ + "/cgroup.kill";
        int fd = open(kill_path.c_str(), O_WRONLY | O_CLOEXEC);
        if (fd >= 0) {
            ssize_t w = write(fd, "1\n", 2);
            close(fd);
            if (w > 0 && pid > 0) {
                int st = 0;
                waitpid(pid, &st, 0);
                return;
            }
        }
    }
#endif
    if (pid > 0) {
        kill(-pid, SIGTERM);
        int st = 0;
        if (waitpid(pid, &st, WNOHANG) == 0) {
            usleep(30000);
            if (waitpid(pid, &st, WNOHANG) == 0) {
                kill(-pid, SIGKILL);
                waitpid(pid, &st, 0);
            }
        }
    }
}

} // namespace ciel
