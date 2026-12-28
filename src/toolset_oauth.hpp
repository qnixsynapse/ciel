#pragma once

#include "http_client.hpp"
#include "toolset_config.hpp"

#include <cstdint>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

namespace ciel {

struct PkceChallenge {
    std::string code_verifier;
    std::string code_challenge;
    std::string state;
};

struct WwwAuthenticateChallenge {
    std::string scheme;
    std::string resource_metadata;
    std::string scope;
    std::string error;
    std::string error_description;
};

struct ProtectedResourceMetadata {
    std::string resource;
    std::vector<std::string> authorization_servers;
    std::vector<std::string> scopes_supported;
};

struct AuthServerMetadata {
    std::string issuer;
    std::string authorization_endpoint;
    std::string token_endpoint;
    std::string registration_endpoint;
    std::vector<std::string> scopes_supported;
    std::vector<std::string> code_challenge_methods_supported;
};

struct OAuthTokenSet {
    std::string access_token;
    std::string token_type = "Bearer";
    std::string refresh_token;
    std::string scope;
    std::int64_t expires_at_epoch = 0; // Unix epoch seconds; 0 = unknown / non-expiring
    std::string client_id;
    std::string client_secret;
    std::string token_endpoint;
    std::string resource_url;

    [[nodiscard]] bool is_expired(std::int64_t leeway_sec = 60, std::int64_t now_epoch = 0) const;
};

enum class OAuthStatus {
    Discovering,
    Registering,
    AwaitingBrowser,
    ExchangingToken,
    Refreshing,
    Authenticated,
    Failed,
    Cancelled
};

struct OAuthCallbacks {
    std::function<void(const std::string& authorize_url)> on_authorize_url;
    std::function<void(OAuthStatus status, const std::string& detail)> on_status;
    std::function<bool()> should_cancel;
};

// Encoding & PKCE helpers (OpenSSL CSPRNG + SHA-256)
[[nodiscard]] std::string base64url_encode(const std::string& raw);
[[nodiscard]] std::string url_encode(const std::string& value);
[[nodiscard]] std::string url_decode(const std::string& value);
[[nodiscard]] std::string compute_s256_challenge(const std::string& code_verifier);
[[nodiscard]] PkceChallenge generate_pkce_challenge();
[[nodiscard]] std::string default_toolset_auth_dir();
[[nodiscard]] std::string hash_toolset_auth_key(const std::string& server_name, const std::string& server_url);

// Header & metadata helpers
[[nodiscard]] WwwAuthenticateChallenge parse_www_authenticate(const std::string& header_value);
[[nodiscard]] std::string build_authorization_url(
    const AuthServerMetadata& as_meta,
    const std::string& client_id,
    const std::string& redirect_uri,
    const PkceChallenge& pkce,
    const std::string& scope,
    const std::string& resource_url
);
[[nodiscard]] std::string build_token_exchange_form(
    const std::string& code,
    const std::string& redirect_uri,
    const std::string& client_id,
    const std::string& client_secret,
    const std::string& code_verifier,
    const std::string& resource_url
);
[[nodiscard]] std::string build_refresh_token_form(
    const std::string& refresh_token,
    const std::string& client_id,
    const std::string& client_secret,
    const std::string& resource_url
);

class OAuthTokenStore {
public:
    explicit OAuthTokenStore(std::string auth_dir = "");

    [[nodiscard]] std::string auth_dir() const { return auth_dir_; }
    [[nodiscard]] std::string token_path(const std::string& server_name, const std::string& server_url) const;
    [[nodiscard]] std::optional<OAuthTokenSet> load(const std::string& server_name, const std::string& server_url) const;
    bool save(const std::string& server_name, const std::string& server_url, const OAuthTokenSet& token) const;
    bool remove(const std::string& server_name, const std::string& server_url) const;

private:
    std::string auth_dir_;
    mutable std::mutex mu_;
};

class OAuthManager {
public:
    explicit OAuthManager(std::string auth_dir = "");

    [[nodiscard]] OAuthTokenStore& store() { return store_; }
    [[nodiscard]] const OAuthTokenStore& store() const { return store_; }

    // RFC 9728 Protected Resource Metadata discovery
    bool discover_protected_resource(
        HttpClient& http,
        const std::string& resource_url,
        const std::string& www_authenticate_header,
        ProtectedResourceMetadata& out_meta,
        std::string* out_error = nullptr
    ) const;

    // RFC 8414 / OIDC Discovery Authorization Server Metadata
    bool discover_auth_server(
        HttpClient& http,
        const std::string& issuer_url,
        AuthServerMetadata& out_meta,
        std::string* out_error = nullptr
    ) const;

    // RFC 7591 Dynamic Client Registration
    bool register_dynamic_client(
        HttpClient& http,
        const std::string& registration_endpoint,
        const std::string& redirect_uri,
        const std::string& client_name,
        std::string& out_client_id,
        std::string& out_client_secret,
        std::string* out_error = nullptr
    ) const;

    // Full MCP OAuth 2.1 authorization flow (loopback redirect + PKCE S256 + RFC 8707 resource)
    bool authorize(
        const ToolsetConfig& cfg,
        const std::string& www_authenticate_header,
        const OAuthCallbacks& callbacks,
        OAuthTokenSet& out_token,
        std::string* out_error = nullptr,
        int redirect_timeout_sec = 300
    );

    // Returns a valid cached access token, refreshing transparently when expired/near-expiry.
    bool get_valid_access_token(
        const ToolsetConfig& cfg,
        const OAuthCallbacks& callbacks,
        std::string& out_access_token,
        std::string* out_error = nullptr
    );

    // Forces a token refresh using the stored refresh_token.
    bool refresh_token(
        const ToolsetConfig& cfg,
        const OAuthTokenSet& existing,
        const OAuthCallbacks& callbacks,
        OAuthTokenSet& out_token,
        std::string* out_error = nullptr
    );

private:
    OAuthTokenStore store_;
};

} // namespace ciel
