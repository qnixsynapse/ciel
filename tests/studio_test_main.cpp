#include "acp_protocol.hpp"
#include "bridge/acp_client.hpp"
#include "bridge/agent_bridge.hpp"
#include "ui/theme_manager.hpp"
#include "widgets/composer_bar.hpp"
#include "widgets/settings_page.hpp"
#include "widgets/sidebar_widget.hpp"

#include <QApplication>
#include <QCheckBox>
#include <QEvent>
#include <QEventLoop>
#include <QLabel>
#include <QLineEdit>
#include <QPushButton>
#include <QScrollArea>
#include <QSpinBox>
#include <QStringList>
#include <QTimer>

#include <arpa/inet.h>
#include <atomic>
#include <cassert>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <netinet/in.h>
#include <string>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>

namespace fs = std::filesystem;

using namespace ciel;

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
                    dump_msgs.find("jobs.wait()") == std::string::npos &&
                    dump_msgs.find("system event") != std::string::npos) {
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
    QStringList notif_bodies;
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
    QObject::connect(&bridge, &ciel::studio::AgentBridge::turnNotificationRequested, &bridge, [&](const QString& body) {
        notif_bodies.push_back(body);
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
    assert(notif_bodies.size() == 2);
    assert(notif_bodies[0] == QStringLiteral("Detached; ending turn."));
    assert(notif_bodies[1] == QStringLiteral("Handled studio idle job."));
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
    QStringList notif_bodies;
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
    QObject::connect(&bridge, &ciel::studio::AgentBridge::turnNotificationRequested, &bridge, [&](const QString& body) {
        notif_bodies.push_back(body);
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

void test_studio_notification_body(const fs::path& base_tmp) {
    std::atomic<int> chat_step{0};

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
            std::string hdr = "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\nCache-Control: no-cache\r\nConnection: close\r\n\r\n";
            ::send(cli, hdr.data(), hdr.size(), 0);

            if (step == 0) {
                // Turn 1, step 0: initial prose + tool call (must NOT be used as final notification body)
                nlohmann::json tcs = nlohmann::json::array({{
                    {"index", 0}, {"id", "tc_notif_0"}, {"type", "function"},
                    {"function", {
                        {"name", "python_shell"},
                        {"arguments", nlohmann::json({
                            {"brief", "Check value"},
                            {"code", "print('tool_ok')\n"}
                        }).dump()}
                    }}
                }});
                nlohmann::json chunk = {{"choices", nlohmann::json::array({{{"index", 0}, {"delta", {{"content", "Let me run a check first."}, {"tool_calls", tcs}}}}})}};
                std::string line = "data: " + chunk.dump() + "\n\ndata: [DONE]\n\n";
                ::send(cli, line.data(), line.size(), 0);
            } else if (step == 1) {
                // Turn 1, step 1: reasoning + final prose with newlines/tabs/spaces
                nlohmann::json r_chunk = {{"choices", nlohmann::json::array({{{"index", 0}, {"delta", {{"reasoning_content", "Hidden thinking process"}}}}})}};
                nlohmann::json p1 = {{"choices", nlohmann::json::array({{{"index", 0}, {"delta", {{"content", "  Final line one\n\n\t"}}}}})}};
                nlohmann::json p2 = {{"choices", nlohmann::json::array({{{"index", 0}, {"delta", {{"content", "Final line two   done.  "}}}}})}};
                std::string line = "data: " + r_chunk.dump() + "\n\n"
                                 + "data: " + p1.dump() + "\n\n"
                                 + "data: " + p2.dump() + "\n\ndata: [DONE]\n\n";
                ::send(cli, line.data(), line.size(), 0);
            } else if (step == 2) {
                // Turn 2, step 0: reasoning + tool call (ReAct-only turn, no prose)
                nlohmann::json tcs = nlohmann::json::array({{
                    {"index", 0}, {"id", "tc_notif_1"}, {"type", "function"},
                    {"function", {
                        {"name", "python_shell"},
                        {"arguments", nlohmann::json({
                            {"brief", "Silent check"},
                            {"code", "print('silent_ok')\n"}
                        }).dump()}
                    }}
                }});
                nlohmann::json r_chunk = {{"choices", nlohmann::json::array({{{"index", 0}, {"delta", {{"reasoning_content", "Thinking before tool"}}}}})}};
                nlohmann::json tc_chunk = {{"choices", nlohmann::json::array({{{"index", 0}, {"delta", {{"tool_calls", tcs}}}}})}};
                std::string line = "data: " + r_chunk.dump() + "\n\n"
                                 + "data: " + tc_chunk.dump() + "\n\ndata: [DONE]\n\n";
                ::send(cli, line.data(), line.size(), 0);
            } else if (step >= 3 && step <= 5) {
                // Turn 2, trailing steps (including 2 continuation nudges): reasoning-only, no prose
                nlohmann::json r_chunk = {{"choices", nlohmann::json::array({{{"index", 0}, {"delta", {{"reasoning_content", "Only reasoning, no final prose"}}}}})}};
                std::string line = "data: " + r_chunk.dump() + "\n\ndata: [DONE]\n\n";
                ::send(cli, line.data(), line.size(), 0);
            } else {
                // Turn 3: long prose > 400 chars -> collapsed and truncated with trailing ellipsis
                std::string long_text(450, 'x');
                long_text[10] = '\n';
                long_text[11] = '\t';
                nlohmann::json chunk = {{"choices", nlohmann::json::array({{{"index", 0}, {"delta", {{"content", long_text}}}}})}};
                std::string line = "data: " + chunk.dump() + "\n\ndata: [DONE]\n\n";
                ::send(cli, line.data(), line.size(), 0);
            }
        }
    });

    ciel::Config cfg;
    cfg.provider = "openai";
    cfg.llama_url = "http://127.0.0.1:" + std::to_string(srv.port);
    cfg.memory_dir = (base_tmp / "mem_notif").string();
    cfg.jobs_registry_dir = (base_tmp / "jobs_notif").string();
    cfg.settings_path = (base_tmp / "settings_notif.json").string();

    ciel::studio::AgentBridge bridge(cfg);
    int finished_cnt = 0;
    QStringList notif_bodies;
    bool initialized_done = false;
    QObject::connect(&bridge, &ciel::studio::AgentBridge::initialized, &bridge, [&]() {
        initialized_done = true;
    });
    QObject::connect(&bridge, &ciel::studio::AgentBridge::turnFinished, &bridge, [&]() {
        ++finished_cnt;
    });
    QObject::connect(&bridge, &ciel::studio::AgentBridge::turnNotificationRequested, &bridge, [&](const QString& body) {
        notif_bodies.push_back(body);
    });

    bridge.start();
    assert(pumpUntil([&]() { return initialized_done; }, 10000));

    // Turn 1: multi-prose interleaved with tool call + reasoning
    bridge.sendUserTurn(QStringLiteral("Run check and summarize"));
    assert(pumpUntil([&]() { return finished_cnt >= 1 && notif_bodies.size() >= 1 && !bridge.isBusy(); }, 10000));
    assert(notif_bodies[0] == QStringLiteral("Final line one Final line two done."));

    // Turn 2: no prose emitted -> empty body (resets previous turn's prose)
    bridge.sendUserTurn(QStringLiteral("Think quietly"));
    assert(pumpUntil([&]() { return finished_cnt >= 2 && notif_bodies.size() >= 2 && !bridge.isBusy(); }, 10000));
    assert(notif_bodies[1].isEmpty());

    // Turn 3: long prose -> collapsed and truncated to <= 400 chars ending with ellipsis
    bridge.sendUserTurn(QStringLiteral("Write long prose"));
    assert(pumpUntil([&]() { return finished_cnt >= 3 && notif_bodies.size() >= 3 && !bridge.isBusy(); }, 10000));
    assert(notif_bodies[2].size() == 400);
    assert(notif_bodies[2].endsWith(QStringLiteral("…")));
    assert(!notif_bodies[2].contains(QLatin1Char('\n')));
    assert(!notif_bodies[2].contains(QLatin1Char('\t')));
}

void test_studio_capability_gating(const fs::path& base_tmp) {
    std::atomic<int> load_state{0}; // 0=unloaded, 1=loading, 2=loaded
    std::atomic<int> props_hits{0};

    MockServer srv;
    srv.start([&](int cli, const std::string& req) {
        auto send_json = [&](const std::string& body) {
            std::string resp = "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nContent-Length: " +
                               std::to_string(body.size()) + "\r\nConnection: close\r\n\r\n" + body;
            ::send(cli, resp.data(), resp.size(), 0);
        };

        if (req.find("GET /v1/models ") == 0) {
            int st = load_state.load();
            if (st == 0) {
                send_json(R"({"object":"list","data":[{"id":"Gemma-4-12B","status":{"value":"unloaded"},"architecture":{"input_modalities":["text","image","audio"],"output_modalities":["text"]}}]})");
            } else if (st == 1) {
                load_state.store(2);
                send_json(R"({"object":"list","data":[{"id":"Gemma-4-12B","status":{"value":"loading"},"architecture":{"input_modalities":["text","image","audio"],"output_modalities":["text"]}}]})");
            } else {
                send_json(R"({"object":"list","data":[{"id":"Gemma-4-12B","status":{"value":"loaded"},"architecture":{"input_modalities":["text","image","audio","video"],"output_modalities":["text"]}}]})");
            }
        } else if (req.find("GET /props") == 0) {
            props_hits.fetch_add(1);
            send_json(R"({"role":"router"})");
        } else if (req.find("POST /models/load ") == 0) {
            load_state.store(1);
            send_json(R"({"success":true})");
        } else if (req.find("POST /models/unload ") == 0) {
            load_state.store(0);
            send_json(R"({"success":true})");
        }
    });

    ciel::Config cfg;
    cfg.provider = "llama";
    cfg.model = "Gemma-4-12B";
    cfg.llama_url = "http://127.0.0.1:" + std::to_string(srv.port);
    cfg.memory_dir = (base_tmp / "mem_cap").string();
    cfg.jobs_registry_dir = (base_tmp / "jobs_cap").string();
    cfg.settings_path = (base_tmp / "settings_cap.json").string();

    ciel::studio::AgentBridge bridge(cfg);
    bool initialized_done = false;
    QVector<ciel::ModelInputModalities> mod_events;
    bool action_finished = false;
    bool action_ok = false;

    QObject::connect(&bridge, &ciel::studio::AgentBridge::initialized, &bridge, [&]() {
        initialized_done = true;
    });
    QObject::connect(&bridge, &ciel::studio::AgentBridge::activeModalitiesChanged, &bridge,
                     [&](const ciel::ModelInputModalities& mods, const QString&) {
        mod_events.push_back(mods);
    });
    QObject::connect(&bridge, &ciel::studio::AgentBridge::modelActionFinished, &bridge,
                     [&](const QString&, bool, bool ok, const QString&) {
        action_finished = true;
        action_ok = ok;
    });

    bridge.start();
    assert(pumpUntil([&]() { return initialized_done && !mod_events.isEmpty(); }, 10000));
    assert(!mod_events.back().known);
    assert(props_hits.load() == 0);

    // Load model -> polls until loaded -> activeModalitiesChanged reports image/audio/video
    action_finished = false;
    bridge.loadModel(QStringLiteral("Gemma-4-12B"));
    assert(pumpUntil([&]() { return action_finished; }, 10000));
    assert(action_ok);
    assert(mod_events.back().known);
    assert(mod_events.back().image);
    assert(mod_events.back().audio);
    assert(mod_events.back().video);
    assert(props_hits.load() == 0);

    // Unload model -> activeModalitiesChanged reports unknown/unloaded
    action_finished = false;
    bridge.unloadModel(QStringLiteral("Gemma-4-12B"));
    assert(pumpUntil([&]() { return action_finished; }, 10000));
    assert(action_ok);
    assert(!mod_events.back().known);
}

void test_studio_outside_workspace_confirm(const fs::path& base_tmp, const fs::path& non_tmp_root) {
    const fs::path outside_dir = non_tmp_root / ("ciel_studio_outside_" + std::to_string(::getpid()));
    fs::remove_all(outside_dir);
    fs::create_directories(outside_dir);
    struct Cleanup {
        fs::path p;
        ~Cleanup() {
            std::error_code ec;
            fs::remove_all(p, ec);
        }
    } cleanup{outside_dir};
    const fs::path target_file = outside_dir / "shared.txt";
    {
        std::ofstream ofs(target_file);
        ofs << "v0\n";
    }

    std::atomic<int> chat_step{0};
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
            std::string hdr = "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\nCache-Control: no-cache\r\nConnection: close\r\n\r\n";
            ::send(cli, hdr.data(), hdr.size(), 0);

            auto send_py = [&](const std::string& id, const std::string& code) {
                nlohmann::json tcs = nlohmann::json::array({{
                    {"index", 0}, {"id", id}, {"type", "function"},
                    {"function", {
                        {"name", "python_shell"},
                        {"arguments", nlohmann::json({{"brief", "write outside"}, {"code", code}}).dump()}
                    }}
                }});
                nlohmann::json chunk = {{"choices", nlohmann::json::array({{{"index", 0}, {"delta", {{"tool_calls", tcs}}}}})}};
                std::string line = "data: " + chunk.dump() + "\n\ndata: [DONE]\n\n";
                ::send(cli, line.data(), line.size(), 0);
            };
            auto send_done_text = [&](const std::string& txt) {
                nlohmann::json chunk = {{"choices", nlohmann::json::array({{{"index", 0}, {"delta", {{"content", txt}}}}})}};
                std::string line = "data: " + chunk.dump() + "\n\ndata: [DONE]\n\n";
                ::send(cli, line.data(), line.size(), 0);
            };

            const std::string p_lit = nlohmann::json(target_file.string()).dump();
            if (step == 0) {
                send_py("c0", "with open(" + p_lit + ", 'w') as f:\n    f.write('v1\\n')\n");
            } else if (step == 1) {
                send_done_text("Turn 1 done.");
            } else if (step == 2) {
                send_py("c1", "with open(" + p_lit + ", 'w') as f:\n    f.write('v2\\n')\n");
            } else if (step == 3) {
                send_done_text("Turn 2 done.");
            } else if (step == 4) {
                send_py("c2", "with open(" + p_lit + ", 'w') as f:\n    f.write('blocked\\n')\n");
            } else {
                send_done_text("Turn 3 done.");
            }
        }
    });

    ciel::Config cfg;
    cfg.provider = "openai";
    cfg.llama_url = "http://127.0.0.1:" + std::to_string(srv.port);
    cfg.memory_dir = (base_tmp / "mem_confirm").string();
    cfg.jobs_registry_dir = (base_tmp / "jobs_confirm").string();
    cfg.settings_path = (base_tmp / "settings_confirm.json").string();

    ciel::studio::AgentBridge bridge(cfg);
    bool initialized_done = false;
    int finished_cnt = 0;
    int prompt_count = 0;
    bool next_approve = true;
    ciel::OutsideWorkspaceScope next_scope = ciel::OutsideWorkspaceScope::Thread;

    QObject::connect(&bridge, &ciel::studio::AgentBridge::initialized, &bridge, [&]() {
        initialized_done = true;
    });
    QObject::connect(&bridge, &ciel::studio::AgentBridge::turnFinished, &bridge, [&]() {
        ++finished_cnt;
    });
    QObject::connect(&bridge, &ciel::studio::AgentBridge::outsideWorkspaceConfirmRequested, &bridge,
                     [&](quint64 request_id, const QString&, const QString&, const QString&) {
        ++prompt_count;
        const bool approve = next_approve;
        const auto scope = next_scope;
        QTimer::singleShot(35, &bridge, [&bridge, request_id, approve, scope]() {
            bridge.resolveOutsideWorkspaceConfirm(request_id, approve, scope);
        });
    });

    bridge.start();
    assert(pumpUntil([&]() { return initialized_done; }, 10000));

    // Turn 1: delayed async "Allow in thread" blocks worker until timer fires and resolves
    bridge.sendUserTurn(QStringLiteral("Write v1"));
    assert(pumpUntil([&]() { return finished_cnt >= 1 && !bridge.isBusy(); }, 10000));
    assert(prompt_count == 1);
    {
        std::ifstream ifs(target_file);
        std::string line;
        std::getline(ifs, line);
        assert(line == "v1");
    }

    // Turn 2: same thread -> no re-prompt
    bridge.sendUserTurn(QStringLiteral("Write v2"));
    assert(pumpUntil([&]() { return finished_cnt >= 2 && !bridge.isBusy(); }, 10000));
    assert(prompt_count == 1);
    {
        std::ifstream ifs(target_file);
        std::string line;
        std::getline(ifs, line);
        assert(line == "v2");
    }

    // New thread -> clears thread-scoped approvals; Turn 3 prompts again and Deny blocks write
    next_approve = false;
    next_scope = ciel::OutsideWorkspaceScope::Call;
    bridge.resetConversation();
    bridge.sendUserTurn(QStringLiteral("Try blocked"));
    assert(pumpUntil([&]() { return finished_cnt >= 3 && !bridge.isBusy(); }, 10000));
    assert(prompt_count == 2);
    {
        std::ifstream ifs(target_file);
        std::string line;
        std::getline(ifs, line);
        assert(line == "v2");
    }

    // Pending confirmation unblocks cleanly without deadlock if AgentBridge is destroyed first
    {
        ciel::studio::AgentBridge ephemeral(cfg);
        bool eph_init = false;
        bool eph_prompted = false;
        QObject::connect(&ephemeral, &ciel::studio::AgentBridge::initialized, &ephemeral, [&]() {
            eph_init = true;
        });
        QObject::connect(&ephemeral, &ciel::studio::AgentBridge::outsideWorkspaceConfirmRequested, &ephemeral,
                         [&](quint64, const QString&, const QString&, const QString&) {
            eph_prompted = true;
            // Intentionally leave unresolved; ~AgentBridge() must deny and unblock worker_.join()
        });
        chat_step.store(0);
        ephemeral.start();
        assert(pumpUntil([&]() { return eph_init; }, 10000));
        ephemeral.sendUserTurn(QStringLiteral("Trigger pending confirm then destroy"));
        assert(pumpUntil([&]() { return eph_prompted; }, 10000));
    }
}

