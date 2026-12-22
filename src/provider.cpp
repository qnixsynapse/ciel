#include "provider.hpp"
#include "provider/anthropic-provider.hpp"
#include "provider/llama-provider.hpp"
#include "provider/openai-responses-provider.hpp"

#include <algorithm>
#include <cctype>

namespace ciel {

namespace {

std::string normalize_base_url(std::string url) {
    while (!url.empty() && url.back() == '/') {
        url.pop_back();
    }
    return url;
}

std::string to_lower_copy(std::string s) {
    for (char& ch : s) {
        ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    }
    return s;
}

} // namespace

const char* Provider::modality_label(AttachmentModality modality) {
    switch (modality) {
        case AttachmentModality::Image: return "image";
        case AttachmentModality::Audio: return "audio";
        case AttachmentModality::Video: return "video";
    }
    return "media";
}

std::string ModelInputModalities::rejection_reason(AttachmentModality modality, const std::string& model_name) const {
    if (!known) {
        return unavailable_reason.empty()
            ? "Model capabilities are unknown (no model loaded)."
            : unavailable_reason;
    }
    if (supports(modality)) {
        return "";
    }
    const std::string label = Provider::modality_label(modality);
    if (!model_name.empty()) {
        return "Active model '" + model_name + "' does not support " + label + " input.";
    }
    return "Active model does not support " + label + " input.";
}

Provider::Provider(std::string base_url)
    : base_url_(normalize_base_url(std::move(base_url))) {}

void Provider::set_base_url(std::string url) {
    base_url_ = normalize_base_url(std::move(url));
}

void Provider::configure_auth(HttpClient& http, const std::string& api_key) const {
    http.set_bearer_token(api_key);
    http.set_extra_headers({});
}

ProviderCapabilities Provider::capabilities() const {
    return ProviderCapabilities{};
}

std::string Provider::format_prefill_status(int /*processed*/, int /*total*/, int /*cache*/) const {
    return "";
}

bool Provider::parse_output_modalities_tts(const nlohmann::json& arr) {
    if (!arr.is_array()) return false;
    for (const auto& item : arr) {
        if (!item.is_string()) continue;
        std::string mod = item.get<std::string>();
        for (char& ch : mod) {
            ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
        }
        if (mod == "audio") {
            return true;
        }
    }
    return false;
}

bool Provider::parse_input_modalities_array(const nlohmann::json& arr, ModelInputModalities& out) {
    if (!arr.is_array()) return false;
    ModelInputModalities parsed;
    parsed.known = true;
    for (const auto& item : arr) {
        if (!item.is_string()) continue;
        std::string mod = to_lower_copy(item.get<std::string>());
        if (mod == "text") {
            parsed.text = true;
        } else if (mod == "image" || mod == "vision") {
            parsed.image = true;
        } else if (mod == "audio") {
            parsed.audio = true;
        } else if (mod == "video") {
            parsed.video = true;
        }
    }
    out = std::move(parsed);
    return true;
}

bool Provider::is_embedding_model_json(const nlohmann::json& m) {
    if (!m.is_object()) return false;
    std::string id = to_lower_copy(m.value("id", ""));
    if (id.find("embed") != std::string::npos || id.find("bge-") != std::string::npos) {
        return true;
    }
    if (m.contains("meta") && m["meta"].is_object()) {
        std::string arch = to_lower_copy(m["meta"].value("arch", ""));
        if (arch.find("bert") != std::string::npos || arch.find("nomic") != std::string::npos) {
            return true;
        }
    }
    return false;
}

std::vector<ProviderModelInfo> Provider::list_models(
    HttpClient& http,
    int timeout_ms,
    std::string* out_error
) const {
    std::vector<ProviderModelInfo> out;
    if (base_url_.empty()) return out;

    auto resp = http.get(base_url_ + "/v1/models", timeout_ms);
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
            if (m.contains("aliases") && m["aliases"].is_array()) {
                for (const auto& a : m["aliases"]) {
                    if (a.is_string()) {
                        std::string s = a.get<std::string>();
                        if (!s.empty()) {
                            info.alias = std::move(s);
                            break;
                        }
                    }
                }
            }
            if (info.alias.empty() && m.contains("alias") && m["alias"].is_string()) {
                info.alias = m["alias"].get<std::string>();
            }
            info.is_embedding = is_embedding_model_json(m);
            int arg_ctx = 0;
            if (m.contains("context_length") && m["context_length"].is_number_integer()) {
                info.context_length = m["context_length"].get<int>();
            }
            if (m.contains("status") && m["status"].is_object()) {
                info.has_status = true;
                info.status = m["status"].value("value", "");
                info.is_loaded = (info.status == "loaded");
                if (m["status"].contains("args")) {
                    arg_ctx = parse_ctx_from_args(m["status"]["args"]);
                }
            } else {
                // Single-model / OpenAI-compatible endpoints omit "status"; listed models are ready.
                info.is_loaded = true;
                info.status = "loaded";
            }
            if (m.contains("architecture") && m["architecture"].is_object()) {
                const auto& arch = m["architecture"];
                if (arch.contains("output_modalities")) {
                    info.supports_tts = parse_output_modalities_tts(arch["output_modalities"]);
                }
                if (arch.contains("input_modalities")) {
                    ModelInputModalities in_mods;
                    if (parse_input_modalities_array(arch["input_modalities"], in_mods)) {
                        info.supports_stt = in_mods.audio;
                    }
                }
            }
            if (arg_ctx > 0) {
                // Runtime --ctx-size beats the top-level context_length field, which for
                // llama-server mirrors n_ctx_train rather than the served context.
                info.context_length = arg_ctx;
            }
            if (info.has_status && !info.is_loaded) {
                info.input_modalities.known = false;
                info.input_modalities.unavailable_reason =
                    "Model '" + info.id + "' is not loaded (" +
                    (info.status.empty() ? "unloaded" : info.status) + ").";
            } else if (m.contains("architecture") && m["architecture"].is_object() &&
                       m["architecture"].contains("input_modalities")) {
                parse_input_modalities_array(m["architecture"]["input_modalities"], info.input_modalities);
            }
            out.push_back(std::move(info));
        }
    } catch (...) {}
    return out;
}

