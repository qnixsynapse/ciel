// Qt-free unit tests for background ACP helpers (HelperManager).
// Uses an inline Python mock ACP agent that streams canned updates, honors
// session/cancel, and exercises session/request_permission.
#include "helper_manager.hpp"

#include <algorithm>
#include <cassert>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <thread>
#include <unistd.h>
#include <vector>

using namespace ciel;
namespace fs = std::filesystem;

namespace {

const char* kMockAgentScript = R"PY(
import json, select, sys, time

STATE = {"cancel": False, "turn": 0}
SESSION_ID = "mock-session"

def send(msg):
    sys.stdout.write(json.dumps(msg) + "\n")
    sys.stdout.flush()

def update(sid, u):
    send({"jsonrpc": "2.0", "method": "session/update",
          "params": {"sessionId": sid, "update": u}})

def chunk(sid, kind, text):
    update(sid, {"sessionUpdate": kind, "content": {"type": "text", "text": text}})

def run_turn(sid, text):
    STATE["turn"] += 1
    STATE["cancel"] = False
    n = STATE["turn"]
    chunk(sid, "agent_thought_chunk", "thinking about turn " + str(n))
    chunk(sid, "agent_message_chunk", "turn " + str(n) + ": ")
    update(sid, {"sessionUpdate": "tool_call", "toolCallId": "t1",
                 "title": "mock tool", "kind": "execute", "status": "in_progress"})
    if "gate" in text:
        deadline = time.time() + 30
        while not STATE["cancel"] and time.time() < deadline:
            r, _, _ = select.select([sys.stdin], [], [], 0.05)
            if r:
                line = sys.stdin.readline()
                if not line:
                    sys.exit(0)
                try:
                    msg = json.loads(line)
                except Exception:
                    continue
                if msg.get("method") == "session/cancel":
                    STATE["cancel"] = True
        update(sid, {"sessionUpdate": "tool_call_update", "toolCallId": "t1",
                     "status": "cancelled" if STATE["cancel"] else "completed"})
        chunk(sid, "agent_message_chunk", "gate released")
        return "cancelled" if STATE["cancel"] else "end_turn"
    if text.startswith("slow:"):
        time.sleep(1.2)
    if "perm" in text:
        send({"jsonrpc": "2.0", "id": "perm-1", "method": "session/request_permission",
              "params": {"sessionId": sid,
                         "toolCall": {"toolCallId": "p1", "title": "write /etc/thing",
                                      "kind": "edit", "status": "pending"},
                         "options": [{"optionId": "allow_once", "name": "Allow once"},
                                     {"optionId": "reject_once", "name": "Reject"}]}})
        line = sys.stdin.readline()
        outcome = "none"
        if line:
            try:
                resp = json.loads(line)
                outcome = resp.get("result", {}).get("outcome", "none")
            except Exception:
                pass
        chunk(sid, "agent_message_chunk", "perm:" + outcome)
    update(sid, {"sessionUpdate": "tool_call_update", "toolCallId": "t1", "status": "completed"})
    chunk(sid, "agent_message_chunk", "done")
    return "end_turn"

for line in sys.stdin:
    line = line.strip()
    if not line:
        continue
    try:
        msg = json.loads(line)
    except Exception:
        continue
    method = msg.get("method")
    mid = msg.get("id")
    if method == "initialize":
        send({"jsonrpc": "2.0", "id": mid, "result": {
            "protocolVersion": 1,
            "agentInfo": {"name": "mock", "version": "0"},
            "agentCapabilities": {}, "authMethods": []}})
    elif method == "session/new":
        send({"jsonrpc": "2.0", "id": mid, "result": {"sessionId": SESSION_ID}})
    elif method == "session/set_model":
        send({"jsonrpc": "2.0", "id": mid, "result": {}})
    elif method == "session/prompt":
        params = msg.get("params", {})
        sid = params.get("sessionId", SESSION_ID)
        text = "".join(b.get("text", "") for b in params.get("prompt", [])
                       if isinstance(b, dict) and b.get("type") == "text")
        stop = run_turn(sid, text)
        send({"jsonrpc": "2.0", "id": mid, "result": {"stopReason": stop}})
    elif method == "session/cancel":
        STATE["cancel"] = True
sys.exit(0)
)PY";