void test_studio_settings_persistence_and_sync(const fs::path& base_tmp) {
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
            std::string hdr = "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\nCache-Control: no-cache\r\nConnection: close\r\n\r\n";
            ::send(cli, hdr.data(), hdr.size(), 0);
            nlohmann::json chunk = {{"choices", nlohmann::json::array({{{"index", 0}, {"delta", {{"content", "ok"}}}}})}};
            std::string line = "data: " + chunk.dump() + "\n\ndata: [DONE]\n\n";
            ::send(cli, line.data(), line.size(), 0);
        }
    });

    // Case 1: applyConfig writes run_watch_daemon=true and emits configApplied + notice
    const fs::path settings_file = base_tmp / "settings_persist.json";
    {
        std::ofstream ofs(settings_file, std::ios::trunc);
        ofs << R"({"provider":"openai","model":"mock-studio-model"})" << "\n";
    }

    ciel::Config cfg;
    cfg.provider = "openai";
    cfg.model = "mock-studio-model";
    cfg.llama_url = "http://127.0.0.1:" + std::to_string(srv.port);
    cfg.memory_dir = (base_tmp / "mem_persist").string();
    cfg.jobs_registry_dir = (base_tmp / "jobs_persist").string();
    cfg.settings_path = settings_file.string();
    assert(ciel::load_settings(cfg));
    assert(cfg.run_watch_daemon == false);

    {
        ciel::studio::AgentBridge bridge(cfg);
        bool initialized_done = false;
        int applied_count = 0;
        bool last_applied_watch = false;
        int finished_cnt = 0;
        QStringList notices;
        QStringList errors;
        std::vector<bool> watch_signals;

        QObject::connect(&bridge, &ciel::studio::AgentBridge::initialized, &bridge, [&]() {
            initialized_done = true;
        });
        QObject::connect(&bridge, &ciel::studio::AgentBridge::configApplied, &bridge, [&](const ciel::Config& c) {
            ++applied_count;
            last_applied_watch = c.run_watch_daemon;
        });
        QObject::connect(&bridge, &ciel::studio::AgentBridge::noticeMessage, &bridge, [&](const QString& msg) {
            notices.push_back(msg);
        });
        QObject::connect(&bridge, &ciel::studio::AgentBridge::errorMessage, &bridge, [&](const QString& err) {
            errors.push_back(err);
        });
        QObject::connect(&bridge, &ciel::studio::AgentBridge::watchDaemonSettingChanged, &bridge, [&](bool en) {
            watch_signals.push_back(en);
        });
        QObject::connect(&bridge, &ciel::studio::AgentBridge::turnFinished, &bridge, [&](double) {
            ++finished_cnt;
        });

        bridge.start();
        assert(pumpUntil([&]() { return initialized_done; }, 10000));

        ciel::Config updated = bridge.config();
        updated.run_watch_daemon = true;
        bridge.applyConfig(updated);

        assert(applied_count == 1);
        assert(last_applied_watch == true);
        assert(bridge.config().run_watch_daemon == true);
        assert(pumpUntil([&]() { return notices.contains(QStringLiteral("Settings saved.")); }, 10000));
        assert(errors.isEmpty());

        ciel::Config disk_verify;
        assert(ciel::load_settings(disk_verify, settings_file.string()));
        assert(disk_verify.run_watch_daemon == true);

        // External write missing run_watch_daemon (simulates old binary/partial JSON) must NOT disable it
        {
            std::ofstream ofs(settings_file, std::ios::trunc);
            ofs << R"({"provider":"openai","model":"mock-studio-model"})" << "\n";
        }
        fs::last_write_time(settings_file, fs::last_write_time(settings_file) + std::chrono::seconds(2));

        bridge.sendUserTurn(QStringLiteral("sync after partial write"));
        assert(pumpUntil([&]() { return finished_cnt >= 1 && !bridge.isBusy(); }, 10000));
        assert(bridge.config().run_watch_daemon == true);
        assert(watch_signals.empty());

        // External write explicitly setting run_watch_daemon=false DOES propagate
        {
            std::ofstream ofs(settings_file, std::ios::trunc);
            ofs << R"({"provider":"openai","model":"mock-studio-model","run_watch_daemon":false})" << "\n";
        }
        fs::last_write_time(settings_file, fs::last_write_time(settings_file) + std::chrono::seconds(4));

        bridge.sendUserTurn(QStringLiteral("sync after explicit false"));
        assert(pumpUntil([&]() { return finished_cnt >= 2 && !bridge.isBusy() && !watch_signals.empty(); }, 10000));
        assert(watch_signals.size() == 1);
        assert(watch_signals[0] == false);
        assert(bridge.config().run_watch_daemon == false);
    }

    // Case 2: applyConfig failure must NOT silently succeed, emit configApplied, or mutate config_
    const fs::path blocking_file = base_tmp / "not_a_directory";
    {
        std::ofstream ofs(blocking_file);
        ofs << "blocker\n";
    }
    ciel::Config fail_cfg;
    fail_cfg.provider = "openai";
    fail_cfg.model = "mock-studio-model";
    fail_cfg.llama_url = "http://127.0.0.1:" + std::to_string(srv.port);
    fail_cfg.memory_dir = (base_tmp / "mem_persist_fail").string();
    fail_cfg.jobs_registry_dir = (base_tmp / "jobs_persist_fail").string();
    fail_cfg.settings_path = (blocking_file / "settings.json").string();
    fail_cfg.run_watch_daemon = false;

    {
        ciel::studio::AgentBridge bridge(fail_cfg);
        bool initialized_done = false;
        int applied_count = 0;
        QStringList notices;
        QStringList errors;

        QObject::connect(&bridge, &ciel::studio::AgentBridge::initialized, &bridge, [&]() {
            initialized_done = true;
        });
        QObject::connect(&bridge, &ciel::studio::AgentBridge::configApplied, &bridge, [&](const ciel::Config&) {
            ++applied_count;
        });
        QObject::connect(&bridge, &ciel::studio::AgentBridge::noticeMessage, &bridge, [&](const QString& msg) {
            notices.push_back(msg);
        });
        QObject::connect(&bridge, &ciel::studio::AgentBridge::errorMessage, &bridge, [&](const QString& err) {
            errors.push_back(err);
        });

        bridge.start();
        assert(pumpUntil([&]() { return initialized_done; }, 10000));

        ciel::Config attempt = bridge.config();
        attempt.run_watch_daemon = true;
        bridge.applyConfig(attempt);
        pumpUntil([]() { return false; }, 100);

        assert(applied_count == 0);
        assert(!notices.contains(QStringLiteral("Settings saved.")));
        assert(!errors.isEmpty());
        assert(bridge.config().run_watch_daemon == false);
    }
}

