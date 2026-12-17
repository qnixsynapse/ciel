#include "gguf_profile.hpp"

#include "gguf.h"

#include <algorithm>
#include <cstring>
#include <string>
#include <string_view>

namespace ciel::llama_host {

namespace {

uint32_t get_u32_any(const gguf_context* ctx, const std::string& arch, const char* suffix, uint32_t fallback = 0) {
    const std::string key = arch + "." + suffix;
    const int64_t idx = gguf_find_key(ctx, key.c_str());
    if (idx < 0) return fallback;
    switch (gguf_get_kv_type(ctx, idx)) {
        case GGUF_TYPE_UINT32: return gguf_get_val_u32(ctx, idx);
        case GGUF_TYPE_INT32:  return static_cast<uint32_t>(std::max<int32_t>(0, gguf_get_val_i32(ctx, idx)));
        case GGUF_TYPE_UINT64: return static_cast<uint32_t>(gguf_get_val_u64(ctx, idx));
        default:               return fallback;
    }
}

uint32_t get_u32_kv_or_arr0(const gguf_context* ctx, const std::string& arch, const char* suffix, uint32_t fallback = 0) {
    const std::string key = arch + "." + suffix;
    const int64_t idx = gguf_find_key(ctx, key.c_str());
    if (idx < 0) return fallback;
    if (gguf_get_kv_type(ctx, idx) == GGUF_TYPE_ARRAY) {
        const size_t n = gguf_get_arr_n(ctx, idx);
        if (n == 0) return fallback;
        if (gguf_get_arr_type(ctx, idx) == GGUF_TYPE_UINT32) {
            const auto* arr = static_cast<const uint32_t*>(gguf_get_arr_data(ctx, idx));
            uint32_t mx = 0;
            for (size_t i = 0; i < n; ++i) mx = std::max(mx, arr[i]);
            return mx > 0 ? mx : fallback;
        }
        return fallback;
    }
    return get_u32_any(ctx, arch, suffix, fallback);
}

bool is_ple_tensor(std::string_view name) {
    return name.find("per_layer_") != std::string_view::npos;
}

bool is_token_embd_tensor(std::string_view name) {
    return name.rfind("token_embd", 0) == 0;
}

bool is_moe_exps_tensor(std::string_view name) {
    return name.find("_exps.") != std::string_view::npos ||
           name.find("_chexps.") != std::string_view::npos;
}

bool is_layer_tensor(std::string_view name) {
    return name.rfind("blk.", 0) == 0;
}

} // namespace

bool inspect_gguf_profile(
    const std::string& model_path,
    ciel::engine::ModelMemoryProfile& out,
    std::string* out_error
) {
    out = {};
    struct gguf_init_params gparams{
        /*.no_alloc =*/ true,
        /*.ctx      =*/ nullptr,
    };
    gguf_context* ctx = gguf_init_from_file(model_path.c_str(), gparams);
    if (!ctx) {
        if (out_error) {
            *out_error = "Failed to open GGUF header: " + model_path;
        }
        return false;
    }

    const int64_t arch_idx = gguf_find_key(ctx, "general.architecture");
    if (arch_idx >= 0 && gguf_get_kv_type(ctx, arch_idx) == GGUF_TYPE_STRING) {
        out.arch = gguf_get_val_str(ctx, arch_idx);
    }
    if (out.arch.empty()) {
        out.arch = "llama";
    }

    out.n_layers = get_u32_any(ctx, out.arch, "block_count", 0);
    out.n_expert = get_u32_any(ctx, out.arch, "expert_count", 0);
    out.n_expert_used = get_u32_any(ctx, out.arch, "expert_used_count", 0);
    out.n_ctx_train = get_u32_any(ctx, out.arch, "context_length", 8192);
    out.n_embd = get_u32_any(ctx, out.arch, "embedding_length", 0);
    out.n_embd_per_layer = get_u32_any(ctx, out.arch, "embedding_length_per_layer_input", 0);

    const uint32_t n_head = get_u32_kv_or_arr0(ctx, out.arch, "attention.head_count", 0);
    const uint32_t n_head_kv = get_u32_kv_or_arr0(ctx, out.arch, "attention.head_count_kv", n_head);
    const uint32_t key_len = get_u32_any(ctx, out.arch, "attention.key_length",
                                         n_head > 0 ? out.n_embd / n_head : 128);
    const uint32_t val_len = get_u32_any(ctx, out.arch, "attention.value_length", key_len);

    if (out.n_layers > 0 && n_head_kv > 0) {
        // F16 KV per token across all layers = n_layers * n_head_kv * (key_len + val_len) * 2 bytes
        out.kv_bytes_per_token_f16 = static_cast<uint64_t>(out.n_layers) *
                                     static_cast<uint64_t>(n_head_kv) *
                                     static_cast<uint64_t>(key_len + val_len) * 2ULL;
    }

    uint64_t total_layer_dense = 0;
    uint64_t total_layer_moe = 0;

    const int64_t n_tensors = gguf_get_n_tensors(ctx);
    for (int64_t i = 0; i < n_tensors; ++i) {
        const char* cname = gguf_get_tensor_name(ctx, i);
        const std::string_view name = cname ? std::string_view(cname) : std::string_view{};
        const uint64_t sz = static_cast<uint64_t>(gguf_get_tensor_size(ctx, i));
        out.total_model_bytes += sz;

        if (is_ple_tensor(name)) {
            out.ple_bytes += sz;
        } else if (is_token_embd_tensor(name)) {
            out.token_embd_bytes += sz;
        } else if (is_layer_tensor(name)) {
            if (is_moe_exps_tensor(name)) {
                total_layer_moe += sz;
            } else {
                total_layer_dense += sz;
            }
        } else {
            out.shared_non_layer_bytes += sz;
        }
    }

    if (out.n_layers > 0) {
        out.per_layer_dense_bytes = total_layer_dense / out.n_layers;
        out.per_layer_moe_exps_bytes = total_layer_moe / out.n_layers;
    }

    gguf_free(ctx);
    return true;
}

} // namespace ciel::llama_host