int Provider::parse_ctx_from_args(const nlohmann::json& args) {
    if (!args.is_array()) return 0;
    for (size_t i = 0; i < args.size(); ++i) {
        if (!args[i].is_string()) continue;
        std::string flag = args[i].get<std::string>();
        if ((flag == "--ctx-size" || flag == "--fit-ctx" || flag == "-c") && i + 1 < args.size() && args[i + 1].is_string()) {
            try {
                int v = std::stoi(args[i + 1].get<std::string>());
                if (v > 0) return v;
            } catch (...) {}
        }
        for (const char* prefix : {"--ctx-size=", "--fit-ctx=", "-c="}) {
            const std::string pfx(prefix);
            if (flag.rfind(pfx, 0) == 0) {
                try {
                    int v = std::stoi(flag.substr(pfx.size()));
                    if (v > 0) return v;
                } catch (...) {}
            }
        }
    }
    return 0;
}

ModelInputModalities Provider::query_model_input_modalities(
    HttpClient& /*http*/,
    const ProviderModelInfo& model,
    int /*timeout_ms*/,
    int* out_n_ctx
) const {
    if (out_n_ctx) *out_n_ctx = 0;
    if (model.id.empty()) {
        ModelInputModalities out;
        out.unavailable_reason = "No model selected.";
        return out;
    }
    if (model.has_status && !model.is_loaded) {
        ModelInputModalities out;
        out.unavailable_reason = "Model '" + model.id + "' is not loaded (" +
                                 (model.status.empty() ? "unloaded" : model.status) + ").";
        return out;
    }
    if (model.input_modalities.known) {
        return model.input_modalities;
    }
    ModelInputModalities out;
    out.unavailable_reason = "Provider '" + name() + "' did not report input modalities for '" + model.id + "'.";
    return out;
}

ServerSlotProbe Provider::probe_server_slots(HttpClient& /*http*/, const std::string& /*model_name*/, int /*timeout_ms*/) const {
    return ServerSlotProbe{};
}

bool Provider::is_model_busy(HttpClient& /*http*/, const std::string& /*model_name*/) const {
    return false;
}

std::optional<int> Provider::find_idle_slot(HttpClient& /*http*/, const std::string& /*model_name*/) const {
    return std::nullopt;
}

bool Provider::save_slot(HttpClient& /*http*/, const std::string& /*model_name*/, int /*slot_id*/, const std::string& /*filename*/) const {
    return false;
}

