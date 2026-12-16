#include "fit_planner.hpp"

#include <algorithm>
#include <cstdint>

namespace ciel::engine {

namespace {

constexpr uint64_t kMiB = 1024ULL * 1024ULL;

uint64_t kv_bytes_for_ctx(const ModelMemoryProfile& model, int n_ctx, KvCacheQuant q) {
    if (n_ctx <= 0 || model.kv_bytes_per_token_f16 == 0) return 0;
    const uint64_t f16_total = model.kv_bytes_per_token_f16 * static_cast<uint64_t>(n_ctx);
    switch (q) {
        case KvCacheQuant::F16:  return f16_total;
        case KvCacheQuant::Q8_0: return (f16_total * 9ULL) / 16ULL;
        case KvCacheQuant::Q4_0: return (f16_total * 5ULL) / 16ULL;
    }
    return f16_total;
}

} // namespace

FitPlan compute_fit_plan(
    const HardwareSnapshot& hw,
    const ModelMemoryProfile& model,
    const FitPreferences& prefs
) {
    FitPlan plan;
    const uint32_t n_layers = model.n_layers;
    const bool is_moe = (model.n_expert > 1 && model.per_layer_moe_exps_bytes > 0);
    const bool has_ple = (model.ple_bytes > 0);

    // CPU thread selection: physical cores for tg, logical cores for pp batching.
    plan.n_threads = std::clamp(hw.cpu_physical_cores, 1, 16);
    plan.n_threads_batch = std::max(plan.n_threads, std::min(hw.cpu_logical_cores, 32));
    plan.use_mmap = true;
    plan.use_mlock = false;

    const int train_ctx = model.n_ctx_train > 0 ? static_cast<int>(model.n_ctx_train) : 8192;
    int target_ctx = prefs.requested_n_ctx > 0
        ? std::min(prefs.requested_n_ctx, train_ctx)
        : std::min(train_ctx, 32768);
    const int min_ctx = std::min(target_ctx, std::max(1024, prefs.min_n_ctx));

    // Compute usable VRAM after safety headroom (compositor + compute graph scratch).
    uint64_t vram_budget = 0;
    if (hw.has_gpu && hw.vram_free_bytes > 0) {
        const uint64_t auto_reserve = std::max<uint64_t>(512ULL * kMiB, hw.vram_total_bytes / 12ULL);
        const uint64_t reserve = prefs.vram_reserve_bytes > 0 ? prefs.vram_reserve_bytes : auto_reserve;
        const uint64_t scratch = std::max<uint64_t>(256ULL * kMiB, model.per_layer_dense_bytes * 2ULL);
        const uint64_t overhead = reserve + scratch;
        if (hw.vram_free_bytes > overhead) {
            vram_budget = hw.vram_free_bytes - overhead;
        }
    }

    const uint64_t all_dense_layers = static_cast<uint64_t>(n_layers) * model.per_layer_dense_bytes;
    const uint64_t all_moe_layers = static_cast<uint64_t>(n_layers) * model.per_layer_moe_exps_bytes;

    // Decide whether PLE should be pinned to CPU mmap (always true for large PLE or hybrid MoE).
    if (has_ple) {
        if (!hw.has_gpu || is_moe || model.ple_bytes > vram_budget / 4) {
            plan.ple_on_cpu_mmap = true;
        }
    }
    const uint64_t vram_ple = (has_ple && !plan.ple_on_cpu_mmap) ? model.ple_bytes : 0;
    const uint64_t vram_base_shared = model.shared_non_layer_bytes + vram_ple;

    // Choose KV quant + n_ctx that leaves room for dense layers on GPU when possible.
    plan.n_ctx = target_ctx;
    plan.kv_quant = KvCacheQuant::F16;
    if (vram_budget > 0) {
        const uint64_t dense_plus_shared = vram_base_shared + all_dense_layers;
        if (dense_plus_shared + kv_bytes_for_ctx(model, plan.n_ctx, KvCacheQuant::F16) > vram_budget) {
            if (prefs.allow_kv_quant &&
                dense_plus_shared + kv_bytes_for_ctx(model, plan.n_ctx, KvCacheQuant::Q8_0) <= vram_budget) {
                plan.kv_quant = KvCacheQuant::Q8_0;
            } else if (prefs.allow_kv_quant) {
                plan.kv_quant = KvCacheQuant::Q8_0;
                // Step down context in halves until dense layers + KV fit, or hit min_ctx.
                while (plan.n_ctx > min_ctx &&
                       dense_plus_shared + kv_bytes_for_ctx(model, plan.n_ctx, plan.kv_quant) > vram_budget) {
                    plan.n_ctx = std::max(min_ctx, plan.n_ctx / 2);
                }
            }
        }
    }

    const uint64_t kv_bytes = kv_bytes_for_ctx(model, plan.n_ctx, plan.kv_quant);

    // Extreme fallback: no GPU or VRAM too small for even shared + 1 layer + KV.
    if (vram_budget == 0 || vram_base_shared + kv_bytes + model.per_layer_dense_bytes > vram_budget) {
        plan.n_gpu_layers = 0;
        plan.cpu_moe_all = is_moe;
        plan.n_cpu_moe_layers = is_moe ? static_cast<int>(n_layers) : 0;
        plan.ple_on_cpu_mmap = has_ple;
        plan.estimated_vram_bytes = 0;
        plan.estimated_mmap_bytes = model.total_model_bytes;
        plan.estimated_ram_bytes = std::min(hw.ram_available_bytes, model.total_model_bytes + kv_bytes);
        plan.mode_label = "CPU + mmap Fallback";
        return plan;
    }

    // Case 1: Full model (dense + MoE + KV + shared) fits in VRAM.
    const uint64_t full_vram_need = vram_base_shared + all_dense_layers + all_moe_layers + kv_bytes;
    if (full_vram_need <= vram_budget) {
        plan.n_gpu_layers = static_cast<int>(n_layers);
        plan.n_cpu_moe_layers = 0;
        plan.cpu_moe_all = false;
        plan.estimated_vram_bytes = full_vram_need;
        plan.estimated_mmap_bytes = plan.ple_on_cpu_mmap ? model.ple_bytes : 0;
        plan.estimated_ram_bytes = plan.estimated_mmap_bytes;
        plan.mode_label = plan.ple_on_cpu_mmap ? "Full GPU (PLE mmap)" : "Full GPU";
        return plan;
    }

    // Case 2 (MoE): All dense attention/KV layers fit in VRAM; pack as many MoE ffn_exps on GPU as fit.
    if (is_moe && (vram_base_shared + all_dense_layers + kv_bytes) <= vram_budget) {
        plan.n_gpu_layers = static_cast<int>(n_layers);
        const uint64_t rem_for_moe = vram_budget - (vram_base_shared + all_dense_layers + kv_bytes);
        const uint32_t gpu_moe_layers = static_cast<uint32_t>(
            std::min<uint64_t>(n_layers, rem_for_moe / model.per_layer_moe_exps_bytes));
        plan.n_cpu_moe_layers = static_cast<int>(n_layers - gpu_moe_layers);
        plan.cpu_moe_all = (gpu_moe_layers == 0);
        plan.estimated_vram_bytes = vram_base_shared + all_dense_layers + kv_bytes +
                                    static_cast<uint64_t>(gpu_moe_layers) * model.per_layer_moe_exps_bytes;
        const uint64_t cpu_moe_bytes = static_cast<uint64_t>(plan.n_cpu_moe_layers) * model.per_layer_moe_exps_bytes;
        plan.estimated_mmap_bytes = cpu_moe_bytes + (plan.ple_on_cpu_mmap ? model.ple_bytes : 0);
        plan.estimated_ram_bytes = plan.estimated_mmap_bytes;
        plan.mode_label = (gpu_moe_layers == 0) ? "GPU Attention + CPU MoE" : "Hybrid GPU + CPU MoE";
        return plan;
    }

    // Case 3: Partial GPU layer offload (all MoE on CPU if MoE, pack dense layers into VRAM).
    plan.cpu_moe_all = is_moe;
    plan.n_cpu_moe_layers = is_moe ? static_cast<int>(n_layers) : 0;
    const uint64_t rem_for_layers = vram_budget - (vram_base_shared + kv_bytes);
    const uint32_t ngl = static_cast<uint32_t>(
        std::min<uint64_t>(n_layers, model.per_layer_dense_bytes > 0 ? rem_for_layers / model.per_layer_dense_bytes : 0));
    plan.n_gpu_layers = static_cast<int>(ngl);
    plan.estimated_vram_bytes = vram_base_shared + kv_bytes + static_cast<uint64_t>(ngl) * model.per_layer_dense_bytes;
    plan.estimated_mmap_bytes = model.total_model_bytes > plan.estimated_vram_bytes
        ? (model.total_model_bytes - plan.estimated_vram_bytes)
        : 0;
    plan.estimated_ram_bytes = plan.estimated_mmap_bytes;
    plan.mode_label = "Hybrid GPU/CPU";
    return plan;
}

} // namespace ciel::engine
