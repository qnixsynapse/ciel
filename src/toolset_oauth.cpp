#include "toolset_oauth.hpp"

#include "config.hpp"

#include <arpa/inet.h>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <netinet/in.h>
#include <nlohmann/json.hpp>
#include <openssl/rand.h>
#include <openssl/sha.h>
#include <poll.h>
#include <sstream>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

namespace ciel {

using json = nlohmann::json;
namespace fs = std::filesystem;

namespace {

std::int64_t current_epoch_sec() {
    return std::chrono::duration_cast<std::chrono::seconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}

std::string hex_encode(const unsigned char* data, size_t len) {
    static constexpr char kHex[] = "0123456789abcdef";
    std::string out;
    out.reserve(len * 2);
    for (size_t i = 0; i < len; ++i) {
        out.push_back(kHex[(data[i] >> 4) & 0x0f]);
        out.push_back(kHex[data[i] & 0x0f]);
    }
    return out;
}

std::string sha256_bytes(const std::string& input) {
    unsigned char digest[SHA256_DIGEST_LENGTH];
    SHA256(reinterpret_cast<const unsigned char*>(input.data()), input.size(), digest);
    return std::string(reinterpret_cast<const char*>(digest), SHA256_DIGEST_LENGTH);
}

std::string random_base64url(size_t num_bytes) {
    std::string raw(num_bytes, '\0');
    if (RAND_bytes(reinterpret_cast<unsigned char*>(raw.data()), static_cast<int>(num_bytes)) != 1) {
        return {};
    }
    return base64url_encode(raw);
}

std::string extract_url_origin(const std::string& url) {
    auto scheme_end = url.find("://");
    if (scheme_end == std::string::npos) return url;
    auto path_start = url.find('/', scheme_end + 3);
    if (path_start == std::string::npos) return url;
    return url.substr(0, path_start);
}

std::string extract_url_path(const std::string& url) {
    auto scheme_end = url.find("://");
    if (scheme_end == std::string::npos) return "";
    auto path_start = url.find('/', scheme_end + 3);
    if (path_start == std::string::npos) return "";
    auto query_start = url.find_first_of("?#", path_start);
    if (query_start == std::string::npos) return url.substr(path_start);
    return url.substr(path_start, query_start - path_start);
}

std::string trim_right_slashes(std::string s) {
    while (s.size() > 1 && s.back() == '/') {
        s.pop_back();
    }
    return s;
}

std::string parse_query_param(const std::string& query, const std::string& key) {
    size_t pos = 0;
    while (pos < query.size()) {
        size_t amp = query.find('&', pos);
        std::string pair = (amp == std::string::npos) ? query.substr(pos) : query.substr(pos, amp - pos);
        size_t eq = pair.find('=');
        if (eq != std::string::npos) {
            std::string k = url_decode(pair.substr(0, eq));
            if (k == key) {
                return url_decode(pair.substr(eq + 1));
            }
        }
        if (amp == std::string::npos) break;
        pos = amp + 1;
    }
    return {};
}

void emit_status(const OAuthCallbacks& cb, OAuthStatus status, const std::string& detail) {
    if (cb.on_status) {
        cb.on_status(status, detail);
    }
}

bool is_cancelled(const OAuthCallbacks& cb) {
    return cb.should_cancel && cb.should_cancel();
}

std::string join_strings(const std::vector<std::string>& items, const char* sep) {
    std::string out;
    for (size_t i = 0; i < items.size(); ++i) {
        if (i > 0) out += sep;
        out += items[i];
    }
    return out;
}

void send_http_html(int fd, const char* status_line, const std::string& body) {
    std::ostringstream oss;
    oss << "HTTP/1.1 " << status_line << "\r\n"
        << "Content-Type: text/html; charset=utf-8\r\n"
        << "Content-Length: " << body.size() << "\r\n"
        << "Connection: close\r\n\r\n"
        << body;
    const std::string resp = oss.str();
    size_t sent = 0;
    while (sent < resp.size()) {
        ssize_t n = ::send(fd, resp.data() + sent, resp.size() - sent, MSG_NOSIGNAL);
        if (n <= 0) break;
        sent += static_cast<size_t>(n);
    }
}

bool parse_token_response(
    const HttpResponse& resp,
    const std::string& client_id,
    const std::string& client_secret,
    const std::string& token_endpoint,
    const std::string& resource_url,
    const std::string& fallback_refresh_token,
    OAuthTokenSet& out_token,
    std::string* out_error
) {
    if (!resp.ok()) {
        if (out_error) {
            *out_error = "OAuth token endpoint returned HTTP " + std::to_string(resp.status) +
                         (resp.error.empty() ? "" : (": " + resp.error)) +
                         (resp.body.empty() ? "" : (" — " + resp.body));
        }
        return false;
    }
    json j = json::parse(resp.body, nullptr, false);
    if (j.is_discarded() || !j.is_object()) {
        if (out_error) *out_error = "Invalid JSON from OAuth token endpoint";
        return false;
    }
    std::string access_token = j.value("access_token", "");
    if (access_token.empty()) {
        if (out_error) {
            *out_error = j.value("error_description", j.value("error", "Token response missing access_token"));
        }
        return false;
    }
    OAuthTokenSet tok;
    tok.access_token = std::move(access_token);
    tok.token_type = j.value("token_type", "Bearer");
    tok.refresh_token = j.value("refresh_token", fallback_refresh_token);
    tok.scope = j.value("scope", "");
    if (j.contains("expires_in") && j["expires_in"].is_number()) {
        std::int64_t expires_in = j["expires_in"].get<std::int64_t>();
        if (expires_in > 0) {
            tok.expires_at_epoch = current_epoch_sec() + expires_in;
        }
    }
    tok.client_id = client_id;
    tok.client_secret = client_secret;
    tok.token_endpoint = token_endpoint;
    tok.resource_url = resource_url;
    out_token = std::move(tok);
    return true;
}

class LoopbackCallbackServer {
public:
    ~LoopbackCallbackServer() { close_fd(); }