bool Provider::restore_slot(HttpClient& /*http*/, const std::string& /*model_name*/, int /*slot_id*/, const std::string& /*filename*/) const {
    return false;
}

SlotActionResult Provider::save_slot_ex(
    HttpClient& /*http*/,
    const std::string& /*model_name*/,
    int /*slot_id*/,
    const std::string& /*filename*/,
    int /*timeout_ms*/,
    const std::function<bool()>& /*should_cancel*/
) const {
    SlotActionResult res;
    res.not_supported = true;
    res.error = "Slot save is not supported by this provider";
    return res;
}

SlotActionResult Provider::restore_slot_ex(
    HttpClient& /*http*/,
    const std::string& /*model_name*/,
    int /*slot_id*/,
    const std::string& /*filename*/,
    int /*timeout_ms*/,
    const std::function<bool()>& /*should_cancel*/
) const {
    SlotActionResult res;
    res.not_supported = true;
    res.error = "Slot restore is not supported by this provider";
    return res;
}

bool Provider::load_model(HttpClient& /*http*/, const std::string& /*model_name*/, std::string* out_error) const {
    if (out_error) {
        *out_error = "Model loading is not supported by this provider";
    }
    return false;
}

bool Provider::unload_model(HttpClient& /*http*/, const std::string& /*model_name*/, std::string* out_error) const {
    if (out_error) {
        *out_error = "Model unloading is not supported by this provider";
    }
    return false;
}

TtsResult Provider::synthesize_speech(
    HttpClient& http,
    const TtsRequest& req,
    long timeout_ms,
    const std::function<bool()>& should_cancel
) const {
    TtsResult out;
    if (base_url_.empty()) {
        out.error = "Server URL is not configured.";
        return out;
    }
    if (req.input.empty()) {
        out.error = "TTS input text is empty.";
        return out;
    }
    nlohmann::json body = {
        {"input", req.input},
        {"response_format", req.response_format.empty() ? "wav" : req.response_format}
    };
    if (!req.model.empty()) {
        body["model"] = req.model;
    }
    if (!req.voice.empty()) {
        body["voice"] = req.voice;
    }
    if (!req.lang.empty()) {
        body["lang"] = req.lang;
    }
    auto resp = http.post_json(base_url_ + "/v1/audio/speech", body.dump(), timeout_ms, should_cancel);
    if (!resp.ok()) {
        out.error = format_server_error(resp.status, resp.error, resp.body);
        return out;
    }
    if (resp.body.empty()) {
        out.error = "TTS server returned an empty audio response.";
        return out;
    }
    out.ok = true;
    out.audio_bytes = std::move(resp.body);
    return out;
}

SttResult Provider::transcribe_audio(
    HttpClient& http,
    const SttRequest& req,
    long timeout_ms,
    const std::function<bool()>& should_cancel
) const {
    SttResult out;
    if (base_url_.empty()) {
        out.error = "Server URL is not configured.";
        return out;
    }
    if (req.audio_bytes.empty()) {
        out.error = "Audio input is empty.";
        return out;
    }
    std::vector<MultipartField> fields;
    if (!req.model.empty()) {
        fields.push_back({"model", req.model});
    }
    if (!req.language.empty()) {
        fields.push_back({"language", req.language});
    }
    fields.push_back({"response_format", "json"});

    std::vector<MultipartFile> files = {
        {
            "file",
            req.filename.empty() ? "audio.wav" : req.filename,
            req.mime_type.empty() ? "audio/wav" : req.mime_type,
            req.audio_bytes
        }
    };

    auto resp = http.post_multipart(base_url_ + "/v1/audio/transcriptions", fields, files, timeout_ms, should_cancel);
    if (!resp.ok()) {
        out.error = format_server_error(resp.status, resp.error, resp.body);
        return out;
    }
    try {
        auto j = nlohmann::json::parse(resp.body);
        if (j.is_object() && j.contains("text") && j["text"].is_string()) {
            out.text = j["text"].get<std::string>();
            out.ok = true;
            return out;
        }
    } catch (...) {
        // Fallback if server returned plain text
        if (!resp.body.empty()) {
            out.text = resp.body;
            out.ok = true;
            return out;
        }
    }
    out.error = "STT server returned an unexpected response.";
    return out;
}

