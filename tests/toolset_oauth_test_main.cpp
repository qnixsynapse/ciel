#include "http_client.hpp"
#include "toolset_config.hpp"
#include "toolset_oauth.hpp"

#include <arpa/inet.h>
#include <atomic>
#include <cassert>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <iostream>
#include <netinet/in.h>
#include <nlohmann/json.hpp>
#include <poll.h>
#include <sstream>
#include <string>
#include <sys/socket.h>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>
#include <vector>

namespace fs = std::filesystem;
using json = nlohmann::json;

namespace {

class MockHttpServer {
public:
    using Handler = std::function<void(const std::string& method,
                                       const std::string& target,
                                       const std::string& body,
                                       std::string& out_status,
                                       std::string& out_content_type,
                                       std::vector<std::pair<std::string, std::string>>& out_headers,
                                       std::string& out_body)>;

    explicit MockHttpServer(Handler h) : handler_(std::move(h)) {}
    ~MockHttpServer() { stop(); }

    int start() {
        listen_fd_ = ::socket(AF_INET, SOCK_STREAM, 0);
        assert(listen_fd_ >= 0);
        int opt = 1;
        ::setsockopt(listen_fd_, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        addr.sin_port = 0;
        assert(::bind(listen_fd_, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0);
        assert(::listen(listen_fd_, 8) == 0);

        socklen_t len = sizeof(addr);
        assert(::getsockname(listen_fd_, reinterpret_cast<sockaddr*>(&addr), &len) == 0);
        port_ = ntohs(addr.sin_port);

        thread_ = std::thread([this]() { loop(); });
        return port_;
    }

    void stop() {
        if (stop_.exchange(true)) return;
        if (thread_.joinable()) thread_.join();
        if (listen_fd_ >= 0) {
            ::close(listen_fd_);
            listen_fd_ = -1;
        }
    }

    std::string base_url() const {
        return "http://127.0.0.1:" + std::to_string(port_);
    }

private:
    void loop() {
        while (!stop_.load()) {
            pollfd pfd{};
            pfd.fd = listen_fd_;
            pfd.events = POLLIN;
            int pr = ::poll(&pfd, 1, 50);
            if (pr <= 0) continue;

            int cfd = ::accept(listen_fd_, nullptr, nullptr);
            if (cfd < 0) continue;

            std::string raw;
            char buf[4096];
            size_t header_end = std::string::npos;
            size_t content_len = 0;
            while (true) {
                ssize_t n = ::recv(cfd, buf, sizeof(buf), 0);
                if (n <= 0) break;
                raw.append(buf, static_cast<size_t>(n));
                if (header_end == std::string::npos) {
                    header_end = raw.find("\r\n\r\n");
                    if (header_end != std::string::npos) {
                        std::string hdrs = raw.substr(0, header_end);
                        std::string low = hdrs;
                        for (char& c : low) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
                        auto pos = low.find("content-length:");
                        if (pos != std::string::npos) {
                            auto end = low.find("\r\n", pos);
                            std::string val = low.substr(pos + 15, end - (pos + 15));
                            content_len = static_cast<size_t>(std::strtoul(val.c_str(), nullptr, 10));
                        }
                    }
                }
                if (header_end != std::string::npos && raw.size() >= header_end + 4 + content_len) {
                    break;
                }
            }
            if (header_end == std::string::npos) {
                ::close(cfd);
                continue;
            }
            size_t line_end = raw.find("\r\n");
            std::string req_line = raw.substr(0, line_end);
            size_t sp1 = req_line.find(' ');
            size_t sp2 = req_line.find(' ', sp1 + 1);
            std::string method = req_line.substr(0, sp1);
            std::string target = req_line.substr(sp1 + 1, sp2 - sp1 - 1);
            std::string body = raw.substr(header_end + 4, content_len);

            std::string status = "200 OK";
            std::string content_type = "application/json";
            std::vector<std::pair<std::string, std::string>> headers;
            std::string resp_body;
            handler_(method, target, body, status, content_type, headers, resp_body);

            std::ostringstream oss;
            oss << "HTTP/1.1 " << status << "\r\n"
                << "Content-Type: " << content_type << "\r\n";
            for (const auto& [k, v] : headers) {
                oss << k << ": " << v << "\r\n";
            }
            oss << "Content-Length: " << resp_body.size() << "\r\n"
                << "Connection: close\r\n\r\n"
                << resp_body;
            const std::string out = oss.str();
            size_t sent = 0;
            while (sent < out.size()) {
                ssize_t n = ::send(cfd, out.data() + sent, out.size() - sent, MSG_NOSIGNAL);
                if (n <= 0) break;
                sent += static_cast<size_t>(n);
            }
            ::close(cfd);
        }
    }

    Handler handler_;
    std::atomic<bool> stop_{false};
    std::thread thread_;
    int listen_fd_ = -1;
    int port_ = 0;
};

std::string query_param_from_url(const std::string& url, const std::string& key) {
    auto q = url.find('?');
    if (q == std::string::npos) return {};
    std::string qs = url.substr(q + 1);
    size_t pos = 0;
    while (pos < qs.size()) {
        size_t amp = qs.find('&', pos);
        std::string pair = (amp == std::string::npos) ? qs.substr(pos) : qs.substr(pos, amp - pos);
        size_t eq = pair.find('=');
        if (eq != std::string::npos && ciel::url_decode(pair.substr(0, eq)) == key) {
            return ciel::url_decode(pair.substr(eq + 1));
        }
        if (amp == std::string::npos) break;
        pos = amp + 1;
    }
    return {};
}

void test_toolset_config_roundtrip() {
    ciel::ToolsetConfig cfg;
    assert(cfg.enabled);
    assert(cfg.auth_mode == ciel::ToolsetAuthMode::OAuth);

    cfg.name = "github";
    cfg.url = "https://api.example.com/mcp";
    cfg.description = "GitHub remote MCP";
    cfg.headers = {"X-Test: 1"};
    cfg.oauth_scope = "repo read:org";
    cfg.oauth_redirect_port = 43210;

    json j = ciel::toolset_config_to_json(cfg);
    assert(j["auth_mode"] == "oauth");

    ciel::ToolsetConfig parsed;
    assert(ciel::toolset_config_from_json(j, parsed));
    assert(parsed == cfg);

    // Invalid JSON rejected
    assert(!ciel::toolset_config_from_json(json{{"name", "only"}}, parsed));
}

void test_pkce_and_www_authenticate() {
    // RFC 7636 Appendix B test vector
    const std::string verifier = "dBjftJeZ4CVP-mB92K27uhbUJU1p1r_wW1gFWFOEjXk";
    const std::string expected = "E9Melhoa2OwvFrEMTJguCHaoeK1t8URWbuGJSstw-cM";
    assert(ciel::compute_s256_challenge(verifier) == expected);

    auto pkce = ciel::generate_pkce_challenge();
    assert(pkce.code_verifier.size() >= 43);
    assert(pkce.code_challenge == ciel::compute_s256_challenge(pkce.code_verifier));
    assert(!pkce.state.empty());

    assert(ciel::url_decode(ciel::url_encode("a b/c?d=e&f")) == "a b/c?d=e&f");

    auto ch = ciel::parse_www_authenticate(
        R"(Bearer realm="mcp", resource_metadata="https://mcp.example.com/.well-known/oauth-protected-resource", scope="read write", error=invalid_token)"
    );
    assert(ch.scheme == "Bearer");
    assert(ch.resource_metadata == "https://mcp.example.com/.well-known/oauth-protected-resource");
    assert(ch.scope == "read write");
    assert(ch.error == "invalid_token");
}

void test_token_store_permissions_and_expiry() {
    fs::path tmp = fs::temp_directory_path() / "ciel_toolset_oauth_store_test";
    std::error_code ec;
    fs::remove_all(tmp, ec);

    ciel::OAuthTokenStore store(tmp.string());
    ciel::OAuthTokenSet tok;
    tok.access_token = "access_123";
    tok.refresh_token = "refresh_456";
    tok.expires_at_epoch = 1000;
    tok.client_id = "cid_1";
    tok.token_endpoint = "http://127.0.0.1/token";
    tok.resource_url = "http://127.0.0.1/mcp";

    assert(tok.is_expired(60, 950));
    assert(!tok.is_expired(60, 900));

    assert(store.save("demo", "https://demo.example/mcp", tok));
    struct stat st{};
    const std::string p = store.token_path("demo", "https://demo.example/mcp");
    assert(::stat(p.c_str(), &st) == 0);
    assert((st.st_mode & 0777) == 0600);

    auto loaded = store.load("demo", "https://demo.example/mcp");
    assert(loaded.has_value());
    assert(loaded->access_token == "access_123");
    assert(loaded->refresh_token == "refresh_456");

    assert(store.remove("demo", "https://demo.example/mcp"));
    assert(!store.load("demo", "https://demo.example/mcp").has_value());
    fs::remove_all(tmp, ec);
}

void test_full_oauth_flow_and_refresh() {
    bool saw_dcr = false;
    bool saw_exchange = false;
    bool saw_refresh = false;
    std::string registered_client_id = "dyn_client_42";

    std::string base;
    MockHttpServer server([&](const std::string& method,
                              const std::string& target,
                              const std::string& body,
                              std::string& out_status,
                              std::string& out_ct,
                              std::vector<std::pair<std::string, std::string>>& out_headers,
                              std::string& out_body) {
        (void)out_status;
        (void)out_ct;
        (void)out_headers;
        if (method == "GET" && target == "/.well-known/oauth-protected-resource/mcp") {
            out_body = json{
                {"resource", base + "/mcp"},
                {"authorization_servers", json::array({base})},
                {"scopes_supported", json::array({"tools:read", "tools:call"})}
            }.dump();
            return;
        }
        if (method == "GET" && target == "/.well-known/oauth-authorization-server") {
            out_body = json{
                {"issuer", base},
                {"authorization_endpoint", base + "/authorize"},
                {"token_endpoint", base + "/token"},
                {"registration_endpoint", base + "/register"},
                {"code_challenge_methods_supported", json::array({"S256"})}
            }.dump();
            return;
        }
        if (method == "POST" && target == "/register") {
            json req = json::parse(body);
            assert(req["redirect_uris"].is_array() && !req["redirect_uris"].empty());
            saw_dcr = true;
            out_body = json{{"client_id", registered_client_id}}.dump();
            return;
        }
        if (method == "POST" && target == "/token") {
            if (body.find("grant_type=authorization_code") != std::string::npos) {
                assert(body.find("code=auth_code_99") != std::string::npos);
                assert(body.find("code_verifier=") != std::string::npos);
                assert(body.find("resource=") != std::string::npos);
                saw_exchange = true;
                out_body = json{
                    {"access_token", "tok_initial"},
                    {"refresh_token", "ref_initial"},
                    {"token_type", "Bearer"},
                    {"expires_in", 3600}
                }.dump();
                return;
            }
            if (body.find("grant_type=refresh_token") != std::string::npos) {
                assert(body.find("refresh_token=ref_initial") != std::string::npos);
                saw_refresh = true;
                out_body = json{
                    {"access_token", "tok_refreshed"},
                    {"refresh_token", "ref_rotated"},
                    {"token_type", "Bearer"},
                    {"expires_in", 3600}
                }.dump();
                return;
            }
        }
        out_status = "404 Not Found";
        out_body = R"({"error":"not_found"})";
    });
    server.start();
    base = server.base_url();

    fs::path tmp = fs::temp_directory_path() / "ciel_toolset_oauth_flow_test";
    std::error_code ec;
    fs::remove_all(tmp, ec);

    ciel::OAuthManager mgr(tmp.string());
    ciel::ToolsetConfig cfg;
    cfg.name = "mock_mcp";
    cfg.url = base + "/mcp";

    std::thread browser_thread;
    std::vector<ciel::OAuthStatus> statuses;
    ciel::OAuthCallbacks cb;
    cb.on_status = [&](ciel::OAuthStatus st, const std::string&) { statuses.push_back(st); };
    cb.on_authorize_url = [&](const std::string& auth_url) {
        const std::string redirect_uri = query_param_from_url(auth_url, "redirect_uri");
        const std::string state = query_param_from_url(auth_url, "state");
        assert(query_param_from_url(auth_url, "code_challenge_method") == "S256");
        assert(query_param_from_url(auth_url, "client_id") == registered_client_id);
        browser_thread = std::thread([redirect_uri, state]() {
            ciel::HttpClient browser;
            auto resp = browser.get(redirect_uri + "?code=auth_code_99&state=" + ciel::url_encode(state), 5000);
            assert(resp.ok());
        });
    };

    ciel::OAuthTokenSet token;
    std::string err;
    const std::string www_auth =
        "Bearer resource_metadata=\"" + base + "/.well-known/oauth-protected-resource/mcp\"";
    assert(mgr.authorize(cfg, www_auth, cb, token, &err, 10));
    if (browser_thread.joinable()) browser_thread.join();

    assert(saw_dcr);
    assert(saw_exchange);
    assert(token.access_token == "tok_initial");
    assert(token.refresh_token == "ref_initial");

    // Cached token returned directly when not expired
    std::string valid_tok;
    assert(mgr.get_valid_access_token(cfg, cb, valid_tok, &err));
    assert(valid_tok == "tok_initial");
    assert(!saw_refresh);

    // Expire token and verify transparent refresh
    token.expires_at_epoch = 1;
    assert(mgr.store().save(cfg.name, cfg.url, token));
    assert(mgr.get_valid_access_token(cfg, cb, valid_tok, &err));
    assert(saw_refresh);
    assert(valid_tok == "tok_refreshed");

    fs::remove_all(tmp, ec);
}

void test_http_json_or_sse_and_delete() {
    MockHttpServer server([](const std::string& method,
                             const std::string& target,
                             const std::string&,
                             std::string& out_status,
                             std::string& out_ct,
                             std::vector<std::pair<std::string, std::string>>& out_headers,
                             std::string& out_body) {
        if (method == "POST" && target == "/json") {
            out_ct = "application/json";
            out_headers.emplace_back("Mcp-Session-Id", "sess-abc");
            out_body = R"({"jsonrpc":"2.0","id":1,"result":{"ok":true}})";
            return;
        }
        if (method == "POST" && target == "/sse") {
            out_ct = "text/event-stream";
            out_headers.emplace_back("Mcp-Session-Id", "sess-xyz");
            out_body = "event: message\ndata: {\"jsonrpc\":\"2.0\",\"id\":2,\"result\":{\"stream\":true}}\n\n";
            return;
        }
        if (method == "DELETE" && target == "/session") {
            out_status = "204 No Content";
            out_body.clear();
            return;
        }
        out_status = "404 Not Found";
        out_body = "{}";
    });
    server.start();

    ciel::HttpClient http;
    std::vector<std::string> events;
    auto r1 = http.post_json_or_sse(server.base_url() + "/json", "{}", [&](const std::string& d) {
        events.push_back(d);
    });
    assert(r1.ok());
    assert(events.empty());
    assert(r1.header("mcp-session-id") == "sess-abc");
    assert(r1.body.find("\"ok\":true") != std::string::npos);

    auto r2 = http.post_json_or_sse(server.base_url() + "/sse", "{}", [&](const std::string& d) {
        events.push_back(d);
    });
    assert(r2.ok());
    assert(events.size() == 1);
    assert(r2.header("mcp-session-id") == "sess-xyz");
    assert(events[0].find("\"stream\":true") != std::string::npos);

    auto r3 = http.http_delete(server.base_url() + "/session");
    assert(r3.status == 204);
}

} // namespace

int main() {
    test_toolset_config_roundtrip();
    test_pkce_and_www_authenticate();
    test_token_store_permissions_and_expiry();
    test_full_oauth_flow_and_refresh();
    test_http_json_or_sse_and_delete();
    std::cout << "All toolset OAuth tests passed!\n";
    return 0;
}
