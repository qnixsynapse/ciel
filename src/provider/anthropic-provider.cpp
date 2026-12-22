#include "provider/anthropic-provider.hpp"

#include <algorithm>
#include <string_view>

namespace ciel {

namespace {

constexpr const char* kAnthropicVersion = "2023-06-01";
constexpr int kDefaultMaxTokens = 8192;

bool ends_with(std::string_view s, std::string_view suffix) {
    return s.size() >= suffix.size() &&
           s.compare(s.size() - suffix.size(), suffix.size(), suffix) == 0;
}

std::string extract_text_from_content(const nlohmann::json& content) {
    if (content.is_string()) {
        return content.get<std::string>();
    }
    if (!content.is_array()) {
        return "";
    }
    std::string out;
    for (const auto& part : content) {
        if (!part.is_object()) continue;
        if (part.value("type", "") == "text" &&
            part.contains("text") && part["text"].is_string()) {
            out += part["text"].get<std::string>();
        }
    }
    return out;
}

nlohmann::json convert_image_url_block(const std::string& url) {
    if (url.rfind("data:", 0) == 0) {
        const size_t semi = url.find(";base64,");
        if (semi != std::string::npos) {
            const std::string media_type = url.substr(5, semi - 5);
            const std::string data = url.substr(semi + 8);
            return {
                {"type", "image"},
                {"source", {
                    {"type", "base64"},
                    {"media_type", media_type},
                    {"data", data}
                }}
            };
        }
    }
    return {
        {"type", "image"},
        {"source", {
            {"type", "url"},
            {"url", url}
        }}
    };
}

nlohmann::json convert_content_to_blocks(const nlohmann::json& content) {
    nlohmann::json blocks = nlohmann::json::array();
    if (content.is_string()) {
        const std::string s = content.get<std::string>();
        if (!s.empty()) {
            blocks.push_back({{"type", "text"}, {"text", s}});
        }
        return blocks;
    }
    if (!content.is_array()) {
        return blocks;
    }
    for (const auto& part : content) {
        if (!part.is_object()) continue;
        const std::string type = part.value("type", "");
        if (type == "text" && part.contains("text") && part["text"].is_string()) {
            blocks.push_back({{"type", "text"}, {"text", part["text"].get<std::string>()}});
        } else if (type == "image_url" && part.contains("image_url")) {
            std::string url;
            if (part["image_url"].is_object()) {
                url = part["image_url"].value("url", "");
            } else if (part["image_url"].is_string()) {
                url = part["image_url"].get<std::string>();
            }
            if (!url.empty()) {
                blocks.push_back(convert_image_url_block(url));
            }
        }
    }
    return blocks;
}

void append_to_role_message(nlohmann::json& out_messages, const std::string& role, nlohmann::json blocks) {
    if (blocks.empty()) return;
    if (!out_messages.empty() && out_messages.back().is_object() &&
        out_messages.back().value("role", "") == role &&
        out_messages.back().contains("content") &&
        out_messages.back()["content"].is_array()) {
        for (auto& b : blocks) {
            out_messages.back()["content"].push_back(std::move(b));
        }
        return;
    }
    out_messages.push_back({
        {"role", role},
        {"content", std::move(blocks)}
    });
}

nlohmann::json convert_tools_to_anthropic(const nlohmann::json& tools) {
    if (!tools.is_array()) {
        return nlohmann::json::array();
    }
    nlohmann::json out = nlohmann::json::array();
    for (const auto& t : tools) {
        if (!t.is_object()) continue;
        if (t.value("type", "") == "function" && t.contains("function") && t["function"].is_object()) {
            const auto& fn = t["function"];
            nlohmann::json item = {
                {"name", fn.value("name", "")},
                {"input_schema", fn.contains("parameters") && fn["parameters"].is_object()
                    ? fn["parameters"]
                    : nlohmann::json{{"type", "object"}, {"properties", nlohmann::json::object()}}}
            };
            if (fn.contains("description") && fn["description"].is_string()) {
                item["description"] = fn["description"];
            }
            out.push_back(std::move(item));
        } else {
            out.push_back(t);
        }
    }
    return out;
}

int thinking_budget_for_effort(const std::string& effort) {
    if (effort == "minimal") return 1024;
    if (effort == "low") return 2048;
    if (effort == "medium") return 8192;
    if (effort == "high") return 16384;
    if (effort == "xhigh" || effort == "max") return 32768;
    return 0;
}

} // namespace

AnthropicProvider::AnthropicProvider(std::string base_url)
    : Provider(std::move(base_url)) {}

ProviderCapabilities AnthropicProvider::capabilities() const {
    ProviderCapabilities caps;
    caps.supports_reasoning_effort = true;
    caps.supports_mid_system_role = false;
    return caps;
}

void AnthropicProvider::configure_auth(HttpClient& http, const std::string& api_key) const {
    http.set_bearer_token("");
    std::vector<std::string> headers;
    headers.emplace_back(std::string("anthropic-version: ") + kAnthropicVersion);
    if (!api_key.empty()) {
        headers.emplace_back("x-api-key: " + api_key);
    }
    http.set_extra_headers(std::move(headers));
}

std::string AnthropicProvider::build_endpoint_url(std::string_view suffix) const {
    if (base_url_.empty()) return "";
    if (ends_with(base_url_, "/v1")) {
        return base_url_ + std::string(suffix);
    }
    return base_url_ + "/v1" + std::string(suffix);
}

std::vector<ProviderModelInfo> AnthropicProvider::list_models(
    HttpClient& http,
    int timeout_ms,
    std::string* out_error
) const {
    std::vector<ProviderModelInfo> out;
    if (base_url_.empty()) return out;

    auto resp = http.get(build_endpoint_url("/models"), timeout_ms);
    if (!resp.ok()) {
        if (out_error) {
            *out_error = format_server_error(resp.status, resp.error, resp.body);
        }
        return out;
    }
    try {
        auto j = nlohmann::json::parse(resp.body);
        if (!j.contains("data") || !j["data"].is_array()) return out;
        for (const auto& m : j["data"]) {
            if (!m.is_object()) continue;
            std::string id = m.value("id", "");
            if (id.empty()) continue;
            ProviderModelInfo info;
            info.id = std::move(id);
            info.alias = m.value("display_name", "");
            info.is_loaded = true;
            info.status = "loaded";
            out.push_back(std::move(info));
        }
    } catch (...) {}
    return out;
}

nlohmann::json AnthropicProvider::build_chat_request(
    const std::vector<nlohmann::json>& messages,
    const nlohmann::json& tools,
    const std::string& model,
    const std::string& reasoning_effort
) const {
    std::string system_prompt;
    nlohmann::json out_messages = nlohmann::json::array();
    bool past_leading_system = false;

    for (const auto& msg : messages) {
        if (!msg.is_object()) continue;
        const std::string role = msg.value("role", "");
        const bool has_content = msg.contains("content") && !msg["content"].is_null();

        if (role == "system" || role == "developer") {
            const std::string txt = has_content ? extract_text_from_content(msg["content"]) : "";
            if (!past_leading_system) {
                if (!txt.empty()) {
                    if (!system_prompt.empty()) system_prompt += "\n\n";
                    system_prompt += txt;
                }
            } else if (!txt.empty()) {
                append_to_role_message(
                    out_messages,
                    "user",
                    nlohmann::json::array({{{"type", "text"}, {"text", "[System event]: " + txt}}}));
            }
            continue;
        }

        past_leading_system = true;

        if (role == "user") {
            nlohmann::json blocks = has_content ? convert_content_to_blocks(msg["content"]) : nlohmann::json::array();
            if (blocks.empty()) {
                blocks.push_back({{"type", "text"}, {"text", ""}});
            }
            append_to_role_message(out_messages, "user", std::move(blocks));
        } else if (role == "assistant") {
            nlohmann::json blocks = has_content ? convert_content_to_blocks(msg["content"]) : nlohmann::json::array();
            if (msg.contains("tool_calls") && msg["tool_calls"].is_array()) {
                for (const auto& tc : msg["tool_calls"]) {
                    if (!tc.is_object()) continue;
                    std::string id = tc.value("id", "");
                    std::string fn_name;
                    nlohmann::json input_obj = nlohmann::json::object();
                    if (tc.contains("function") && tc["function"].is_object()) {
                        fn_name = tc["function"].value("name", "");
                        if (tc["function"].contains("arguments")) {
                            const auto& raw_args = tc["function"]["arguments"];
                            if (raw_args.is_object()) {
                                input_obj = raw_args;
                            } else if (raw_args.is_string()) {
                                try {
                                    auto parsed = nlohmann::json::parse(raw_args.get<std::string>());
                                    if (parsed.is_object()) {
                                        input_obj = std::move(parsed);
                                    }
                                } catch (...) {}
                            }
                        }
                    }
                    blocks.push_back({
                        {"type", "tool_use"},
                        {"id", std::move(id)},
                        {"name", std::move(fn_name)},
                        {"input", std::move(input_obj)}
                    });
                }
            }
            append_to_role_message(out_messages, "assistant", std::move(blocks));
        } else if (role == "tool") {
            std::string tool_use_id = msg.value("tool_call_id", "");
            std::string content_str = has_content ? extract_text_from_content(msg["content"]) : "";
            append_to_role_message(
                out_messages,
                "user",
                nlohmann::json::array({{
                    {"type", "tool_result"},
                    {"tool_use_id", std::move(tool_use_id)},
                    {"content", std::move(content_str)}
                }}));
        }
    }

    int max_tokens = kDefaultMaxTokens;
    const int budget = thinking_budget_for_effort(reasoning_effort);
    if (budget > 0 && max_tokens <= budget) {
        max_tokens = budget + 4096;
    }

    nlohmann::json req = {
        {"max_tokens", max_tokens},
        {"messages", std::move(out_messages)},
        {"stream", true}
    };
    if (!system_prompt.empty()) {
        req["system"] = std::move(system_prompt);
    }
    if (!model.empty()) {
        req["model"] = model;
    }
    nlohmann::json a_tools = convert_tools_to_anthropic(tools);
    if (!a_tools.empty()) {
        req["tools"] = std::move(a_tools);
    }
    if (budget > 0) {
        req["thinking"] = {
            {"type", "enabled"},
            {"budget_tokens", budget}
        };
    }
    return req;
}

nlohmann::json AnthropicProvider::build_compaction_request(
    const std::vector<nlohmann::json>& summarize_messages,
    const nlohmann::json& tools,
    const std::string& model,
    const std::string& reasoning_effort
) const {
    nlohmann::json req = build_chat_request(summarize_messages, tools, model, reasoning_effort);
    req["tool_choice"] = {{"type", "none"}};
    return req;
}

void AnthropicProvider::parse_anthropic_event(
    const nlohmann::json& event,
    const ProviderStreamCallbacks& callbacks,
    ChatStreamResult& result,
    StreamState& state
) {
    if (!event.is_object()) return;
    const std::string type = event.value("type", "");

    if (type == "message_start") {
        if (event.contains("message") && event["message"].is_object()) {
            const auto& msg = event["message"];
            if (msg.contains("usage") && msg["usage"].is_object()) {
                const auto& u = msg["usage"];
                if (u.contains("input_tokens") && u["input_tokens"].is_number_integer()) {
                    result.prompt_tokens = std::max(0, u["input_tokens"].get<int>());
                }
                if (u.contains("cache_read_input_tokens") && u["cache_read_input_tokens"].is_number_integer()) {
                    result.cache_tokens = std::max(0, u["cache_read_input_tokens"].get<int>());
                }
            }
        }
        return;
    }

    if (type == "content_block_start") {
        const int block_idx = event.value("index", 0);
        if (event.contains("content_block") && event["content_block"].is_object()) {
            const auto& block = event["content_block"];
            if (block.value("type", "") == "tool_use") {
                const size_t tool_idx = state.next_tool_idx++;
                state.block_to_tool_idx[block_idx] = tool_idx;
                const std::string id = block.value("id", "");
                const std::string name = block.value("name", "");
                if (callbacks.on_tool_call_delta) {
                    callbacks.on_tool_call_delta(tool_idx, id, name, "");
                }
            }
        }
        return;
    }

    if (type == "content_block_delta") {
        const int block_idx = event.value("index", 0);
        if (!event.contains("delta") || !event["delta"].is_object()) return;
        const auto& delta = event["delta"];
        const std::string dtype = delta.value("type", "");

        if (dtype == "text_delta") {
            const std::string text = delta.value("text", "");
            if (!text.empty() && callbacks.on_content_delta) {
                callbacks.on_content_delta(text);
            }
        } else if (dtype == "thinking_delta") {
            const std::string thinking = delta.value("thinking", "");
            if (!thinking.empty() && callbacks.on_reasoning_delta) {
                callbacks.on_reasoning_delta("thinking", thinking);
            }
        } else if (dtype == "input_json_delta") {
            const std::string partial = delta.value("partial_json", "");
            auto it = state.block_to_tool_idx.find(block_idx);
            if (it != state.block_to_tool_idx.end() && !partial.empty() && callbacks.on_tool_call_delta) {
                callbacks.on_tool_call_delta(it->second, "", "", partial);
            }
        }
        return;
    }

    if (type == "message_delta") {
        if (event.contains("usage") && event["usage"].is_object()) {
            const auto& u = event["usage"];
            if (u.contains("output_tokens") && u["output_tokens"].is_number_integer()) {
                result.completion_tokens = std::max(0, u["output_tokens"].get<int>());
            }
        }
        if (event.contains("delta") && event["delta"].is_object()) {
            const auto& d = event["delta"];
            if (d.contains("stop_reason") && d["stop_reason"].is_string()) {
                const std::string sr = d["stop_reason"].get<std::string>();
                if (sr == "tool_use") {
                    result.finish_reason = "tool_calls";
                } else if (sr == "max_tokens") {
                    result.finish_reason = "length";
                } else {
                    result.finish_reason = "stop";
                }
            }
        }
        return;
    }

    if (type == "message_stop") {
        result.received_done = true;
        if (result.finish_reason.empty()) {
            result.finish_reason = state.next_tool_idx > 0 ? "tool_calls" : "stop";
        }
        return;
    }

    if (type == "error") {
        long err_status = 0;
        std::string err_msg;
        if (extract_sse_chunk_error(event, err_status, &err_msg)) {
            result.sse_error_status = err_status;
            result.sse_error_message = std::move(err_msg);
        } else {
            result.sse_error_status = 500;
            result.sse_error_message = event.dump();
        }
        result.sse_error_body = event.dump();
    }
}

ChatStreamResult AnthropicProvider::stream_chat_completion(
    HttpClient& http,
    const nlohmann::json& request,
    const ProviderStreamCallbacks& callbacks,
    const std::function<bool()>& should_cancel
) const {
    ChatStreamResult result;
    StreamState state;

    result.response = http.post_sse(
        build_endpoint_url("/messages"),
        request.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace),
        [&](const std::string& data) {
            if (data == "[DONE]") {
                result.received_done = true;
                return;
            }
            try {
                auto event = nlohmann::json::parse(data);
                result.received_any_chunk = true;
                long err_status = 0;
                std::string err_msg;
                if (extract_sse_chunk_error(event, err_status, &err_msg)) {
                    result.sse_error_body = data;
                    result.sse_error_status = err_status;
                    result.sse_error_message = std::move(err_msg);
                    return;
                }
                parse_anthropic_event(event, callbacks, result, state);
            } catch (...) {
                ++result.malformed_chunks;
            }
        },
        should_cancel
    );

    if (!result.sse_error_body.empty()) {
        result.response.body = result.sse_error_body;
        if (result.response.status >= 200 && result.response.status < 300) {
            result.response.status = (result.sse_error_status >= 400) ? result.sse_error_status : 500;
        }
    }

    const bool cancelled = (should_cancel && should_cancel());
    if (result.response.ok() && !cancelled && !result.received_done && result.finish_reason.empty()) {
        result.response.error = result.received_any_chunk
            ? "SSE stream closed prematurely before completion (message_stop missing)"
            : "Server returned empty SSE stream";
    }

    return result;
}

bool AnthropicProvider::is_context_exceeded_error(const HttpResponse& resp, int* out_server_ctx) const {
    if (Provider::is_context_exceeded_error(resp, out_server_ctx)) {
        return true;
    }
    return resp.status == 400 &&
           (resp.body.find("prompt is too long") != std::string::npos ||
            resp.body.find("maximum context length") != std::string::npos);
}

} // namespace ciel
