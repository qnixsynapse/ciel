#pragma once

#include "http_client.hpp"

#include <functional>
#include <memory>
#include <nlohmann/json.hpp>
#include <optional>
#include <string>
#include <vector>

namespace ciel {

struct ProviderCapabilities {
    bool supports_prefill_progress = false;
    bool supports_timings = false;
    bool supports_slots = false;
    bool supports_model_management = false;
    bool supports_reasoning_effort = true;
    bool supports_mid_system_role = true;
};

enum class AttachmentModality {
    Image,
    Audio,
    Video,
};

struct ModelInputModalities {
    bool known = false;
    bool text = false;
    bool image = false;
    bool audio = false;
    bool video = false;
    std::string unavailable_reason;

    [[nodiscard]] bool supports(AttachmentModality modality) const {
        if (!known) return false;
        switch (modality) {
            case AttachmentModality::Image: return image;
            case AttachmentModality::Audio: return audio;
            case AttachmentModality::Video: return video;
        }
        return false;
    }

    [[nodiscard]] std::string rejection_reason(AttachmentModality modality, const std::string& model_name = "") const;

    bool operator==(const ModelInputModalities& other) const = default;
};

struct ProviderModelInfo {
    std::string id;
    std::string alias;
    int context_length = 0;
    bool is_loaded = false;
    bool has_status = false;
    std::string status;
    double load_progress = -1.0; // 0.0..1.0 while loading, -1 if unavailable
    bool is_embedding = false;
    bool supports_tts = false;
    bool supports_stt = false;
    ModelInputModalities input_modalities;
};

struct TtsRequest {
    std::string model;
    std::string input;
    std::string voice;
    std::string lang;
    std::string response_format = "wav";
};

struct TtsResult {
    bool ok = false;
    std::string audio_bytes;
    std::string error;
};

struct SttRequest {
    std::string model;
    std::string audio_bytes;
    std::string filename = "audio.wav";
    std::string mime_type = "audio/wav";
    std::string language;
};

struct SttResult {
    bool ok = false;
    std::string text;
    std::string error;
};

struct TokenCandidateProb {
    std::string token;
    double prob = 0.0;
    double logprob = 0.0;
};

struct TokenSampleEvent {
    std::string chosen_token;
    double chosen_prob = 0.0;
    double chosen_logprob = 0.0;
    std::vector<TokenCandidateProb> top_candidates;
};

struct InferenceTimingsSnapshot {
    int cache_tokens = 0;
    int prompt_tokens = 0;
    double prompt_tps = 0.0;
    int predicted_tokens = 0;
    double predicted_tps = 0.0;
};

struct ProviderStreamCallbacks {
    std::function<void(const std::string& delta)> on_content_delta;
    std::function<void(const std::string& key, const std::string& delta)> on_reasoning_delta;
    std::function<void(size_t index, const std::string& id, const std::string& name, const std::string& args_delta)> on_tool_call_delta;
    std::function<void(int processed, int total, int cache)> on_prefill_progress;
    std::function<void(int cache_tokens, double predicted_tps, int predicted_n)> on_timings;
    std::function<void(const InferenceTimingsSnapshot& timings)> on_timings_ex;
    std::function<void(const TokenSampleEvent& sample)> on_token_sample;
};

struct ChatStreamResult {
    HttpResponse response;
    int prompt_tokens = 0;
    int completion_tokens = 0;
    int cache_tokens = 0;
    double prompt_tps = 0.0;
    double predicted_tps = 0.0;
    int predicted_n = 0;
    std::string finish_reason;
    std::string sse_error_body;
    std::string sse_error_message;
    long sse_error_status = 0;
    bool received_done = false;
    bool received_any_chunk = false;
    size_t malformed_chunks = 0;
};

struct ServerSlotDetail {
    int id = -1;
    bool is_processing = false;
    bool has_prompt_tokens = false;
    int n_prompt_tokens = 0;
    int n_prompt_tokens_cache = 0;
    long long id_task = -1;
};

struct SlotActionResult {
    bool ok = false;
    bool not_supported = false;
    long http_status = 0;
    int id_slot = -1;
    int n_tokens = 0;
    size_t n_bytes = 0;
    std::string error;
};

struct ServerSlotProbe {
    bool reachable = false;
    bool healthy = false;
    bool any_busy = false;
    bool slots_endpoint_supported = true;
    std::optional<int> idle_slot_id;
    int total_slots = 0;
    std::string model_id;
    std::vector<ServerSlotDetail> slot_details;
};

class Provider {
public:
    explicit Provider(std::string base_url);
    virtual ~Provider() = default;

