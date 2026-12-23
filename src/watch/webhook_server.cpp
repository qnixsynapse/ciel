#include "watch/webhook_server.hpp"

#include <algorithm>
#include <arpa/inet.h>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <netdb.h>
#include <netinet/in.h>
#include <nlohmann/json.hpp>
#include <poll.h>
#include <sstream>
#include <sys/socket.h>
#include <unistd.h>
#include <unordered_map>

namespace ciel::watch {

namespace {

constexpr size_t kMaxRequestBytes = 256 * 1024;
constexpr int kClientTimeoutMs = 3000;

int64_t now_epoch_sec() {
    return std::chrono::duration_cast<std::chrono::seconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
}

std::string to_lower_copy(std::string_view sv) {
    std::string out;
    out.reserve(sv.size());
    for (char ch : sv) {
        out.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(ch))));
    }
    return out;
}

std::string trim_copy(std::string_view sv) {
    const size_t first = sv.find_first_not_of(" \t\r\n");
    if (first == std::string_view::npos) return {};
    const size_t last = sv.find_last_not_of(" \t\r\n");
    return std::string(sv.substr(first, last - first + 1));
}

bool constant_time_equal(std::string_view a, std::string_view b) {
    if (a.size() != b.size()) return false;
    unsigned char diff = 0;
    for (size_t i = 0; i < a.size(); ++i) {
        diff |= static_cast<unsigned char>(a[i] ^ b[i]);
    }
    return diff == 0;
}

std::string strip_query(std::string_view path) {
    const size_t q = path.find('?');
    return std::string((q == std::string_view::npos) ? path : path.substr(0, q));
}

std::string normalize_route_path(std::string path) {
    path = trim_copy(strip_query(path));
    if (path.empty()) return "/";
    if (path[0] != '/') path = "/" + path;
    while (path.size() > 1 && path.back() == '/') {
        path.pop_back();
    }
    return path;
}

void send_http_response(int fd, int status, const char* reason, const nlohmann::json& body) {
    const std::string payload = body.dump() + "\n";
    std::ostringstream oss;
    oss << "HTTP/1.1 " << status << " " << reason << "\r\n"
        << "Content-Type: application/json\r\n"
        << "Content-Length: " << payload.size() << "\r\n"
        << "Connection: close\r\n\r\n"
        << payload;
    const std::string raw = oss.str();
    size_t sent = 0;
    while (sent < raw.size()) {
        const ssize_t n = ::send(fd, raw.data() + sent, raw.size() - sent, MSG_NOSIGNAL);
        if (n <= 0) break;
        sent += static_cast<size_t>(n);
    }
}

bool read_http_request(
    int fd,
    std::string& out_method,
    std::string& out_path,
    std::unordered_map<std::string, std::string>& out_headers,
    std::string& out_body
) {
    std::string raw;
    raw.reserve(2048);
    char buf[4096];
    size_t header_end = std::string::npos;
    size_t content_length = 0;

    while (raw.size() < kMaxRequestBytes) {
        struct pollfd pfd {};
        pfd.fd = fd;
        pfd.events = POLLIN;
        const int pr = ::poll(&pfd, 1, kClientTimeoutMs);
        if (pr <= 0) break;

        const ssize_t n = ::recv(fd, buf, sizeof(buf), 0);
        if (n <= 0) break;
        raw.append(buf, static_cast<size_t>(n));

        if (header_end == std::string::npos) {
            header_end = raw.find("\r\n\r\n");
            if (header_end != std::string::npos) {
                std::istringstream hs(raw.substr(0, header_end));
                std::string req_line;
                if (!std::getline(hs, req_line)) return false;
                if (!req_line.empty() && req_line.back() == '\r') req_line.pop_back();
                std::istringstream rls(req_line);
                if (!(rls >> out_method >> out_path)) return false;

                std::string hline;
                while (std::getline(hs, hline)) {
                    if (!hline.empty() && hline.back() == '\r') hline.pop_back();
                    const size_t colon = hline.find(':');
                    if (colon == std::string::npos) continue;
                    const std::string key = to_lower_copy(trim_copy(std::string_view(hline).substr(0, colon)));
                    const std::string val = trim_copy(std::string_view(hline).substr(colon + 1));
                    out_headers[key] = val;
                    if (key == "content-length") {
                        try {
                            content_length = static_cast<size_t>(std::stoull(val));
                        } catch (...) {
                            return false;
                        }
                        if (content_length > kMaxRequestBytes) return false;
                    }
                }
            }
        }

        if (header_end != std::string::npos) {
            const size_t body_start = header_end + 4;
            if (raw.size() - body_start >= content_length) {
                out_body = raw.substr(body_start, content_length);
                return true;
            }
        }
    }

    if (header_end != std::string::npos && content_length == 0) {
        out_body.clear();
        return true;
    }
    return false;
}

