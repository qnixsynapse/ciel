#pragma once

// Agent Client Protocol (ACP): JSON-RPC 2.0 over newline-delimited stdio.
// Qt-free shared helpers used by the `ciel` ACP server and the Studio ACP client.

#include <nlohmann/json.hpp>

#include <map>
#include <optional>
#include <string>
#include <vector>

namespace ciel {

inline constexpr int kAcpProtocolVersion = 1;

// Standard JSON-RPC 2.0 error codes.
namespace acp_error {
inline constexpr int kParseError = -32700;
inline constexpr int kInvalidRequest = -32600;
inline constexpr int kMethodNotFound = -32601;
inline constexpr int kInvalidParams = -32602;
inline constexpr int kInternalError = -32603;
} // namespace acp_error

// A JSON-RPC 2.0 request. `id` may be an integer or a string.
[[nodiscard]] nlohmann::json make_request(const nlohmann::json& id,
                                          const std::string& method,
                                          const nlohmann::json& params = nlohmann::json::object());

// A JSON-RPC 2.0 success response.
[[nodiscard]] nlohmann::json make_response(const nlohmann::json& id, const nlohmann::json& result);

// A JSON-RPC 2.0 error response. `data` defaults to null.
[[nodiscard]] nlohmann::json make_error_response(const nlohmann::json& id,
                                                 int code,
                                                 const std::string& message,
                                                 const nlohmann::json& data = nullptr);

// A JSON-RPC 2.0 notification (no id).
[[nodiscard]] nlohmann::json make_notification(const std::string& method,
                                               const nlohmann::json& params = nlohmann::json::object());

struct AcpParsedMessage {
    bool ok = false;         // true when the line parsed into a valid JSON object message
    nlohmann::json message;  // parsed message (valid only when ok)
    int error_code = 0;      // JSON-RPC error code when !ok
    std::string error_message;
};

// Parses one newline-delimited JSON-RPC message. Returns a structured error
// (ParseError / InvalidRequest) instead of throwing.
[[nodiscard]] AcpParsedMessage parse_message(std::string_view line);

// Builds the inner `update` payload of a `session/update` notification.
[[nodiscard]] nlohmann::json acp_agent_message_chunk(const std::string& text);
[[nodiscard]] nlohmann::json acp_agent_thought_chunk(const std::string& text);
[[nodiscard]] nlohmann::json acp_tool_call(const std::string& tool_call_id,
                                           const std::string& title,
                                           const std::string& kind,
                                           const std::string& status,
                                           const nlohmann::json& raw_input = nullptr);
[[nodiscard]] nlohmann::json acp_tool_call_update(const std::string& tool_call_id,
                                                  const std::string& status,
                                                  const nlohmann::json& content = nullptr,
                                                  const nlohmann::json& raw_output = nullptr,
                                                  const std::string& title = "",
                                                  const std::string& kind = "",
                                                  const nlohmann::json& raw_input = nullptr);
[[nodiscard]] nlohmann::json acp_plan(const std::vector<nlohmann::json>& entries);

// External agent profile (Studio settings persistence + launch configuration).
struct AcpAgentProfile {
    std::string id;      // stable profile id (generated when empty)
    std::string name;    // display name
    std::string command; // executable to spawn (e.g. "ciel")
    std::vector<std::string> args;
    std::map<std::string, std::string> env;
    bool enabled = true;
    bool auto_approve_outside_workspace = false;

    bool operator==(const AcpAgentProfile& other) const = default;
};

[[nodiscard]] nlohmann::json acp_agent_profile_to_json(const AcpAgentProfile& profile);
// Returns false when required fields (id, command) are missing or malformed.
[[nodiscard]] bool acp_agent_profile_from_json(const nlohmann::json& j, AcpAgentProfile& out);

} // namespace ciel