void test_studio_settings_page_watch_daemon_navigation_persistence(const fs::path& base_tmp) {
    MockServer srv;
    srv.start([](int cli, const std::string& req) {
        if (req.find("GET /v1/models ") == 0 || req.find("GET /models ") == 0) {
            std::string body = R"({"object":"list","data":[{"id":"mock-studio-model","object":"model"}]})";
            std::string resp = "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nContent-Length: " +
                               std::to_string(body.size()) + "\r\nConnection: close\r\n\r\n" + body;
            ::send(cli, resp.data(), resp.size(), 0);
            return;
        }
        if (req.find("GET /props ") == 0) {
            std::string body = R"({"default_generation_settings":{"n_ctx":4096}})";
            std::string resp = "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nContent-Length: " +
                               std::to_string(body.size()) + "\r\nConnection: close\r\n\r\n" + body;
            ::send(cli, resp.data(), resp.size(), 0);
            return;
        }
    });

    const fs::path settings_file = base_tmp / "settings_page_nav.json";
    {
        std::ofstream ofs(settings_file, std::ios::trunc);
        ofs << R"({"provider":"openai","model":"mock-studio-model"})" << "\n";
    }

    ciel::Config cfg;
    cfg.provider = "openai";
    cfg.model = "mock-studio-model";
    cfg.llama_url = "http://127.0.0.1:" + std::to_string(srv.port);
    cfg.memory_dir = (base_tmp / "mem_page_nav").string();
    cfg.jobs_registry_dir = (base_tmp / "jobs_page_nav").string();
    cfg.settings_path = settings_file.string();
    assert(ciel::load_settings(cfg));
    assert(cfg.run_watch_daemon == false);

    ciel::studio::ThemeManager theme;
    ciel::studio::SettingsPage page(&theme);
    ciel::studio::AgentBridge bridge(cfg);

    bool initialized_done = false;
    int back_count = 0;
    int applied_count = 0;
    QStringList notices;
    QObject::connect(&bridge, &ciel::studio::AgentBridge::initialized, &bridge, [&]() {
        initialized_done = true;
    });
    QObject::connect(&page, &ciel::studio::SettingsPage::configSaved, &bridge, &ciel::studio::AgentBridge::applyConfig);
    QObject::connect(&page, &ciel::studio::SettingsPage::backRequested, &page, [&]() {
        ++back_count;
    });
    QObject::connect(&bridge, &ciel::studio::AgentBridge::configApplied, &bridge, [&](const ciel::Config&) {
        ++applied_count;
    });
    QObject::connect(&bridge, &ciel::studio::AgentBridge::noticeMessage, &bridge, [&](const QString& msg) {
        notices.push_back(msg);
    });

    bridge.start();
    assert(pumpUntil([&]() { return initialized_done; }, 10000));

    QCheckBox* watch_check = nullptr;
    for (auto* cb : page.findChildren<QCheckBox*>()) {
        if (cb->text().contains(QStringLiteral("Run proactive watcher service"))) {
            watch_check = cb;
            break;
        }
    }
    assert(watch_check != nullptr);

    QPushButton* back_btn = nullptr;
    QPushButton* save_btn = nullptr;
    for (auto* btn : page.findChildren<QPushButton*>()) {
        // Redesigned header uses an icon-only back button ("←") whose
        // tooltip carries the label; fall back to the old text match.
        if (btn->objectName() == QLatin1String("settingsIconBtn") ||
            btn->toolTip().contains(QStringLiteral("Back to chat")) ||
            btn->text().contains(QStringLiteral("Back to chat"))) {
            back_btn = btn;
        } else if (btn->text() == QLatin1String("Save Changes")) {
            save_btn = btn;
        }
    }
    assert(back_btn != nullptr);
    assert(save_btn != nullptr);

    auto* scroll = page.findChild<QScrollArea*>();
    assert(scroll != nullptr);
    assert(scroll->widget() != nullptr);
    assert(!scroll->widget()->isAncestorOf(save_btn));
    assert(!scroll->widget()->isAncestorOf(back_btn));

    // Open settings -> loadConfig must not trigger configSaved
    page.loadConfig(bridge.config());
    assert(!watch_check->isChecked());
    assert(applied_count == 0);

    // Toggle Watch Daemon ON and navigate back without clicking Save Changes
    watch_check->setChecked(true);
    assert(applied_count == 1);
    back_btn->click();
    assert(back_count == 1);
    assert(bridge.config().run_watch_daemon == true);

    ciel::Config disk_after_toggle;
    assert(ciel::load_settings(disk_after_toggle, settings_file.string()));
    assert(disk_after_toggle.run_watch_daemon == true);

    // Reopening Settings must preserve the checked state
    page.loadConfig(bridge.config());
    assert(watch_check->isChecked());

    // Toggle Watch Daemon OFF via Save Changes and reopen Settings
    notices.clear();
    watch_check->setChecked(false);
    save_btn->click();
    assert(back_count == 2);
    assert(bridge.config().run_watch_daemon == false);
    assert(pumpUntil([&]() { return notices.contains(QStringLiteral("Settings saved.")); }, 10000));

    ciel::Config disk_after_save;
    assert(ciel::load_settings(disk_after_save, settings_file.string()));
    assert(disk_after_save.run_watch_daemon == false);

    page.loadConfig(bridge.config());
    assert(!watch_check->isChecked());

    // Verify KV Slot Save controls round-trip through SettingsPage -> AgentBridge -> disk
    QCheckBox* slot_save_check = nullptr;
    for (auto* cb : page.findChildren<QCheckBox*>()) {
        if (cb->text().contains(QStringLiteral("KV slot state"))) {
            slot_save_check = cb;
            break;
        }
    }
    assert(slot_save_check != nullptr);
    assert(slot_save_check->isChecked());

    QLineEdit* slot_path_edit = nullptr;
    for (auto* le : page.findChildren<QLineEdit*>()) {
        if (le->placeholderText().contains(QStringLiteral("--slot-save-path"))) {
            slot_path_edit = le;
            break;
        }
    }
    assert(slot_path_edit != nullptr);

    QSpinBox* slot_min_spin = nullptr;
    for (auto* sb : page.findChildren<QSpinBox*>()) {
        if (sb->suffix() == QLatin1String(" tokens")) {
            slot_min_spin = sb;
            break;
        }
    }
    assert(slot_min_spin != nullptr);

    notices.clear();
    slot_save_check->setChecked(false);
    slot_path_edit->setText(QStringLiteral("/tmp/studio-slot-dir"));
    slot_min_spin->setValue(4096);
    save_btn->click();
    assert(pumpUntil([&]() { return notices.contains(QStringLiteral("Settings saved.")); }, 10000));

    ciel::Config disk_after_slot_save;
    assert(ciel::load_settings(disk_after_slot_save, settings_file.string()));
    assert(disk_after_slot_save.slot_save_enabled == false);
    assert(disk_after_slot_save.slot_save_path == "/tmp/studio-slot-dir");
    assert(disk_after_slot_save.slot_save_min_tokens == 4096);

    page.loadConfig(disk_after_slot_save);
    assert(!slot_save_check->isChecked());
    assert(slot_path_edit->text() == QStringLiteral("/tmp/studio-slot-dir"));
    assert(slot_min_spin->value() == 4096);
}

