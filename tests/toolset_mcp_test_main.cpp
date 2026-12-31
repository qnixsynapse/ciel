#include "config.hpp"
#include "toolset_manager.hpp"
#include "toolset_mcp_client.hpp"

#include <arpa/inet.h>
#include <atomic>
#include <cassert>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <iostream>
#include <netinet/in.h>
#include <nlohmann/json.hpp>
#include <poll.h>
#include <sstream>
#include <string>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>
#include <vector>

namespace fs = std::filesystem;
using json = nlohmann::json;

namespace {

class MockMcpServer {
public:
    MockMcpServer() = default;
    ~MockMcpServer() { stop(); }

    std::string start() {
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
        return "http://127.0.0.1:" + std::to_string(port_) + "/mcp";
    }

    void stop() {
        if (stop_.exchange(true)) return;
        if (thread_.joinable()) thread_.join();
        if (listen_fd_ >= 0) {
            ::close(listen_fd_);
            listen_fd_ = -1;
        }
    }

    std::atomic<bool> saw_init{false};
    std::atomic<bool> saw_initialized_notif{false};
    std::atomic<bool> saw_delete{false};
    std::atomic<int> call_count{0};
    std::string required_bearer = "secret-tok";

private:
    void loop() {
        while (!stop_.load()) {
            pollfd pfd{};
            pfd.fd = listen_fd_;
            pfd.events = POLLIN;
            if (::poll(&pfd, 1, 50) <= 0) continue;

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
                        std::string low = raw.substr(0, header_end);
                        for (char& c : low) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
                        auto pos = low.find("content-length:");
                        if (pos != std::string::npos) {
                            auto end = low.find("\r\n", pos);
                            content_len = static_cast<size_t>(std::strtoul(low.substr(pos + 15, end - (pos + 15)).c_str(), nullptr, 10));
                        }
                    }
                }
                if (header_end != std::string::npos && raw.size() >= header_end + 4 + content_len) break;
            }
            if (header_end == std::string::npos) {
                ::close(cfd);
                continue;
            }

            std::string hdrs = raw.substr(0, header_end);
            std::string line = hdrs.substr(0, hdrs.find("\r\n"));
            std::string method = line.substr(0, line.find(' '));
            std::string body = raw.substr(header_end + 4, content_len);

            std::string status = "200 OK";
            std::string ct = "application/json";
            std::vector<std::pair<std::string, std::string>> resp_hdrs;
            std::string resp_body;

