// Qt-free unit tests for the ACP protocol helpers and server framing.
#include "acp_protocol.hpp"
#include "acp_server.hpp"

#include <algorithm>
#include <atomic>
#include <cassert>
#include <chrono>
#include <condition_variable>
#include <iostream>
#include <memory>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <unistd.h>
#include <vector>

using namespace ciel;

namespace {

// Fake agent that streams canned updates and honors cancel, without any LLM.
class FakeAgent final : public AcpSessionAgent {
public:
    explicit FakeAgent(std::function<void(const nlohmann::json&)> on_update)
        : on_update_(std::move(on_update)) {}

    bool initialize(std::string*) override { return true; }
    void run_user_turn(const std::string& user_input, const std::vector<std::string>&) override {
        last_input_ = user_input;
        busy_ = true;
        if (emit_updates_) {
            on_update_(acp_agent_thought_chunk("thinking..."));
            on_update_(acp_agent_message_chunk("hello "));
            on_update_(acp_agent_message_chunk("world"));
        }
        if (permission_flow_) {
            permission_calls.fetch_add(1);
            auto decision = permission_flow_();
            last_decision_ = decision.approved;
            last_scope_is_thread_ = decision.scope == OutsideWorkspaceScope::Thread;
        }
        // Simulate a long-running tool call until cancelled or released
        // (skipped when the test does not need a blocking turn).
        if (gate_until_released_) {
            std::unique_lock<std::mutex> lock(gate_mutex_);
            gate_cv_.wait(lock, [&]() { return cancel_requested_ || gate_open_; });
            gate_cv_.notify_all();
        }
        busy_ = false;
    }
    void request_cancel() override {
        {
            std::lock_guard<std::mutex> lock(gate_mutex_);
            cancel_requested_ = true;
        }
        gate_cv_.notify_all();
    }
    void clear_cancel() override {
        std::lock_guard<std::mutex> lock(gate_mutex_);
        cancel_requested_ = false;
        gate_open_ = false;
    }
    void release_turn() {
        {
            std::lock_guard<std::mutex> lock(gate_mutex_);
            gate_open_ = true;
        }
        gate_cv_.notify_all();
    }
    bool is_busy() const override { return busy_; }
    void set_model(const std::string& model) override { model_ = model; }
    std::string current_thread_id() override { return "fake-thread"; }
    bool resume_thread(const std::string& thread_id, std::string*) override {
        resumed_ = true;
        thread_id_ = thread_id;
        return true;
    }
    std::vector<nlohmann::json> thread_messages() override { return {}; }
    bool set_working_directory(const std::string& dir) override {
        if (dir.empty()) return false;
        cwd_ = dir;
        return true;
    }
    void set_temporary_mode(bool) override {}

    void set_emit_updates(bool on) { emit_updates_ = on; }
    void set_gate_until_released(bool on) { gate_until_released_ = on; }
    void set_permission_flow(std::function<OutsideWorkspaceDecision()> confirm) {
        permission_flow_ = std::move(confirm);
    }
    [[nodiscard]] const std::string& last_input() const { return last_input_; }
    [[nodiscard]] const std::string& model() const { return model_; }
    [[nodiscard]] bool resumed() const { return resumed_; }
    [[nodiscard]] const std::string& resumed_thread() const { return thread_id_; }
    [[nodiscard]] const std::string& cwd() const { return cwd_; }
    [[nodiscard]] bool last_decision() const { return last_decision_; }
    [[nodiscard]] bool last_scope_is_thread() const { return last_scope_is_thread_; }
    std::atomic<int> permission_calls{0};

private:
    std::function<void(const nlohmann::json&)> on_update_;
    std::function<OutsideWorkspaceDecision()> permission_flow_;
    std::mutex gate_mutex_;
    std::condition_variable gate_cv_;
    bool busy_ = false;
    bool cancel_requested_ = false;
    bool gate_open_ = false;
    bool gate_until_released_ = true;
    bool emit_updates_ = true;
    std::string last_input_;
    std::string model_;
    bool resumed_ = false;
    std::string thread_id_;
    std::string cwd_;
    bool last_decision_ = false;
    bool last_scope_is_thread_ = false;
};

class TestServer final : public AcpServer {
public:
    TestServer() : AcpServer(Config{}) {}
    std::unique_ptr<AcpSessionAgent> create_agent(const std::string&) override {
        auto agent = std::make_unique<FakeAgent>([this](const nlohmann::json& u) {
            emit_session_update("fixed-session", u);
        });
        if (require_permission_) {
            agent->set_permission_flow([this]() {
                return request_permission("write", "/etc/thing", "/home/user");
            });
        }
        agent->set_gate_until_released(gate_until_released_);
        last_agent_ = agent.get();
        return agent;
    }
    [[nodiscard]] FakeAgent* last_agent() const { return last_agent_; }
    void set_gate(bool on) {
        gate_until_released_ = on;
        if (last_agent_) last_agent_->set_gate_until_released(on);
    }
    void set_require_permission(bool on) { require_permission_ = on; }