nlohmann::json Provider::build_chat_request(
    const std::vector<nlohmann::json>& messages,
    const nlohmann::json& tools,
    const std::string& model,
    const std::string& reasoning_effort
) const {
    nlohmann::json req = {
        {"messages", messages},
        {"tools", tools},
        {"stream", true},
        {"stream_options", {{"include_usage", true}}},
        {"return_progress", true}
    };
    if (!model.empty()) {
        req["model"] = model;
    }
    if (!reasoning_effort.empty() && capabilities().supports_reasoning_effort) {
        req["reasoning_effort"] = reasoning_effort;
    }
    return req;
}

nlohmann::json Provider::build_compaction_request(
    const std::vector<nlohmann::json>& summarize_messages,
    const nlohmann::json& tools,
    const std::string& model,
    const std::string& reasoning_effort
) const {
    nlohmann::json req = {
        {"messages", summarize_messages},
        {"tools", tools},
        {"tool_choice", "none"},
        {"stream", true},
        {"stream_options", {{"include_usage", true}}},
        {"return_progress", true}
    };
    if (!model.empty()) {
        req["model"] = model;
    }
    if (!reasoning_effort.empty() && capabilities().supports_reasoning_effort) {
        req["reasoning_effort"] = reasoning_effort;
    }
    return req;
}

bool Provider::extract_sse_chunk_error(
    const nlohmann::json& chunk,
    long& out_status,
    std::string* out_message
) {
    out_status = 0;
    if (!chunk.is_object() || !chunk.contains("error") || chunk["error"].is_null()) {
        return false;
    }
    const auto& err = chunk["error"];
    if (err.is_object()) {
        if (err.contains("code") && err["code"].is_number_integer()) {
            out_status = err["code"].get<long>();
        } else if (err.contains("status") && err["status"].is_number_integer()) {
            out_status = err["status"].get<long>();
        }
        if (out_message) {
            *out_message = err.value("message", err.dump());
        }
    } else if (err.is_string()) {
        if (out_message) {
            *out_message = err.get<std::string>();
        }
    } else if (out_message) {
        *out_message = err.dump();
    }
    if (out_status <= 0) {
        out_status = 500;
    }
    return true;
}

std::string Provider::format_server_error(
    long status,
    const std::string& transport_error,
    const std::string& body
) {
    if (!transport_error.empty()) {
        return transport_error;
    }
    std::string detail;
    if (!body.empty()) {
        try {
            auto j = nlohmann::json::parse(body);
            if (j.is_object()) {
                if (j.contains("error")) {
                    if (j["error"].is_object()) {
                        detail = j["error"].value("message", "");
                        if (detail.empty()) {
                            detail = j["error"].dump();
                        }
                    } else if (j["error"].is_string()) {
                        detail = j["error"].get<std::string>();
                    }
                }
                if (detail.empty() && j.contains("message") && j["message"].is_string()) {
                    detail = j["message"].get<std::string>();
                }
                if (detail.empty() && j.contains("detail") && j["detail"].is_string()) {
                    detail = j["detail"].get<std::string>();
                }
            }
        } catch (...) {
            detail = body;
        }
        if (detail.empty()) {
            detail = body;
        }
        size_t start = detail.find_first_not_of(" \t\r\n");
        size_t end = detail.find_last_not_of(" \t\r\n");
        if (start == std::string::npos) {
            detail.clear();
        } else {
            detail = detail.substr(start, end - start + 1);
        }
        if (detail.size() > 400) {
            detail = detail.substr(0, 397) + "...";
        }
    }
    std::string prefix = status > 0 ? ("LLM HTTP " + std::to_string(status)) : "LLM server error";
    return detail.empty() ? prefix : (prefix + ": " + detail);
}