void test_studio_responsive_layout_no_extra_padding() {
    ciel::studio::ThemeManager theme;
    ciel::studio::SettingsPage page(&theme);
    page.resize(480, 600);
    page.show();
    QCoreApplication::processEvents();

    auto* back_btn = page.findChild<QPushButton*>(QStringLiteral("settingsIconBtn"));
    assert(back_btn != nullptr);
    QWidget* hdr_bar = back_btn->parentWidget();
    assert(hdr_bar != nullptr);
    // Redesigned settings: full-width sticky header bar, content pinned to the
    // 24px layout margin - no centered column, no extra stretch padding.
    assert(hdr_bar->width() == 480);
    assert(back_btn->x() == 24);

    // Wide viewport: the bar still spans the full width (no 640px cap).
    page.resize(1000, 600);
    QCoreApplication::processEvents();
    assert(hdr_bar->width() == 1000);
    assert(back_btn->x() == 24);
}


// ---------------------------------------------------------------------------
// ACP client tests: a mock agent runs this same binary with --acp-mock.
// ---------------------------------------------------------------------------

void mock_write(const nlohmann::json& msg) {
    std::cout << msg.dump() << "\n" << std::flush;
}

// Minimal ACP agent for client tests. Modes:
//   stream     - initialize, session/new, prompt with streamed updates
//   cancel     - prompt blocks until session/cancel, then replies "cancelled"
//   permission - prompt emits session/request_permission, waits for response
int run_acp_mock_agent(int argc, char** argv) {
    const std::string mode = (argc > 2) ? argv[2] : "stream";
    std::string line;
    while (std::getline(std::cin, line)) {
        if (line.empty()) continue;
        const auto parsed = parse_message(line);
        if (!parsed.ok) continue;
        const nlohmann::json& msg = parsed.message;
        if (!msg.contains("method")) continue;
        const std::string method = msg["method"].get<std::string>();

        if (method == "initialize") {
            mock_write(make_response(msg["id"], {
                {"protocolVersion", kAcpProtocolVersion},
                {"agentInfo", {{"name", "mock"}, {"title", "Mock Agent"}, {"version", "0.0.1"}}},
                {"agentCapabilities", {{"loadSession", false},
                                       {"promptCapabilities", {{"image", true}}}}},
                {"authMethods", nlohmann::json::array()},
            }));
        } else if (method == "session/new") {
            mock_write(make_response(msg["id"], {{"sessionId", "mock-session"}}));
        } else if (method == "session/prompt") {
            mock_write(make_notification("session/update", {
                {"sessionId", "mock-session"},
                {"update", acp_agent_thought_chunk("thinking")},
            }));
            mock_write(make_notification("session/update", {
                {"sessionId", "mock-session"},
                {"update", acp_tool_call("tc1", "run command", "execute", "in_progress")},
            }));
            mock_write(make_notification("session/update", {
                {"sessionId", "mock-session"},
                {"update", acp_agent_message_chunk("hello ")},
            }));
            mock_write(make_notification("session/update", {
                {"sessionId", "mock-session"},
                {"update", acp_agent_message_chunk("world")},
            }));
            mock_write(make_notification("session/update", {
                {"sessionId", "mock-session"},
                {"update", acp_tool_call_update("tc1", "completed", nlohmann::json::array(),
                                                {{"output", "done"}})},
            }));

            std::string stop_reason = "end_turn";
            if (mode == "permission") {
                mock_write(make_request("perm-1", "session/request_permission", {
                    {"sessionId", "mock-session"},
                    {"toolCall", acp_tool_call("perm-1", "write file", "edit", "pending",
                                               {{"path", "/etc/thing"}})},
                    {"options", nlohmann::json::array({
                        {{"optionId", "allow_once"}, {"name", "Allow once"}, {"kind", "allow_once"}},
                        {{"optionId", "allow_always"}, {"name", "Always allow"}, {"kind", "allow_always"}},
                        {{"optionId", "reject_once"}, {"name", "Reject"}, {"kind", "reject_once"}},
                    })},
                }));
                // Wait for the client's response to perm-1.
                std::string resp_line;
                while (std::getline(std::cin, resp_line)) {
                    const auto resp = parse_message(resp_line);
                    if (resp.ok && !resp.message.contains("method") &&
                        resp.message.contains("id") && resp.message["id"] == "perm-1") {
                        break;
                    }
                }
            } else if (mode == "cancel") {
                // Block until the cancel notification arrives.
                std::string wait_line;
                while (std::getline(std::cin, wait_line)) {
                    const auto note = parse_message(wait_line);
                    if (note.ok && note.message.contains("method") &&
                        note.message["method"] == "session/cancel") {
                        stop_reason = "cancelled";
                        break;
                    }
                }
            }
            mock_write(make_response(msg["id"], {{"stopReason", stop_reason}}));
        }
        // session/cancel and anything else: ignored outside prompt modes.
    }
    return 0;
}

