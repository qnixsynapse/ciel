#pragma once

#include "provider.hpp"

namespace ciel {

class OpenAIResponsesProvider final : public Provider {
public:
    explicit OpenAIResponsesProvider(std::string base_url);

    std::string name() const override { return "openai-responses"; }
    ProviderCapabilities capabilities() const override;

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

    // Public for focused unit testing of SSE event parsing.
    static void parse_responses_event(
        const nlohmann::json& event,
        const ProviderStreamCallbacks& callbacks,
        ChatStreamResult& result,
        std::vector<std::string>& item_id_to_call_idx,
        bool& saw_function_call
    );

private:
    std::string build_endpoint_url(std::string_view suffix) const;
};

} // namespace ciel