    const std::string& base_url() const { return base_url_; }
    void set_base_url(std::string url);
    virtual void configure_auth(HttpClient& http, const std::string& api_key) const;

    virtual std::string name() const { return "openai"; }
    virtual ProviderCapabilities capabilities() const;

    // Formats provider-specific prefill progress text (empty if unsupported or total <= 0).
    virtual std::string format_prefill_status(int processed, int total, int cache) const;

    virtual std::vector<ProviderModelInfo> list_models(
        HttpClient& http,
        int timeout_ms = 3000,
        std::string* out_error = nullptr
    ) const;

    virtual ModelInputModalities query_model_input_modalities(
        HttpClient& http,
        const ProviderModelInfo& model,
        int timeout_ms = 3000,
        int* out_n_ctx = nullptr
    ) const;

    virtual ServerSlotProbe probe_server_slots(
        HttpClient& http,
        const std::string& model_name = "",
        int timeout_ms = 1500
    ) const;
    virtual bool is_model_busy(HttpClient& http, const std::string& model_name) const;
    virtual std::optional<int> find_idle_slot(HttpClient& http, const std::string& model_name) const;
    virtual bool save_slot(HttpClient& http, const std::string& model_name, int slot_id, const std::string& filename) const;
    virtual bool restore_slot(HttpClient& http, const std::string& model_name, int slot_id, const std::string& filename) const;
    virtual SlotActionResult save_slot_ex(
        HttpClient& http,
        const std::string& model_name,
        int slot_id,
        const std::string& filename,
        int timeout_ms = 15000,
        const std::function<bool()>& should_cancel = nullptr
    ) const;
    virtual SlotActionResult restore_slot_ex(
        HttpClient& http,
        const std::string& model_name,
        int slot_id,
        const std::string& filename,
        int timeout_ms = 15000,
        const std::function<bool()>& should_cancel = nullptr
    ) const;
    virtual bool load_model(HttpClient& http, const std::string& model_name, std::string* out_error = nullptr) const;
    virtual bool unload_model(HttpClient& http, const std::string& model_name, std::string* out_error = nullptr) const;

    virtual TtsResult synthesize_speech(
        HttpClient& http,
        const TtsRequest& req,
        long timeout_ms = 120000,
        const std::function<bool()>& should_cancel = nullptr
    ) const;

    virtual SttResult transcribe_audio(
        HttpClient& http,
        const SttRequest& req,
        long timeout_ms = 120000,
        const std::function<bool()>& should_cancel = nullptr
    ) const;

    virtual nlohmann::json build_chat_request(
        const std::vector<nlohmann::json>& messages,
        const nlohmann::json& tools,
        const std::string& model,
        const std::string& reasoning_effort
    ) const;

    virtual nlohmann::json build_compaction_request(
        const std::vector<nlohmann::json>& summarize_messages,
        const nlohmann::json& tools,
        const std::string& model,
        const std::string& reasoning_effort = ""
    ) const;

    virtual ChatStreamResult stream_chat_completion(
        HttpClient& http,
        const nlohmann::json& request,
        const ProviderStreamCallbacks& callbacks,
        const std::function<bool()>& should_cancel
    ) const;

    virtual bool is_context_exceeded_error(const HttpResponse& resp, int* out_server_ctx = nullptr) const;
    virtual bool is_vision_unsupported_error(const HttpResponse& resp) const;
    virtual bool is_media_unsupported_error(const HttpResponse& resp) const;
    virtual bool is_invalid_tool_json_error(const HttpResponse& resp) const;
    virtual bool is_mid_system_role_error(const HttpResponse& resp) const;

    static bool extract_sse_chunk_error(const nlohmann::json& chunk, long& out_status, std::string* out_message = nullptr);
    static std::string format_server_error(
        long status,
        const std::string& transport_error,
        const std::string& body
    );
    static bool is_embedding_model_json(const nlohmann::json& model_obj);
    // Extracts the runtime context size from a llama-server status.args array (0 if absent).
    static int parse_ctx_from_args(const nlohmann::json& args);
    static bool parse_input_modalities_array(const nlohmann::json& arr, ModelInputModalities& out);
    static bool parse_output_modalities_tts(const nlohmann::json& arr);
    static const char* modality_label(AttachmentModality modality);

    static std::unique_ptr<Provider> create(
        const std::string& base_url,
        const std::string& provider_name = "llama"
    );

protected:
    virtual void parse_provider_chunk(
        const nlohmann::json& chunk,
        const ProviderStreamCallbacks& callbacks,
        ChatStreamResult& result
    ) const;

    std::string base_url_;
};

} // namespace ciel