struct MockEnv {
    fs::path dir;
    fs::path script;

    MockEnv() {
        dir = fs::temp_directory_path() /
              ("ciel_helper_test_" + std::to_string(static_cast<long>(getpid())));
        fs::create_directories(dir);
        script = dir / "mock_acp_agent.py";
        std::ofstream out(script);
        out << kMockAgentScript;
    }
    ~MockEnv() {
        std::error_code ec;
        fs::remove_all(dir, ec);
    }
    AcpAgentProfile profile(bool auto_approve) const {
        AcpAgentProfile p;
        p.id = "mock";
        p.name = "mock";
        p.command = "python3";
        p.args = {script.string()};
        p.auto_approve_outside_workspace = auto_approve;
        return p;
    }
};

template <typename F>
bool wait_for(F pred, double timeout_s = 20.0) {
    const auto deadline = std::chrono::steady_clock::now() +
                          std::chrono::duration_cast<std::chrono::steady_clock::duration>(
                              std::chrono::duration<double>(timeout_s));
    while (std::chrono::steady_clock::now() < deadline) {
        if (pred()) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(25));
    }
    return pred();
}

bool contains(const std::string& haystack, const std::string& needle) {
    return haystack.find(needle) != std::string::npos;
}

HelperManager::OpResult spawn_mock(HelperManager& mgr, const std::string& prompt,
                                   const std::string& agent = "mock") {
    HelperManager::SpawnRequest req;
    req.prompt = prompt;
    req.agent = agent;
    req.task = "task: " + prompt;
    return mgr.spawn(req);
}

void test_spawn_streaming_done(const MockEnv& env) {
    HelperManager mgr;
    mgr.set_agents({env.profile(false)});
    mgr.set_helpers_dir((env.dir / "helpers").string());

    int done_calls = 0;
    std::string done_status;
    mgr.set_callbacks(
        [&](const HelperSnapshot& snap) {
            done_calls++;
            done_status = snap.status;
        },
        nullptr, nullptr);

    auto r = spawn_mock(mgr, "summarize the repo");
    assert(r.ok);
    assert(r.snapshot.ok);
    assert(r.snapshot.id == 1);
    assert(r.snapshot.status == "starting" || r.snapshot.status == "running");
    assert(r.snapshot.task == "task: summarize the repo");
    assert(!r.snapshot.log_path.empty());

    HelperSnapshot snap;
    assert(wait_for([&]() { return mgr.get(1, snap) && snap.status == "done"; }));
    assert(wait_for([&]() { return done_calls == 1; })); // callback fires just after finalize
    assert(snap.ok);
    assert(snap.session_id == "mock-session");
    assert(contains(snap.last_message, "turn 1"));
    assert(contains(snap.last_message, "done"));
    assert(contains(snap.last_thought, "thinking"));
    assert(contains(snap.last_tool, "mock tool"));
    assert(snap.total_events >= 5);
    assert(snap.elapsed_seconds > 0.0);
    assert(done_status == "done");
    assert(fs::file_size(snap.log_path) > 0);

    std::vector<std::string> ring;
    assert(mgr.get(1, snap, &ring));
    assert(!ring.empty());
    bool saw_tool = false;
    for (const auto& line : ring) {
        if (contains(line, "[tool] mock tool")) saw_tool = true;
    }
    assert(saw_tool);
    assert(format_helper_completion_event(snap).find("status=done") != std::string::npos);

    std::cout << "spawn_streaming_done OK\n";
}