int bind_listen_socket(const std::string& host, int port, int& out_actual_port, std::string* out_error) {
    struct addrinfo hints {};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_flags = AI_PASSIVE;

    const std::string port_str = std::to_string(std::max(0, port));
    struct addrinfo* res = nullptr;
    const int gai = ::getaddrinfo(host.empty() ? "127.0.0.1" : host.c_str(), port_str.c_str(), &hints, &res);
    if (gai != 0 || !res) {
        if (out_error) *out_error = std::string("getaddrinfo failed: ") + ::gai_strerror(gai);
        return -1;
    }

    int fd = -1;
    for (struct addrinfo* p = res; p != nullptr; p = p->ai_next) {
        fd = ::socket(p->ai_family, p->ai_socktype | SOCK_CLOEXEC, p->ai_protocol);
        if (fd < 0) continue;
        int opt = 1;
        (void)::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));
        if (::bind(fd, p->ai_addr, p->ai_addrlen) == 0 && ::listen(fd, 16) == 0) {
            struct sockaddr_storage ss {};
            socklen_t slen = sizeof(ss);
            if (::getsockname(fd, reinterpret_cast<struct sockaddr*>(&ss), &slen) == 0) {
                if (ss.ss_family == AF_INET) {
                    out_actual_port = ntohs(reinterpret_cast<struct sockaddr_in*>(&ss)->sin_port);
                } else if (ss.ss_family == AF_INET6) {
                    out_actual_port = ntohs(reinterpret_cast<struct sockaddr_in6*>(&ss)->sin6_port);
                }
            }
            break;
        }
        ::close(fd);
        fd = -1;
    }
    ::freeaddrinfo(res);
    if (fd < 0 && out_error) {
        *out_error = std::string("bind/listen failed: ") + std::strerror(errno);
    }
    return fd;
}

std::string extract_webhook_summary(const std::string& raw_body, nlohmann::json& out_payload_meta) {
    const std::string trimmed = trim_copy(raw_body);
    if (trimmed.empty()) {
        return "(empty payload)";
    }
    try {
        nlohmann::json j = nlohmann::json::parse(trimmed);
        out_payload_meta = j;
        if (j.is_object()) {
            for (const char* key : {"message", "text", "summary", "title", "event", "status", "action"}) {
                if (j.contains(key) && j[key].is_string()) {
                    const std::string val = trim_copy(j[key].get<std::string>());
                    if (!val.empty()) {
                        return val;
                    }
                }
            }
        }
        const std::string dumped = j.dump();
        return dumped.size() > 360 ? (dumped.substr(0, 360) + "...") : dumped;
    } catch (...) {
        out_payload_meta = trimmed.size() > 2048 ? trimmed.substr(0, 2048) : trimmed;
        return trimmed.size() > 360 ? (trimmed.substr(0, 360) + "...") : trimmed;
    }
}

} // namespace

WebhookServer::WebhookServer(EventCallback on_event)
    : on_event_(std::move(on_event)) {}

WebhookServer::~WebhookServer() {
    stop();
}

std::string WebhookServer::bound_host() const {
    std::lock_guard<std::mutex> lock(routes_mutex_);
    return bound_host_;
}

void WebhookServer::set_routes(const std::vector<WebhookRouteConfig>& routes) {
    std::lock_guard<std::mutex> lock(routes_mutex_);
    routes_ = routes;
    for (auto& r : routes_) {
        r.path = normalize_route_path(r.path);
    }
}

bool WebhookServer::start_or_update(
    const std::string& host,
    int port,
    const std::vector<WebhookRouteConfig>& routes,
    std::string* out_error
) {
    set_routes(routes);

    const std::string target_host = host.empty() ? "127.0.0.1" : host;
    if (running_.load()) {
        std::lock_guard<std::mutex> lock(routes_mutex_);
        if (bound_host_ == target_host && (port == 0 || bound_port_.load() == port)) {
            return true;
        }
    }

    stop();

    int actual_port = 0;
    const int fd = bind_listen_socket(target_host, port, actual_port, out_error);
    if (fd < 0) {
        return false;
    }

    listen_fd_ = fd;
    bound_port_.store(actual_port);
    {
        std::lock_guard<std::mutex> lock(routes_mutex_);
        bound_host_ = target_host;
    }
    stop_flag_.store(false);
    running_.store(true);
    accept_thread_ = std::thread(&WebhookServer::accept_loop, this);
    return true;
}

