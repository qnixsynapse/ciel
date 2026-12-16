#pragma once

#include "hw_probe.hpp"

#include <cstdint>
#include <string>

namespace ciel::engine {

enum class KvCacheQuant {
    F16,
    Q8_0,
    Q4_0,
};

struct ModelMemoryProfile {
    std::string arch;
    uint32_t n_layers = 0;
    uint32_t n_expert = 0;
    uint32_t n_expert_used = 0;
    uint32_t n_ctx_train = 4096;
    uint32_t n_embd = 0;
    uint32_t n_embd_per_layer = 0;

    uint64_t total_model_bytes = 0;
    uint64_t shared_non_layer_bytes = 0; // token_embd + output_norm + lm_head (excluding PLE)
    uint64_t ple_bytes = 0;              // per_layer_token_embd + per_layer_model_proj + per_layer_proj_norm
    uint64_t per_layer_dense_bytes = 0;  // avg attention + norms + router + shared experts per layer
    uint64_t per_layer_moe_exps_bytes = 0; // avg ffn_*_exps per layer
    uint64_t kv_bytes_per_token_f16 = 0; // total across all layers at F16
};

struct FitPreferences {
    int requested_n_ctx = 0;        // 0 = auto (up to min(n_ctx_train, 32768))
    int min_n_ctx = 4096;
    int requested_n_gpu_layers = -1; // -1 = auto
    uint64_t vram_reserve_bytes = 0; // 0 = auto (max(512 MiB, 8% of total VRAM))
    bool allow_kv_quant = true;
};

struct FitPlan {
    int n_gpu_layers = 0;       // 0..n_layers
    int n_cpu_moe_layers = 0;   // number of layers whose ffn_exps are offloaded to CPU (from layer 0..n_cpu_moe_layers-1)
    bool cpu_moe_all = false;
    bool ple_on_cpu_mmap = false;
    bool use_mmap = true;
    bool use_mlock = false;
    int n_ctx = 4096;
    KvCacheQuant kv_quant = KvCacheQuant::F16;
    int n_threads = 4;
    int n_threads_batch = 4;
    uint64_t estimated_vram_bytes = 0;
    uint64_t estimated_ram_bytes = 0;
    uint64_t estimated_mmap_bytes = 0;
    std::string mode_label;
};

/// Computes a GPU-first, MoE/PLE-aware FitPlan from Linux hardware metrics and GGUF tensor profile.
[[nodiscard]] FitPlan compute_fit_plan(
    const HardwareSnapshot& hw,
    const ModelMemoryProfile& model,
    const FitPreferences& prefs = {}
);

} // namespace ciel::engine
