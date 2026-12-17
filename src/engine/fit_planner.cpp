#include "fit_planner.hpp"

#include <algorithm>
#include <cctype>
#include <cstdint>

namespace ciel::engine {

namespace {

constexpr uint64_t kMiB = 1024ULL * 1024ULL;

// Approximate bytes per 64 elements relative to F16 (128 bytes per 64 elements).
// Used as (f16_half * num) / 128 for K and V separately.
uint64_t kv_ratio_num_per_128(KvCacheQuant q) noexcept {
    switch (q) {
        case KvCacheQuant::F32:     return 256ULL;
        case KvCacheQuant::F16:     return 128ULL;
        case KvCacheQuant::BF16:    return 128ULL;
        case KvCacheQuant::F8_E4M3: return 64ULL;
        case KvCacheQuant::Q8_0:    return 68ULL;  // 34 bytes / 32 elems -> 68 / 128
        case KvCacheQuant::Q5_1:    return 48ULL;  // 24 bytes / 32 elems
        case KvCacheQuant::Q5_0:    return 44ULL;  // 22 bytes / 32 elems
        case KvCacheQuant::Q4_1:    return 40ULL;  // 20 bytes / 32 elems
        case KvCacheQuant::Q4_0:    return 36ULL;  // 18 bytes / 32 elems
        case KvCacheQuant::IQ4_NL:  return 36ULL;
        case KvCacheQuant::Auto:    return 128ULL;
    }
    return 128ULL;
}

uint64_t kv_bytes_for_ctx(const ModelMemoryProfile& model, int n_ctx, KvCacheQuant qk, KvCacheQuant qv) {
    if (n_ctx <= 0) return 0;
    const uint64_t k_per_tok = model.kv_bytes_per_token_k_f16 > 0
        ? model.kv_bytes_per_token_k_f16
        : (model.kv_bytes_per_token_f16 / 2ULL);
    const uint64_t v_per_tok = model.kv_bytes_per_token_v_f16 > 0
        ? model.kv_bytes_per_token_v_f16
        : (model.kv_bytes_per_token_f16 / 2ULL);
    if (k_per_tok == 0 && v_per_tok == 0) return 0;
    const uint64_t k_f16 = k_per_tok * static_cast<uint64_t>(n_ctx);
    const uint64_t v_f16 = v_per_tok * static_cast<uint64_t>(n_ctx);
    const uint64_t k_bytes = (k_f16 * kv_ratio_num_per_128(qk)) / 128ULL;
    const uint64_t v_bytes = (v_f16 * kv_ratio_num_per_128(qv)) / 128ULL;
    return k_bytes + v_bytes;
}

} // namespace

const char* kv_cache_type_name(KvCacheQuant q) noexcept {
    switch (q) {
        case KvCacheQuant::Auto:    return "auto";
        case KvCacheQuant::F32:     return "f32";
        case KvCacheQuant::F16:     return "f16";
        case KvCacheQuant::BF16:    return "bf16";
        case KvCacheQuant::F8_E4M3: return "f8_e4m3";
        case KvCacheQuant::Q8_0:    return "q8_0";
        case KvCacheQuant::Q4_0:    return "q4_0";
        case KvCacheQuant::Q4_1:    return "q4_1";
        case KvCacheQuant::IQ4_NL:  return "iq4_nl";
        case KvCacheQuant::Q5_0:    return "q5_0";
        case KvCacheQuant::Q5_1:    return "q5_1";
    }
    return "f16";
}

std::optional<KvCacheQuant> parse_kv_cache_type(std::string_view s) noexcept {
    std::string low;
    low.reserve(s.size());
    for (unsigned char ch : s) {
        low.push_back(static_cast<char>(std::tolower(ch)));
    }
    if (low == "auto" || low.empty()) return KvCacheQuant::Auto;
    if (low == "f32")     return KvCacheQuant::F32;
    if (low == "f16")     return KvCacheQuant::F16;
    if (low == "bf16")    return KvCacheQuant::BF16;
    if (low == "f8_e4m3") return KvCacheQuant::F8_E4M3;
    if (low == "q8_0")    return KvCacheQuant::Q8_0;
    if (low == "q4_0")    return KvCacheQuant::Q4_0;
    if (low == "q4_1")    return KvCacheQuant::Q4_1;
    if (low == "iq4_nl")  return KvCacheQuant::IQ4_NL;
    if (low == "q5_0")    return KvCacheQuant::Q5_0;
    if (low == "q5_1")    return KvCacheQuant::Q5_1;
    return std::nullopt;
}

const std::vector<KvCacheQuant>& supported_kv_cache_types() noexcept {
    static const std::vector<KvCacheQuant> kTypes = {
        KvCacheQuant::F32,
        KvCacheQuant::F16,
        KvCacheQuant::BF16,
        KvCacheQuant::F8_E4M3,
        KvCacheQuant::Q8_0,
        KvCacheQuant::Q4_0,
        KvCacheQuant::Q4_1,
        KvCacheQuant::IQ4_NL,
        KvCacheQuant::Q5_0,
        KvCacheQuant::Q5_1,
    };
    return kTypes;
}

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
    plan.load_mode = prefs.load_mode.empty() ? std::string("none") : prefs.load_mode;
    plan.use_mmap = (plan.load_mode == "mmap" || plan.load_mode == "mmap+mlock" || plan.load_mode == "auto");
    plan.use_mlock = (plan.load_mode == "mlock" || plan.load_mode == "mmap+mlock");

