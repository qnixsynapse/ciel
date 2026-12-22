#include "provider/openai-responses-provider.hpp"

#include <algorithm>
#include <string_view>

namespace ciel {

namespace {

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

nlohmann::json convert_user_content(const nlohmann::json& content) {
    if (content.is_string()) {
        return content;
    }
    if (!content.is_array()) {
        return "";
    }
    nlohmann::json out = nlohmann::json::array();
    for (const auto& part : content) {
        if (!part.is_object()) continue;
        const std::string type = part.value("type", "");
        if (type == "text" && part.contains("text") && part["text"].is_string()) {
            out.push_back({
                {"type", "input_text"},
                {"text", part["text"].get<std::string>()}
            });
        } else if (type == "image_url" && part.contains("image_url")) {
            std::string url;
            if (part["image_url"].is_object()) {
                url = part["image_url"].value("url", "");
            } else if (part["image_url"].is_string()) {
                url = part["image_url"].get<std::string>();
            }
            if (!url.empty()) {
                out.push_back({
                    {"type", "input_image"},
                    {"image_url", std::move(url)}
                });
            }
        }
    }
    return out.empty() ? nlohmann::json("") : out;
}

nlohmann::json convert_tools_to_responses(const nlohmann::json& tools) {
    if (!tools.is_array()) {
        return nlohmann::json::array();
    }
    nlohmann::json out = nlohmann::json::array();
    for (const auto& t : tools) {
        if (!t.is_object()) continue;
        if (t.value("type", "") == "function" && t.contains("function") && t["function"].is_object()) {
            const auto& fn = t["function"];
            nlohmann::json item = {
                {"type", "function"},
                {"name", fn.value("name", "")}
            };
            if (fn.contains("description") && fn["description"].is_string()) {
                item["description"] = fn["description"];
            }
            if (fn.contains("parameters") && fn["parameters"].is_object()) {
                item["parameters"] = fn["parameters"];
            }
            out.push_back(std::move(item));
        } else {
            out.push_back(t);
        }
    }
    return out;
}

void translate_messages_to_responses(
    const std::vector<nlohmann::json>& messages,
    std::string& out_instructions,
    nlohmann::json& out_input
) {
    out_instructions.clear();
    out_input = nlohmann::json::array();
    bool past_leading_system = false;

    for (const auto& msg : messages) {
        if (!msg.is_object()) continue;
        const std::string role = msg.value("role", "");
        const bool has_content = msg.contains("content") && !msg["content"].is_null();

        if (role == "system" || role == "developer") {
            const std::string txt = has_content ? extract_text_from_content(msg["content"]) : "";
            if (!past_leading_system) {
                if (!txt.empty()) {
                    if (!out_instructions.empty()) out_instructions += "\n\n";
                    out_instructions += txt;
                }
            } else if (!txt.empty()) {
                out_input.push_back({
                    {"role", "developer"},
                    {"content", txt}
                });
            }
            continue;
        }

        past_leading_system = true;

        if (role == "user") {
            out_input.push_back({
                {"role", "user"},
                {"content", has_content ? convert_user_content(msg["content"]) : nlohmann::json("")}
            });
        } else if (role == "assistant") {
            const std::string txt = has_content ? extract_text_from_content(msg["content"]) : "";
            if (!txt.empty()) {
                out_input.push_back({
                    {"role", "assistant"},
                    {"content", nlohmann::json::array({
                        {{"type", "output_text"}, {"text", txt}}
                    })}
                });
            }
            if (msg.contains("tool_calls") && msg["tool_calls"].is_array()) {
                for (const auto& tc : msg["tool_calls"]) {
                    if (!tc.is_object()) continue;
                    std::string call_id = tc.value("id", "");
                    std::string fn_name;
                    std::string fn_args = "{}";
                    if (tc.contains("function") && tc["function"].is_object()) {
                        fn_name = tc["function"].value("name", "");
                        if (tc["function"].contains("arguments")) {
                            if (tc["function"]["arguments"].is_string()) {
                                fn_args = tc["function"]["arguments"].get<std::string>();
                            } else {
                                fn_args = tc["function"]["arguments"].dump();
                            }
                        }
                    }
                    out_input.push_back({
                        {"type", "function_call"},
                        {"call_id", std::move(call_id)},
                        {"name", std::move(fn_name)},
                        {"arguments", std::move(fn_args)}
                    });
                }
            }
        } else if (role == "tool") {
            std::string call_id = msg.value("tool_call_id", "");
            std::string output = has_content ? extract_text_from_content(msg["content"]) : "";
            out_input.push_back({
                {"type", "function_call_output"},
                {"call_id", std::move(call_id)},
                {"output", std::move(output)}
            });
        }
    }
}

size_t lookup_or_register_item_id(std::vector<std::string>& item_ids, const std::string& item_id) {
    if (!item_id.empty()) {
        for (size_t i = 0; i < item_ids.size(); ++i) {
            if (item_ids[i] == item_id) {
                return i;
            }
        }
    }
    item_ids.push_back(item_id);
    return item_ids.size() - 1;
}

} // namespace

OpenAIResponsesProvider::OpenAIResponsesProvider(std::string base_url)
    : Provider(std::move(base_url)) {}

ProviderCapabilities OpenAIResponsesProvider::capabilities() const {
    ProviderCapabilities caps;
    caps.supports_reasoning_effort = true;
    caps.supports_mid_system_role = true;
    return caps;
}

std::string OpenAIResponsesProvider::build_endpoint_url(std::string_view suffix) const {
    if (base_url_.empty()) return "";
    if (ends_with(base_url_, "/v1")) {
        return base_url_ + std::string(suffix);
    }
    return base_url_ + "/v1" + std::string(suffix);
}

std::vector<ProviderModelInfo> OpenAIResponsesProvider::list_models(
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
            info.is_embedding = is_embedding_model_json(m);
            info.is_loaded = true;
            info.status = "loaded";
            if (m.contains("context_length") && m["context_length"].is_number_integer()) {
                info.context_length = m["context_length"].get<int>();
            }
            out.push_back(std::move(info));
        }
    } catch (...) {}
    return out;
}

