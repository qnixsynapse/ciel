#include "provider/llama-provider.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <sstream>

namespace ciel {

namespace {

std::string url_encode_query(const std::string& s) {
    static const char hex[] = "0123456789ABCDEF";
    std::string out;
    out.reserve(s.size());
    for (unsigned char c : s) {
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
            (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.' || c == '~') {
            out.push_back(static_cast<char>(c));
        } else {
            out.push_back('%');
            out.push_back(hex[(c >> 4) & 0x0F]);
            out.push_back(hex[c & 0x0F]);
        }
    }
    return out;
}

bool is_slot_unsupported_response(long status, const std::string& body) {
    if (status == 501 || status == 404) {
        return true;
    }
    std::string lower;
    lower.reserve(body.size());
    for (unsigned char c : body) {
        lower.push_back(static_cast<char>(std::tolower(c)));
    }
    return lower.find("slot-save-path") != std::string::npos ||
           lower.find("slot save path") != std::string::npos ||
           lower.find("slot_save_path") != std::string::npos ||
           lower.find("slot saving") != std::string::npos ||
           lower.find("slots are disabled") != std::string::npos ||
           lower.find("does not support slots") != std::string::npos ||
           lower.find("not_supported") != std::string::npos;
}

} // namespace

LlamaProvider::LlamaProvider(std::string base_url)
    : Provider(std::move(base_url)) {}

ProviderCapabilities LlamaProvider::capabilities() const {
    ProviderCapabilities caps;
    caps.supports_prefill_progress = true;
    caps.supports_timings = true;
    caps.supports_slots = true;
    caps.supports_model_management = true;
    caps.supports_reasoning_effort = true;
    caps.supports_mid_system_role = true;
    return caps;
}

std::string LlamaProvider::format_prefill_status(int processed, int total, int cache) const {
    if (total <= 0) return "";
    int pct = processed * 100 / total;
    std::string st = "prefill " + std::to_string(pct) + "% (" +
                     std::to_string(processed) + "/" + std::to_string(total);
    if (cache > 0) {
        st += ", kv:" + std::to_string(cache);
    }
    st += ")";
    return st;
}

int LlamaProvider::parse_ctx_from_args(const nlohmann::json& args) {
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
            const std::string p(prefix);
            if (flag.rfind(p, 0) == 0) {
                try {
                    int v = std::stoi(flag.substr(p.size()));
                    if (v > 0) return v;
                } catch (...) {}
            }
        }
    }
    return 0;
}