    const int train_ctx = model.n_ctx_train > 0 ? static_cast<int>(model.n_ctx_train) : 8192;
    const int min_ctx = std::max(512, prefs.min_n_ctx);
    int target_ctx = prefs.requested_n_ctx > 0
        ? std::max(min_ctx, std::min(prefs.requested_n_ctx, std::max(train_ctx, min_ctx)))
        : std::max(min_ctx, std::min(train_ctx, 32768));

    // Compute usable VRAM after safety headroom (compositor + compute graph scratch).
    uint64_t vram_budget = 0;
    if (hw.has_gpu && hw.vram_free_bytes > 0) {
        const uint64_t target_reserve = prefs.fit_target_mib > 0
            ? static_cast<uint64_t>(prefs.fit_target_mib) * kMiB
            : std::max<uint64_t>(512ULL * kMiB, hw.vram_total_bytes / 12ULL);
        const uint64_t reserve = prefs.vram_reserve_bytes > 0 ? prefs.vram_reserve_bytes : target_reserve;
        const uint64_t scratch = std::max<uint64_t>(512ULL * kMiB, model.per_layer_dense_bytes * 2ULL);
        const uint64_t overhead = reserve + scratch;
        if (hw.vram_free_bytes > overhead) {
            vram_budget = hw.vram_free_bytes - overhead;
        }
    }

    const uint64_t all_dense_layers = static_cast<uint64_t>(n_layers) * model.per_layer_dense_bytes;
    const uint64_t all_moe_layers = static_cast<uint64_t>(n_layers) * model.per_layer_moe_exps_bytes;

    // PLE always uses lazy mode (mmap) and resides in RAM; token_embd also resides in RAM.
    if (has_ple) {
        plan.ple_on_cpu_mmap = true;
    }
    const uint64_t cpu_resident_base = model.token_embd_bytes + (plan.ple_on_cpu_mmap ? model.ple_bytes : 0);
    const uint64_t vram_base_shared = model.shared_non_layer_bytes + model.extra_vram_bytes;

    // Resolve K and V types: honor explicit selections; auto-select only for Auto slots.
    const bool auto_k = (prefs.kv_type_k == KvCacheQuant::Auto);
    const bool auto_v = (prefs.kv_type_v == KvCacheQuant::Auto);
    KvCacheQuant qk = auto_k ? KvCacheQuant::F16 : prefs.kv_type_k;
    KvCacheQuant qv = auto_v ? KvCacheQuant::F16 : prefs.kv_type_v;