    // Processes one client line on the calling (test) thread while run() is
    // live; used to exercise cancel/permission responsiveness.
    void feed_line(std::ostream& sink, const std::string& line) { handle_line(line, sink); }

protected:
    // Fixed session ids keep the piped-input tests deterministic.
    std::string generate_session_id() override { return "fixed-session"; }

private:
    FakeAgent* last_agent_ = nullptr;
    bool gate_until_released_ = true;
    bool require_permission_ = false;
};

std::vector<nlohmann::json> split_lines(const std::string& s) {
    std::vector<nlohmann::json> out;
    std::istringstream iss(s);
    std::string line;
    while (std::getline(iss, line)) {
        if (line.empty()) continue;
        out.push_back(nlohmann::json::parse(line));
    }
    return out;
}

std::string req_line(int id, const std::string& method, const nlohmann::json& params) {
    return make_request(id, method, params).dump() + "\n";
}

std::string prompt_line(int id, const std::string& session_id, const std::string& text) {
    return req_line(id, "session/prompt",
                    nlohmann::json{{"sessionId", session_id},
                                   {"prompt", nlohmann::json::array({nlohmann::json{{"type", "text"}, {"text", text}}})}});
}

void test_json_rpc_roundtrip() {
    auto req = make_request(7, "initialize", nlohmann::json{{"protocolVersion", kAcpProtocolVersion}});
    assert(req["jsonrpc"] == "2.0");
    assert(req["id"] == 7);
    assert(req["method"] == "initialize");
    assert(req["params"]["protocolVersion"] == 1);

    auto parsed = parse_message(req.dump());
    assert(parsed.ok);
    assert(parsed.message == req);

    // String ids round-trip too.
    auto sreq = make_request("abc", "session/new", nlohmann::json::object());
    auto sparsed = parse_message(sreq.dump());
    assert(sparsed.ok && sparsed.message["id"] == "abc");

    auto resp = make_response(3, nlohmann::json{{"ok", true}});
    assert(resp["id"] == 3 && resp["result"]["ok"] == true);
    assert(!resp.contains("error"));

    auto err = make_error_response(4, acp_error::kMethodNotFound, "nope");
    assert(err["error"]["code"] == -32601);
    assert(err["error"]["message"] == "nope");
    assert(!err["error"].contains("data"));

    auto err2 = make_error_response(4, acp_error::kInternalError, "bad", nlohmann::json{{"k", 1}});
    assert(err2["error"]["data"]["k"] == 1);

    auto note = make_notification("session/cancel", nlohmann::json{{"sessionId", "s1"}});
    assert(!note.contains("id"));
    assert(note["method"] == "session/cancel");

    // Empty notification serializes without params.
    auto bare = make_notification("x");
    assert(!bare.contains("params"));

    std::cout << "json_rpc_roundtrip OK\n";
}

void test_parse_message_errors() {
    auto bad = parse_message("{not json");
    assert(!bad.ok && bad.error_code == acp_error::kParseError);

    auto empty = parse_message("");
    assert(!empty.ok && empty.error_code == acp_error::kInvalidRequest);

    auto arr = parse_message("[1,2,3]");
    assert(!arr.ok && arr.error_code == acp_error::kInvalidRequest);

    auto badver = parse_message(R"({"jsonrpc":"1.0","id":1,"method":"x"})");
    assert(!badver.ok && badver.error_code == acp_error::kInvalidRequest);

    // Trailing CRLF tolerated.
    auto crlf = parse_message(R"({"jsonrpc":"2.0","id":1,"method":"x"})" "\r\n");
    assert(crlf.ok && crlf.message["method"] == "x");

    // Response shape parses (no method).
    auto resp = parse_message(R"({"jsonrpc":"2.0","id":1,"result":{}})");
    assert(resp.ok && !resp.message.contains("method"));

    std::cout << "parse_message_errors OK\n";
}

void test_session_update_builders() {
    auto msg = acp_agent_message_chunk("hi");
    assert(msg["sessionUpdate"] == "agent_message_chunk");
    assert(msg["content"]["type"] == "text");
    assert(msg["content"]["text"] == "hi");

    auto thought = acp_agent_thought_chunk("hmm");
    assert(thought["sessionUpdate"] == "agent_thought_chunk");
    assert(thought["content"]["text"] == "hmm");

    auto tool = acp_tool_call("t1", "Read file", "read", "in_progress",
                              nlohmann::json{{"path", "/tmp/x"}});
    assert(tool["sessionUpdate"] == "tool_call");
    assert(tool["toolCallId"] == "t1");
    assert(tool["title"] == "Read file");
    assert(tool["kind"] == "read");
    assert(tool["status"] == "in_progress");
    assert(tool["rawInput"]["path"] == "/tmp/x");

    // Empty kind falls back to "other"; null rawInput omitted.
    auto tool2 = acp_tool_call("t2", "Do thing", "", "pending");
    assert(tool2["kind"] == "other");
    assert(!tool2.contains("rawInput"));

    auto upd = acp_tool_call_update("t1", "completed", nlohmann::json::array(),
                                    nlohmann::json{{"out", "ok"}});
    assert(upd["sessionUpdate"] == "tool_call_update");
    assert(upd["toolCallId"] == "t1");
    assert(upd["status"] == "completed");
    assert(upd["rawOutput"]["out"] == "ok");
    assert(upd["content"].is_array());

    auto plan = acp_plan({nlohmann::json{{"content", "step"}, {"status", "pending"}}});
    assert(plan["sessionUpdate"] == "plan");
    assert(plan["entries"].size() == 1);

    std::cout << "session_update_builders OK\n";
}

void test_server_framing() {
    TestServer server;
    std::ostringstream out;

    // Garbage line -> ParseError with null id.
    server.handle_line("{oops", out);
    auto msgs = split_lines(out.str());
    assert(msgs.size() == 1);
    assert(msgs[0]["error"]["code"] == acp_error::kParseError);
    assert(msgs[0]["id"].is_null());
    out.str("");

    // Request before initialize -> InvalidRequest.
    server.handle_line(req_line(1, "session/new", nlohmann::json::object()), out);
    msgs = split_lines(out.str());
    assert(msgs.size() == 1 && msgs[0]["error"]["code"] == acp_error::kInvalidRequest);
    out.str("");

    // initialize -> protocolVersion 1 + capabilities.
    server.handle_line(req_line(2, "initialize",
                                nlohmann::json{{"protocolVersion", kAcpProtocolVersion}}), out);
    msgs = split_lines(out.str());
    assert(msgs.size() == 1);
    assert(msgs[0]["result"]["protocolVersion"] == kAcpProtocolVersion);
    assert(msgs[0]["result"]["agentInfo"]["name"] == "ciel");
    assert(msgs[0]["result"]["agentCapabilities"]["loadSession"] == true);
    assert(msgs[0]["result"]["agentCapabilities"]["promptCapabilities"]["image"] == true);
    assert(msgs[0]["result"]["authMethods"].is_array());
    out.str("");

    // Unsupported protocol version rejected.
    server.handle_line(req_line(3, "initialize", nlohmann::json{{"protocolVersion", 2}}), out);
    msgs = split_lines(out.str());
    assert(msgs.size() == 1 && msgs[0]["error"]["code"] == acp_error::kInvalidRequest);
    out.str("");

    // session/new -> sessionId.
    server.handle_line(req_line(4, "session/new", nlohmann::json::object()), out);
    msgs = split_lines(out.str());
    assert(msgs.size() == 1);
    std::string session_id = msgs[0]["result"]["sessionId"].get<std::string>();
    assert(!session_id.empty());
    out.str("");

    // Unknown method -> -32601.
    server.handle_line(req_line(5, "bogus/method", nlohmann::json::object()), out);
    msgs = split_lines(out.str());
    assert(msgs.size() == 1 && msgs[0]["error"]["code"] == acp_error::kMethodNotFound);
    out.str("");

    // session/prompt with unknown session -> -32602.
    server.handle_line(req_line(6, "session/prompt",
                                nlohmann::json{{"sessionId", "nope"},
                                               {"prompt", nlohmann::json::array(
                                                   {{"type", "text"}, {"text", "hi"}})}}), out);
    msgs = split_lines(out.str());
    assert(msgs.size() == 1 && msgs[0]["error"]["code"] == acp_error::kInvalidParams);
    out.str("");

    // session/cancel for unknown session is a silent no-op (notification).
    server.handle_line(make_notification("session/cancel",
                                         nlohmann::json{{"sessionId", "nope"}}).dump() + "\n", out);
    assert(out.str().empty());

    // set_mode no-op acknowledgement.
    server.handle_line(req_line(7, "session/set_mode", nlohmann::json{{"sessionId", session_id}}), out);
    msgs = split_lines(out.str());
    assert(msgs.size() == 1 && msgs[0].contains("result"));
    out.str("");

    std::cout << "server_framing OK\n";
}

// Blocking input stream backed by a pipe read end. getline() blocks until
// the writer sends data or closes the pipe, so run() stays live until the
// test decides the "client" has disconnected. underflow() fills a small get
// area so the istream sentry's whitespace skip sees real characters.
class PipeStreamBuf : public std::streambuf {
public:
    explicit PipeStreamBuf(int fd) : fd_(fd) {
        static constexpr std::streamsize kChunk = 256;
        buffer_.resize(static_cast<std::size_t>(kChunk));
        setg(buffer_.data(), buffer_.data(), buffer_.data());
    }

protected:
    std::streamsize xsgetn(char* s, std::streamsize n) override {
        // Drain any buffered characters first (the sentry may have refilled
        // the get area), then read the rest straight from the pipe.
        std::streamsize got = 0;
        if (gptr() < egptr()) {
            got = std::min(egptr() - gptr(), n);
            traits_type::copy(s, gptr(), static_cast<std::size_t>(got));
            gbump(got);
        }
        while (got < n) {
            ssize_t r = ::read(fd_, s + got, static_cast<std::size_t>(n - got));
            if (r <= 0) break; // EOF or error
            got += r;
        }
        return got > 0 ? got : std::streamsize{-1};
    }

