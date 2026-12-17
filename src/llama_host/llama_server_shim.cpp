#include "llama_server_shim.hpp"

#include "engine/fit_planner.hpp"
#include "engine/hw_probe.hpp"
#include "gguf_profile.hpp"

#include "arg.h"
#include "common.h"
#include "fit.h"
#include "http.h"
#include "llama.h"
#include "server-stream.h"

#include <nlohmann/json.hpp>

#include <cerrno>
#include <clocale>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <poll.h>
#include <string>
#include <string_view>
#include <sys/prctl.h>
#include <unistd.h>
#include <vector>

// Declared in llama.cpp tools/server/server.cpp (linked via llama-server-impl)
int llama_server(common_params& params, int argc, char** argv);
void llama_server_terminate();

namespace ciel::llama_host {

namespace {

std::atomic<LlamaServerShim*> g_active_shim{nullptr};

void handle_termination_signal(int /*sig*/) {
    if (auto* shim = g_active_shim.load(std::memory_order_acquire)) {
        shim->request_shutdown();
    } else {
        llama_server_terminate();
    }
}

bool set_fd_nonblocking(int fd) {
    // wake_pipe_ only needs a 1-byte write; standard blocking pipe is fine.
    (void)fd;
    return true;
}

} // namespace

ShutdownWatcher::ShutdownWatcher(std::function<void()> on_shutdown, pid_t expected_ppid)
    : on_shutdown_(std::move(on_shutdown))
    , expected_ppid_(expected_ppid) {}

ShutdownWatcher::~ShutdownWatcher() {
    stop();
}

void ShutdownWatcher::start() {
    if (started_.exchange(true, std::memory_order_acq_rel)) {
        return;
    }

    // Install Linux parent-death signal so even SIGKILL on ciel-studio cleans up VRAM/mmap.
    if (::prctl(PR_SET_PDEATHSIG, SIGTERM) == 0) {
        if (expected_ppid_ > 0 && ::getppid() != expected_ppid_) {
            trigger();
            return;
        }
    }

    if (::pipe(wake_pipe_) != 0) {
        wake_pipe_[0] = -1;
        wake_pipe_[1] = -1;
    } else {
        set_fd_nonblocking(wake_pipe_[1]);
    }

    watcher_thread_ = std::thread([this]() { run_loop(); });
}

void ShutdownWatcher::stop() {
    if (!started_.load(std::memory_order_acquire)) {
        return;
    }
    if (!stopping_.exchange(true, std::memory_order_acq_rel)) {
        if (wake_pipe_[1] >= 0) {
            const char byte = 1;
            const ssize_t ignored = ::write(wake_pipe_[1], &byte, 1);
            (void)ignored;
        }
    }
    if (watcher_thread_.joinable()) {
        watcher_thread_.join();
    }
    if (wake_pipe_[0] >= 0) {
        ::close(wake_pipe_[0]);
        wake_pipe_[0] = -1;
    }
    if (wake_pipe_[1] >= 0) {
        ::close(wake_pipe_[1]);
        wake_pipe_[1] = -1;
    }
}

void ShutdownWatcher::trigger() {
    if (!triggered_.exchange(true, std::memory_order_acq_rel)) {
        if (on_shutdown_) {
            on_shutdown_();
        }
    }
}

void ShutdownWatcher::run_loop() {
    std::string line_buf;
    char buf[256];

    while (!stopping_.load(std::memory_order_acquire)) {
        struct pollfd fds[2];
        nfds_t nfds = 0;

        fds[nfds].fd = STDIN_FILENO;
        fds[nfds].events = POLLIN | POLLHUP | POLLERR;
        fds[nfds].revents = 0;
        ++nfds;

        if (wake_pipe_[0] >= 0) {
            fds[nfds].fd = wake_pipe_[0];
            fds[nfds].events = POLLIN;
            fds[nfds].revents = 0;
            ++nfds;
        }

        const int rc = ::poll(fds, nfds, 1000);
        if (rc < 0) {
            if (errno == EINTR) {
                continue;
            }
            break;
        }

        if (expected_ppid_ > 0 && ::getppid() != expected_ppid_) {
            trigger();
            break;
        }

        if (rc == 0) {
            continue;
        }

        if (nfds == 2 && (fds[1].revents & POLLIN) != 0) {
            break; // stop() requested
        }

        const short rev = fds[0].revents;
        if ((rev & (POLLHUP | POLLERR | POLLNVAL)) != 0 && (rev & POLLIN) == 0) {
            trigger();
            break;
        }

        if ((rev & POLLIN) != 0) {
            const ssize_t n = ::read(STDIN_FILENO, buf, sizeof(buf));
            if (n == 0) {
                // Clean stdin EOF -> parent closed pipe or exited
                trigger();
                break;
            }
            if (n < 0) {
                if (errno == EINTR || errno == EAGAIN) {
                    continue;
                }
                trigger();
                break;
            }

            line_buf.append(buf, static_cast<size_t>(n));
            size_t nl = std::string::npos;
            while ((nl = line_buf.find('\n')) != std::string::npos) {
                std::string cmd = line_buf.substr(0, nl);
                if (!cmd.empty() && cmd.back() == '\r') {
                    cmd.pop_back();
                }
                line_buf.erase(0, nl + 1);
                if (cmd == "shutdown" || cmd == "quit" || cmd == "exit") {
                    trigger();
                    return;
                }
            }
        }
    }
}

void LlamaServerShim::request_shutdown() {
    if (!shutdown_requested_.exchange(true, std::memory_order_acq_rel)) {
        llama_server_terminate();
    }
}

static ggml_type to_ggml_kv_type(ciel::engine::KvCacheQuant q) noexcept {
    switch (q) {
        case ciel::engine::KvCacheQuant::F32:     return GGML_TYPE_F32;
        case ciel::engine::KvCacheQuant::F16:     return GGML_TYPE_F16;
        case ciel::engine::KvCacheQuant::BF16:    return GGML_TYPE_BF16;
        case ciel::engine::KvCacheQuant::F8_E4M3: return GGML_TYPE_F8_E4M3;
        case ciel::engine::KvCacheQuant::Q8_0:    return GGML_TYPE_Q8_0;
        case ciel::engine::KvCacheQuant::Q4_0:    return GGML_TYPE_Q4_0;
        case ciel::engine::KvCacheQuant::Q4_1:    return GGML_TYPE_Q4_1;
        case ciel::engine::KvCacheQuant::IQ4_NL:  return GGML_TYPE_IQ4_NL;
        case ciel::engine::KvCacheQuant::Q5_0:    return GGML_TYPE_Q5_0;
        case ciel::engine::KvCacheQuant::Q5_1:    return GGML_TYPE_Q5_1;
        case ciel::engine::KvCacheQuant::Auto:    return GGML_TYPE_F16;
    }
    return GGML_TYPE_F16;
}

void LlamaServerShim::prepare_params(common_params& params, const ShimOptions& opts) {
    if (opts.auto_port || params.port == 0) {
        const int free_port = common_http_get_free_port();
        if (free_port > 0) {
            params.port = free_port;
        }
    }
    const char* env_disable_fit = std::getenv("CIEL_DISABLE_AUTO_FIT");
    const bool disable_auto_fit = opts.disable_upstream_fit ||
        (env_disable_fit && std::string_view(env_disable_fit) == "1");
    if (disable_auto_fit) {
        params.fit_params = false;
    }

    // Run Ciel's GPU-first, MoE/PLE-aware FitPlanner when a local model path is provided
    // and the user hasn't manually overridden tensor_buft_overrides or disabled auto-fit.
    const bool has_user_tbo = !params.tensor_buft_overrides.empty() &&
                              params.tensor_buft_overrides.front().pattern != nullptr;
    if (!disable_auto_fit && params.fit_params && !params.model.path.empty() && !has_user_tbo) {
        ciel::engine::ModelMemoryProfile profile;
        std::string err;
        if (inspect_gguf_profile(params.model.path, profile, &err)) {
            const auto hw = ciel::engine::probe_hardware(params.model.path);
            ciel::engine::FitPreferences prefs;
            prefs.requested_n_ctx = params.n_ctx > 0 ? params.n_ctx : 0;
            prefs.requested_n_gpu_layers = params.n_gpu_layers;
            prefs.prefer_cmoe_cache = true;

            const auto plan = ciel::engine::compute_fit_plan(hw, profile, prefs);

            params.fit_params = false;
            if (params.n_gpu_layers < 0) {
                params.n_gpu_layers = plan.n_gpu_layers;
            }
            if (params.n_ctx <= 0) {
                params.n_ctx = plan.n_ctx;
            }
            params.cache_type_k = to_ggml_kv_type(plan.kv_type_k);
            params.cache_type_v = to_ggml_kv_type(plan.kv_type_v);
            params.load_mode = LLAMA_LOAD_MODE_NONE;
            params.lazy_mode = plan.ple_on_cpu_mmap ? LLAMA_LAZY_MODE_ON : LLAMA_LAZY_MODE_AUTO;
            params.cpuparams.n_threads = plan.n_threads;
            params.cpuparams_batch.n_threads = plan.n_threads_batch;

            params.tensor_buft_overrides.clear();
            if (plan.cpu_moe_all) {
                params.tensor_buft_overrides.push_back(llm_ffn_exps_cpu_override());
                if (plan.moe_cache_mib > 0 && params.moe_cache_size == 0) {
                    params.moe_cache_size = static_cast<size_t>(plan.moe_cache_mib) * 1024ULL * 1024ULL;
                }
            } else if (plan.n_cpu_moe_layers > 0) {
                llm_add_n_cpu_ffn_overrides(
                    plan.n_cpu_moe_layers, LLM_FFN_EXPS_REGEX, params.tensor_buft_overrides);
            }
            params.tensor_buft_overrides.push_back({nullptr, nullptr});

            std::fprintf(stdout,
                "CIEL_FIT_PLAN={\"mode\":\"%s\",\"ngl\":%d,\"cpu_moe\":%d,\"ple_mmap\":%s,"
                "\"n_ctx\":%d,\"vram_mb\":%llu,\"ram_mb\":%llu,\"threads\":%d}\n",
                plan.mode_label.c_str(),
                params.n_gpu_layers,
                plan.n_cpu_moe_layers,
                plan.ple_on_cpu_mmap ? "true" : "false",
                params.n_ctx,
                static_cast<unsigned long long>(plan.estimated_vram_bytes / (1024ULL * 1024ULL)),
                static_cast<unsigned long long>(plan.estimated_ram_bytes / (1024ULL * 1024ULL)),
                params.cpuparams.n_threads);
            std::fflush(stdout);
        }
    }
}

int LlamaServerShim::run(int argc, char** argv) {
    std::setlocale(LC_NUMERIC, "C");

    std::signal(SIGPIPE, SIG_IGN);
    g_active_shim.store(this, std::memory_order_release);
    std::signal(SIGTERM, handle_termination_signal);
    std::signal(SIGINT, handle_termination_signal);

    ShimOptions opts;
    std::vector<char*> filtered_argv;
    filtered_argv.reserve(static_cast<size_t>(argc) + 1);
    if (argc > 0) {
        filtered_argv.push_back(argv[0]);
    }

    for (int i = 1; i < argc; ++i) {
        const std::string_view arg(argv[i]);
        if (arg == "--ciel-parent-pid" && i + 1 < argc) {
            opts.expected_parent_pid = static_cast<pid_t>(std::strtol(argv[++i], nullptr, 10));
        } else if (arg == "--ciel-auto-port") {
            opts.auto_port = true;
        } else if (arg == "--ciel-no-upstream-fit") {
            opts.disable_upstream_fit = true;
        } else if (arg == "--ciel-measure-memory") {
            opts.measure_memory = true;
        } else {
            filtered_argv.push_back(argv[i]);
        }
    }

    int filtered_argc = static_cast<int>(filtered_argv.size());
    filtered_argv.push_back(nullptr);

    common_init();
    server_stream_session_manager_start();

    common_params params;
    if (!common_params_parse(filtered_argc, filtered_argv.data(), params, LLAMA_EXAMPLE_SERVER)) {
        return 1;
    }

    if (opts.measure_memory) {
        ggml_backend_load_all();
        llama_backend_init();
        nlohmann::json out;
        try {
            auto mparams = common_model_params_to_llama(params);
            auto cparams = common_context_params_to_llama(params);
            if (params.n_gpu_layers == -1) {
                mparams.n_gpu_layers = 999;
            }
            if (cparams.n_seq_max == 0 || cparams.n_seq_max > 256) {
                cparams.n_seq_max = 1;
            }
            uint32_t n_ctx_train = 0;
            uint32_t n_ctx_out = cparams.n_ctx;
            const auto rows = common_fit_measure(
                params.model.get_paths(), &mparams, &cparams,
                &n_ctx_train, &n_ctx_out, GGML_LOG_LEVEL_ERROR);
            nlohmann::json jrows = nlohmann::json::array();
            for (const auto& r : rows) {
                const char* kind = "buffer";
                if (r.kind == common_memory_breakdown_row::DEVICE) kind = "device";
                else if (r.kind == common_memory_breakdown_row::HOST) kind = "host";
                jrows.push_back({
                    {"kind", kind},
                    {"name", r.name},
                    {"description", r.description},
                    {"total", r.total},
                    {"free", r.free},
                    {"model", r.model},
                    {"context", r.context},
                    {"compute", r.compute},
                });
            }
            out = {
                {"ok", true},
                {"n_ctx_train", n_ctx_train},
                {"n_ctx", n_ctx_out},
                {"rows", jrows},
            };
        } catch (const std::exception& e) {
            out = {
                {"ok", false},
                {"error", e.what()},
            };
        }
        std::fprintf(stdout, "CIEL_MEASURE_JSON=%s\n", out.dump().c_str());
        std::fflush(stdout);
        llama_backend_free();
        return out.value("ok", false) ? 0 : 1;
    }

    prepare_params(params, opts);

    // Announce bound port before entering blocking server loop so parent can connect immediately.
    std::fprintf(stdout, "CIEL_LLAMA_PORT=%d\n", params.port);
    std::fflush(stdout);

    llama_backend_init();
    llama_numa_init(params.numa);

    ShutdownWatcher watcher([this]() { request_shutdown(); }, opts.expected_parent_pid);
    watcher.start();

    const int rc = llama_server(params, filtered_argc, filtered_argv.data());

    watcher.stop();
    g_active_shim.store(nullptr, std::memory_order_release);
    return rc;
}

} // namespace ciel::llama_host
