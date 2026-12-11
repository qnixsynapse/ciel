#include "bridge/agent_bridge.hpp"

#include <QCoreApplication>
#include <QEventLoop>
#include <QTimer>

#include <arpa/inet.h>
#include <atomic>
#include <cassert>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <netinet/in.h>
#include <string>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>

namespace fs = std::filesystem;

namespace {

struct MockServer {
    int fd = -1;
    int port = 0;
    std::atomic<bool> stop{false};
    std::thread thread;

    template <typename Handler>
    void start(Handler handler) {
        fd = ::socket(AF_INET, SOCK_STREAM, 0);
        assert(fd >= 0);
        int opt = 1;
        setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        addr.sin_port = 0;
        assert(::bind(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0);
        assert(::listen(fd, 8) == 0);

        socklen_t len = sizeof(addr);
        int rc = ::getsockname(fd, reinterpret_cast<sockaddr*>(&addr), &len);
        assert(rc == 0);
        (void)rc;
        port = ntohs(addr.sin_port);

        thread = std::thread([this, handler = std::move(handler)]() mutable {
            while (!stop.load()) {
                fd_set rfds;
                FD_ZERO(&rfds);
                FD_SET(fd, &rfds);
                timeval tv{0, 50000};
                int r = ::select(fd + 1, &rfds, nullptr, nullptr, &tv);
                if (r <= 0) continue;
                int cli = ::accept(fd, nullptr, nullptr);
                if (cli < 0) continue;

                std::string req;
                char buf[4096];
                while (true) {
                    ssize_t n = ::recv(cli, buf, sizeof(buf), 0);
                    if (n <= 0) break;
                    req.append(buf, static_cast<size_t>(n));
                    size_t hdr_end = req.find("\r\n\r\n");
                    if (hdr_end != std::string::npos) {
                        size_t cl_pos = req.find("Content-Length:");
                        size_t cl = 0;
                        if (cl_pos != std::string::npos && cl_pos < hdr_end) {
                            cl = static_cast<size_t>(std::stoul(req.substr(cl_pos + 15)));
                        }
                        if (req.size() >= hdr_end + 4 + cl) break;
                    }
                }
                handler(cli, req);
                ::close(cli);
            }
        });
    }

    ~MockServer() {
        stop.store(true);
        if (thread.joinable()) thread.join();
        if (fd >= 0) ::close(fd);
    }
};

bool pumpUntil(const std::function<bool()>& pred, int timeout_ms) {
    QEventLoop loop;
    QTimer check;
    QTimer timeout;
    bool ok = false;
    check.setInterval(15);
    timeout.setSingleShot(true);
    QObject::connect(&check, &QTimer::timeout, [&]() {
        if (pred()) {
            ok = true;
            loop.quit();
        }
    });
    QObject::connect(&timeout, &QTimer::timeout, &loop, &QEventLoop::quit);
    check.start();
    timeout.start(timeout_ms);
    if (!pred()) {
        loop.exec();
    } else {
        ok = true;
    }
    return ok;
}

void test_studio_idle_wakeup(const fs::path& base_tmp) {
    std::atomic<int> chat_step{0};
    std::atomic<bool> saw_detach_note{false};
    std::atomic<bool> saw_idle_event{false};

    MockServer srv;
    srv.start([&](int cli, const std::string& req) {
        if (req.find("GET /v1/models ") == 0) {
            std::string body = R"({"data":[{"id":"mock-studio-model"}]})";
            std::string resp = "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nContent-Length: " +
                               std::to_string(body.size()) + "\r\nConnection: close\r\n\r\n" + body;
            ::send(cli, resp.data(), resp.size(), 0);
            return;
        }
        if (req.find("POST /v1/chat/completions ") == 0) {
            int step = chat_step.fetch_add(1);
            size_t hdr_end = req.find("\r\n\r\n");
            nlohmann::json body = nlohmann::json::parse(req.substr(hdr_end + 4));
            std::string dump_msgs = body["messages"].dump();

            std::string hdr = "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\nCache-Control: no-cache\r\nConnection: close\r\n\r\n";
            ::send(cli, hdr.data(), hdr.size(), 0);

            if (step == 0) {
                nlohmann::json tcs = nlohmann::json::array({{
                    {"index", 0}, {"id", "st_idle_0"}, {"type", "function"},
                    {"function", {
                        {"name", "python_shell"},
                        {"arguments", nlohmann::json({
                            {"brief", "Studio idle bg job"},
                            {"code", "import time\ntime.sleep(0.35)\nfor i in range(5):\n    print(f'studio_idle_{i}')\n"},
                            {"timeout", 0.0}
                        }).dump()}
                    }}
                }});
                nlohmann::json chunk = {{"choices", nlohmann::json::array({{{"index", 0}, {"delta", {{"tool_calls", tcs}}}}})}};
                std::string line = "data: " + chunk.dump() + "\n\ndata: [DONE]\n\n";
                ::send(cli, line.data(), line.size(), 0);
            } else if (step == 1) {
                if (dump_msgs.find("END YOUR TURN") != std::string::npos &&
                    dump_msgs.find("jobs.wait()") != std::string::npos) {
                    saw_detach_note.store(true);
                }
                nlohmann::json chunk = {{"choices", nlohmann::json::array({{{"index", 0}, {"delta", {{"content", "Detached; ending turn."}}}}})}};
                std::string line = "data: " + chunk.dump() + "\n\ndata: [DONE]\n\n";
                ::send(cli, line.data(), line.size(), 0);
            } else {
                if (dump_msgs.find("[Event @ ") != std::string::npos &&
                    dump_msgs.find("status=done") != std::string::npos &&
                    dump_msgs.find("Full output:") != std::string::npos &&
                    dump_msgs.find("studio_idle_0") != std::string::npos &&
                    dump_msgs.find("studio_idle_4") != std::string::npos &&
                    dump_msgs.find("Full output log:") == std::string::npos) {
                    saw_idle_event.store(true);
                }
                nlohmann::json chunk = {{"choices", nlohmann::json::array({{{"index", 0}, {"delta", {{"content", "Handled studio idle job."}}}}})}};
                std::string line = "data: " + chunk.dump() + "\n\ndata: [DONE]\n\n";
                ::send(cli, line.data(), line.size(), 0);
            }
        }
    });

    ciel::Config cfg;
    cfg.provider = "openai";
    cfg.llama_url = "http://127.0.0.1:" + std::to_string(srv.port);
    cfg.memory_dir = (base_tmp / "mem_idle").string();
    cfg.jobs_registry_dir = (base_tmp / "jobs_idle").string();
    cfg.settings_path = (base_tmp / "settings_idle.json").string();

    ciel::studio::AgentBridge bridge(cfg);
    int started_cnt = 0;
    int finished_cnt = 0;
    bool initialized_done = false;
    QObject::connect(&bridge, &ciel::studio::AgentBridge::initialized, &bridge, [&]() {
        initialized_done = true;
    });
    QObject::connect(&bridge, &ciel::studio::AgentBridge::turnStarted, &bridge, [&]() {
        ++started_cnt;
    });
    QObject::connect(&bridge, &ciel::studio::AgentBridge::turnFinished, &bridge, [&]() {
        ++finished_cnt;
    });

    bridge.start();
    assert(pumpUntil([&]() { return initialized_done; }, 10000));

    bridge.sendUserTurn(QStringLiteral("Run background task"));

    // First turn completes while background job is still sleeping -> bridge becomes idle
    assert(pumpUntil([&]() { return finished_cnt >= 1 && !bridge.isBusy(); }, 10000));
    assert(chat_step.load() == 2);

    // Job finishes while Studio is idle -> AgentBridge must wake up and run one system event turn
    assert(pumpUntil([&]() { return finished_cnt >= 2 && !bridge.isBusy(); }, 15000));

    // Pump for 300ms to confirm no duplicate delivery occurs
    pumpUntil([]() { return false; }, 300);

    assert(started_cnt == 2);
    assert(finished_cnt == 2);
    assert(chat_step.load() == 3);
    assert(saw_detach_note.load());
    assert(saw_idle_event.load());
}

void test_studio_inflight_no_duplicate(const fs::path& base_tmp) {
    std::atomic<int> chat_step{0};
    std::atomic<int> event_seen_count{0};

    MockServer srv;
    srv.start([&](int cli, const std::string& req) {
        if (req.find("GET /v1/models ") == 0) {
            std::string body = R"({"data":[{"id":"mock-studio-model"}]})";
            std::string resp = "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nContent-Length: " +
                               std::to_string(body.size()) + "\r\nConnection: close\r\n\r\n" + body;
            ::send(cli, resp.data(), resp.size(), 0);
            return;
        }
        if (req.find("POST /v1/chat/completions ") == 0) {
            int step = chat_step.fetch_add(1);
            size_t hdr_end = req.find("\r\n\r\n");
            nlohmann::json body = nlohmann::json::parse(req.substr(hdr_end + 4));
            std::string dump_msgs = body["messages"].dump();

            if (step == 1) {
                // Hold step 1 briefly so the 0.15s background job completes while this turn is still in-flight
                std::this_thread::sleep_for(std::chrono::milliseconds(450));
            }
            if (step >= 2 && dump_msgs.find("studio_inflight_ok") != std::string::npos) {
                event_seen_count.fetch_add(1);
            }

            std::string hdr = "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\nCache-Control: no-cache\r\nConnection: close\r\n\r\n";
            ::send(cli, hdr.data(), hdr.size(), 0);

            if (step == 0) {
                nlohmann::json tcs = nlohmann::json::array({{
                    {"index", 0}, {"id", "st_inf_0"}, {"type", "function"},
                    {"function", {
                        {"name", "python_shell"},
                        {"arguments", nlohmann::json({
                            {"brief", "Studio inflight bg job"},
                            {"code", "import time\ntime.sleep(0.15)\nprint('studio_inflight_ok')\n"},
                            {"timeout", 0.0}
                        }).dump()}
                    }}
                }});
                nlohmann::json chunk = {{"choices", nlohmann::json::array({{{"index", 0}, {"delta", {{"tool_calls", tcs}}}}})}};
                std::string line = "data: " + chunk.dump() + "\n\ndata: [DONE]\n\n";
                ::send(cli, line.data(), line.size(), 0);
            } else if (step == 1) {
                nlohmann::json chunk = {{"choices", nlohmann::json::array({{{"index", 0}, {"delta", {{"content", "First response."}}}}})}};
                std::string line = "data: " + chunk.dump() + "\n\ndata: [DONE]\n\n";
                ::send(cli, line.data(), line.size(), 0);
            } else {
                nlohmann::json chunk = {{"choices", nlohmann::json::array({{{"index", 0}, {"delta", {{"content", "Processed in-flight event."}}}}})}};
                std::string line = "data: " + chunk.dump() + "\n\ndata: [DONE]\n\n";
                ::send(cli, line.data(), line.size(), 0);
            }
        }
    });

    ciel::Config cfg;
    cfg.provider = "openai";
    cfg.llama_url = "http://127.0.0.1:" + std::to_string(srv.port);
    cfg.memory_dir = (base_tmp / "mem_inflight").string();
    cfg.jobs_registry_dir = (base_tmp / "jobs_inflight").string();
    cfg.settings_path = (base_tmp / "settings_inflight.json").string();

    ciel::studio::AgentBridge bridge(cfg);
    int started_cnt = 0;
    int finished_cnt = 0;
    bool initialized_done = false;
    QObject::connect(&bridge, &ciel::studio::AgentBridge::initialized, &bridge, [&]() {
        initialized_done = true;
    });
    QObject::connect(&bridge, &ciel::studio::AgentBridge::turnStarted, &bridge, [&]() {
        ++started_cnt;
    });
    QObject::connect(&bridge, &ciel::studio::AgentBridge::turnFinished, &bridge, [&]() {
        ++finished_cnt;
    });

    bridge.start();
    assert(pumpUntil([&]() { return initialized_done; }, 10000));

    bridge.sendUserTurn(QStringLiteral("Run fast background task"));
    assert(pumpUntil([&]() { return finished_cnt >= 1 && !bridge.isBusy(); }, 15000));

    // Pump for 300ms to confirm no duplicate idle-triggered turn fires
    pumpUntil([]() { return false; }, 300);

    assert(started_cnt == 1);
    assert(finished_cnt == 1);
    assert(chat_step.load() == 3);
    assert(event_seen_count.load() == 1);
}

} // namespace

int main(int argc, char** argv) {
    const fs::path prev_cwd = fs::current_path();
    const fs::path base_tmp = fs::temp_directory_path() / (
        "ciel_studio_tests_" + std::to_string(::getpid())
    );
    fs::remove_all(base_tmp);
    fs::create_directories(base_tmp / "xdg_config");
    fs::create_directories(base_tmp / "xdg_data");

    ::setenv("XDG_CONFIG_HOME", (base_tmp / "xdg_config").c_str(), 1);
    ::setenv("XDG_DATA_HOME", (base_tmp / "xdg_data").c_str(), 1);

    QCoreApplication app(argc, argv);

    test_studio_idle_wakeup(base_tmp);
    test_studio_inflight_no_duplicate(base_tmp);

    fs::current_path(prev_cwd);
    fs::remove_all(base_tmp);
    return 0;
}