void Provider::parse_provider_chunk(
    const nlohmann::json& chunk,
    const ProviderStreamCallbacks& callbacks,
    ChatStreamResult& result
) const {
    // llama.cpp-style extensions: prompt_progress (live prefill) and timings
    // (attached to the final chunk alongside usage). Servers that don't send
    // these fields simply never trigger the branches below.
    if (chunk.contains("prompt_progress") && chunk["prompt_progress"].is_object()) {
        const auto& pp = chunk["prompt_progress"];
        int total = pp.value("total", 0);
        int cache = pp.value("cache", 0);
        int processed = pp.value("processed", 0);
        if (cache > 0) {
            result.cache_tokens = cache;
        }
        if (total > 0 && callbacks.on_prefill_progress) {
            callbacks.on_prefill_progress(processed, total, cache);
        }
    }
    if (chunk.contains("timings") && chunk["timings"].is_object()) {
        const auto& tm = chunk["timings"];
        if (tm.contains("cache_n") && tm["cache_n"].is_number_integer()) {
            result.cache_tokens = std::max(0, tm["cache_n"].get<int>());
        }
        if (tm.contains("prompt_n") && tm["prompt_n"].is_number_integer()) {
            const int timings_prompt = result.cache_tokens + std::max(0, tm["prompt_n"].get<int>());
            result.prompt_tokens = std::max(result.prompt_tokens, timings_prompt);
        }
        if (tm.contains("prompt_per_second") && tm["prompt_per_second"].is_number()) {
            result.prompt_tps = std::max(0.0, tm["prompt_per_second"].get<double>());
        }
        if (tm.contains("predicted_per_second") && tm["predicted_per_second"].is_number()) {
            result.predicted_tps = std::max(0.0, tm["predicted_per_second"].get<double>());
        }
        if (tm.contains("predicted_n") && tm["predicted_n"].is_number_integer()) {
            result.predicted_n = std::max(0, tm["predicted_n"].get<int>());
        }
        if (callbacks.on_timings) {
            callbacks.on_timings(result.cache_tokens, result.predicted_tps, result.predicted_n);
        }
        if (callbacks.on_timings_ex) {
            InferenceTimingsSnapshot snap;
            snap.cache_tokens = result.cache_tokens;
            snap.prompt_tokens = result.prompt_tokens;
            snap.prompt_tps = result.prompt_tps;
            snap.predicted_tokens = result.predicted_n;
            snap.predicted_tps = result.predicted_tps;
            callbacks.on_timings_ex(snap);
        }
    }
}