            if (!required_bearer.empty() && hdrs.find("Bearer " + required_bearer) == std::string::npos) {
                status = "401 Unauthorized";
                resp_hdrs.emplace_back("WWW-Authenticate", R"(Bearer resource_metadata="http://127.0.0.1/.well-known/oauth-protected-resource")");
                resp_body = R"({"error":"unauthorized"})";
            } else if (method == "DELETE") {
                saw_delete.store(true);
                status = "204 No Content";
            } else {
                json req = json::parse(body, nullptr, false);
                const std::string m = req.value("method", "");
                const json id = req.contains("id") ? req["id"] : json(nullptr);
                if (m == "initialize") {
                    saw_init.store(true);
                    resp_hdrs.emplace_back("Mcp-Session-Id", "mcp-sess-1");
                    resp_body = json{
                        {"jsonrpc", "2.0"},
                        {"id", id},
                        {"result", {{"protocolVersion", "2025-03-26"}, {"serverInfo", {{"name", "mock"}}}}}
                    }.dump();
                } else if (m == "notifications/initialized") {
                    saw_initialized_notif.store(true);
                    status = "202 Accepted";
                } else if (m == "tools/list") {
                    const std::string cursor = req.value("params", json::object()).value("cursor", "");
                    if (cursor.empty()) {
                        resp_body = json{
                            {"jsonrpc", "2.0"},
                            {"id", id},
                            {"result", {
                                {"tools", json::array({
                                    {{"name", "echo"}, {"description", "Echo text"}, {"inputSchema", {{"type", "object"}, {"properties", {{"text", {{"type", "string"}}}}}, {"required", json::array({"text"})}}}}
                                })},
                                {"nextCursor", "page2"}
                            }}
                        }.dump();
                    } else {
                        resp_body = json{
                            {"jsonrpc", "2.0"},
                            {"id", id},
                            {"result", {
                                {"tools", json::array({
                                    {{"name", "add"}, {"description", "Add numbers via SSE"}, {"inputSchema", {{"type", "object"}, {"properties", {{"a", {{"type", "number"}}}, {"b", {{"type", "number"}}}}}}}}
                                })}
                            }}
                        }.dump();
                    }
                } else if (m == "tools/call") {
                    call_count.fetch_add(1);
                    const auto params = req.value("params", json::object());
                    const std::string tname = params.value("name", "");
                    const auto args = params.value("arguments", json::object());
                    if (tname == "echo") {
                        resp_body = json{
                            {"jsonrpc", "2.0"},
                            {"id", id},
                            {"result", {{"content", json::array({{{"type", "text"}, {"text", "echo:" + args.value("text", "")}}})}}}
                        }.dump();
                    } else if (tname == "add") {
                        ct = "text/event-stream";
                        double sum = args.value("a", 0.0) + args.value("b", 0.0);
                        json msg = {
                            {"jsonrpc", "2.0"},
                            {"id", id},
                            {"result", {{"content", json::array({{{"type", "text"}, {"text", std::to_string(static_cast<int>(sum))}}})}}}
                        };
                        resp_body = "event: message\ndata: " + msg.dump() + "\n\n";
                    } else {
                        resp_body = json{
                            {"jsonrpc", "2.0"},
                            {"id", id},
                            {"result", {{"isError", true}, {"content", json::array({{{"type", "text"}, {"text", "unknown tool"}}})}}}
                        }.dump();
                    }
                }
            }

            std::ostringstream oss;
            oss << "HTTP/1.1 " << status << "\r\n"
                << "Content-Type: " << ct << "\r\n";
            for (const auto& [k, v] : resp_hdrs) oss << k << ": " << v << "\r\n";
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

    std::atomic<bool> stop_{false};
    std::thread thread_;
    int listen_fd_ = -1;
    int port_ = 0;
};

void test_mcp_client_and_manager() {
    MockMcpServer srv;
    const std::string url = srv.start();

    fs::path tmp = fs::temp_directory_path() / "ciel_toolset_mcp_test";
    std::error_code ec;
    fs::remove_all(tmp, ec);

    ciel::ToolsetManager mgr(tmp.string());
    ciel::ToolsetConfig cfg;
    cfg.name = "demo";
    cfg.url = url;
    cfg.description = "Demo MCP server";
    cfg.enabled = true;
    cfg.auth_mode = ciel::ToolsetAuthMode::Bearer;
    cfg.bearer_token = "secret-tok";

    mgr.set_configs({cfg});
    // connect_enabled_if_needed() connects enabled-but-disconnected toolsets once
    assert(mgr.connect_enabled_if_needed() == 1);
    assert(mgr.connect_enabled_if_needed() == 0);
    assert(srv.saw_init.load());
    assert(srv.saw_initialized_notif.load());

    // Enabled + connected toolset exposes native OpenAI-spec tools in deterministic sorted order
    json tools = mgr.build_tool_schemas();
    assert(tools.size() == 2);
    assert(tools[0]["type"] == "function");
    assert(tools[0]["function"]["name"] == "toolset__demo__add");
    assert(tools[1]["function"]["name"] == "toolset__demo__echo");

    // Disabling removes tools from OpenAI tools array immediately
    assert(mgr.set_enabled("demo", false));
    assert(mgr.build_tool_schemas().empty());
    assert(mgr.set_enabled("demo", true));
    assert(mgr.build_tool_schemas().size() == 2);

    // Call JSON response tool
    assert(mgr.has_tool("toolset__demo__echo"));
    ciel::McpCallResult res1;
    assert(mgr.call_tool("toolset__demo__echo", {{"text", "hi"}}, {}, res1));
    assert(res1.text == "echo:hi");

    // Call SSE response tool
    ciel::McpCallResult res2;
    assert(mgr.call_tool("toolset__demo__add", {{"a", 2}, {"b", 3}}, {}, res2));
    assert(res2.text == "5");

    // Unknown tool guard returns helpful error naming available tools
    ciel::McpCallResult res_unk;
    assert(!mgr.call_tool("nonexistent_tool", {}, {}, res_unk));
    assert(res_unk.error.find("unknown tool `nonexistent_tool`") != std::string::npos);
    assert(res_unk.error.find("python_shell") != std::string::npos);
    assert(res_unk.error.find("toolset__demo__echo") != std::string::npos);

    // Disconnect sends DELETE with Mcp-Session-Id
    mgr.disconnect_all();
    assert(srv.saw_delete.load());

    // After disconnect, disabled toolset is skipped; re-enabling reconnects it
    assert(mgr.set_enabled("demo", false));
    assert(mgr.connect_enabled_if_needed() == 0);
    assert(mgr.set_enabled("demo", true));
    assert(mgr.connect_enabled_if_needed() == 1);
    assert(mgr.build_tool_schemas().size() == 2);
    mgr.disconnect_all();
    fs::remove_all(tmp, ec);
}

void test_config_toolsets_persistence() {
    fs::path tmp = fs::temp_directory_path() / "ciel_toolset_cfg_test.json";
    std::error_code ec;
    fs::remove(tmp, ec);

    ciel::Config cfg;
    ciel::ToolsetConfig ts;
    ts.name = "gh";
    ts.url = "https://mcp.example.com/github";
    ts.description = "GitHub";
    ts.auth_mode = ciel::ToolsetAuthMode::OAuth;
    cfg.toolsets.push_back(ts);

    assert(ciel::save_settings(cfg, tmp.string()));
    ciel::Config loaded;
    assert(ciel::load_settings(loaded, tmp.string()));
    assert(loaded.toolsets.size() == 1);
    assert(loaded.toolsets[0] == ts);
    fs::remove(tmp, ec);
}

} // namespace

int main() {
    test_mcp_client_and_manager();
    test_config_toolsets_persistence();
    std::cout << "All toolset MCP tests passed!\n";
    return 0;
}
