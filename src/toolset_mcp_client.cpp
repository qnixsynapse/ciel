#include "toolset_mcp_client.hpp"

#include <cctype>
#include <sstream>

namespace ciel {

using json = nlohmann::json;

namespace {

std::string flatten_mcp_content(const json& result) {
    if (!result.is_object()) {
        return result.dump();
    }
    if (result.contains("content") && result["content"].is_array()) {
        std::ostringstream oss;
        bool first = true;
        for (const auto& block : result["content"]) {
            if (!block.is_object()) continue;
            const std::string type = block.value("type", "");
            std::string piece;
            if (type == "text") {
                piece = block.value("text", "");
            } else if (type == "resource" && block.contains("resource") && block["resource"].is_object()) {
                const auto& r = block["resource"];
                if (r.contains("text") && r["text"].is_string()) {
                    piece = r["text"].get<std::string>();
                } else {
                    piece = "[resource: " + r.value("uri", "unknown") + "]";
                }
            } else if (type == "image") {
                piece = "[image omitted (" + block.value("mimeType", "image/*") + ")]";
            } else if (type == "audio") {
                piece = "[audio omitted (" + block.value("mimeType", "audio/*") + ")]";
            } else {
                piece = block.dump();
            }
            if (!piece.empty()) {
                if (!first) oss << '\n';
                oss << piece;
                first = false;
            }
        }
        return oss.str();
    }
    if (result.contains("structuredContent")) {
        return result["structuredContent"].dump(2);
    }
    return result.dump();
}

} // namespace

std::string sanitize_toolset_identifier(const std::string& raw) {
    std::string out;
    out.reserve(raw.size());
    for (unsigned char c : raw) {
        if (std::isalnum(c) || c == '_' || c == '-') {
            out.push_back(static_cast<char>(c));
        } else {
            out.push_back('_');
        }
    }
    if (out.empty()) out = "toolset";
    return out;
}

std::string make_qualified_mcp_tool_name(const std::string& toolset_name, const std::string& tool_name) {
    std::string qualified = "toolset__" + sanitize_toolset_identifier(toolset_name) + "__" + sanitize_toolset_identifier(tool_name);
    // OpenAI function names are typically capped at 64 chars.
    if (qualified.size() > 64) {
        qualified.resize(64);
    }
    return qualified;
}

json McpToolInfo::to_openai_tool() const {
    json params = input_schema;
    if (!params.is_object()) {
        params = json{{"type", "object"}, {"properties", json::object()}};
    } else if (!params.contains("type")) {
        params["type"] = "object";
    }
    return json{
        {"type", "function"},
        {"function", {
            {"name", qualified_name},
            {"description", description},
            {"parameters", params}
        }}
    };
}

McpClient::McpClient(std::string toolset_name, std::string endpoint_url)
    : toolset_name_(std::move(toolset_name)), endpoint_url_(std::move(endpoint_url)) {}

void McpClient::set_bearer_token(std::string token) {
    std::lock_guard<std::mutex> lock(mu_);
    bearer_token_ = std::move(token);
    apply_headers_locked();
}

void McpClient::set_extra_headers(std::vector<std::string> headers) {
    std::lock_guard<std::mutex> lock(mu_);
    extra_headers_ = std::move(headers);
    apply_headers_locked();
}

std::string McpClient::session_id() const {
    std::lock_guard<std::mutex> lock(mu_);
    return session_id_;
}

void McpClient::apply_headers_locked() {
    http_.set_bearer_token(bearer_token_);
    std::vector<std::string> combined = extra_headers_;
    if (!session_id_.empty()) {
        combined.push_back("Mcp-Session-Id: " + session_id_);
    }
    http_.set_extra_headers(std::move(combined));
}

bool McpClient::send_rpc(
    const std::string& method,
    const json& params,
    bool is_notification,
    json& out_rpc_response,
    long timeout_ms,
    const std::function<bool()>& should_cancel,
    std::string* out_error,
    long* out_status,
    std::string* out_www_authenticate
) {
    int req_id = 0;
    json payload = {
        {"jsonrpc", "2.0"},
        {"method", method},
    };
    if (!is_notification) {
        std::lock_guard<std::mutex> lock(mu_);
        req_id = next_id_++;
        payload["id"] = req_id;
    }
    if (!params.is_null()) {
        payload["params"] = params;
    }

    json sse_match;
    bool got_sse_match = false;
    HttpResponse resp = http_.post_json_or_sse(
        endpoint_url_,
        payload.dump(),
        [&](const std::string& data) {
            if (is_notification || got_sse_match || data.empty() || data == "[DONE]") return;
            json msg = json::parse(data, nullptr, false);
            if (msg.is_discarded() || !msg.is_object()) return;
            if (msg.contains("id") && msg["id"].is_number_integer() && msg["id"].get<int>() == req_id) {
                sse_match = std::move(msg);
                got_sse_match = true;
            } else if (!msg.contains("method") && (msg.contains("result") || msg.contains("error"))) {
                sse_match = std::move(msg);
                got_sse_match = true;
            }
        },
        should_cancel,
        timeout_ms
    );

    if (out_status) *out_status = resp.status;
    if (out_www_authenticate) *out_www_authenticate = resp.header("www-authenticate");

    const std::string new_sid = resp.header("mcp-session-id");
    if (!new_sid.empty()) {
        std::lock_guard<std::mutex> lock(mu_);
        if (session_id_ != new_sid) {
            session_id_ = new_sid;
            apply_headers_locked();
        }
    }

    if (!resp.ok()) {
        if (out_error) {
            *out_error = "MCP " + method + " failed (HTTP " + std::to_string(resp.status) + ")" +
                         (resp.error.empty() ? "" : (": " + resp.error)) +
                         (resp.body.empty() ? "" : (" — " + resp.body));
        }
        return false;
    }
    if (is_notification) {
        return true;
    }
    if (got_sse_match) {
        out_rpc_response = std::move(sse_match);
    } else {
        json parsed = json::parse(resp.body, nullptr, false);
        if (parsed.is_discarded() || !parsed.is_object()) {
            if (out_error) *out_error = "MCP " + method + " returned invalid JSON response";
            return false;
        }
        out_rpc_response = std::move(parsed);
    }
    if (out_rpc_response.contains("error") && out_rpc_response["error"].is_object()) {
        if (out_error) {
            const auto& e = out_rpc_response["error"];
            *out_error = "MCP error " + std::to_string(e.value("code", -1)) + ": " + e.value("message", "unknown error");
        }
        return false;
    }
    return true;
}

bool McpClient::initialize(
    long timeout_ms,
    const std::function<bool()>& should_cancel,
    std::string* out_error,
    long* out_status,
    std::string* out_www_authenticate
) {
    json params = {
        {"protocolVersion", "2025-03-26"},
        {"capabilities", json::object()},
        {"clientInfo", {
            {"name", "ciel"},
            {"version", "0.1.0"}
        }}
    };
    json rpc_resp;
    if (!send_rpc("initialize", params, /*is_notification=*/false, rpc_resp, timeout_ms, should_cancel, out_error, out_status, out_www_authenticate)) {
        return false;
    }
    initialized_ = true;

    // Best-effort notification per MCP spec; ignore non-fatal errors from minimal servers.
    json unused;
    send_rpc("notifications/initialized", json::object(), /*is_notification=*/true, unused, 5000, should_cancel, nullptr, nullptr, nullptr);
    return true;
}

bool McpClient::list_tools(
    std::vector<McpToolInfo>& out_tools,
    long timeout_ms,
    const std::function<bool()>& should_cancel,
    std::string* out_error,
    long* out_status,
    std::string* out_www_authenticate
) {
    out_tools.clear();
    std::string cursor;
    for (int page = 0; page < 20; ++page) {
        json params = json::object();
        if (!cursor.empty()) {
            params["cursor"] = cursor;
        }
        json rpc_resp;
        if (!send_rpc("tools/list", params, /*is_notification=*/false, rpc_resp, timeout_ms, should_cancel, out_error, out_status, out_www_authenticate)) {
            return false;
        }
        const json result = rpc_resp.value("result", json::object());
        if (result.contains("tools") && result["tools"].is_array()) {
            for (const auto& t : result["tools"]) {
                if (!t.is_object()) continue;
                std::string name = t.value("name", "");
                if (name.empty()) continue;
                McpToolInfo info;
                info.toolset_name = toolset_name_;
                info.name = name;
                info.qualified_name = make_qualified_mcp_tool_name(toolset_name_, name);
                info.description = t.value("description", "");
                if (t.contains("inputSchema") && t["inputSchema"].is_object()) {
                    info.input_schema = t["inputSchema"];
                } else if (t.contains("parameters") && t["parameters"].is_object()) {
                    info.input_schema = t["parameters"];
                }
                out_tools.push_back(std::move(info));
            }
        }
        cursor = result.value("nextCursor", "");
        if (cursor.empty()) {
            break;
        }
    }
    return true;
}

bool McpClient::call_tool(
    const std::string& tool_name,
    const json& arguments,
    McpCallResult& out_result,
    long timeout_ms,
    const std::function<bool()>& should_cancel
) {
    out_result = McpCallResult{};
    json params = {
        {"name", tool_name},
        {"arguments", arguments.is_object() ? arguments : json::object()}
    };
    json rpc_resp;
    if (!send_rpc("tools/call", params, /*is_notification=*/false, rpc_resp, timeout_ms, should_cancel,
                  &out_result.error, &out_result.status_code, &out_result.www_authenticate)) {
        out_result.ok = false;
        out_result.is_error = true;
        return false;
    }
    out_result.raw_result = rpc_resp.value("result", json::object());
    out_result.is_error = out_result.raw_result.value("isError", false);
    out_result.ok = !out_result.is_error;
    out_result.text = flatten_mcp_content(out_result.raw_result);
    if (out_result.is_error && out_result.error.empty()) {
        out_result.error = out_result.text;
    }
    return out_result.ok;
}

void McpClient::close() {
    std::string sid;
    {
        std::lock_guard<std::mutex> lock(mu_);
        sid = session_id_;
        session_id_.clear();
        initialized_ = false;
    }
    if (!sid.empty()) {
        http_.http_delete(endpoint_url_, 5000);
    }
}

} // namespace ciel