void test_monitor(const MockEnv& env) {
    HelperManager mgr;
    mgr.set_agents({env.profile(false)});
    mgr.set_helpers_dir((env.dir / "helpers2").string());

    auto fast = spawn_mock(mgr, "quick pass");
    auto gated = spawn_mock(mgr, "gate for monitor");
    assert(fast.ok && gated.ok);
    assert(fast.snapshot.id != gated.snapshot.id);

    HelperSnapshot snap;
    assert(wait_for([&]() { return mgr.get(fast.snapshot.id, snap) && snap.status == "done"; }));
    assert(wait_for([&]() { return mgr.get(gated.snapshot.id, snap) && snap.status == "running"; }));

    auto all = mgr.list(true);
    assert(all.size() == 2);
    auto live = mgr.list(false);
    assert(live.size() == 1);
    assert(live[0].id == gated.snapshot.id);

    // Single-helper monitor with tail via the RPC layer.
    auto resp = mgr.handle_rpc(nlohmann::json{
        {"type", "helpers_monitor"}, {"id", fast.snapshot.id}, {"tail", 3}});
    assert(resp.value("ok", false));
    assert(resp["helpers"].size() == 1);
    assert(resp["helpers"][0]["id"] == fast.snapshot.id);
    assert(resp["helpers"][0]["tail"].size() <= 3);
    assert(!resp["helpers"][0]["tail"].empty());

    resp = mgr.handle_rpc(nlohmann::json{{"type", "helpers_monitor"}, {"tail", 20}});
    assert(resp.value("ok", false));
    assert(resp["helpers"].size() == 2);

    resp = mgr.handle_rpc(nlohmann::json{{"type", "helpers_monitor"}, {"id", 999}});
    assert(!resp.value("ok", true));

    mgr.stop(gated.snapshot.id);
    std::cout << "monitor OK\n";
}

void test_steer_cancel_and_reprompt(const MockEnv& env) {
    HelperManager mgr;
    mgr.set_agents({env.profile(false)});
    mgr.set_helpers_dir((env.dir / "helpers3").string());

    auto r = spawn_mock(mgr, "gate one");
    assert(r.ok);
    const int id = r.snapshot.id;

    HelperSnapshot snap;
    assert(wait_for([&]() {
        return mgr.get(id, snap) && snap.status == "running" &&
               contains(snap.last_message, "turn 1");
    }));
    const std::string session_id = snap.session_id;
    assert(!session_id.empty());

    auto s = mgr.steer(id, "second instruction", "cancel_and_reprompt");
    assert(s.ok);
    assert(s.snapshot.status == "steering");
    assert(s.snapshot.pending_steer);
    assert(s.snapshot.session_id == session_id); // same ACP session

    assert(wait_for([&]() { return mgr.get(id, snap) && snap.status == "done"; }));
    assert(snap.ok);
    assert(snap.session_id == session_id);
    assert(contains(snap.last_message, "turn 2"));
    assert(!snap.pending_steer);
    assert(format_helper_completion_event(snap).find("status=done") != std::string::npos);
    std::cout << "steer_cancel_and_reprompt OK\n";
}

void test_steer_queue(const MockEnv& env) {
    HelperManager mgr;
    mgr.set_agents({env.profile(false)});
    mgr.set_helpers_dir((env.dir / "helpers4").string());

    auto r = spawn_mock(mgr, "slow:first turn");
    assert(r.ok);
    const int id = r.snapshot.id;

    HelperSnapshot snap;
    assert(wait_for([&]() {
        return mgr.get(id, snap) && snap.status == "running" &&
               contains(snap.last_message, "turn 1");
    }));

    auto s = mgr.steer(id, "follow-up turn", "queue");
    assert(s.ok);
    assert(s.snapshot.pending_steer);
    assert(s.snapshot.status == "running"); // queue mode does not cancel

    assert(wait_for([&]() { return mgr.get(id, snap) && snap.status == "done"; }));
    assert(snap.ok);
    // First turn ran to completion AND the queued second turn ran on the same session.
    assert(contains(snap.last_message, "turn 1"));
    assert(contains(snap.last_message, "turn 2"));
    std::cout << "steer_queue OK\n";
}

void test_stop_cleanup(const MockEnv& env) {
    HelperManager mgr;
    mgr.set_agents({env.profile(false)});
    mgr.set_helpers_dir((env.dir / "helpers5").string());

    auto r = spawn_mock(mgr, "gate for stop");
    assert(r.ok);
    const int id = r.snapshot.id;
    const pid_t pid = r.snapshot.pid;
    assert(pid > 0);

    HelperSnapshot snap;
    assert(wait_for([&]() { return mgr.get(id, snap) && snap.status == "running"; }));

    auto s = mgr.stop(id);
    assert(s.ok);
    assert(s.snapshot.status == "cancelled");
    assert(!s.snapshot.ok);

    // The child must be fully gone (reaped, not zombified).
    const fs::path proc = fs::path("/proc") / std::to_string(pid);
    assert(wait_for([&]() { return !fs::exists(proc); }, 5.0));
    assert(!fs::exists(proc));

    assert(mgr.get(id, snap));
    assert(snap.status == "cancelled");

    // Stopping again is a no-op, not an error.
    auto s2 = mgr.stop(id);
    assert(s2.ok);
    assert(s2.snapshot.status == "cancelled");
    std::cout << "stop_cleanup OK\n";
}