ciel::AcpAgentProfile make_mock_profile(const std::string& mode) {
    ciel::AcpAgentProfile profile;
    profile.id = "mock-" + mode;
    profile.name = "Mock";
    profile.command = QCoreApplication::applicationFilePath().toStdString();
    profile.args = {"--acp-mock", mode};
    return profile;
}

void test_acp_client_handshake_and_stream() {
    ciel::studio::AcpClient client;
    bool connected = false;
    QString agent_name;
    QString session_id;
    QStringList prose;
    QStringList thoughts;
    QStringList tool_started;
    QStringList tool_status;
    QString stop_reason;
    QObject::connect(&client, &ciel::studio::AcpClient::connected,
                     [&](const QString& name, const QString&, const QJsonObject&) {
        connected = true;
        agent_name = name;
    });
    QObject::connect(&client, &ciel::studio::AcpClient::sessionCreated,
                     [&](const QString& sid) { session_id = sid; });
    QObject::connect(&client, &ciel::studio::AcpClient::proseDelta,
                     [&](const QString& d) { prose << d; });
    QObject::connect(&client, &ciel::studio::AcpClient::reasoningDelta,
                     [&](const QString& d) { thoughts << d; });
    QObject::connect(&client, &ciel::studio::AcpClient::toolCallStarted,
                     [&](const QString& id, const QString&, const QString&, const QJsonObject&) {
        tool_started << id;
    });
    QObject::connect(&client, &ciel::studio::AcpClient::toolCallUpdated,
                     [&](const QString& id, const QString& status, const QJsonArray&, const QJsonObject&) {
        tool_status << id + ":" + status;
    });
    QObject::connect(&client, &ciel::studio::AcpClient::promptFinished,
                     [&](const QString& r) { stop_reason = r; });

    client.start(make_mock_profile("stream"));
    assert(pumpUntil([&]() { return !session_id.isEmpty(); }, 15000));
    client.sendPrompt(QStringLiteral("say hi"));
    assert(pumpUntil([&]() { return !stop_reason.isEmpty(); }, 15000));
    assert(connected);
    assert(agent_name == QLatin1String("mock"));
    assert(session_id == QLatin1String("mock-session"));
    assert(prose == QStringList({QStringLiteral("hello "), QStringLiteral("world")}));
    assert(thoughts.size() == 1 && thoughts.first() == QLatin1String("thinking"));
    assert(tool_started.size() == 1 && tool_started.first() == QLatin1String("tc1"));
    assert(tool_status.size() == 1 && tool_status.first() == QLatin1String("tc1:completed"));
    assert(stop_reason == QLatin1String("end_turn"));
    client.stop();
}

