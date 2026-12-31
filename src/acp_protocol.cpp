#include "acp_protocol.hpp"

#include <utility>

namespace ciel {

nlohmann::json make_request(const nlohmann::json& id,
                            const std::string& method,
                            const nlohmann::json& params) {
    nlohmann::json j = nlohmann::json::object();
    j["jsonrpc"] = "2.0";
    j["id"] = id;
    j["method"] = method;
    // Omit null AND empty-object params (nothing to send).
    if (!(params.is_null() || (params.is_object() && params.empty()))) {
        j["params"] = params;
    }
    return j;
}

nlohmann::json make_response(const nlohmann::json& id, const nlohmann::json& result) {
    nlohmann::json j = nlohmann::json::object();
    j["jsonrpc"] = "2.0";
    j["id"] = id;
    j["result"] = result;
    return j;
}

nlohmann::json make_error_response(const nlohmann::json& id,
                                   int code,
                                   const std::string& message,
                                   const nlohmann::json& data) {
    nlohmann::json j = nlohmann::json::object();
    j["jsonrpc"] = "2.0";
    j["id"] = id;
    j["error"] = nlohmann::json{
        {"code", code},
        {"message", message},
    };
    if (!data.is_null()) {
        j["error"]["data"] = data;
    }
    return j;
}

nlohmann::json make_notification(const std::string& method, const nlohmann::json& params) {
    nlohmann::json j = nlohmann::json::object();
    j["jsonrpc"] = "2.0";
    j["method"] = method;
    if (!(params.is_null() || (params.is_object() && params.empty()))) {
        j["params"] = params;
    }
    return j;
}

AcpParsedMessage parse_message(std::string_view line) {
    AcpParsedMessage parsed;
    // Tolerate a trailing carriage return from clients that emit \r\n.
    while (!line.empty() && (line.back() == '\n' || line.back() == '\r')) {
        line.remove_suffix(1);
    }
    if (line.empty()) {
        parsed.error_code = acp_error::kInvalidRequest;
        parsed.error_message = "Empty message";
        return parsed;
    }
    nlohmann::json j;
    try {
        j = nlohmann::json::parse(line);
    } catch (const nlohmann::json::exception&) {
        parsed.error_code = acp_error::kParseError;
        parsed.error_message = "Parse error";
        return parsed;
    }
    if (!j.is_object()) {
        parsed.error_code = acp_error::kInvalidRequest;
        parsed.error_message = "Invalid Request: message must be a JSON object";
        return parsed;
    }
    if (j.contains("jsonrpc") && !(j["jsonrpc"].is_string() && j["jsonrpc"] == "2.0")) {
        parsed.error_code = acp_error::kInvalidRequest;
        parsed.error_message = "Invalid Request: jsonrpc must be \"2.0\"";
        return parsed;
    }
    parsed.ok = true;
    parsed.message = std::move(j);
    return parsed;
}

namespace {

nlohmann::json content_block(const std::string& type, const std::string& text) {
    return nlohmann::json{
        {"type", type},
        {"text", text},
    };
}

} // namespace

nlohmann::json acp_agent_message_chunk(const std::string& text) {
    return nlohmann::json{
        {"sessionUpdate", "agent_message_chunk"},
        {"content", content_block("text", text)},
    };
}

nlohmann::json acp_agent_thought_chunk(const std::string& text) {
    return nlohmann::json{
        {"sessionUpdate", "agent_thought_chunk"},
        {"content", content_block("text", text)},
    };
}

nlohmann::json acp_tool_call(const std::string& tool_call_id,
                             const std::string& title,
                             const std::string& kind,
                             const std::string& status,
                             const nlohmann::json& raw_input) {
    nlohmann::json j = nlohmann::json{
        {"sessionUpdate", "tool_call"},
        {"toolCallId", tool_call_id},
        {"title", title},
        {"kind", kind.empty() ? std::string("other") : kind},
        {"status", status},
    };
    if (!raw_input.is_null()) {
        j["rawInput"] = raw_input;
    }
    return j;
}

nlohmann::json acp_tool_call_update(const std::string& tool_call_id,
                                    const std::string& status,
                                    const nlohmann::json& content,
                                    const nlohmann::json& raw_output,
                                    const std::string& title,
                                    const std::string& kind,
                                    const nlohmann::json& raw_input) {
    nlohmann::json j = nlohmann::json{
        {"sessionUpdate", "tool_call_update"},
        {"toolCallId", tool_call_id},
    };
    if (!status.empty()) {
        j["status"] = status;
    }
    if (!title.empty()) {
        j["title"] = title;
    }
    if (!kind.empty()) {
        j["kind"] = kind;
    }
    if (!raw_input.is_null()) {
        j["rawInput"] = raw_input;
    }
    if (!content.is_null()) {
        j["content"] = content;
    }
    if (!raw_output.is_null()) {
        j["rawOutput"] = raw_output;
    }
    return j;
}

nlohmann::json acp_plan(const std::vector<nlohmann::json>& entries) {
    nlohmann::json j = nlohmann::json{
        {"sessionUpdate", "plan"},
    };
    j["entries"] = entries;
    return j;
}

nlohmann::json acp_agent_profile_to_json(const AcpAgentProfile& profile) {
    nlohmann::json j = nlohmann::json::object();
    j["id"] = profile.id;
    j["name"] = profile.name;
    j["command"] = profile.command;
    j["args"] = profile.args;
    nlohmann::json env_obj = nlohmann::json::object();
    for (const auto& [key, value] : profile.env) {
        env_obj[key] = value;
    }
    j["env"] = std::move(env_obj);
    j["enabled"] = profile.enabled;
    j["auto_approve_outside_workspace"] = profile.auto_approve_outside_workspace;
    return j;
}

bool acp_agent_profile_from_json(const nlohmann::json& j, AcpAgentProfile& out) {
    if (!j.is_object()) return false;
    if (!j.contains("id") || !j["id"].is_string() || j["id"].get<std::string>().empty()) {
        return false;
    }
    if (!j.contains("command") || !j["command"].is_string() || j["command"].get<std::string>().empty()) {
        return false;
    }
    out = AcpAgentProfile{};
    out.id = j["id"].get<std::string>();
    out.command = j["command"].get<std::string>();
    if (j.contains("name") && j["name"].is_string()) {
        out.name = j["name"].get<std::string>();
    }
    if (j.contains("args") && j["args"].is_array()) {
        for (const auto& arg : j["args"]) {
            if (arg.is_string()) {
                out.args.push_back(arg.get<std::string>());
            }
        }
    }
    if (j.contains("env") && j["env"].is_object()) {
        for (auto it = j["env"].begin(); it != j["env"].end(); ++it) {
            if (it.value().is_string()) {
                out.env[it.key()] = it.value().get<std::string>();
            }
        }
    }
    if (j.contains("enabled") && j["enabled"].is_boolean()) {
        out.enabled = j["enabled"].get<bool>();
    }
    if (j.contains("auto_approve_outside_workspace") && j["auto_approve_outside_workspace"].is_boolean()) {
        out.auto_approve_outside_workspace = j["auto_approve_outside_workspace"].get<bool>();
    }
    return true;
}

} // namespace ciel