    int_type underflow() override {
        // Refill the get area with one blocking read.
        if (gptr() < egptr()) return traits_type::to_int_type(*gptr());
        setg(buffer_.data(), buffer_.data(), buffer_.data());
        ssize_t r = ::read(fd_, buffer_.data(), buffer_.size());
        if (r <= 0) return traits_type::eof();
        setg(buffer_.data(), buffer_.data(), buffer_.data() + r);
        return traits_type::to_int_type(*gptr());
    }

private:
    int fd_;
    std::vector<char> buffer_;
};

// Thread-safe output sink: collects complete lines as the server writes them
// and lets tests wait for a given number of messages without racing.
class LineSink : public std::ostream {
public:
    LineSink() : std::ostream(&buf_) {}

    bool wait_lines(std::size_t count, int timeout_ms = 10000) {
        std::unique_lock<std::mutex> lock(buf_.mutex_);
        return buf_.cv_.wait_for(lock, std::chrono::milliseconds(timeout_ms),
                                 [&] { return buf_.lines_.size() >= count; });
    }

    [[nodiscard]] std::vector<std::string> lines() {
        std::lock_guard<std::mutex> lock(buf_.mutex_);
        return buf_.lines_;
    }

    [[nodiscard]] bool contains(const std::string& needle) {
        std::lock_guard<std::mutex> lock(buf_.mutex_);
        for (const auto& line : buf_.lines_) {
            if (line.find(needle) != std::string::npos) return true;
        }
        return false;
    }

private:
    class Buf : public std::streambuf {
    public:
        std::streamsize xsputn(const char* s, std::streamsize n) override {
            {
                std::lock_guard<std::mutex> lock(mutex_);
                for (std::streamsize i = 0; i < n; ++i) {
                    if (s[i] == '\n') {
                        lines_.push_back(pending_);
                        pending_.clear();
                    } else if (s[i] != '\r') {
                        pending_.push_back(s[i]);
                    }
                }
            }
            cv_.notify_all();
            return n;
        }

