#pragma once

#include "provider.hpp"

#include <unordered_map>

namespace ciel {

class AnthropicProvider final : public Provider {
public:
    explicit AnthropicProvider(std::string base_url);

    std::string name() const override { return "anthropic"; }
    ProviderCapabilities capabilities() const override;
    void configure_auth(HttpClient& http, const std::string& api_key) const override;

    std::vector<ProviderModelInfo> list_models(
        HttpClient& http,
        int timeout_ms = 3000,
        std::string* out_error = nullptr
    ) const override;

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

    ChatStreamResult stream_chat_completion(
        HttpClient& http,
        const nlohmann::json& request,
        const ProviderStreamCallbacks& callbacks,
        const std::function<bool()>& should_cancel
    ) const override;

    bool is_context_exceeded_error(const HttpResponse& resp, int* out_server_ctx = nullptr) const override;

    struct StreamState {
        std::unordered_map<int, size_t> block_to_tool_idx;
        size_t next_tool_idx = 0;
    };

    // Public for focused unit testing of Anthropic SSE event parsing.
    static void parse_anthropic_event(
        const nlohmann::json& event,
        const ProviderStreamCallbacks& callbacks,
        ChatStreamResult& result,
        StreamState& state
    );

private:
    std::string build_endpoint_url(std::string_view suffix) const;
};

} // namespace ciel
