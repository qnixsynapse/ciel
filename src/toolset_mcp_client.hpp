#pragma once

#include "http_client.hpp"

#include <functional>
#include <mutex>
#include <nlohmann/json.hpp>
#include <string>
#include <vector>

namespace ciel {

struct McpToolInfo {
    std::string toolset_name;
    std::string name;           // raw MCP tool name
    std::string qualified_name; // OpenAI function name: toolset__<sanitized>__<tool>
    std::string description;
    nlohmann::json input_schema = nlohmann::json{{"type", "object"}, {"properties", nlohmann::json::object()}};

    [[nodiscard]] nlohmann::json to_openai_tool() const;
};

struct McpCallResult {
    bool ok = false;
    bool is_error = false;
    std::string text;
    nlohmann::json raw_result;
    std::string error;
    long status_code = 0;
    std::string www_authenticate;
};

[[nodiscard]] std::string sanitize_toolset_identifier(const std::string& raw);
[[nodiscard]] std::string make_qualified_mcp_tool_name(const std::string& toolset_name, const std::string& tool_name);

class McpClient {
public:
    McpClient(std::string toolset_name, std::string endpoint_url);

    void set_bearer_token(std::string token);
    void set_extra_headers(std::vector<std::string> headers);

    [[nodiscard]] const std::string& toolset_name() const noexcept { return toolset_name_; }
    [[nodiscard]] const std::string& endpoint_url() const noexcept { return endpoint_url_; }
    [[nodiscard]] std::string session_id() const;
    [[nodiscard]] bool is_initialized() const noexcept { return initialized_; }

    bool initialize(
        long timeout_ms = 15000,
        const std::function<bool()>& should_cancel = nullptr,
        std::string* out_error = nullptr,
        long* out_status = nullptr,
        std::string* out_www_authenticate = nullptr
    );

    bool list_tools(
        std::vector<McpToolInfo>& out_tools,
        long timeout_ms = 15000,
        const std::function<bool()>& should_cancel = nullptr,
        std::string* out_error = nullptr,
        long* out_status = nullptr,
        std::string* out_www_authenticate = nullptr
    );

    bool call_tool(
        const std::string& tool_name,
        const nlohmann::json& arguments,
        McpCallResult& out_result,
        long timeout_ms = 60000,
        const std::function<bool()>& should_cancel = nullptr
    );

    void close();

private:
    bool send_rpc(
        const std::string& method,
        const nlohmann::json& params,
        bool is_notification,
        nlohmann::json& out_rpc_response,
        long timeout_ms,
        const std::function<bool()>& should_cancel,
        std::string* out_error,
        long* out_status,
        std::string* out_www_authenticate
    );

    void apply_headers_locked();

    std::string toolset_name_;
    std::string endpoint_url_;
    HttpClient http_;

    mutable std::mutex mu_;
    std::string bearer_token_;
    std::vector<std::string> extra_headers_;
    std::string session_id_;
    bool initialized_ = false;
    int next_id_ = 1;
};

} // namespace ciel