void test_acp_client_cancel() {
    ciel::studio::AcpClient client;
    QString session_id;
    QString stop_reason;
    QObject::connect(&client, &ciel::studio::AcpClient::sessionCreated,
                     [&](const QString& sid) { session_id = sid; });
    QObject::connect(&client, &ciel::studio::AcpClient::promptFinished,
                     [&](const QString& r) { stop_reason = r; });

    client.start(make_mock_profile("cancel"));
    assert(pumpUntil([&]() { return !session_id.isEmpty(); }, 15000));
    client.sendPrompt(QStringLiteral("long task"));
    assert(pumpUntil([&]() { return client.isPromptActive(); }, 5000));
    client.cancelPrompt();
    assert(pumpUntil([&]() { return !stop_reason.isEmpty(); }, 15000));
    assert(stop_reason == QLatin1String("cancelled"));
    client.stop();
}

void test_acp_client_permission() {
    ciel::studio::AcpClient client;
    QString perm_request_id;
    QString perm_title;
    int option_count = 0;
    QString session_id;
    QString stop_reason;
    QObject::connect(&client, &ciel::studio::AcpClient::sessionCreated,
                     [&](const QString& sid) { session_id = sid; });
    QObject::connect(&client, &ciel::studio::AcpClient::permissionRequested,
                     [&](const QString& id, const QString& title, const QJsonArray& options) {
        perm_request_id = id;
        perm_title = title;
        option_count = options.size();
        client.respondToPermission(id, QStringLiteral("allow_always"));
    });
    QObject::connect(&client, &ciel::studio::AcpClient::promptFinished,
                     [&](const QString& r) { stop_reason = r; });

    client.start(make_mock_profile("permission"));
    assert(pumpUntil([&]() { return !session_id.isEmpty(); }, 15000));
    client.sendPrompt(QStringLiteral("touch /etc/thing"));
    assert(pumpUntil([&]() { return !stop_reason.isEmpty(); }, 15000));
    assert(perm_request_id == QLatin1String("perm-1"));
    assert(perm_title == QLatin1String("write file"));
    assert(option_count == 3);
    assert(stop_reason == QLatin1String("end_turn"));
    client.stop();
}