    bool bind_and_listen(int preferred_port, std::string* out_error) {
        listen_fd_ = ::socket(AF_INET, SOCK_STREAM, 0);
        if (listen_fd_ < 0) {
            if (out_error) *out_error = std::string("socket() failed: ") + std::strerror(errno);
            return false;
        }
        int opt = 1;
        ::setsockopt(listen_fd_, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        addr.sin_port = htons(static_cast<uint16_t>(preferred_port > 0 ? preferred_port : 0));

        if (::bind(listen_fd_, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) < 0) {
            if (out_error) *out_error = std::string("bind() failed: ") + std::strerror(errno);
            close_fd();
            return false;
        }
        if (::listen(listen_fd_, 4) < 0) {
            if (out_error) *out_error = std::string("listen() failed: ") + std::strerror(errno);
            close_fd();
            return false;
        }
        socklen_t len = sizeof(addr);
        if (::getsockname(listen_fd_, reinterpret_cast<sockaddr*>(&addr), &len) < 0) {
            if (out_error) *out_error = std::string("getsockname() failed: ") + std::strerror(errno);
            close_fd();
            return false;
        }
        port_ = ntohs(addr.sin_port);
        return true;
    }

    [[nodiscard]] int port() const noexcept { return port_; }
    [[nodiscard]] std::string redirect_uri() const {
        return "http://127.0.0.1:" + std::to_string(port_) + "/callback";
    }

    bool wait_for_callback(
        const std::string& expected_state,
        const OAuthCallbacks& callbacks,
        int timeout_sec,
        std::string& out_code,
        std::string* out_error
    ) {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(timeout_sec);
        while (std::chrono::steady_clock::now() < deadline) {
            if (is_cancelled(callbacks)) {
                if (out_error) *out_error = "OAuth authorization cancelled";
                return false;
            }
            pollfd pfd{};
            pfd.fd = listen_fd_;
            pfd.events = POLLIN;
            int pr = ::poll(&pfd, 1, 200);
            if (pr < 0) {
                if (errno == EINTR) continue;
                if (out_error) *out_error = std::string("poll() failed: ") + std::strerror(errno);
                return false;
            }
            if (pr == 0) continue;

            int client_fd = ::accept(listen_fd_, nullptr, nullptr);
            if (client_fd < 0) continue;

            char buf[8192];
            ssize_t n = ::recv(client_fd, buf, sizeof(buf) - 1, 0);
            if (n <= 0) {
                ::close(client_fd);
                continue;
            }
            buf[n] = '\0';
            std::string req(buf, static_cast<size_t>(n));
            size_t line_end = req.find("\r\n");
            std::string req_line = (line_end == std::string::npos) ? req : req.substr(0, line_end);
            size_t sp1 = req_line.find(' ');
            size_t sp2 = (sp1 == std::string::npos) ? std::string::npos : req_line.find(' ', sp1 + 1);
            if (sp1 == std::string::npos || sp2 == std::string::npos) {
                send_http_html(client_fd, "400 Bad Request", "<h1>Bad Request</h1>");
                ::close(client_fd);
                continue;
            }
            std::string target = req_line.substr(sp1 + 1, sp2 - sp1 - 1);
            size_t qpos = target.find('?');
            std::string path = (qpos == std::string::npos) ? target : target.substr(0, qpos);
            std::string query = (qpos == std::string::npos) ? "" : target.substr(qpos + 1);
            if (path != "/callback") {
                send_http_html(client_fd, "404 Not Found", "<h1>Not Found</h1>");
                ::close(client_fd);
                continue;
            }

            std::string oauth_err = parse_query_param(query, "error");
            if (!oauth_err.empty()) {
                std::string desc = parse_query_param(query, "error_description");
                send_http_html(
                    client_fd,
                    "400 Bad Request",
                    "<html><body><h2>Authorization failed</h2><p>You can close this window.</p></body></html>"
                );
                ::close(client_fd);
                if (out_error) {
                    *out_error = desc.empty() ? oauth_err : (oauth_err + ": " + desc);
                }
                return false;
            }

            std::string state = parse_query_param(query, "state");
            std::string code = parse_query_param(query, "code");
            if (state != expected_state || code.empty()) {
                send_http_html(
                    client_fd,
                    "400 Bad Request",
                    "<html><body><h2>Invalid OAuth callback</h2><p>State mismatch or missing code.</p></body></html>"
                );
                ::close(client_fd);
                if (out_error) *out_error = "OAuth callback state mismatch or missing authorization code";
                return false;
            }

            send_http_html(
                client_fd,
                "200 OK",
                "<html><body><h2>Ciel Toolset Authorized</h2><p>You can close this tab and return to Ciel.</p></body></html>"
            );
            ::close(client_fd);
            out_code = std::move(code);
            return true;
        }
        if (out_error) *out_error = "Timed out waiting for OAuth callback";
        return false;
    }

private:
    void close_fd() {
        if (listen_fd_ >= 0) {
            ::close(listen_fd_);
            listen_fd_ = -1;
        }
    }

    int listen_fd_ = -1;
    int port_ = 0;
};

} // namespace

bool OAuthTokenSet::is_expired(std::int64_t leeway_sec, std::int64_t now_epoch) const {
    if (access_token.empty()) return true;
    if (expires_at_epoch <= 0) return false;
    const std::int64_t now = (now_epoch > 0) ? now_epoch : current_epoch_sec();
    return now + leeway_sec >= expires_at_epoch;
}

std::string base64url_encode(const std::string& raw) {
    static constexpr char kTable[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
    std::string out;
    out.reserve(((raw.size() + 2) / 3) * 4);
    size_t i = 0;
    while (i + 3 <= raw.size()) {
        unsigned int n = (static_cast<unsigned char>(raw[i]) << 16) |
                         (static_cast<unsigned char>(raw[i + 1]) << 8) |
                         static_cast<unsigned char>(raw[i + 2]);
        out.push_back(kTable[(n >> 18) & 0x3f]);
        out.push_back(kTable[(n >> 12) & 0x3f]);
        out.push_back(kTable[(n >> 6) & 0x3f]);
        out.push_back(kTable[n & 0x3f]);
        i += 3;
    }
    if (i < raw.size()) {
        unsigned int n = static_cast<unsigned char>(raw[i]) << 16;
        if (i + 1 < raw.size()) {
            n |= static_cast<unsigned char>(raw[i + 1]) << 8;
        }
        out.push_back(kTable[(n >> 18) & 0x3f]);
        out.push_back(kTable[(n >> 12) & 0x3f]);
        if (i + 1 < raw.size()) {
            out.push_back(kTable[(n >> 6) & 0x3f]);
        }
    }
    return out;
}

std::string url_encode(const std::string& value) {
    static constexpr char kHex[] = "0123456789ABCDEF";
    std::string out;
    out.reserve(value.size() * 2);
    for (unsigned char c : value) {
        if (std::isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') {
            out.push_back(static_cast<char>(c));
        } else {
            out.push_back('%');
            out.push_back(kHex[(c >> 4) & 0x0f]);
            out.push_back(kHex[c & 0x0f]);
        }
    }
    return out;
}

std::string url_decode(const std::string& value) {
    auto hex_val = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        return -1;
    };
    std::string out;
    out.reserve(value.size());
    for (size_t i = 0; i < value.size(); ++i) {
        if (value[i] == '+') {
            out.push_back(' ');
        } else if (value[i] == '%' && i + 2 < value.size()) {
            int hi = hex_val(value[i + 1]);
            int lo = hex_val(value[i + 2]);
            if (hi >= 0 && lo >= 0) {
                out.push_back(static_cast<char>((hi << 4) | lo));
                i += 2;
                continue;
            }
            out.push_back(value[i]);
        } else {
            out.push_back(value[i]);
        }
    }
    return out;
}

std::string compute_s256_challenge(const std::string& code_verifier) {
    return base64url_encode(sha256_bytes(code_verifier));
}

PkceChallenge generate_pkce_challenge() {
    PkceChallenge pkce;
    pkce.code_verifier = random_base64url(32); // 43 chars
    pkce.code_challenge = compute_s256_challenge(pkce.code_verifier);
    pkce.state = random_base64url(24);
    return pkce;
}

std::string default_toolset_auth_dir() {
    const char* xdg = std::getenv("XDG_DATA_HOME");
    if (xdg && xdg[0] != '\0') {
        return (fs::path(xdg) / "ciel" / "toolsets" / "auth").string();
    }
    const char* home = std::getenv("HOME");
    if (home && home[0] != '\0') {
        return (fs::path(home) / ".local" / "share" / "ciel" / "toolsets" / "auth").string();
    }
    return ".ciel/toolsets/auth";
}

std::string hash_toolset_auth_key(const std::string& server_name, const std::string& server_url) {
    const std::string digest = sha256_bytes(server_name + "\n" + server_url);
    return hex_encode(reinterpret_cast<const unsigned char*>(digest.data()), 16);
}

WwwAuthenticateChallenge parse_www_authenticate(const std::string& header_value) {
    WwwAuthenticateChallenge out;
    size_t i = header_value.find_first_not_of(" \t\r\n");
    if (i == std::string::npos) return out;
    size_t sp = header_value.find_first_of(" \t", i);
    if (sp == std::string::npos) {
        out.scheme = header_value.substr(i);
        return out;
    }
    out.scheme = header_value.substr(i, sp - i);
    i = sp + 1;

    while (i < header_value.size()) {
        while (i < header_value.size() && (header_value[i] == ' ' || header_value[i] == '\t' || header_value[i] == ',')) {
            ++i;
        }
        size_t eq = header_value.find('=', i);
        if (eq == std::string::npos) break;
        std::string key = header_value.substr(i, eq - i);
        size_t ke = key.find_last_not_of(" \t");
        if (ke != std::string::npos) key.resize(ke + 1);
        for (char& ch : key) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
        i = eq + 1;
        while (i < header_value.size() && (header_value[i] == ' ' || header_value[i] == '\t')) ++i;
        std::string val;
        if (i < header_value.size() && header_value[i] == '"') {
            ++i;
            while (i < header_value.size() && header_value[i] != '"') {
                if (header_value[i] == '\\' && i + 1 < header_value.size()) {
                    ++i;
                }
                val.push_back(header_value[i++]);
            }
            if (i < header_value.size() && header_value[i] == '"') ++i;
        } else {
            size_t start = i;
            while (i < header_value.size() && header_value[i] != ',' && header_value[i] != ' ' && header_value[i] != '\t') {
                ++i;
            }
            val = header_value.substr(start, i - start);
        }
        if (key == "resource_metadata") out.resource_metadata = val;
        else if (key == "scope") out.scope = val;
        else if (key == "error") out.error = val;
        else if (key == "error_description") out.error_description = val;
    }
    return out;
}

std::string build_authorization_url(
    const AuthServerMetadata& as_meta,
    const std::string& client_id,
    const std::string& redirect_uri,
    const PkceChallenge& pkce,
    const std::string& scope,
    const std::string& resource_url
) {
    std::string sep = (as_meta.authorization_endpoint.find('?') == std::string::npos) ? "?" : "&";
    std::ostringstream oss;
    oss << as_meta.authorization_endpoint << sep
        << "response_type=code"
        << "&client_id=" << url_encode(client_id)
        << "&redirect_uri=" << url_encode(redirect_uri)
        << "&code_challenge=" << url_encode(pkce.code_challenge)
        << "&code_challenge_method=S256"
        << "&state=" << url_encode(pkce.state);
    if (!scope.empty()) {
        oss << "&scope=" << url_encode(scope);
    }
    if (!resource_url.empty()) {
        oss << "&resource=" << url_encode(resource_url);
    }
    return oss.str();
}

std::string build_token_exchange_form(
    const std::string& code,
    const std::string& redirect_uri,
    const std::string& client_id,
    const std::string& client_secret,
    const std::string& code_verifier,
    const std::string& resource_url
) {
    std::ostringstream oss;
    oss << "grant_type=authorization_code"
        << "&code=" << url_encode(code)
        << "&redirect_uri=" << url_encode(redirect_uri)
        << "&client_id=" << url_encode(client_id)
        << "&code_verifier=" << url_encode(code_verifier);
    if (!client_secret.empty()) {
        oss << "&client_secret=" << url_encode(client_secret);
    }
    if (!resource_url.empty()) {
        oss << "&resource=" << url_encode(resource_url);
    }
    return oss.str();
}

std::string build_refresh_token_form(
    const std::string& refresh_token,
    const std::string& client_id,
    const std::string& client_secret,
    const std::string& resource_url
) {
    std::ostringstream oss;
    oss << "grant_type=refresh_token"
        << "&refresh_token=" << url_encode(refresh_token)
        << "&client_id=" << url_encode(client_id);
    if (!client_secret.empty()) {
        oss << "&client_secret=" << url_encode(client_secret);
    }
    if (!resource_url.empty()) {
        oss << "&resource=" << url_encode(resource_url);
    }
    return oss.str();
}

OAuthTokenStore::OAuthTokenStore(std::string auth_dir)
    : auth_dir_(auth_dir.empty() ? default_toolset_auth_dir() : std::move(auth_dir)) {}

std::string OAuthTokenStore::token_path(const std::string& server_name, const std::string& server_url) const {
    return (fs::path(auth_dir_) / (hash_toolset_auth_key(server_name, server_url) + ".json")).string();
}

std::optional<OAuthTokenSet> OAuthTokenStore::load(const std::string& server_name, const std::string& server_url) const {
    std::lock_guard<std::mutex> lock(mu_);
    const std::string path = token_path(server_name, server_url);
    std::ifstream ifs(path);
    if (!ifs.is_open()) return std::nullopt;
    json j = json::parse(ifs, nullptr, false);
    if (j.is_discarded() || !j.is_object()) return std::nullopt;
    OAuthTokenSet tok;
    tok.access_token = j.value("access_token", "");
    tok.token_type = j.value("token_type", "Bearer");
    tok.refresh_token = j.value("refresh_token", "");
    tok.scope = j.value("scope", "");
    tok.expires_at_epoch = j.value("expires_at_epoch", std::int64_t{0});
    tok.client_id = j.value("client_id", "");
    tok.client_secret = j.value("client_secret", "");
    tok.token_endpoint = j.value("token_endpoint", "");
    tok.resource_url = j.value("resource_url", "");
    if (tok.access_token.empty() && tok.refresh_token.empty()) return std::nullopt;
    return tok;
}

bool OAuthTokenStore::save(const std::string& server_name, const std::string& server_url, const OAuthTokenSet& token) const {
    std::lock_guard<std::mutex> lock(mu_);
    std::error_code ec;
    fs::create_directories(auth_dir_, ec);
    if (ec) return false;
    ::chmod(auth_dir_.c_str(), 0700);

    const std::string path = token_path(server_name, server_url);
    const std::string tmp_path = path + ".tmp";
    json j = {
        {"server_name", server_name},
        {"server_url", server_url},
        {"access_token", token.access_token},
        {"token_type", token.token_type},
        {"refresh_token", token.refresh_token},
        {"scope", token.scope},
        {"expires_at_epoch", token.expires_at_epoch},
        {"client_id", token.client_id},
        {"client_secret", token.client_secret},
        {"token_endpoint", token.token_endpoint},
        {"resource_url", token.resource_url},
    };
    {
        std::ofstream ofs(tmp_path, std::ios::trunc);
        if (!ofs.is_open()) return false;
        ofs << j.dump(2) << '\n';
        ofs.flush();
        if (!ofs.good()) return false;
    }
    ::chmod(tmp_path.c_str(), 0600);
    fs::rename(tmp_path, path, ec);
    if (ec) {
        fs::remove(tmp_path, ec);
        return false;
    }
    ::chmod(path.c_str(), 0600);
    return true;
}

bool OAuthTokenStore::remove(const std::string& server_name, const std::string& server_url) const {
    std::lock_guard<std::mutex> lock(mu_);
    std::error_code ec;
    return fs::remove(token_path(server_name, server_url), ec);
}

OAuthManager::OAuthManager(std::string auth_dir)
    : store_(std::move(auth_dir)) {}

bool OAuthManager::discover_protected_resource(
    HttpClient& http,
    const std::string& resource_url,
    const std::string& www_authenticate_header,
    ProtectedResourceMetadata& out_meta,
    std::string* out_error
) const {
    std::vector<std::string> candidates;
    if (!www_authenticate_header.empty()) {
        auto ch = parse_www_authenticate(www_authenticate_header);
        if (!ch.resource_metadata.empty()) {
            candidates.push_back(ch.resource_metadata);
        }
    }
    const std::string origin = extract_url_origin(resource_url);
    const std::string path = extract_url_path(resource_url);
    if (!path.empty() && path != "/") {
        candidates.push_back(origin + "/.well-known/oauth-protected-resource" + path);
    }
    candidates.push_back(origin + "/.well-known/oauth-protected-resource");

    std::string last_err;
    for (const auto& url : candidates) {
        HttpResponse resp = http.get(url, 10000);
        if (!resp.ok()) {
            last_err = url + " returned HTTP " + std::to_string(resp.status);
            continue;
        }
        json j = json::parse(resp.body, nullptr, false);
        if (j.is_discarded() || !j.is_object()) {
            last_err = url + " returned invalid JSON";
            continue;
        }
        ProtectedResourceMetadata meta;
        meta.resource = j.value("resource", resource_url);
        if (j.contains("authorization_servers") && j["authorization_servers"].is_array()) {
            for (const auto& s : j["authorization_servers"]) {
                if (s.is_string()) meta.authorization_servers.push_back(s.get<std::string>());
            }
        }
        if (j.contains("scopes_supported") && j["scopes_supported"].is_array()) {
            for (const auto& s : j["scopes_supported"]) {
                if (s.is_string()) meta.scopes_supported.push_back(s.get<std::string>());
            }
        }
        if (!meta.authorization_servers.empty()) {
            out_meta = std::move(meta);
            return true;
        }
        last_err = url + " missing authorization_servers";
    }
    if (out_error) {
        *out_error = last_err.empty() ? "Protected resource metadata discovery failed" : last_err;
    }
    return false;
}

bool OAuthManager::discover_auth_server(
    HttpClient& http,
    const std::string& issuer_url,
    AuthServerMetadata& out_meta,
    std::string* out_error
) const {
    const std::string base = trim_right_slashes(issuer_url);
    const std::string origin = extract_url_origin(base);
    const std::string path = extract_url_path(base);

    std::vector<std::string> candidates;
    if (!path.empty() && path != "/") {
        candidates.push_back(origin + "/.well-known/oauth-authorization-server" + path);
        candidates.push_back(origin + "/.well-known/openid-configuration" + path);
        candidates.push_back(base + "/.well-known/openid-configuration");
    } else {
        candidates.push_back(origin + "/.well-known/oauth-authorization-server");
        candidates.push_back(origin + "/.well-known/openid-configuration");
    }

    std::string last_err;
    for (const auto& url : candidates) {
        HttpResponse resp = http.get(url, 10000);
        if (!resp.ok()) {
            last_err = url + " returned HTTP " + std::to_string(resp.status);
            continue;
        }
        json j = json::parse(resp.body, nullptr, false);
        if (j.is_discarded() || !j.is_object()) {
            last_err = url + " returned invalid JSON";
            continue;
        }
        AuthServerMetadata meta;
        meta.issuer = j.value("issuer", base);
        meta.authorization_endpoint = j.value("authorization_endpoint", "");
        meta.token_endpoint = j.value("token_endpoint", "");
        meta.registration_endpoint = j.value("registration_endpoint", "");
        if (j.contains("scopes_supported") && j["scopes_supported"].is_array()) {
            for (const auto& s : j["scopes_supported"]) {
                if (s.is_string()) meta.scopes_supported.push_back(s.get<std::string>());
            }
        }
        if (j.contains("code_challenge_methods_supported") && j["code_challenge_methods_supported"].is_array()) {
            for (const auto& s : j["code_challenge_methods_supported"]) {
                if (s.is_string()) meta.code_challenge_methods_supported.push_back(s.get<std::string>());
            }
        }
        if (!meta.authorization_endpoint.empty() && !meta.token_endpoint.empty()) {
            out_meta = std::move(meta);
            return true;
        }
        last_err = url + " missing authorization_endpoint or token_endpoint";
    }
    if (out_error) {
        *out_error = last_err.empty() ? "Authorization server metadata discovery failed" : last_err;
    }
    return false;
}

bool OAuthManager::register_dynamic_client(
    HttpClient& http,
    const std::string& registration_endpoint,
    const std::string& redirect_uri,
    const std::string& client_name,
    std::string& out_client_id,
    std::string& out_client_secret,
    std::string* out_error
) const {
    json body = {
        {"client_name", client_name.empty() ? "Ciel" : client_name},
        {"redirect_uris", json::array({redirect_uri})},
        {"grant_types", json::array({"authorization_code", "refresh_token"})},
        {"response_types", json::array({"code"})},
        {"token_endpoint_auth_method", "none"},
    };
    HttpResponse resp = http.post_json(registration_endpoint, body.dump(), 15000);
    if (!resp.ok()) {
        if (out_error) {
            *out_error = "Dynamic client registration failed (HTTP " + std::to_string(resp.status) + ")" +
                         (resp.body.empty() ? "" : (": " + resp.body));
        }
        return false;
    }
    json j = json::parse(resp.body, nullptr, false);
    if (j.is_discarded() || !j.is_object()) {
        if (out_error) *out_error = "Invalid JSON from dynamic client registration";
        return false;
    }
    std::string cid = j.value("client_id", "");
    if (cid.empty()) {
        if (out_error) *out_error = "Dynamic client registration response missing client_id";
        return false;
    }
    out_client_id = std::move(cid);
    out_client_secret = j.value("client_secret", "");
    return true;
}

bool OAuthManager::authorize(
    const ToolsetConfig& cfg,
    const std::string& www_authenticate_header,
    const OAuthCallbacks& callbacks,
    OAuthTokenSet& out_token,
    std::string* out_error,
    int redirect_timeout_sec
) {
    HttpClient http;
    emit_status(callbacks, OAuthStatus::Discovering, "Discovering OAuth metadata...");

    ProtectedResourceMetadata prm;
    std::string err;
    if (!discover_protected_resource(http, cfg.url, www_authenticate_header, prm, &err)) {
        emit_status(callbacks, OAuthStatus::Failed, err);
        if (out_error) *out_error = err;
        return false;
    }
    if (is_cancelled(callbacks)) {
        emit_status(callbacks, OAuthStatus::Cancelled, "Cancelled");
        if (out_error) *out_error = "Cancelled";
        return false;
    }

    AuthServerMetadata as_meta;
    if (!discover_auth_server(http, prm.authorization_servers.front(), as_meta, &err)) {
        emit_status(callbacks, OAuthStatus::Failed, err);
        if (out_error) *out_error = err;
        return false;
    }

    LoopbackCallbackServer cb_server;
    if (!cb_server.bind_and_listen(cfg.oauth_redirect_port, &err)) {
        emit_status(callbacks, OAuthStatus::Failed, err);
        if (out_error) *out_error = err;
        return false;
    }
    const std::string redirect_uri = cb_server.redirect_uri();

    std::string client_id = cfg.oauth_client_id;
    std::string client_secret = cfg.oauth_client_secret;
    if (client_id.empty()) {
        if (as_meta.registration_endpoint.empty()) {
            err = "Authorization server does not advertise registration_endpoint and no oauth_client_id is configured";
            emit_status(callbacks, OAuthStatus::Failed, err);
            if (out_error) *out_error = err;
            return false;
        }
        emit_status(callbacks, OAuthStatus::Registering, "Registering OAuth client...");
        if (!register_dynamic_client(http, as_meta.registration_endpoint, redirect_uri, "Ciel", client_id, client_secret, &err)) {
            emit_status(callbacks, OAuthStatus::Failed, err);
            if (out_error) *out_error = err;
            return false;
        }
    }

    std::string scope = cfg.oauth_scope;
    if (scope.empty() && !www_authenticate_header.empty()) {
        scope = parse_www_authenticate(www_authenticate_header).scope;
    }
    if (scope.empty() && !prm.scopes_supported.empty()) {
        scope = join_strings(prm.scopes_supported, " ");
    }

    const PkceChallenge pkce = generate_pkce_challenge();
    const std::string auth_url = build_authorization_url(
        as_meta, client_id, redirect_uri, pkce, scope, prm.resource);

    emit_status(callbacks, OAuthStatus::AwaitingBrowser, "Waiting for browser authorization...");
    if (callbacks.on_authorize_url) {
        callbacks.on_authorize_url(auth_url);
    }

    std::string code;
    if (!cb_server.wait_for_callback(pkce.state, callbacks, redirect_timeout_sec, code, &err)) {
        emit_status(
            callbacks,
            is_cancelled(callbacks) ? OAuthStatus::Cancelled : OAuthStatus::Failed,
            err
        );
        if (out_error) *out_error = err;
        return false;
    }

    emit_status(callbacks, OAuthStatus::ExchangingToken, "Exchanging authorization code for token...");
    const std::string form = build_token_exchange_form(
        code, redirect_uri, client_id, client_secret, pkce.code_verifier, prm.resource);
    HttpResponse token_resp = http.post_form(as_meta.token_endpoint, form, 30000, callbacks.should_cancel);
    if (!parse_token_response(token_resp, client_id, client_secret, as_meta.token_endpoint, prm.resource, "", out_token, &err)) {
        emit_status(callbacks, OAuthStatus::Failed, err);
        if (out_error) *out_error = err;
        return false;
    }

    if (!store_.save(cfg.name, cfg.url, out_token)) {
        err = "Failed to persist OAuth token to " + store_.token_path(cfg.name, cfg.url);
        emit_status(callbacks, OAuthStatus::Failed, err);
        if (out_error) *out_error = err;
        return false;
    }
    emit_status(callbacks, OAuthStatus::Authenticated, "Authenticated");
    return true;
}

bool OAuthManager::refresh_token(
    const ToolsetConfig& cfg,
    const OAuthTokenSet& existing,
    const OAuthCallbacks& callbacks,
    OAuthTokenSet& out_token,
    std::string* out_error
) {
    if (existing.refresh_token.empty() || existing.token_endpoint.empty()) {
        if (out_error) *out_error = "No refresh_token or token_endpoint available";
        return false;
    }
    emit_status(callbacks, OAuthStatus::Refreshing, "Refreshing OAuth token...");
    HttpClient http;
    const std::string form = build_refresh_token_form(
        existing.refresh_token, existing.client_id, existing.client_secret, existing.resource_url);
    HttpResponse resp = http.post_form(existing.token_endpoint, form, 30000, callbacks.should_cancel);
    std::string err;
    if (!parse_token_response(
            resp,
            existing.client_id,
            existing.client_secret,
            existing.token_endpoint,
            existing.resource_url,
            existing.refresh_token,
            out_token,
            &err)) {
        emit_status(callbacks, OAuthStatus::Failed, err);
        if (out_error) *out_error = err;
        return false;
    }
    store_.save(cfg.name, cfg.url, out_token);
    emit_status(callbacks, OAuthStatus::Authenticated, "Token refreshed");
    return true;
}

bool OAuthManager::get_valid_access_token(
    const ToolsetConfig& cfg,
    const OAuthCallbacks& callbacks,
    std::string& out_access_token,
    std::string* out_error
) {
    auto cached = store_.load(cfg.name, cfg.url);
    if (!cached) {
        if (out_error) *out_error = "Not authenticated; run OAuth authorization first";
        return false;
    }
    if (!cached->is_expired()) {
        out_access_token = cached->access_token;
        return true;
    }
    OAuthTokenSet refreshed;
    if (!refresh_token(cfg, *cached, callbacks, refreshed, out_error)) {
        return false;
    }
    out_access_token = refreshed.access_token;
    return true;
}

} // namespace ciel