nlohmann::json OpenAIResponsesProvider::build_chat_request(
    const std::vector<nlohmann::json>& messages,
    const nlohmann::json& tools,
    const std::string& model,
    const std::string& reasoning_effort
) const {
    std::string instructions;
    nlohmann::json input;
    translate_messages_to_responses(messages, instructions, input);

    nlohmann::json req = {
        {"input", std::move(input)},
        {"stream", true}
    };
    if (!instructions.empty()) {
        req["instructions"] = std::move(instructions);
    }
    if (!model.empty()) {
        req["model"] = model;
    }
    nlohmann::json r_tools = convert_tools_to_responses(tools);
    if (!r_tools.empty()) {
        req["tools"] = std::move(r_tools);
    }
    if (!reasoning_effort.empty() && reasoning_effort != "none") {
        req["reasoning"] = {{"effort", reasoning_effort}};
    }
    return req;
}

nlohmann::json OpenAIResponsesProvider::build_compaction_request(
    const std::vector<nlohmann::json>& summarize_messages,
    const nlohmann::json& tools,
    const std::string& model,
    const std::string& reasoning_effort
) const {
    nlohmann::json req = build_chat_request(summarize_messages, tools, model, reasoning_effort);
    req["tool_choice"] = "none";
    return req;
}

void OpenAIResponsesProvider::parse_responses_event(
    const nlohmann::json& event,
    const ProviderStreamCallbacks& callbacks,
    ChatStreamResult& result,
    std::vector<std::string>& item_ids,
    bool& saw_function_call
) {
    if (!event.is_object()) return;

    const std::string type = event.value("type", "");
    if (type == "response.output_text.delta") {
        if (event.contains("delta") && event["delta"].is_string()) {
            const std::string delta = event["delta"].get<std::string>();
            if (!delta.empty() && callbacks.on_content_delta) {
                callbacks.on_content_delta(delta);
            }
        }
        return;
    }

    if (type == "response.reasoning_summary_text.delta" || type == "response.reasoning_text.delta") {
        if (event.contains("delta") && event["delta"].is_string()) {
            const std::string delta = event["delta"].get<std::string>();
            if (!delta.empty() && callbacks.on_reasoning_delta) {
                callbacks.on_reasoning_delta("reasoning", delta);
            }
        }
        return;
    }

    if (type == "response.output_item.added") {
        if (event.contains("item") && event["item"].is_object()) {
            const auto& item = event["item"];
            if (item.value("type", "") == "function_call") {
                saw_function_call = true;
                const std::string item_id = item.value("id", "");
                const std::string call_id = item.value("call_id", item_id);
                const std::string fn_name = item.value("name", "");
                const size_t idx = lookup_or_register_item_id(item_ids, item_id);
                if (callbacks.on_tool_call_delta) {
                    callbacks.on_tool_call_delta(idx, call_id, fn_name, "");
                }
            }
        }
        return;
    }

    if (type == "response.function_call_arguments.delta") {
        if (event.contains("delta") && event["delta"].is_string()) {
            saw_function_call = true;
            const std::string item_id = event.value("item_id", "");
            const std::string args_delta = event["delta"].get<std::string>();
            const size_t idx = lookup_or_register_item_id(item_ids, item_id);
            if (!args_delta.empty() && callbacks.on_tool_call_delta) {
                callbacks.on_tool_call_delta(idx, "", "", args_delta);
            }
        }
        return;
    }

    if (type == "response.completed" || type == "response.done") {
        result.received_done = true;
        if (event.contains("response") && event["response"].is_object()) {
            const auto& r = event["response"];
            if (r.contains("usage") && r["usage"].is_object()) {
                const auto& u = r["usage"];
                if (u.contains("input_tokens") && u["input_tokens"].is_number_integer()) {
                    result.prompt_tokens = std::max(0, u["input_tokens"].get<int>());
                }
                if (u.contains("output_tokens") && u["output_tokens"].is_number_integer()) {
                    result.completion_tokens = std::max(0, u["output_tokens"].get<int>());
                }
                if (u.contains("input_tokens_details") && u["input_tokens_details"].is_object()) {
                    const auto& d = u["input_tokens_details"];
                    if (d.contains("cached_tokens") && d["cached_tokens"].is_number_integer()) {
                        result.cache_tokens = std::max(0, d["cached_tokens"].get<int>());
                    }
                }
            }
            std::string finish = saw_function_call ? "tool_calls" : "stop";
            if (r.contains("incomplete_details") && r["incomplete_details"].is_object()) {
                if (r["incomplete_details"].value("reason", "") == "max_output_tokens") {
                    finish = "length";
                }
            }
            result.finish_reason = std::move(finish);
        } else {
            result.finish_reason = saw_function_call ? "tool_calls" : "stop";
        }
        return;
    }

    if (type == "response.failed") {
        result.sse_error_status = 500;
        result.sse_error_body = event.dump();
        if (event.contains("response") && event["response"].is_object() &&
            event["response"].contains("error") && event["response"]["error"].is_object()) {
            result.sse_error_message = event["response"]["error"].value("message", "Response failed");
        } else {
            result.sse_error_message = "Response failed";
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
            result.sse_error_message = event.value("message", event.dump());
        }
        result.sse_error_body = event.dump();
    }
}

ChatStreamResult OpenAIResponsesProvider::stream_chat_completion(
    HttpClient& http,
    const nlohmann::json& request,
    const ProviderStreamCallbacks& callbacks,
    const std::function<bool()>& should_cancel
) const {
    ChatStreamResult result;
    std::vector<std::string> item_ids;
    bool saw_function_call = false;

    result.response = http.post_sse(
        build_endpoint_url("/responses"),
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
                parse_responses_event(event, callbacks, result, item_ids, saw_function_call);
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
            ? "SSE stream closed prematurely before completion (response.completed missing)"
            : "Server returned empty SSE stream";
    }

    return result;
}

bool OpenAIResponsesProvider::is_context_exceeded_error(const HttpResponse& resp, int* out_server_ctx) const {
    if (Provider::is_context_exceeded_error(resp, out_server_ctx)) {
        return true;
    }
    return resp.status == 400 &&
           (resp.body.find("exceeds the context window") != std::string::npos ||
            resp.body.find("input is too long") != std::string::npos);
}

} // namespace ciel