void test_acp_config_persistence(const fs::path& base_tmp) {
    const fs::path settings_file = base_tmp / "settings_acp.json";
    {
        // Config without the acp_agents key: migration guard must not seed or fail.
        std::ofstream ofs(settings_file, std::ios::trunc);
        ofs << R"({"provider":"openai"})" << "\n";
    }
    ciel::Config cfg;
    cfg.settings_path = settings_file.string();
    assert(ciel::load_settings(cfg));
    assert(cfg.acp_agents.empty());

    ciel::AcpAgentProfile profile;
    profile.id = "p1";
    profile.name = "Local Ciel";
    profile.command = "ciel";
    profile.args = {"--acp"};
    profile.enabled = true;
    profile.auto_approve_outside_workspace = false;
    cfg.acp_agents = {profile};
    assert(ciel::save_settings(cfg));

    ciel::Config loaded;
    loaded.settings_path = settings_file.string();
    assert(ciel::load_settings(loaded));
    assert(loaded.acp_agents.size() == 1);
    assert(loaded.acp_agents[0] == profile);
}

void test_settings_acp_rows(const fs::path&) {
    ciel::studio::ThemeManager theme;
    ciel::studio::SettingsPage page(&theme);
    page.show();
    QCoreApplication::processEvents();

    ciel::AcpAgentProfile p1;
    p1.id = "a1";
    p1.name = "Agent One";
    p1.command = "ciel";
    p1.args = {"--acp"};
    p1.enabled = true;
    ciel::AcpAgentProfile p2;
    p2.id = "a2";
    p2.name = "Agent Two";
    p2.command = "some-agent";
    p2.args = {"--flag", "x"};
    p2.enabled = false;
    p2.auto_approve_outside_workspace = true;

    ciel::Config cfg;
    cfg.acp_agents = {p1, p2};
    page.loadConfig(cfg);
    QCoreApplication::processEvents();

    int name_edits = 0;
    for (auto* le : page.findChildren<QLineEdit*>()) {
        if (le->placeholderText() == QLatin1String("Display name")) ++name_edits;
    }
    assert(name_edits == 2);

    // Remove the first row via its x button and verify the list updates.
    for (auto* btn : page.findChildren<QPushButton*>()) {
        if (btn->text() == QChar(0xd7)) { // multiplication sign
            btn->click();
            break;
        }
    }
    QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
    QCoreApplication::processEvents();
    name_edits = 0;
    for (auto* le : page.findChildren<QLineEdit*>()) {
        if (le->placeholderText() == QLatin1String("Display name")) ++name_edits;
    }
    assert(name_edits == 1);
}

} // namespace

