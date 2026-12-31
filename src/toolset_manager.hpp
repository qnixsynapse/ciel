#pragma once

#include "toolset_config.hpp"
#include "toolset_mcp_client.hpp"
#include "toolset_oauth.hpp"

#include <memory>
#include <mutex>
#include <nlohmann/json.hpp>
#include <string>
#include <unordered_map>
#include <vector>

namespace ciel {

struct ToolsetRuntimeStatus {
    ToolsetConfig config;
    bool connected = false;
    bool authenticated = false;
    size_t tool_count = 0;
    std::string last_error;
};

class ToolsetManager {
public:
    explicit ToolsetManager(std::string auth_dir = "");
    ~ToolsetManager();

    ToolsetManager(const ToolsetManager&) = delete;
    ToolsetManager& operator=(const ToolsetManager&) = delete;

    void set_configs(const std::vector<ToolsetConfig>& configs);
    [[nodiscard]] std::vector<ToolsetConfig> configs() const;
    [[nodiscard]] std::vector<ToolsetRuntimeStatus> statuses() const;

    bool set_enabled(const std::string& name, bool enabled);

    // Authenticates a toolset via OAuth 2.1 (probing endpoint for 401 WWW-Authenticate if needed).
    bool authenticate(
        const std::string& name,
        const OAuthCallbacks& callbacks,
        std::string* out_error = nullptr
    );

    // Connects (initializes MCP session & fetches tools/list) for a single toolset.
    bool connect_toolset(
        const std::string& name,
        const OAuthCallbacks& callbacks,
        std::string* out_error = nullptr
    );

    // Connects all enabled toolsets (best-effort; errors are recorded in status).
    void connect_enabled(const OAuthCallbacks& callbacks = {});

    // Connects only enabled-but-not-yet-connected toolsets. Returns how many
    // toolsets were connected by this call.
    size_t connect_enabled_if_needed(const OAuthCallbacks& callbacks = {});

    void disconnect_all();

    // OpenAI-spec tools array for all enabled & connected toolsets.
    [[nodiscard]] nlohmann::json build_tool_schemas() const;

    // Compact summary of configured/enabled toolsets.
    [[nodiscard]] std::string build_compact_index() const;

    [[nodiscard]] bool has_tool(const std::string& qualified_name) const;
    [[nodiscard]] std::vector<McpToolInfo> list_all_tools() const;

    bool call_tool(
        const std::string& qualified_name,
        const nlohmann::json& arguments,
        const OAuthCallbacks& callbacks,
        McpCallResult& out_result
    );

    // Guard message for unknown tool calls, listing known toolsets/tools.
    [[nodiscard]] std::string format_unknown_tool_error(const std::string& tool_name) const;

    [[nodiscard]] OAuthManager& oauth() { return oauth_; }
    [[nodiscard]] const OAuthManager& oauth() const { return oauth_; }

private:
    struct Entry {
        ToolsetConfig config;
        std::unique_ptr<McpClient> client;
        std::vector<McpToolInfo> tools;
        bool connected = false;
        std::string last_error;
    };

    OAuthManager oauth_;
    mutable std::mutex mu_;
    std::vector<std::string> order_;
    std::unordered_map<std::string, Entry> entries_;
    std::unordered_map<std::string, std::pair<std::string, std::string>> tool_index_;
    void rebuild_tool_index_locked();
    [[nodiscard]] std::string format_unknown_tool_error_locked(const std::string& tool_name) const;
};

} // namespace ciel