void WebhookServer::stop() {
    if (!running_.load() && !accept_thread_.joinable() && listen_fd_ < 0) {
        return;
    }
    stop_flag_.store(true);
    if (accept_thread_.joinable()) {
        accept_thread_.join();
    }
    if (listen_fd_ >= 0) {
        ::close(listen_fd_);
        listen_fd_ = -1;
    }
    bound_port_.store(0);
    running_.store(false);
}

std::vector<WatchEvent> WebhookServer::drain_buffered_events() {
    std::lock_guard<std::mutex> lock(buffer_mutex_);
    std::vector<WatchEvent> out;
    out.swap(buffered_events_);
    return out;
}

void WebhookServer::dispatch_event(WatchEvent ev) {
    if (on_event_) {
        on_event_(std::move(ev));
        return;
    }
    std::lock_guard<std::mutex> lock(buffer_mutex_);
    buffered_events_.push_back(std::move(ev));
}

void WebhookServer::accept_loop() {
    while (!stop_flag_.load()) {
        struct pollfd pfd {};
        pfd.fd = listen_fd_;
        pfd.events = POLLIN;
        const int pr = ::poll(&pfd, 1, 150);
        if (pr <= 0) {
            continue;
        }
        if ((pfd.revents & POLLIN) == 0) {
            continue;
        }
        struct sockaddr_storage addr {};
        socklen_t addrlen = sizeof(addr);
        const int client_fd = ::accept4(
            listen_fd_,
            reinterpret_cast<struct sockaddr*>(&addr),
            &addrlen,
            SOCK_CLOEXEC
        );
        if (client_fd < 0) {
            continue;
        }
        handle_client(client_fd);
        ::close(client_fd);
    }
}

void WebhookServer::handle_client(int client_fd) {
    std::string method;
    std::string raw_path;
    std::unordered_map<std::string, std::string> headers;
    std::string body;
    if (!read_http_request(client_fd, method, raw_path, headers, body)) {
        send_http_response(client_fd, 400, "Bad Request", {{"ok", false}, {"error", "invalid_http_request"}});
        return;
    }

    const std::string path = normalize_route_path(raw_path);
    if (method == "GET" && path == "/health") {
        size_t enabled_routes = 0;
        {
            std::lock_guard<std::mutex> lock(routes_mutex_);
            for (const auto& r : routes_) {
                if (r.enabled) ++enabled_routes;
            }
        }
        send_http_response(client_fd, 200, "OK", {{"ok", true}, {"routes", enabled_routes}});
        return;
    }

    if (method != "POST" && method != "PUT") {
        send_http_response(client_fd, 405, "Method Not Allowed", {{"ok", false}, {"error", "method_not_allowed"}});
        return;
    }

    WebhookRouteConfig matched;
    bool found = false;
    {
        std::lock_guard<std::mutex> lock(routes_mutex_);
        for (const auto& r : routes_) {
            if (r.enabled && r.path == path) {
                matched = r;
                found = true;
                break;
            }
        }
    }

    if (!found) {
        send_http_response(client_fd, 404, "Not Found", {{"ok", false}, {"error", "unknown_webhook_path"}, {"path", path}});
        return;
    }

    if (!matched.secret.empty()) {
        std::string provided;
        if (auto it = headers.find("x-webhook-secret"); it != headers.end()) {
            provided = it->second;
        } else if (auto it2 = headers.find("authorization"); it2 != headers.end()) {
            const std::string& auth = it2->second;
            if (auth.size() > 7 && to_lower_copy(std::string_view(auth).substr(0, 7)) == "bearer ") {
                provided = trim_copy(std::string_view(auth).substr(7));
            }
        }
        if (!constant_time_equal(provided, matched.secret)) {
            send_http_response(client_fd, 401, "Unauthorized", {{"ok", false}, {"error", "invalid_secret"}});
            return;
        }
    }

    nlohmann::json payload_meta;
    const std::string summary = extract_webhook_summary(body, payload_meta);
    const int64_t ts = now_epoch_sec();

    WatchEvent ev;
    ev.source = matched.source.empty() ? "webhook" : matched.source;
    ev.severity_hint = severity_from_string(matched.severity);
    ev.ts = ts;
    ev.text = "Webhook [" + matched.path + "]: " + summary;
    if (!matched.prompt.empty()) {
        ev.text += "\nInstruction: " + matched.prompt;
    }
    ev.dedup_key = "webhook:" + matched.path + ":" + summary.substr(0, 48);
    ev.metadata = {
        {"webhook_id", matched.id},
        {"webhook_path", matched.path},
        {"method", method},
        {"prompt", matched.prompt},
        {"model", matched.model},
        {"payload", payload_meta}
    };

    dispatch_event(std::move(ev));
    send_http_response(client_fd, 202, "Accepted", {{"ok", true}, {"path", matched.path}, {"ts", ts}});
}

} // namespace ciel::watch