std::vector<ProviderModelInfo> LlamaProvider::list_models(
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
            if (m.contains("status") && m["status"].is_object()) {
                info.has_status = true;
                info.status = m["status"].value("value", "");
                if (m["status"].value("failed", false) ||
                    (info.status == "unloaded" && m["status"].value("exit_code", 0) != 0)) {
                    info.status = "failed";
                }
                info.is_loaded = (info.status == "loaded");
                if (m["status"].contains("progress")) {
                    const auto& pr = m["status"]["progress"];
                    if (pr.is_number()) {
                        info.load_progress = std::clamp(pr.get<double>(), 0.0, 1.0);
                    } else if (pr.is_object() && pr.contains("value") && pr["value"].is_number()) {
                        info.load_progress = std::clamp(pr["value"].get<double>(), 0.0, 1.0);
                    }
                }
                if (m["status"].contains("args")) {
                    arg_ctx = parse_ctx_from_args(m["status"]["args"]);
                    if (m["status"]["args"].is_array()) {
                        for (const auto& a : m["status"]["args"]) {
                            if (a.is_string() && a.get<std::string>() == "--embeddings") {
                                info.is_embedding = true;
                            }
                        }
                    }
                }
            } else {
                // Single-model llama-server omits "status"; listed models are loaded and ready.
                info.is_loaded = true;
                info.status = "loaded";
            }
            if (arg_ctx > 0) {
                info.context_length = arg_ctx;
            } else if (m.contains("context_length") && m["context_length"].is_number_integer()) {
                info.context_length = m["context_length"].get<int>();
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

bool LlamaProvider::parse_props_modalities(const nlohmann::json& props_json, ModelInputModalities& out) {
    if (!props_json.is_object() || !props_json.contains("modalities") || !props_json["modalities"].is_object()) {
        return false;
    }
    const auto& mod = props_json["modalities"];
    ModelInputModalities parsed;
    parsed.known = true;
    parsed.text = true;
    parsed.image = mod.value("vision", false);
    parsed.audio = mod.value("audio", false);
    parsed.video = mod.value("video", false);
    out = std::move(parsed);
    return true;
}

ModelInputModalities LlamaProvider::query_model_input_modalities(
    HttpClient& http,
    const ProviderModelInfo& model,
    int timeout_ms,
    int* out_n_ctx
) const {
    if (out_n_ctx) *out_n_ctx = 0;
    if (base_url_.empty() || model.id.empty()) {
        ModelInputModalities out;
        out.unavailable_reason = base_url_.empty() ? "Server URL is not configured." : "No model selected.";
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

    // Fallback for llama-server builds that omit architecture.input_modalities in /v1/models:
    // only query /props once the model is confirmed loaded (passing ?model= in router mode).
    const std::string url = model.has_status
        ? (base_url_ + "/props?model=" + url_encode_query(model.id))
        : (base_url_ + "/props");
    auto resp = http.get(url, timeout_ms);
    if (!resp.ok()) {
        ModelInputModalities out;
        out.unavailable_reason = "Failed to query model capabilities (" +
                                 format_server_error(resp.status, resp.error, resp.body) + ").";
        return out;
    }
    try {
        auto j = nlohmann::json::parse(resp.body);
        if (out_n_ctx) {
            if (j.contains("default_generation_settings") &&
                j["default_generation_settings"].is_object() &&
                j["default_generation_settings"].contains("n_ctx") &&
                j["default_generation_settings"]["n_ctx"].is_number_integer()) {
                *out_n_ctx = std::max(0, j["default_generation_settings"]["n_ctx"].get<int>());
            } else if (j.contains("n_ctx") && j["n_ctx"].is_number_integer()) {
                *out_n_ctx = std::max(0, j["n_ctx"].get<int>());
            }
        }
        ModelInputModalities parsed;
        if (parse_props_modalities(j, parsed)) {
            return parsed;
        }
    } catch (...) {}

    ModelInputModalities out;
    out.unavailable_reason = "Server /props did not report modalities for '" + model.id + "'.";
    return out;
}

ServerSlotProbe LlamaProvider::probe_server_slots(
    HttpClient& http,
    const std::string& model_name,
    int timeout_ms
) const {
    ServerSlotProbe out;
    if (base_url_.empty()) {
        return out;
    }

    auto health_resp = http.get(base_url_ + "/health", timeout_ms);
    out.reachable = health_resp.error.empty() && health_resp.status > 0;
    out.healthy = health_resp.ok();
    if (!out.reachable) {
        return out;
    }

    std::string resolved_model = model_name;
    bool slots_unsupported = false;
    auto fetch_slots = [&](const std::string& m, nlohmann::json& out_arr) -> bool {
        const std::string url = m.empty()
            ? (base_url_ + "/slots")
            : (base_url_ + "/slots?model=" + url_encode_query(m));
        auto resp = http.get(url, timeout_ms);
        if (!resp.ok()) {
            if (is_slot_unsupported_response(resp.status, resp.body)) {
                slots_unsupported = true;
            }
            return false;
        }
        try {
            auto parsed = nlohmann::json::parse(resp.body);
            if (parsed.is_array()) {
                out_arr = std::move(parsed);
                return true;
            }
        } catch (...) {}
        return false;
    };

    nlohmann::json slots_json;
    bool got_slots = fetch_slots(resolved_model, slots_json);
    if (!got_slots && !slots_unsupported && resolved_model.empty()) {
        auto models = list_models(http, timeout_ms);
        for (const auto& m : models) {
            if (!m.is_embedding && !m.id.empty() && (!m.has_status || m.is_loaded)) {
                resolved_model = m.id;
                got_slots = fetch_slots(resolved_model, slots_json);
                if (got_slots || slots_unsupported) break;
            }
        }
    }
    out.model_id = resolved_model;
    out.slots_endpoint_supported = !slots_unsupported;

    if (got_slots) {
        out.total_slots = static_cast<int>(slots_json.size());
        for (const auto& slot : slots_json) {
            if (!slot.is_object()) continue;
            const int id = slot.value("id", -1);
            const bool busy = slot.value("is_processing", false) || (slot.value("state", 0) != 0);
            ServerSlotDetail detail;
            detail.id = id;
            detail.is_processing = busy;
            if (slot.contains("n_prompt_tokens") && slot["n_prompt_tokens"].is_number_integer()) {
                detail.has_prompt_tokens = true;
                detail.n_prompt_tokens = slot["n_prompt_tokens"].get<int>();
            }
            if (slot.contains("n_prompt_tokens_cache") && slot["n_prompt_tokens_cache"].is_number_integer()) {
                detail.n_prompt_tokens_cache = slot["n_prompt_tokens_cache"].get<int>();
            }
            if (slot.contains("id_task") && slot["id_task"].is_number_integer()) {
                detail.id_task = slot["id_task"].get<long long>();
            }
            out.slot_details.push_back(detail);
            if (busy) {
                out.any_busy = true;
            } else if (!out.idle_slot_id.has_value() && id >= 0) {
                out.idle_slot_id = id;
            }
        }
        return out;
    }

    const std::string props_url = resolved_model.empty()
        ? (base_url_ + "/props")
        : (base_url_ + "/props?model=" + url_encode_query(resolved_model));
    auto props_resp = http.get(props_url, timeout_ms);
    if (props_resp.ok()) {
        try {
            auto pj = nlohmann::json::parse(props_resp.body);
            if (pj.is_object() && pj.contains("total_slots") && pj["total_slots"].is_number_integer()) {
                out.total_slots = pj["total_slots"].get<int>();
            }
        } catch (...) {}
    }
    return out;
}

bool LlamaProvider::is_model_busy(HttpClient& http, const std::string& model_name) const {
    if (base_url_.empty()) return false;
    return probe_server_slots(http, model_name, 3000).any_busy;
}

std::optional<int> LlamaProvider::find_idle_slot(HttpClient& http, const std::string& model_name) const {
    if (base_url_.empty()) return std::nullopt;
    return probe_server_slots(http, model_name, 3000).idle_slot_id;
}

namespace {

SlotActionResult post_slot_action(
    const std::string& base_url,
    HttpClient& http,
    const std::string& model_name,
    int slot_id,
    const std::string& filename,
    const std::string& action,
    int timeout_ms,
    const std::function<bool()>& should_cancel
) {
    SlotActionResult res;
    if (base_url.empty() || slot_id < 0 || filename.empty()) {
        res.error = "Invalid slot action parameters";
        return res;
    }
    nlohmann::json body = {{"filename", filename}};
    if (!model_name.empty()) {
        body["model"] = model_name;
    }
    const std::string url = base_url + "/slots/" + std::to_string(slot_id) + "?action=" + action;
    auto resp = http.post_json(url, body.dump(), timeout_ms, should_cancel);
    res.http_status = resp.status;
    if (!resp.ok()) {
        res.error = Provider::format_server_error(resp.status, resp.error, resp.body);
        res.not_supported = is_slot_unsupported_response(resp.status, resp.body);
        return res;
    }
    res.ok = true;
    res.id_slot = slot_id;
    try {
        auto j = nlohmann::json::parse(resp.body);
        if (j.is_object()) {
            res.id_slot = j.value("id_slot", slot_id);
            if (action == "save") {
                res.n_tokens = j.value("n_saved", 0);
                res.n_bytes = j.value("n_written", size_t{0});
            } else {
                res.n_tokens = j.value("n_restored", 0);
                res.n_bytes = j.value("n_read", size_t{0});
            }
        }
    } catch (...) {}
    return res;
}

} // namespace

SlotActionResult LlamaProvider::save_slot_ex(
    HttpClient& http,
    const std::string& model_name,
    int slot_id,
    const std::string& filename,
    int timeout_ms,
    const std::function<bool()>& should_cancel
) const {
    return post_slot_action(base_url_, http, model_name, slot_id, filename, "save", timeout_ms, should_cancel);
}

SlotActionResult LlamaProvider::restore_slot_ex(
    HttpClient& http,
    const std::string& model_name,
    int slot_id,
    const std::string& filename,
    int timeout_ms,
    const std::function<bool()>& should_cancel
) const {
    return post_slot_action(base_url_, http, model_name, slot_id, filename, "restore", timeout_ms, should_cancel);
}

bool LlamaProvider::save_slot(HttpClient& http, const std::string& model_name, int slot_id, const std::string& filename) const {
    return save_slot_ex(http, model_name, slot_id, filename, 15000, nullptr).ok;
}

bool LlamaProvider::restore_slot(HttpClient& http, const std::string& model_name, int slot_id, const std::string& filename) const {
    return restore_slot_ex(http, model_name, slot_id, filename, 15000, nullptr).ok;
}

namespace {

bool check_model_action_body(const std::string& body, std::string* out_error, const char* fallback_action) {
    if (!body.empty()) {
        try {
            auto j = nlohmann::json::parse(body);
            if (j.is_object()) {
                if (j.contains("error")) {
                    if (out_error) {
                        if (j["error"].is_string()) {
                            *out_error = j["error"].get<std::string>();
                        } else if (j["error"].is_object() && j["error"].contains("message") && j["error"]["message"].is_string()) {
                            *out_error = j["error"]["message"].get<std::string>();
                        } else {
                            *out_error = std::string("Server failed to ") + fallback_action + " model";
                        }
                    }
                    return false;
                }
                if (j.contains("success") && j["success"].is_boolean() && !j["success"].get<bool>()) {
                    if (out_error) {
                        *out_error = j.value("message", std::string("Server failed to ") + fallback_action + " model");
                    }
                    return false;
                }
            }
        } catch (...) {
            // Non-JSON 2xx response is treated as success.
        }
    }
    return true;
}

} // namespace

bool LlamaProvider::load_model(HttpClient& http, const std::string& model_name, std::string* out_error) const {
    if (base_url_.empty() || model_name.empty()) {
        if (out_error) *out_error = "Invalid server URL or model name";
        return false;
    }
    nlohmann::json body = {{"model", model_name}};
    auto resp = http.post_json(base_url_ + "/models/load", body.dump(), 300000);
    if (!resp.ok()) {
        if (out_error) {
            *out_error = format_server_error(resp.status, resp.error, resp.body);
        }
        return false;
    }
    return check_model_action_body(resp.body, out_error, "load");
}

bool LlamaProvider::unload_model(HttpClient& http, const std::string& model_name, std::string* out_error) const {
    if (base_url_.empty() || model_name.empty()) {
        if (out_error) *out_error = "Invalid server URL or model name";
        return false;
    }
    nlohmann::json body = {{"model", model_name}};
    auto resp = http.post_json(base_url_ + "/models/unload", body.dump(), 15000);
    if (!resp.ok()) {
        if (out_error) {
            *out_error = format_server_error(resp.status, resp.error, resp.body);
        }
        return false;
    }
    return check_model_action_body(resp.body, out_error, "unload");
}

nlohmann::json LlamaProvider::build_chat_request(
    const std::vector<nlohmann::json>& messages,
    const nlohmann::json& tools,
    const std::string& model,
    const std::string& reasoning_effort
) const {
    auto req = Provider::build_chat_request(messages, tools, model, reasoning_effort);
    req["return_progress"] = true;
    return req;
}

nlohmann::json LlamaProvider::build_compaction_request(
    const std::vector<nlohmann::json>& summarize_messages,
    const nlohmann::json& tools,
    const std::string& model,
    const std::string& reasoning_effort
) const {
    auto req = Provider::build_compaction_request(summarize_messages, tools, model, reasoning_effort);
    req["return_progress"] = true;
    return req;
}

void LlamaProvider::parse_provider_chunk(
    const nlohmann::json& chunk,
    const ProviderStreamCallbacks& callbacks,
    ChatStreamResult& result
) const {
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
    if (callbacks.on_token_sample &&
        chunk.contains("choices") && chunk["choices"].is_array() && !chunk["choices"].empty()) {
        const auto& choice = chunk["choices"][0];
        if (choice.is_object() && choice.contains("logprobs") && choice["logprobs"].is_object()) {
            const auto& lp = choice["logprobs"];
            if (lp.contains("content") && lp["content"].is_array()) {
                for (const auto& entry : lp["content"]) {
                    if (!entry.is_object()) continue;
                    TokenSampleEvent ev;
                    if (entry.contains("token") && entry["token"].is_string()) {
                        ev.chosen_token = entry["token"].get<std::string>();
                    }
                    if (entry.contains("prob") && entry["prob"].is_number()) {
                        ev.chosen_prob = std::clamp(entry["prob"].get<double>(), 0.0, 1.0);
                        ev.chosen_logprob = ev.chosen_prob > 0.0 ? std::log(ev.chosen_prob) : -100.0;
                    } else if (entry.contains("logprob") && entry["logprob"].is_number()) {
                        ev.chosen_logprob = entry["logprob"].get<double>();
                        ev.chosen_prob = std::clamp(std::exp(ev.chosen_logprob), 0.0, 1.0);
                    }
                    const char* top_key = entry.contains("top_logprobs") ? "top_logprobs"
                                        : (entry.contains("top_probs") ? "top_probs" : nullptr);
                    if (top_key && entry[top_key].is_array()) {
                        for (const auto& cand : entry[top_key]) {
                            if (!cand.is_object()) continue;
                            TokenCandidateProb cp;
                            if (cand.contains("token") && cand["token"].is_string()) {
                                cp.token = cand["token"].get<std::string>();
                            }
                            if (cand.contains("prob") && cand["prob"].is_number()) {
                                cp.prob = std::clamp(cand["prob"].get<double>(), 0.0, 1.0);
                                cp.logprob = cp.prob > 0.0 ? std::log(cp.prob) : -100.0;
                            } else if (cand.contains("logprob") && cand["logprob"].is_number()) {
                                cp.logprob = cand["logprob"].get<double>();
                                cp.prob = std::clamp(std::exp(cp.logprob), 0.0, 1.0);
                            }
                            ev.top_candidates.push_back(std::move(cp));
                        }
                    }
                    callbacks.on_token_sample(ev);
                }
            }
        }
    }
}

bool LlamaProvider::is_context_exceeded_error(const HttpResponse& resp, int* out_server_ctx) const {
    if (out_server_ctx) *out_server_ctx = 0;
    if (resp.status != 400 || resp.body.find("exceed_context_size_error") == std::string::npos) {
        return false;
    }
    if (out_server_ctx) {
        try {
            auto ej = nlohmann::json::parse(resp.body);
            if (ej.contains("error") && ej["error"].contains("n_ctx") && ej["error"]["n_ctx"].is_number_integer()) {
                *out_server_ctx = ej["error"]["n_ctx"].get<int>();
            }
        } catch (...) {}
    }
    return true;
}

bool LlamaProvider::is_vision_unsupported_error(const HttpResponse& resp) const {
    return Provider::is_vision_unsupported_error(resp) ||
           resp.body.find("mmproj") != std::string::npos;
}

} // namespace ciel