    plan.n_ctx = target_ctx;
    if (vram_budget > 0) {
        const uint64_t dense_plus_shared = vram_base_shared + all_dense_layers;
        if (dense_plus_shared + kv_bytes_for_ctx(model, plan.n_ctx, qk, qv) > vram_budget) {
            if (prefs.allow_kv_quant && (auto_k || auto_v)) {
                const KvCacheQuant cand_k = auto_k ? KvCacheQuant::Q8_0 : qk;
                const KvCacheQuant cand_v = auto_v ? KvCacheQuant::Q8_0 : qv;
                qk = cand_k;
                qv = cand_v;
                if (dense_plus_shared + kv_bytes_for_ctx(model, plan.n_ctx, qk, qv) > vram_budget) {
                    const KvCacheQuant q4_k = auto_k ? KvCacheQuant::Q4_0 : qk;
                    const KvCacheQuant q4_v = auto_v ? KvCacheQuant::Q4_0 : qv;
                    if (dense_plus_shared + kv_bytes_for_ctx(model, plan.n_ctx, q4_k, q4_v) <= vram_budget) {
                        qk = q4_k;
                        qv = q4_v;
                    }
                }
            }
            while (plan.n_ctx > min_ctx &&
                   dense_plus_shared + kv_bytes_for_ctx(model, plan.n_ctx, qk, qv) > vram_budget) {
                plan.n_ctx = std::max(min_ctx, plan.n_ctx / 2);
            }
        }
    }
    plan.kv_type_k = qk;
    plan.kv_type_v = qv;
    plan.kv_quant = qk;

    const uint64_t kv_bytes = kv_bytes_for_ctx(model, plan.n_ctx, qk, qv);

    // Extreme fallback: no GPU or VRAM too small for even shared + 1 layer + KV.
    if (vram_budget == 0 || vram_base_shared + kv_bytes + model.per_layer_dense_bytes > vram_budget) {
        plan.n_gpu_layers = 0;
        plan.cpu_moe_all = is_moe;
        plan.n_cpu_moe_layers = is_moe ? static_cast<int>(n_layers) : 0;
        plan.moe_cache_mib = 0;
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
        plan.moe_cache_mib = 0;
        plan.estimated_vram_bytes = full_vram_need;
        plan.estimated_mmap_bytes = cpu_resident_base;
        plan.estimated_ram_bytes = cpu_resident_base;
        plan.mode_label = plan.ple_on_cpu_mmap ? "Full GPU (PLE mmap)" : "Full GPU";
        return plan;
    }

    // Case 2 (MoE): All dense attention/KV layers fit in VRAM.
    if (is_moe && (vram_base_shared + all_dense_layers + kv_bytes) <= vram_budget) {
        plan.n_gpu_layers = static_cast<int>(n_layers);
        const uint64_t rem_for_moe = vram_budget - (vram_base_shared + all_dense_layers + kv_bytes);
        if (prefs.prefer_cmoe_cache) {
            plan.cpu_moe_all = true;
            plan.n_cpu_moe_layers = static_cast<int>(n_layers);
            const uint64_t raw_mib = std::min(rem_for_moe, all_moe_layers) / kMiB;
            plan.moe_cache_mib = (raw_mib / 64ULL) * 64ULL;
            plan.estimated_vram_bytes = vram_base_shared + all_dense_layers + kv_bytes + (plan.moe_cache_mib * kMiB);
            plan.estimated_mmap_bytes = all_moe_layers + cpu_resident_base;
            plan.estimated_ram_bytes = plan.estimated_mmap_bytes;
            plan.mode_label = plan.moe_cache_mib > 0 ? "GPU Attention + CPU MoE Cache" : "GPU Attention + CPU MoE";
            return plan;
        }
        const uint32_t gpu_moe_layers = static_cast<uint32_t>(
            std::min<uint64_t>(n_layers, rem_for_moe / model.per_layer_moe_exps_bytes));
        plan.n_cpu_moe_layers = static_cast<int>(n_layers - gpu_moe_layers);
        plan.cpu_moe_all = (gpu_moe_layers == 0);
        plan.moe_cache_mib = 0;
        plan.estimated_vram_bytes = vram_base_shared + all_dense_layers + kv_bytes +
                                    static_cast<uint64_t>(gpu_moe_layers) * model.per_layer_moe_exps_bytes;
        const uint64_t cpu_moe_bytes = static_cast<uint64_t>(plan.n_cpu_moe_layers) * model.per_layer_moe_exps_bytes;
        plan.estimated_mmap_bytes = cpu_moe_bytes + cpu_resident_base;
        plan.estimated_ram_bytes = plan.estimated_mmap_bytes;
        plan.mode_label = (gpu_moe_layers == 0) ? "GPU Attention + CPU MoE" : "Hybrid GPU + CPU MoE";
        return plan;
    }

    // Case 3: Partial GPU layer offload (all MoE on CPU if MoE, pack dense layers into VRAM).
    plan.cpu_moe_all = is_moe;
    plan.n_cpu_moe_layers = is_moe ? static_cast<int>(n_layers) : 0;
    plan.moe_cache_mib = 0;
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
