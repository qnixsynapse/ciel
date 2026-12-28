#include "toolset_config.hpp"

#include <cctype>

namespace ciel {

namespace {

std::string lower_copy(std::string_view s) {
    std::string out(s);
    for (char& ch : out) {
        ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    }
    return out;
}

} // namespace

std::string toolset_auth_mode_to_string(ToolsetAuthMode mode) {
    switch (mode) {
        case ToolsetAuthMode::None:
            return "none";
        case ToolsetAuthMode::Bearer:
            return "bearer";
        case ToolsetAuthMode::OAuth:
        default:
            return "oauth";
    }
}

ToolsetAuthMode toolset_auth_mode_from_string(std::string_view raw) {
    const std::string low = lower_copy(raw);
    if (low == "none") return ToolsetAuthMode::None;
    if (low == "bearer") return ToolsetAuthMode::Bearer;
    return ToolsetAuthMode::OAuth;
}

nlohmann::json toolset_config_to_json(const ToolsetConfig& cfg) {
    nlohmann::json j = {
        {"name", cfg.name},
        {"url", cfg.url},
        {"description", cfg.description},
        {"enabled", cfg.enabled},
        {"auth_mode", toolset_auth_mode_to_string(cfg.auth_mode)},
    };
    if (!cfg.bearer_token.empty()) j["bearer_token"] = cfg.bearer_token;
    if (!cfg.headers.empty()) j["headers"] = cfg.headers;
    if (!cfg.oauth_client_id.empty()) j["oauth_client_id"] = cfg.oauth_client_id;
    if (!cfg.oauth_client_secret.empty()) j["oauth_client_secret"] = cfg.oauth_client_secret;
    if (!cfg.oauth_scope.empty()) j["oauth_scope"] = cfg.oauth_scope;
    if (cfg.oauth_redirect_port > 0) j["oauth_redirect_port"] = cfg.oauth_redirect_port;
    return j;
}

bool toolset_config_from_json(const nlohmann::json& j, ToolsetConfig& out) {
    if (!j.is_object()) return false;
    ToolsetConfig cfg;
    cfg.name = j.value("name", "");
    cfg.url = j.value("url", "");
    if (cfg.name.empty() || cfg.url.empty()) return false;
    cfg.description = j.value("description", "");
    cfg.enabled = j.value("enabled", true);
    cfg.auth_mode = toolset_auth_mode_from_string(j.value("auth_mode", "oauth"));
    cfg.bearer_token = j.value("bearer_token", "");
    if (j.contains("headers") && j["headers"].is_array()) {
        for (const auto& h : j["headers"]) {
            if (h.is_string()) {
                cfg.headers.push_back(h.get<std::string>());
            }
        }
    }
    cfg.oauth_client_id = j.value("oauth_client_id", "");
    cfg.oauth_client_secret = j.value("oauth_client_secret", "");
    cfg.oauth_scope = j.value("oauth_scope", "");
    cfg.oauth_redirect_port = j.value("oauth_redirect_port", 0);
    if (cfg.oauth_redirect_port < 0 || cfg.oauth_redirect_port > 65535) {
        cfg.oauth_redirect_port = 0;
    }
    out = std::move(cfg);
    return true;
}

} // namespace ciel