void test_helpers_ui_widgets(const fs::path&) {
    // ComposerBar: helpers chip hidden at 0, count text/visibility, no separate acp chip, popover rows & signals.
    ciel::studio::ThemeManager theme;
    ciel::studio::ComposerBar composer(&theme);
    QPushButton* helpers_btn = composer.helpersButton();
    assert(helpers_btn != nullptr);
    assert(helpers_btn->isHidden());
    for (auto* b : composer.findChildren<QPushButton*>()) {
        assert(!b->text().startsWith(QLatin1String("acp")));
    }
    composer.setHelpersCount(2);
    assert(helpers_btn->text() == QLatin1String("helpers: 2"));
    assert(!helpers_btn->isHidden());
    composer.setHelpersCount(0);
    assert(helpers_btn->isHidden());

    ciel::studio::HelperSummary bh;
    bh.id = 7;
    bh.agentName = QStringLiteral("ciel");
    bh.task = QStringLiteral("audit");
    bh.status = QStringLiteral("running");
    bh.lastTool = QStringLiteral("file.read [in_progress]");
    composer.setHelpers({bh});
    assert(!helpers_btn->isHidden());
    assert(helpers_btn->text() == QLatin1String("helpers: 1"));
    int stopped_from_popover = -1;
    QObject::connect(&composer, &ciel::studio::ComposerBar::helperStopRequested,
                     [&](int id) { stopped_from_popover = id; });
    helpers_btn->click();
    QCoreApplication::processEvents();
    for (auto* b : composer.findChildren<QPushButton*>()) {
        if (b->property("helperPopoverStopBtn").toBool()) {
            b->click();
            break;
        }
    }
    assert(stopped_from_popover == 7);
    composer.setHelpers({});
    assert(helpers_btn->isHidden());

    // SidebarWidget: helper rows, activity snippet, finished toggle, stop signal.
    ciel::studio::SidebarWidget sidebar(&theme);
    sidebar.show();
    QCoreApplication::processEvents();

    auto count_by_prop = [&sidebar](const char* prop) {
        int n = 0;
        for (auto* w : sidebar.findChildren<QWidget*>()) {
            if (w->property(prop).toBool()) ++n;
        }
        return n;
    };
    assert(count_by_prop("helperRow") == 0);

    ciel::studio::HelperSummary h1;
    h1.id = 7;
    h1.agentName = "codex";
    h1.task = "refactor tests";
    h1.status = "running";
    h1.lastTool = "file.edit tests/x.cpp";
    h1.elapsedSeconds = 12.0;
    h1.totalEvents = 40;
    ciel::studio::HelperSummary h2;
    h2.id = 8;
    h2.agentName = "ciel";
    h2.task = "run lints";
    h2.status = "done";
    h2.ok = true;
    h2.lastMessage = "all clean";
    sidebar.setHelpers({h1, h2});
    QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
    QCoreApplication::processEvents();

    // One running row + one collapsed-finished toggle row; terminal row hidden.
    assert(count_by_prop("helperRow") == 1);
    assert(count_by_prop("finishedToggle") == 1);
    assert(count_by_prop("helperStopBtn") == 1);

    // Live activity snippet rendered under the running row.
    QLabel* activity = nullptr;
    for (auto* lbl : sidebar.findChildren<QLabel*>()) {
        if (lbl->objectName() == QLatin1String("jobActivity")) {
            activity = lbl;
            break;
        }
    }
    assert(activity != nullptr);
    assert(activity->text() == QLatin1String("file.edit tests/x.cpp"));

    // Status pill shows the helper status.
    bool saw_running_status = false;
    for (auto* lbl : sidebar.findChildren<QLabel*>()) {
        if (lbl->objectName() == QLatin1String("jobStatus") &&
            lbl->text() == QLatin1String("RUNNING")) {
            saw_running_status = true;
        }
    }
    assert(saw_running_status);

    // Stop button on the running row emits helperStopRequested with its id.
    int stopped_id = -1;
    QObject::connect(&sidebar, &ciel::studio::SidebarWidget::helperStopRequested,
                     [&](int id) { stopped_id = id; });
    for (auto* b : sidebar.findChildren<QPushButton*>()) {
        if (b->property("helperStopBtn").toBool()) {
            b->click();
            break;
        }
    }
    assert(stopped_id == 7);

    // Expanding the finished toggle reveals the terminal helper row.
    for (auto* b : sidebar.findChildren<QPushButton*>()) {
        if (b->property("finishedToggle").toBool()) {
            b->click();
            break;
        }
    }
    QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
    QCoreApplication::processEvents();
    assert(count_by_prop("helperRow") == 2);

    // Clearing helpers hides the section and removes the rows.
    sidebar.setHelpers({});
    QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
    QCoreApplication::processEvents();
    assert(count_by_prop("helperRow") == 0);
    assert(count_by_prop("finishedToggle") == 0);
}

int main(int argc, char** argv) {
    if (argc > 1 && std::string(argv[1]) == "--acp-mock") {
        return run_acp_mock_agent(argc, argv);
    }
    if (qEnvironmentVariableIsEmpty("QT_QPA_PLATFORM")) {
        qputenv("QT_QPA_PLATFORM", QByteArray("offscreen"));
    }

    const fs::path prev_cwd = fs::current_path();
    const fs::path base_tmp = fs::temp_directory_path() / (
        "ciel_studio_tests_" + std::to_string(::getpid())
    );
    fs::remove_all(base_tmp);
    fs::create_directories(base_tmp / "xdg_config");
    fs::create_directories(base_tmp / "xdg_data");

    ::unsetenv("CIEL_WORKSPACE_ROOT");
    ::setenv("XDG_CONFIG_HOME", (base_tmp / "xdg_config").c_str(), 1);
    ::setenv("XDG_DATA_HOME", (base_tmp / "xdg_data").c_str(), 1);

    QApplication app(argc, argv);

    test_studio_idle_wakeup(base_tmp);
    test_studio_inflight_no_duplicate(base_tmp);
    test_studio_notification_body(base_tmp);
    test_studio_capability_gating(base_tmp);
    test_studio_outside_workspace_confirm(base_tmp, prev_cwd);
    test_studio_settings_persistence_and_sync(base_tmp);
    test_studio_settings_page_watch_daemon_navigation_persistence(base_tmp);
    test_studio_responsive_layout_no_extra_padding();
    test_acp_client_handshake_and_stream();
    test_acp_client_cancel();
    test_acp_client_permission();
    test_acp_config_persistence(base_tmp);
    test_settings_acp_rows(base_tmp);
    test_helpers_ui_widgets(base_tmp);

    fs::current_path(prev_cwd);
    fs::remove_all(base_tmp);
    return 0;
}