void test_permission(const MockEnv& env) {
    // Deny path: auto_approve_outside_workspace == false.
    {
        HelperManager mgr;
        mgr.set_agents({env.profile(false)});
        mgr.set_helpers_dir((env.dir / "helpers6").string());
        int notices = 0;
        mgr.set_callbacks(nullptr, nullptr,
                          [&](const HelperSnapshot&, const std::string& msg) {
                              notices++;
                              assert(contains(msg, "reject_once"));
                          });
        auto r = spawn_mock(mgr, "needs perm check");
        assert(r.ok);
        HelperSnapshot snap;
        assert(wait_for([&]() { return mgr.get(r.snapshot.id, snap) && snap.status == "done"; }));
        assert(contains(snap.last_message, "perm:reject_once"));
        assert(notices == 1);
    }
    // Approve path: auto_approve_outside_workspace == true.
    {
        HelperManager mgr;
        mgr.set_agents({env.profile(true)});
        mgr.set_helpers_dir((env.dir / "helpers7").string());
        int notices = 0;
        mgr.set_callbacks(nullptr, nullptr,
                          [&](const HelperSnapshot&, const std::string&) { notices++; });
        auto r = spawn_mock(mgr, "needs perm check");
        assert(r.ok);
        HelperSnapshot snap;
        assert(wait_for([&]() { return mgr.get(r.snapshot.id, snap) && snap.status == "done"; }));
        assert(contains(snap.last_message, "perm:allow_once"));
        assert(notices == 0);
    }
    std::cout << "permission OK\n";
}

void test_rpc_roundtrip(const MockEnv& env) {
    HelperManager mgr;
    mgr.set_agents({env.profile(false)});
    mgr.set_helpers_dir((env.dir / "helpers8").string());

    // Unknown agent profile.
    auto bad = mgr.handle_rpc(nlohmann::json{{"type", "helper_spawn"}, {"prompt", "x"}, {"agent", "nope"}});
    assert(!bad.value("ok", true));

    // Missing prompt.
    bad = mgr.handle_rpc(nlohmann::json{{"type", "helper_spawn"}});
    assert(!bad.value("ok", true));

    // Valid spawn.
    auto r = mgr.handle_rpc(nlohmann::json{
        {"type", "helper_spawn"}, {"prompt", "gate for rpc"}, {"agent", "mock"}, {"task", "rpc task"}});
    assert(r.value("ok", false));
    assert(r["helper"].value("ok", false));
    const int id = r["helper"]["id"].get<int>();
    assert(r["helper"]["status"].get<std::string>() == "starting" ||
           r["helper"]["status"].get<std::string>() == "running");

    HelperSnapshot snap;
    assert(wait_for([&]() { return mgr.get(id, snap) && snap.status == "running"; }));

    // Invalid steer mode.
    auto s = mgr.handle_rpc(nlohmann::json{
        {"type", "helper_steer"}, {"id", id}, {"message", "go"}, {"mode", "bogus"}});
    assert(!s.value("ok", true));

    // Stop via RPC.
    auto st = mgr.handle_rpc(nlohmann::json{{"type", "helper_stop"}, {"id", id}});
    assert(st.value("ok", false));
    assert(st["helper"]["status"].get<std::string>() == "cancelled");

    // Unknown RPC type.
    auto unk = mgr.handle_rpc(nlohmann::json{{"type", "helper_nope"}});
    assert(!unk.value("ok", true));
    std::cout << "rpc_roundtrip OK\n";
}

} // namespace

int main() {
    MockEnv env;
    test_spawn_streaming_done(env);
    test_monitor(env);
    test_steer_cancel_and_reprompt(env);
    test_steer_queue(env);
    test_stop_cleanup(env);
    test_permission(env);
    test_rpc_roundtrip(env);
    std::cout << "ALL HELPER TESTS PASSED\n";
    return 0;
}