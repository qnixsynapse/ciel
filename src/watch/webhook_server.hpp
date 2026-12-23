#pragma once

#include "watch/watch_config.hpp"
#include "watch/watch_event.hpp"

#include <atomic>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace ciel::watch {

/// Lightweight embedded HTTP webhook listener using POSIX sockets (zero Qt/external deps).
/// Listens on a configurable host/port (loopback 127.0.0.1 by default), validates optional
/// route secrets (Authorization: Bearer <secret> or X-Webhook-Secret: <secret>), and
/// invokes `on_event` for each accepted POST payload.
class WebhookServer {
public:
    using EventCallback = std::function<void(WatchEvent ev)>;

    explicit WebhookServer(EventCallback on_event = nullptr);
    ~WebhookServer();

    WebhookServer(const WebhookServer&) = delete;
    WebhookServer& operator=(const WebhookServer&) = delete;

    /// Starts or reconfigures the listener. Binds socket only when host/port changes.
    /// Returns true if running (or cleanly disabled with no routes).
    bool start_or_update(
        const std::string& host,
        int port,
        const std::vector<WebhookRouteConfig>& routes,
        std::string* out_error = nullptr
    );

    void stop();

    [[nodiscard]] bool is_running() const noexcept { return running_.load(); }
    [[nodiscard]] int bound_port() const noexcept { return bound_port_.load(); }
    [[nodiscard]] std::string bound_host() const;

    /// Updates route table without rebinding the listening socket.
    void set_routes(const std::vector<WebhookRouteConfig>& routes);

    /// Drains any events buffered when no callback was supplied.
    [[nodiscard]] std::vector<WatchEvent> drain_buffered_events();

private:
    void accept_loop();
    void handle_client(int client_fd);
    void dispatch_event(WatchEvent ev);

    EventCallback on_event_;
    std::atomic<bool> running_{false};
    std::atomic<bool> stop_flag_{false};
    std::atomic<int> bound_port_{0};
    int listen_fd_ = -1;
    std::string bound_host_;
    std::thread accept_thread_;

    mutable std::mutex routes_mutex_;
    std::vector<WebhookRouteConfig> routes_;

    mutable std::mutex buffer_mutex_;
    std::vector<WatchEvent> buffered_events_;
};

} // namespace ciel::watch