ChatStreamResult Provider::stream_chat_completion(
    HttpClient& http,
    const nlohmann::json& request,
    const ProviderStreamCallbacks& callbacks,
    const std::function<bool()>& should_cancel
) const {
    ChatStreamResult result;
    result.response = http.post_sse(
        base_url_ + "/v1/chat/completions",
        request.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace),
        [&](const std::string& data) {
            if (data == "[DONE]") {
                result.received_done = true;
                return;
            }
            try {
                auto chunk = nlohmann::json::parse(data);
                result.received_any_chunk = true;
                long err_status = 0;
                std::string err_msg;
                if (extract_sse_chunk_error(chunk, err_status, &err_msg)) {
                    result.sse_error_body = data;
                    result.sse_error_status = err_status;
                    result.sse_error_message = std::move(err_msg);
                    return;
                }

                parse_provider_chunk(chunk, callbacks, result);

                if (chunk.contains("usage") && chunk["usage"].is_object()) {
                    const auto& u = chunk["usage"];
                    if (u.contains("prompt_tokens") && u["prompt_tokens"].is_number_integer()) {
                        result.prompt_tokens = u["prompt_tokens"].get<int>();
                    }
                    if (u.contains("completion_tokens") && u["completion_tokens"].is_number_integer()) {
                        result.completion_tokens = u["completion_tokens"].get<int>();
                    }
                }
                if (!chunk.contains("choices") || !chunk["choices"].is_array() || chunk["choices"].empty()) {
                    return;
                }
                const auto& choice = chunk["choices"][0];
                if (choice.contains("finish_reason") && choice["finish_reason"].is_string()) {
                    result.finish_reason = choice["finish_reason"].get<std::string>();
                }
                if (!choice.contains("delta") || !choice["delta"].is_object()) {
                    return;
                }
                const auto& delta = choice["delta"];
                for (const char* rk : {"reasoning_content", "reasoning"}) {
                    if (delta.contains(rk) && delta[rk].is_string()) {
                        std::string rtok = delta[rk].get<std::string>();
                        if (!rtok.empty() && callbacks.on_reasoning_delta) {
                            callbacks.on_reasoning_delta(rk, rtok);
                        }
                    }
                }
                if (delta.contains("content") && delta["content"].is_string()) {
                    std::string tok = delta["content"].get<std::string>();
                    if (!tok.empty() && callbacks.on_content_delta) {
                        callbacks.on_content_delta(tok);
                    }
                }
                if (delta.contains("tool_calls") && delta["tool_calls"].is_array() && callbacks.on_tool_call_delta) {
                    for (const auto& tc : delta["tool_calls"]) {
                        if (!tc.is_object()) continue;
                        size_t idx = 0;
                        if (tc.contains("index") && tc["index"].is_number_integer()) {
                            const long long raw_idx = tc["index"].get<long long>();
                            if (raw_idx >= 0) {
                                idx = static_cast<size_t>(raw_idx);
                            }
                        }
                        std::string id = (tc.contains("id") && tc["id"].is_string()) ? tc["id"].get<std::string>() : "";
                        std::string name;
                        std::string args;
                        if (tc.contains("function") && tc["function"].is_object()) {
                            const auto& fn = tc["function"];
                            if (fn.contains("name") && fn["name"].is_string()) {
                                name = fn["name"].get<std::string>();
                            }
                            if (fn.contains("arguments") && fn["arguments"].is_string()) {
                                args = fn["arguments"].get<std::string>();
                            }
                        }
                        callbacks.on_tool_call_delta(idx, id, name, args);
                    }
                }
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
    } else if (result.response.ok() && !result.response.body.empty()) {
        try {
            auto j = nlohmann::json::parse(result.response.body);
            long err_status = 0;
            std::string err_msg;
            if (extract_sse_chunk_error(j, err_status, &err_msg)) {
                result.response.status = (err_status >= 400) ? err_status : 500;
                result.sse_error_message = std::move(err_msg);
            }
        } catch (...) {}
    }

    // A 200 OK SSE stream that closes without [DONE] or finish_reason indicates a premature EOF
    // (unless cancelled by caller). Mark it as a transport error so the agent loop can retry.
    const bool cancelled = (should_cancel && should_cancel());
    if (result.response.ok() && !cancelled && !result.received_done && result.finish_reason.empty()) {
        result.response.error = result.received_any_chunk
            ? "SSE stream closed prematurely before completion ([DONE] / finish_reason missing)"
            : "Server returned empty SSE stream";
    }

    return result;
}

bool Provider::is_context_exceeded_error(const HttpResponse& resp, int* out_server_ctx) const {
    if (out_server_ctx) *out_server_ctx = 0;
    const bool matched = resp.status == 400 &&
        (resp.body.find("exceed_context_size_error") != std::string::npos ||
         resp.body.find("context_length_exceeded") != std::string::npos);
    if (matched && out_server_ctx) {
        try {
            auto ej = nlohmann::json::parse(resp.body);
            if (ej.contains("error") && ej["error"].contains("n_ctx") && ej["error"]["n_ctx"].is_number_integer()) {
                *out_server_ctx = ej["error"]["n_ctx"].get<int>();
            }
        } catch (...) {}
    }
    return matched;
}

bool Provider::is_vision_unsupported_error(const HttpResponse& resp) const {
    return resp.body.find("image input is not supported") != std::string::npos ||
           resp.body.find("does not support image") != std::string::npos;
}

bool Provider::is_media_unsupported_error(const HttpResponse& resp) const {
    return is_vision_unsupported_error(resp) ||
           resp.body.find("audio input is not supported") != std::string::npos ||
           resp.body.find("does not support audio") != std::string::npos ||
           resp.body.find("video input is not supported") != std::string::npos ||
           resp.body.find("does not support video") != std::string::npos ||
           resp.body.find("does not support multimodal") != std::string::npos;
}

bool Provider::is_invalid_tool_json_error(const HttpResponse& resp) const {
    return resp.body.find("Failed to parse tool call arguments as JSON") != std::string::npos;
}

bool Provider::is_mid_system_role_error(const HttpResponse& resp) const {
    return resp.status == 400 || resp.status == 500;
}

std::unique_ptr<Provider> Provider::create(
    const std::string& base_url,
    const std::string& provider_name
) {
    std::string lower = to_lower_copy(provider_name);
    if (lower == "openai-responses" || lower == "openai_responses" || lower == "responses") {
        return std::make_unique<OpenAIResponsesProvider>(base_url);
    }
    if (lower == "anthropic" || lower == "anthropic-messages" || lower == "anthropic_messages" || lower == "claude") {
        return std::make_unique<AnthropicProvider>(base_url);
    }
    if (lower.empty() || lower == "auto" || lower == "llama" || lower == "llama-cpp" || lower == "llamacpp" || lower == "llama-server" ||
        lower == "llama-remote" || lower == "llama_remote") {
        return std::make_unique<LlamaProvider>(base_url);
    }
    return std::make_unique<Provider>(base_url);
}

} // namespace ciel
