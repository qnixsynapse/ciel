#pragma once

#include <atomic>
#include <functional>
#include <memory>
#include <string>
#include <sys/types.h>
#include <thread>

struct common_params;

namespace ciel::llama_host {

struct ShimOptions {
    pid_t expected_parent_pid = 0;
    bool auto_port = false;
    bool disable_upstream_fit = false;
    bool measure_memory = false;
};

/// Watches stdin for EOF / "shutdown" command and Linux parent death (PR_SET_PDEATHSIG),
/// invoking `on_shutdown` once so `server_context` terminates cleanly.
class ShutdownWatcher final {
public:
    explicit ShutdownWatcher(std::function<void()> on_shutdown, pid_t expected_ppid = 0);
    ~ShutdownWatcher();

    ShutdownWatcher(const ShutdownWatcher&) = delete;
    ShutdownWatcher& operator=(const ShutdownWatcher&) = delete;

    void start();
    void stop();
    void trigger();

    [[nodiscard]] bool triggered() const noexcept {
        return triggered_.load(std::memory_order_acquire);
    }

private:
    void run_loop();

    std::function<void()> on_shutdown_;
    pid_t expected_ppid_ = 0;
    int wake_pipe_[2] = {-1, -1};
    std::atomic<bool> started_{false};
    std::atomic<bool> stopping_{false};
    std::atomic<bool> triggered_{false};
    std::thread watcher_thread_;
};

/// Thin C++20 shim around llama.cpp's `server_context` / `llama-server-impl`.
/// Provides a clean hook point before `llama_server()` for hardware-aware FitPlanner,
/// MoE/PLE optimizations, and clean stdin-EOF lifecycle management.
class LlamaServerShim final {
public:
    LlamaServerShim() = default;
    ~LlamaServerShim() = default;

    LlamaServerShim(const LlamaServerShim&) = delete;
    LlamaServerShim& operator=(const LlamaServerShim&) = delete;

    int run(int argc, char** argv);
    void request_shutdown();

private:
    void prepare_params(common_params& params, const ShimOptions& opts);

    std::atomic<bool> shutdown_requested_{false};
};

} // namespace ciel::llama_host