        std::mutex mutex_;
        std::condition_variable cv_;
        std::vector<std::string> lines_;
        std::string pending_;
    } buf_;
};

// Starts server.run() on a helper thread with pipe-backed stdio. The caller
// writes request lines to `write_fd` and closes it to deliver EOF.
struct LiveRun {
    int write_fd = -1;
    std::thread runner;

    void close_stdin_and_join() {
        ::close(write_fd);
        write_fd = -1;
        runner.join();
    }
};

void write_payload(int fd, const std::string& payload) {
    std::size_t total = 0;
    while (total < payload.size()) {
        ssize_t n = ::write(fd, payload.data() + total, payload.size() - total);
        assert(n > 0);
        total += static_cast<std::size_t>(n);
    }
}

std::vector<nlohmann::json> parse_lines(const std::vector<std::string>& lines) {
    std::vector<nlohmann::json> out;
    for (const auto& l : lines) {
        if (!l.empty()) out.push_back(nlohmann::json::parse(l));
    }
    return out;
}

void test_server_prompt_streaming() {
    TestServer server;
    server.set_gate(false); // turn completes immediately
    int fds[2];
    assert(::pipe(fds) == 0);
    PipeStreamBuf pipe_in(fds[0]);
    std::istream in(&pipe_in);
    LineSink sink;
    LiveRun live;
    live.write_fd = fds[1];
    live.runner = std::thread([&]() { server.run(in, sink); });

    std::string payload;
    payload += req_line(1, "initialize", nlohmann::json{{"protocolVersion", kAcpProtocolVersion}});
    payload += req_line(2, "session/new", nlohmann::json::object());
    payload += prompt_line(3, "fixed-session", "say hi");
    write_payload(fds[1], payload);

    // Expect 6 messages: initialize + session/new results, 3 session/update
    // chunks, and the prompt result. Wait for all of them BEFORE closing
    // stdin, so EOF never races the in-flight turn.
    assert(sink.wait_lines(6));
    live.close_stdin_and_join();

    auto msgs = parse_lines(sink.lines());
    std::vector<nlohmann::json> updates;
    nlohmann::json prompt_result;
    for (const auto& m : msgs) {
        if (m.value("method", "") == "session/update") {
            updates.push_back(m);
        } else if (m.contains("result") && m["id"] == 3) {
            prompt_result = m;
        }
    }
    assert(updates.size() == 3);
    assert(updates[0]["params"]["update"]["sessionUpdate"] == "agent_thought_chunk");
    assert(updates[1]["params"]["update"]["sessionUpdate"] == "agent_message_chunk");
    assert(updates[2]["params"]["update"]["content"]["text"] == "world");
    for (const auto& u : updates) {
        assert(u["params"]["sessionId"] == "fixed-session");
    }
    assert(prompt_result["result"]["stopReason"] == "end_turn");
    assert(server.last_agent()->last_input() == "say hi");
    std::cout << "server_prompt_streaming OK\n";
}

void test_server_cancel_notification() {
    TestServer server; // gate on: the turn blocks until cancelled
    int fds[2];
    assert(::pipe(fds) == 0);
    PipeStreamBuf in(fds[0]);
    std::istream istream(&in);
    LineSink sink;
    LiveRun live;
    live.write_fd = fds[1];
    live.runner = std::thread([&]() { server.run(istream, sink); });

    std::string payload;
    payload += req_line(1, "initialize", nlohmann::json{{"protocolVersion", kAcpProtocolVersion}});
    payload += req_line(2, "session/new", nlohmann::json::object());
    payload += prompt_line(3, "fixed-session", "long task");
    write_payload(fds[1], payload);

    // The turn starts by emitting 3 updates, then blocks on the gate. The
    // cancel notification arrives while run() is in progress, proving the
    // stdin reader stays responsive.
    assert(sink.wait_lines(5)); // 2 results + 3 updates
    server.feed_line(sink, make_notification("session/cancel",
                                             nlohmann::json{{"sessionId", "fixed-session"}}).dump());
    assert(sink.wait_lines(6)); // prompt result
    live.close_stdin_and_join();

    auto msgs = parse_lines(sink.lines());
    nlohmann::json prompt_result;
    for (const auto& m : msgs) {
        if (m.contains("result") && m["id"] == 3) prompt_result = m;
    }
    assert(prompt_result["result"]["stopReason"] == "cancelled");
    std::cout << "server_cancel_notification OK\n";
}

void test_server_permission_roundtrip() {
    TestServer server;
    server.set_require_permission(true);
    int fds[2];
    assert(::pipe(fds) == 0);
    PipeStreamBuf in(fds[0]);
    std::istream istream(&in);
    LineSink sink;
    LiveRun live;
    live.write_fd = fds[1];
    live.runner = std::thread([&]() { server.run(istream, sink); });

    std::string payload;
    payload += req_line(1, "initialize", nlohmann::json{{"protocolVersion", kAcpProtocolVersion}});
    payload += req_line(2, "session/new", nlohmann::json::object());
    payload += prompt_line(3, "fixed-session", "touch /etc/thing");
    write_payload(fds[1], payload);

    // 2 results + 3 updates + the request_permission call, then the worker
    // blocks on the permission response.
    assert(sink.wait_lines(6));
    assert(sink.contains("session/request_permission"));
    server.feed_line(sink, make_response("perm-1",
                                         nlohmann::json{{"outcome", "allow_always"}}).dump());
    // Release the turn so the prompt finishes.
    assert(server.last_agent() != nullptr);
    server.last_agent()->release_turn();
    assert(sink.wait_lines(7)); // prompt result
    live.close_stdin_and_join();

    auto msgs = parse_lines(sink.lines());
    bool saw_permission_request = false;
    nlohmann::json prompt_result;
    for (const auto& m : msgs) {
        if (m.value("method", "") == "session/request_permission") {
            saw_permission_request = true;
            assert(m["params"]["options"].size() == 3);
            assert(m["params"]["toolCall"]["rawInput"]["path"] == "/etc/thing");
        } else if (m.contains("result") && m["id"] == 3) {
            prompt_result = m;
        }
    }
    assert(saw_permission_request);
    assert(prompt_result["result"]["stopReason"] == "end_turn");
    assert(server.last_agent()->permission_calls.load() == 1);
    assert(server.last_agent()->last_decision());
    assert(server.last_agent()->last_scope_is_thread());
    std::cout << "server_permission_roundtrip OK\n";
}

} // namespace

int main() {
    test_json_rpc_roundtrip();
    test_parse_message_errors();
    test_session_update_builders();
    test_server_framing();
    test_server_prompt_streaming();
    test_server_cancel_notification();
    test_server_permission_roundtrip();
    std::cout << "ALL ACP TESTS PASSED\n";
    return 0;
}