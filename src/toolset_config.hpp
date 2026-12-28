#pragma once

#include <nlohmann/json.hpp>
#include <string>
#include <string_view>
#include <vector>

namespace ciel {

enum class ToolsetAuthMode {
    None,
    Bearer,
    OAuth
};

struct ToolsetConfig {
    std::string name;
    std::string url;
    std::string description;
    bool enabled = true;
    ToolsetAuthMode auth_mode = ToolsetAuthMode::OAuth;
    std::string bearer_token;
    std::vector<std::string> headers;
    std::string oauth_client_id;
    std::string oauth_client_secret;
    std::string oauth_scope;
    int oauth_redirect_port = 0; // 0 = ephemeral loopback port

    bool operator==(const ToolsetConfig& other) const = default;
};

[[nodiscard]] std::string toolset_auth_mode_to_string(ToolsetAuthMode mode);
[[nodiscard]] ToolsetAuthMode toolset_auth_mode_from_string(std::string_view raw);

[[nodiscard]] nlohmann::json toolset_config_to_json(const ToolsetConfig& cfg);
[[nodiscard]] bool toolset_config_from_json(const nlohmann::json& j, ToolsetConfig& out);

} // namespace ciel
