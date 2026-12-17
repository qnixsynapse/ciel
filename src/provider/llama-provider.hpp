#pragma once

#include "provider.hpp"

namespace ciel {

class LlamaProvider final : public Provider {
public:
    explicit LlamaProvider(std::string base_url);

    std::string name() const override { return "llama"; }
    ProviderCapabilities capabilities() const override;

    std::string format_prefill_status(int processed, int total, int cache) const override;

    std::vector<ProviderModelInfo> list_models(
        HttpClient& http,
        int timeout_ms = 3000,
        std::string* out_error = nullptr
    ) const override;

    ModelInputModalities query_model_input_modalities(
        HttpClient& http,
        const ProviderModelInfo& model,
        int timeout_ms = 3000,
        int* out_n_ctx = nullptr
    ) const override;

    ServerSlotProbe probe_server_slots(
        HttpClient& http,
        const std::string& model_name = "",
        int timeout_ms = 1500
    ) const override;
    bool is_model_busy(HttpClient& http, const std::string& model_name) const override;
    std::optional<int> find_idle_slot(HttpClient& http, const std::string& model_name) const override;
    bool save_slot(HttpClient& http, const std::string& model_name, int slot_id, const std::string& filename) const override;
    bool restore_slot(HttpClient& http, const std::string& model_name, int slot_id, const std::string& filename) const override;
    SlotActionResult save_slot_ex(
        HttpClient& http,
        const std::string& model_name,
        int slot_id,
        const std::string& filename,
        int timeout_ms = 15000,
        const std::function<bool()>& should_cancel = nullptr
    ) const override;
    SlotActionResult restore_slot_ex(
        HttpClient& http,
        const std::string& model_name,
        int slot_id,
        const std::string& filename,
        int timeout_ms = 15000,
        const std::function<bool()>& should_cancel = nullptr
    ) const override;
    bool load_model(HttpClient& http, const std::string& model_name, std::string* out_error = nullptr) const override;
    bool unload_model(HttpClient& http, const std::string& model_name, std::string* out_error = nullptr) const override;

    nlohmann::json build_chat_request(
        const std::vector<nlohmann::json>& messages,
        const nlohmann::json& tools,
        const std::string& model,
        const std::string& reasoning_effort
    ) const override;

    nlohmann::json build_compaction_request(
        const std::vector<nlohmann::json>& summarize_messages,
        const nlohmann::json& tools,
        const std::string& model,
        const std::string& reasoning_effort = ""
    ) const override;

    bool is_context_exceeded_error(const HttpResponse& resp, int* out_server_ctx = nullptr) const override;
    bool is_vision_unsupported_error(const HttpResponse& resp) const override;

    static int parse_ctx_from_args(const nlohmann::json& args);
    static bool parse_props_modalities(const nlohmann::json& props_json, ModelInputModalities& out);

    void parse_provider_chunk(
        const nlohmann::json& chunk,
        const ProviderStreamCallbacks& callbacks,
        ChatStreamResult& result
    ) const override;
};

} // namespace ciel
