#include "helper_manager.hpp"

#include <algorithm>
#include <cerrno>
#include <csignal>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <poll.h>
#include <sys/wait.h>
#include <unistd.h>

namespace ciel {

namespace fs = std::filesystem;
using json = nlohmann::json;

namespace {

constexpr size_t kMaxFieldChars = 8000; // caps for last_thought / last_message
constexpr size_t kMaxRingLineChars = 2000;

void set_cloexec(int fd) {
    int flags = fcntl(fd, F_GETFD, 0);
    if (flags >= 0) {
        fcntl(fd, F_SETFD, flags | FD_CLOEXEC);
    }
}

void write_all_fd(int fd, const std::string& data) {
    size_t off = 0;
    while (off < data.size()) {
        ssize_t n = write(fd, data.data() + off, data.size() - off);
        if (n > 0) {
            off += static_cast<size_t>(n);
        } else if (n < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)) {
            continue;
        } else {
            break;
        }
    }
}

void append_capped(std::string& dst, const std::string& add, size_t cap) {
    if (add.empty()) return;
    dst += add;
    if (dst.size() > cap) {
        dst = dst.substr(dst.size() - cap);
    }
}

std::string clip_line(std::string s) {
    for (char& c : s) {
        if (c == '\n' || c == '\r') c = ' ';
    }
    if (s.size() > kMaxRingLineChars) {
        s = s.substr(0, kMaxRingLineChars) + "...";
    }
    return s;
}

std::string chunk_text(const json& update) {
    if (update.contains("content") && update["content"].is_object()) {
        return update["content"].value("text", "");
    }
    return "";
}

// Waits briefly for `pid` to exit, escalating to SIGTERM then SIGKILL.
// Safe if another thread already reaped the child (waitpid returns ECHILD).
void terminate_process(pid_t pid) {
    if (pid <= 0) return;
    auto reaped = [&]() {
        int st = 0;
        pid_t r = waitpid(pid, &st, WNOHANG);
        return r != 0; // reaped or ECHILD
    };
    auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(2000);
    while (std::chrono::steady_clock::now() < deadline && !reaped()) {
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    if (!reaped()) {
        kill(-pid, SIGTERM);
        deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(1000);
        while (std::chrono::steady_clock::now() < deadline && !reaped()) {
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }
    }
    if (!reaped()) {
        kill(-pid, SIGKILL);
        deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(1000);
        while (std::chrono::steady_clock::now() < deadline && !reaped()) {
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }
    }
}

} // namespace

struct HelperManager::Helper {
    int id = 0;
    int pid = -1;
    AcpAgentProfile profile;
    std::string task;
    std::string prompt;
    std::string cwd;
    std::string model;
    std::string session_id;
    std::string status = "starting";
    std::string last_thought;
    std::string last_tool;
    std::string tool_title; // latest tool_call title (kept across updates)
    std::string tool_status;
    std::string last_message;
    std::string error;
    std::string log_path;
    size_t total_events = 0;
    bool ok = true; // healthy while starting/running/steering; set to false on failure/cancel
    bool finished = false;
    std::deque<std::string> ring;        // human-readable tail lines
    std::deque<std::string> steer_queue; // pending prompts (initial + steering)
    int active_prompt_id = 0;            // 0 = none in flight
    int next_request_id = 4;             // 1=initialize, 2=session/new, 3=set_model
    int stdin_fd = -1;                   // child stdin (parent writes)
    int stdout_fd = -1;                  // child stdout (reader thread reads)
    int log_fd = -1;
    std::chrono::steady_clock::time_point started_tp{};
    std::chrono::steady_clock::time_point ended_tp{};
    std::thread reader;
};

nlohmann::json helper_snapshot_to_json(const HelperSnapshot& snap, const std::vector<std::string>& tail) {
    json j;
    j["id"] = snap.id;
    j["pid"] = snap.pid;
    j["agent"] = snap.agent_name;
    j["task"] = snap.task;
    j["prompt"] = snap.prompt;
    j["cwd"] = snap.cwd;
    j["session_id"] = snap.session_id;
    j["status"] = snap.status;
    j["ok"] = snap.ok;
    j["pending_steer"] = snap.pending_steer;
    j["elapsed_seconds"] = snap.elapsed_seconds;
    j["total_events"] = snap.total_events;
    j["last_thought"] = snap.last_thought;
    j["last_tool"] = snap.last_tool;
    j["last_message"] = snap.last_message;
    j["log_path"] = snap.log_path;
    if (!snap.error.empty()) j["error"] = snap.error;
    if (!tail.empty()) j["tail"] = tail;
    return j;
}

std::string format_helper_completion_event(const HelperSnapshot& snap) {
    const std::string label = snap.task.empty() ? snap.agent_name : snap.task;
    std::string ev = "Background ACP helper #" + std::to_string(snap.id) + " (" + label +
                     ") finished with status=" + snap.status + ".";
    if (!snap.error.empty()) {
        ev += " [" + snap.error + "]";
    }
    ev += " In " + std::to_string(static_cast<int>(snap.elapsed_seconds)) + "s (" +
          std::to_string(snap.total_events) + " events).";
    if (!snap.last_message.empty()) {
        std::string tail = snap.last_message;
        if (tail.size() > 1500) tail = tail.substr(tail.size() - 1500);
        ev += "\nLast output:\n" + tail;
    } else {
        ev += "\n(no output)";
    }
    if (!snap.log_path.empty()) {
        ev += "\nFull log: " + snap.log_path;
    }
    return ev;
}

HelperManager::HelperManager() = default;

HelperManager::~HelperManager() {
    for (auto& victim : stop_all()) {
        if (victim->reader.joinable()) {
            victim->reader.join();
        }
    }
}

void HelperManager::set_agents(std::vector<AcpAgentProfile> agents) {
    std::lock_guard<std::mutex> lock(mutex_);
    agents_ = std::move(agents);
}

void HelperManager::set_helpers_dir(std::string dir) {
    std::lock_guard<std::mutex> lock(mutex_);
    helpers_dir_ = std::move(dir);
}

std::string HelperManager::helpers_dir() const {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!helpers_dir_.empty()) return helpers_dir_;
    const char* xdg = std::getenv("XDG_DATA_HOME");
    fs::path base;
    if (xdg && *xdg) {
        base = fs::path(xdg);
    } else {
        const char* home = std::getenv("HOME");
        base = home ? (fs::path(home) / ".local" / "share") : fs::temp_directory_path();
    }
    return (base / "ciel" / "helpers").string();
}

void HelperManager::set_callbacks(
    std::function<void(const HelperSnapshot&)> on_helper_done,
    std::function<void(const std::vector<HelperSnapshot>&)> on_helpers_changed,
    std::function<void(const HelperSnapshot&, const std::string&)> on_helper_notice
) {
    std::lock_guard<std::mutex> lock(mutex_);
    on_helper_done_ = std::move(on_helper_done);
    on_helpers_changed_ = std::move(on_helpers_changed);
    on_helper_notice_ = std::move(on_helper_notice);
}

HelperManager::HelperPtr HelperManager::find_locked(int helper_id) const {
    auto it = helpers_.find(helper_id);
    return it == helpers_.end() ? nullptr : it->second;
}

HelperSnapshot HelperManager::make_snapshot_locked(const Helper& helper) const {
    HelperSnapshot snap;
    snap.id = helper.id;
    snap.pid = helper.pid;
    snap.agent_name = helper.profile.name;
    snap.task = helper.task;
    snap.prompt = helper.prompt;
    snap.cwd = helper.cwd;
    snap.session_id = helper.session_id;
    snap.status = helper.status;
    snap.last_thought = helper.last_thought;
    snap.last_tool = helper.last_tool;
    snap.last_message = helper.last_message;
    snap.error = helper.error;
    snap.log_path = helper.log_path;
    const auto end_tp = helper.finished ? helper.ended_tp : std::chrono::steady_clock::now();
    snap.elapsed_seconds = std::chrono::duration<double>(end_tp - helper.started_tp).count();
    snap.total_events = helper.total_events;
    snap.ok = helper.ok;
    snap.pending_steer = !helper.steer_queue.empty();
    return snap;
}

bool HelperManager::send_locked(HelperPtr helper, const json& message) {
    if (helper->stdin_fd < 0) return false;
    const std::string line = message.dump() + "\n";
    write_all_fd(helper->stdin_fd, line);
    return true;
}

void HelperManager::log_line(HelperPtr helper, const std::string& line) {
    const std::string clipped = clip_line(line);
    helper->ring.push_back(clipped);
    if (helper->ring.size() > kMaxHelperRingLines) {
        helper->ring.pop_front();
    }
    if (helper->log_fd >= 0) {
        write_all_fd(helper->log_fd, clipped + "\n");
    }
}

HelperManager::OpResult HelperManager::spawn(const SpawnRequest& req) {
    OpResult result;
    if (req.prompt.empty()) {
        result.error = "prompt must be a non-empty string";
        return result;
    }

    AcpAgentProfile profile;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (shutting_down_) {
            result.error = "helper manager is shutting down";
            return result;
        }
        const bool local = req.agent.empty() || req.agent == "ciel";
        if (!local) {
            for (const auto& agent : agents_) {
                if (agent.name == req.agent || agent.id == req.agent) {
                    profile = agent;
                    break;
                }
            }
            if (profile.name.empty() && profile.command.empty()) {
                result.error = "Unknown ACP agent profile: " + req.agent +
                               " (configure it in agent settings, or omit `agent` for local ciel)";
                return result;
            }
        } else {
            for (const auto& agent : agents_) {
                if (agent.name == "ciel" || agent.id == "ciel") {
                    profile = agent;
                    break;
                }
            }
            if (profile.command.empty()) {
                profile.name = "ciel";
                profile.command = "ciel";
                profile.args = {"--acp"};
            }
        }
        if (profile.command.empty()) {
            result.error = "ACP agent profile has no command";
            return result;
        }
    }

    if (!req.cwd.empty()) {
        std::error_code ec;
        if (!fs::is_directory(req.cwd, ec)) {
            result.error = "Working directory does not exist: " + req.cwd;
            return result;
        }
    }

    const std::string dir = helpers_dir();
    std::error_code ec;
    fs::create_directories(dir, ec);
    if (ec) {
        result.error = "Cannot create helpers directory " + dir + ": " + ec.message();
        return result;
    }

    int in_pipe[2]{-1, -1};  // parent writes child stdin
    int out_pipe[2]{-1, -1}; // child writes stdout, parent reads
    if (pipe(in_pipe) != 0 || pipe(out_pipe) != 0) {
        result.error = std::string("pipe() failed: ") + std::strerror(errno);
        for (int fd : {in_pipe[0], in_pipe[1], out_pipe[0], out_pipe[1]}) {
            if (fd >= 0) close(fd);
        }
        return result;
    }

    auto helper = std::make_shared<Helper>();
    {
        std::lock_guard<std::mutex> lock(mutex_);
        helper->id = next_helper_id_++;
        helper->profile = profile;
        helper->task = req.task;
        helper->prompt = req.prompt;
        helper->cwd = req.cwd;
        helper->model = req.model;
        helper->started_tp = std::chrono::steady_clock::now();
        helper->steer_queue.push_back(req.prompt);
    }

    const std::string log_path = dir + "/helper-" + std::to_string(helper->id) + ".log";
    const int log_fd = open(log_path.c_str(), O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0644);
    if (log_fd < 0) {
        result.error = "Cannot open helper log " + log_path + ": " + std::strerror(errno);
        close(in_pipe[0]);
        close(in_pipe[1]);
        close(out_pipe[0]);
        close(out_pipe[1]);
        return result;
    }
    helper->log_fd = log_fd;
    helper->log_path = log_path;

    pid_t pid = fork();
    if (pid < 0) {
        result.error = std::string("fork() failed: ") + std::strerror(errno);
        close(log_fd);
        helper->log_fd = -1;
        close(in_pipe[0]);
        close(in_pipe[1]);
        close(out_pipe[0]);
        close(out_pipe[1]);
        return result;
    }

    if (pid == 0) {
        setpgid(0, 0);
        dup2(in_pipe[0], STDIN_FILENO);
        dup2(out_pipe[1], STDOUT_FILENO);
        dup2(log_fd, STDERR_FILENO);
        // Close everything else the parent had open.
        for (int fd = STDERR_FILENO + 1; fd < 1024; ++fd) {
            close(fd);
        }
        if (!req.cwd.empty() && chdir(req.cwd.c_str()) != 0) {
            const char* err_msg = std::strerror(errno);
            write_all_fd(STDERR_FILENO,
                         std::string("chdir(") + req.cwd + ") failed: " + (err_msg ? err_msg : "error") + "\n");
            _exit(127);
        }
        // Merge profile env + spawn env over the inherited environment.
        for (const auto& [key, value] : profile.env) {
            setenv(key.c_str(), value.c_str(), 1);
        }
        for (const auto& [key, value] : req.env) {
            setenv(key.c_str(), value.c_str(), 1);
        }
        std::vector<char*> arg_ptrs;
        arg_ptrs.reserve(profile.args.size() + 2);
        arg_ptrs.push_back(const_cast<char*>(profile.command.c_str()));
        for (const auto& a : profile.args) {
            arg_ptrs.push_back(const_cast<char*>(a.c_str()));
        }
        arg_ptrs.push_back(nullptr);
        execvp(profile.command.c_str(), arg_ptrs.data());
        const char* err_msg = std::strerror(errno);
        write_all_fd(STDERR_FILENO, std::string("exec failed: ") + (err_msg ? err_msg : "error") + "\n");
        _exit(127);
    }

    close(in_pipe[0]);
    close(out_pipe[1]);
    set_cloexec(in_pipe[1]);
    set_cloexec(out_pipe[0]);
    helper->pid = pid;
    helper->stdin_fd = in_pipe[1];
    helper->stdout_fd = out_pipe[0];

    {
        std::lock_guard<std::mutex> lock(mutex_);
        std::string cmd_display = profile.command;
        for (const auto& a : profile.args) cmd_display += " " + a;
        log_line(helper, "[spawn] agent=" + profile.name + " cmd=" + cmd_display +
                         (helper->model.empty() ? "" : " model=" + helper->model));
        helpers_[helper->id] = helper;
    }

    helper->reader = std::thread([this, helper]() { reader_loop(helper); });

    send_locked(helper, make_request(1, "initialize",
                                     json{{"protocolVersion", kAcpProtocolVersion},
                                          {"clientCapabilities", json::object()}}));

    {
        std::lock_guard<std::mutex> lock(mutex_);
        result.snapshot = make_snapshot_locked(*helper);
    }
    result.ok = true;
    if (on_helpers_changed_) {
        std::vector<HelperSnapshot> all;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            for (const auto& [id, h] : helpers_) all.push_back(make_snapshot_locked(*h));
        }
        on_helpers_changed_(all);
    }
    return result;
}

void HelperManager::reader_loop(HelperPtr helper) {
    std::string buf;
    char chunk[4096];
    while (true) {
        ssize_t n = read(helper->stdout_fd, chunk, sizeof(chunk));
        if (n > 0) {
            buf.append(chunk, static_cast<size_t>(n));
            size_t nl;
            while ((nl = buf.find('\n')) != std::string::npos) {
                std::string line = buf.substr(0, nl);
                buf.erase(0, nl + 1);
                if (!line.empty()) handle_line(helper, line);
            }
            continue;
        }
        if (n < 0 && errno == EINTR) continue;
        break; // EOF or error
    }
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (helper->stdout_fd >= 0) {
            close(helper->stdout_fd);
            helper->stdout_fd = -1;
        }
    }
    HelperSnapshot snap;
    bool did_finalize = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!helper->finished) {
            const std::string error = helper->session_id.empty()
                ? std::string("helper process exited before the session was established (see log)")
                : "helper process exited unexpectedly";
            did_finalize = finalize_locked(helper, "failed", false, error, snap);
        }
    }
    if (did_finalize) {
        fire_done_callbacks(snap);
    }
}

void HelperManager::handle_line(HelperPtr helper, const std::string& line) {
    AcpParsedMessage parsed = parse_message(line);
    if (!parsed.ok) {
        std::lock_guard<std::mutex> lock(mutex_);
        log_line(helper, "[rpc] parse error: " + parsed.error_message);
        return;
    }
    const json& msg = parsed.message;
    if (!msg.contains("method")) {
        handle_response_message(helper, msg);
        return;
    }
    const std::string method = msg["method"].get<std::string>();
    if (msg.contains("id")) {
        if (method == "session/request_permission") {
            handle_permission_request(helper, msg);
        } else {
            std::lock_guard<std::mutex> lock(mutex_);
            if (helper->finished) return;
            log_line(helper, "[rpc] unhandled request: " + method);
            send_locked(helper, make_error_response(msg["id"], acp_error::kMethodNotFound,
                                                    "Method not found: " + method));
        }
        return;
    }
    if (method == "session/update") {
        const json params = msg.contains("params") ? msg["params"] : json::object();
        handle_update(helper, params.contains("update") ? params["update"] : json::object());
    }
}

void HelperManager::handle_update(HelperPtr helper, const json& update) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (helper->finished) return;
    helper->total_events++;
    const std::string kind = update.is_object() ? update.value("sessionUpdate", "") : "";
    if (kind == "agent_message_chunk") {
        const std::string text = chunk_text(update);
        append_capped(helper->last_message, text, kMaxFieldChars);
        log_line(helper, "[message] " + text);
    } else if (kind == "agent_thought_chunk") {
        const std::string text = chunk_text(update);
        append_capped(helper->last_thought, text, kMaxFieldChars);
        log_line(helper, "[thought] " + text);
    } else if (kind == "tool_call") {
        helper->tool_title = update.value("title", "");
        helper->tool_status = update.value("status", "");
        helper->last_tool = (helper->tool_title.empty() ? "tool" : helper->tool_title) +
                            " [" + helper->tool_status + "]";
        log_line(helper, "[tool] " + helper->last_tool);
    } else if (kind == "tool_call_update") {
        const std::string title = update.value("title", "");
        if (!title.empty()) helper->tool_title = title;
        const std::string status = update.value("status", "");
        if (!status.empty()) helper->tool_status = status;
        const std::string id = update.value("toolCallId", "");
        const std::string base = helper->tool_title.empty() ? id : helper->tool_title;
        helper->last_tool = base + " [" + helper->tool_status + "]";
        log_line(helper, "[tool-update] " + helper->last_tool);
    } else if (kind == "plan") {
        size_t entries = (update.contains("entries") && update["entries"].is_array())
            ? update["entries"].size() : 0;
        log_line(helper, "[plan] " + std::to_string(entries) + " entries");
    } else {
        log_line(helper, "[update] " + kind);
    }
}

void HelperManager::handle_permission_request(HelperPtr helper, const json& msg) {
    bool allow = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (helper->finished) return;
        allow = helper->profile.auto_approve_outside_workspace;
    }
    const std::string outcome = allow ? "allow_once" : "reject_once";
    std::string title;
    if (msg.contains("params") && msg["params"].contains("toolCall")) {
        title = msg["params"]["toolCall"].value("title", "");
    }
    {
        std::lock_guard<std::mutex> lock(mutex_);
        log_line(helper, std::string("[perm] ") + (allow ? "auto-approved" : "denied") +
                         " (" + outcome + "): " + title);
        send_locked(helper, make_response(msg["id"],
                                          json{{"outcome", outcome}, {"optionId", outcome}}));
    }
    if (on_helper_notice_ && !allow) {
        HelperSnapshot snap;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            snap = make_snapshot_locked(*helper);
        }
        on_helper_notice_(snap, "permission denied automatically (reject_once): " + title +
                                " (set auto_approve_outside_workspace on the agent profile to allow)");
    }
}

void HelperManager::handle_response_message(HelperPtr helper, const json& msg) {
    std::function<void()> after_dispatch;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (helper->finished) return;
        if (!msg.contains("id") || !msg["id"].is_number_integer()) return;
        const int id = msg["id"].get<int>();
        HelperSnapshot snap;
        bool did_finalize = false;

        auto finalize_and_arm = [&](const std::string& status, bool ok, const std::string& error) {
            did_finalize = finalize_locked(helper, status, ok, error, snap);
            if (did_finalize) {
                after_dispatch = [this, snap]() { fire_done_callbacks(snap); };
            }
        };

        const json result = msg.contains("result") ? msg["result"] : json::object();
        if (msg.contains("error")) {
            const std::string message = msg["error"].is_object()
                ? msg["error"].value("message", "request failed")
                : "request failed";
            if (id == helper->active_prompt_id) {
                helper->active_prompt_id = 0;
                finalize_and_arm("failed", false, "prompt error: " + message);
            } else if (id == 1 || id == 2 || id == 3) {
                finalize_and_arm("failed", false, "handshake error: " + message);
            }
        } else if (!msg.contains("result")) {
            // Not a response we care about.
        } else if (id == 1) { // initialize
            log_line(helper, "[rpc] initialize ok (protocol " +
                             std::to_string(result.value("protocolVersion", 0)) + ")");
            send_locked(helper, make_request(2, "session/new",
                                             json{{"cwd", helper->cwd}}));
        } else if (id == 2) { // session/new
            helper->session_id = result.value("sessionId", "");
            if (helper->status == "starting") helper->status = "running";
            log_line(helper, "[rpc] session/new -> " + helper->session_id);
            if (!helper->model.empty()) {
                send_locked(helper, make_request(3, "session/set_model",
                                                 json{{"sessionId", helper->session_id},
                                                      {"modelId", helper->model}}));
            } else if (helper->active_prompt_id == 0 && !helper->steer_queue.empty()) {
                send_next_prompt_locked(helper);
            }
        } else if (id == 3) { // session/set_model
            log_line(helper, "[rpc] set_model ok");
            if (helper->active_prompt_id == 0 && !helper->steer_queue.empty()) {
                send_next_prompt_locked(helper);
            }
        } else if (id == helper->active_prompt_id) { // session/prompt
            helper->active_prompt_id = 0;
            const std::string stop = result.value("stopReason", "");
            log_line(helper, "[rpc] prompt stop=" + stop);
            if (!helper->steer_queue.empty()) {
                send_next_prompt_locked(helper);
            } else if (stop == "end_turn") {
                finalize_and_arm("done", true, "");
            } else if (stop == "cancelled") {
                finalize_and_arm("cancelled", false, "prompt cancelled");
            } else {
                finalize_and_arm("failed", false, "prompt stopped: " + stop);
            }
        } else {
            log_line(helper, "[rpc] unexpected response id " + std::to_string(id));
        }
    }
    if (after_dispatch) after_dispatch();
}

void HelperManager::send_next_prompt_locked(HelperPtr helper) {
    if (helper->steer_queue.empty() || helper->active_prompt_id != 0 || helper->stdin_fd < 0) {
        return;
    }
    const std::string text = helper->steer_queue.front();
    helper->steer_queue.pop_front();
    const int id = helper->next_request_id++;
    helper->active_prompt_id = id;
    helper->status = "running";
    log_line(helper, "[prompt #" + std::to_string(id) + "] " + text);
    send_locked(helper, make_request(id, "session/prompt",
                                     json{{"sessionId", helper->session_id},
                                          {"prompt", json::array({json{{"type", "text"}, {"text", text}}})}}));
}

bool HelperManager::finalize_locked(HelperPtr helper, const std::string& status, bool ok,
                                    const std::string& error, HelperSnapshot& out) {
    // Caller holds mutex_.
    if (helper->finished) return false;
    helper->finished = true;
    helper->status = status;
    helper->ok = ok;
    helper->error = error;
    helper->ended_tp = std::chrono::steady_clock::now();
    helper->steer_queue.clear();
    helper->active_prompt_id = 0;
    if (helper->stdin_fd >= 0) {
        close(helper->stdin_fd);
        helper->stdin_fd = -1;
    }
    if (helper->log_fd >= 0) {
        close(helper->log_fd);
        helper->log_fd = -1;
    }
    if (helper->pid > 0) {
        int st = 0;
        waitpid(helper->pid, &st, WNOHANG);
    }
    out = make_snapshot_locked(*helper);
    return true;
}

void HelperManager::fire_done_callbacks(const HelperSnapshot& snap) {
    std::function<void(const HelperSnapshot&)> done_cb;
    std::function<void(const std::vector<HelperSnapshot>&)> changed_cb;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        done_cb = on_helper_done_;
        changed_cb = on_helpers_changed_;
    }
    if (done_cb) done_cb(snap);
    if (changed_cb) {
        std::vector<HelperSnapshot> all;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            for (const auto& [id, h] : helpers_) all.push_back(make_snapshot_locked(*h));
        }
        changed_cb(all);
    }
}

HelperManager::OpResult HelperManager::steer(int helper_id, const std::string& message,
                                             const std::string& mode) {
    OpResult result;
    if (message.empty()) {
        result.error = "message must be a non-empty string";
        return result;
    }
    if (mode != "cancel_and_reprompt" && mode != "queue") {
        result.error = "mode must be 'cancel_and_reprompt' or 'queue'";
        return result;
    }
    bool need_cancel = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        auto helper = find_locked(helper_id);
        if (!helper) {
            result.error = "Helper not found: #" + std::to_string(helper_id);
            return result;
        }
        if (helper->finished) {
            result.error = "Helper #" + std::to_string(helper_id) + " already finished (status=" +
                           helper->status + ")";
            return result;
        }
        helper->steer_queue.push_back(message);
        if (mode == "cancel_and_reprompt" && helper->active_prompt_id != 0) {
            helper->status = "steering";
            need_cancel = !helper->session_id.empty();
            if (need_cancel) {
                send_locked(helper, make_notification("session/cancel",
                                                      json{{"sessionId", helper->session_id}}));
            }
        }
        if (helper->active_prompt_id == 0 && !helper->session_id.empty()) {
            send_next_prompt_locked(helper);
        }
        result.snapshot = make_snapshot_locked(*helper);
    }
    result.ok = true;
    return result;
}

HelperManager::OpResult HelperManager::stop(int helper_id) {
    OpResult result;
    HelperPtr helper;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        helper = find_locked(helper_id);
        if (!helper) {
            result.error = "Helper not found: #" + std::to_string(helper_id);
            return result;
        }
        if (!helper->finished) {
            helper->status = "cancelled";
            helper->ok = false;
            helper->finished = true;
            helper->ended_tp = std::chrono::steady_clock::now();
            helper->steer_queue.clear();
            helper->active_prompt_id = 0;
            if (!helper->session_id.empty()) {
                send_locked(helper, make_notification("session/cancel",
                                                      json{{"sessionId", helper->session_id}}));
            }
            if (helper->stdin_fd >= 0) {
                close(helper->stdin_fd);
                helper->stdin_fd = -1;
            }
            if (helper->log_fd >= 0) {
                close(helper->log_fd);
                helper->log_fd = -1;
            }
        }
        result.snapshot = make_snapshot_locked(*helper);
    }
    terminate_process(helper->pid);
    if (helper->reader.joinable()) {
        helper->reader.join();
    }
    result.ok = true;
    if (on_helpers_changed_) {
        std::vector<HelperSnapshot> all;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            for (const auto& [id, h] : helpers_) all.push_back(make_snapshot_locked(*h));
        }
        on_helpers_changed_(all);
    }
    return result;
}

std::vector<HelperManager::HelperPtr> HelperManager::stop_all() {
    std::vector<HelperPtr> victims;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        shutting_down_ = true;
        for (auto& [id, helper] : helpers_) {
            if (!helper->finished) {
                helper->status = "cancelled";
                helper->ok = false;
                helper->finished = true;
                helper->ended_tp = std::chrono::steady_clock::now();
                helper->steer_queue.clear();
                helper->active_prompt_id = 0;
                if (!helper->session_id.empty()) {
                    send_locked(helper, make_notification("session/cancel",
                                                          json{{"sessionId", helper->session_id}}));
                }
                if (helper->stdin_fd >= 0) {
                    close(helper->stdin_fd);
                    helper->stdin_fd = -1;
                }
                if (helper->log_fd >= 0) {
                    close(helper->log_fd);
                    helper->log_fd = -1;
                }
            }
            victims.push_back(helper);
        }
    }
    for (auto& helper : victims) {
        if (!helper->finished) {
            terminate_process(helper->pid);
        }
        if (helper->reader.joinable()) {
            helper->reader.join();
        }
    }
    return victims;
}

std::vector<HelperSnapshot> HelperManager::list(bool include_finished) const {
    std::lock_guard<std::mutex> lock(mutex_);
    std::vector<HelperSnapshot> out;
    for (const auto& [id, helper] : helpers_) {
        if (!include_finished && helper->finished) continue;
        out.push_back(make_snapshot_locked(*helper));
    }
    return out;
}

bool HelperManager::get(int helper_id, HelperSnapshot& out, std::vector<std::string>* tail_out) const {
    std::lock_guard<std::mutex> lock(mutex_);
    auto helper = find_locked(helper_id);
    if (!helper) return false;
    out = make_snapshot_locked(*helper);
    if (tail_out) {
        tail_out->assign(helper->ring.begin(), helper->ring.end());
    }
    return true;
}

json HelperManager::handle_rpc(const json& request) {
    json resp;
    const std::string type = request.value("type", "");
    if (type == "helper_spawn") {
        SpawnRequest sr;
        sr.prompt = request.value("prompt", "");
        sr.agent = request.value("agent", "");
        sr.task = request.value("task", "");
        sr.cwd = request.value("cwd", "");
        sr.model = request.value("model", "");
        if (request.contains("env") && request["env"].is_object()) {
            for (auto it = request["env"].begin(); it != request["env"].end(); ++it) {
                if (it.value().is_string()) {
                    sr.env[it.key()] = it.value().get<std::string>();
                }
            }
        }
        auto r = spawn(sr);
        resp["ok"] = r.ok;
        if (r.ok) {
            resp["helper"] = helper_snapshot_to_json(r.snapshot);
        } else {
            resp["error"] = r.error;
        }
    } else if (type == "helper_steer") {
        if (!request.contains("id") || !request["id"].is_number_integer()) {
            resp = json{{"ok", false}, {"error", "helper_steer requires an integer 'id'"}};
        } else {
            auto r = steer(request["id"].get<int>(), request.value("message", ""),
                           request.value("mode", "cancel_and_reprompt"));
            resp["ok"] = r.ok;
            if (r.ok) {
                resp["helper"] = helper_snapshot_to_json(r.snapshot);
            } else {
                resp["error"] = r.error;
            }
        }
    } else if (type == "helpers_monitor") {
        const int tail = request.contains("tail") && request["tail"].is_number_integer()
            ? std::clamp(request["tail"].get<int>(), 0, static_cast<int>(kMaxHelperRingLines))
            : 20;
        const bool include_finished = request.contains("include_finished")
            ? request["include_finished"].get<bool>() : true;
        json helpers_json = json::array();
        if (request.contains("id") && !request["id"].is_null()) {
            if (!request["id"].is_number_integer()) {
                resp = json{{"ok", false}, {"error", "helpers_monitor 'id' must be an integer or null"}};
            } else {
                HelperSnapshot snap;
                std::vector<std::string> ring;
                if (get(request["id"].get<int>(), snap, &ring)) {
                    if (static_cast<int>(ring.size()) > tail) {
                        ring.erase(ring.begin(), ring.end() - tail);
                    }
                    helpers_json.push_back(helper_snapshot_to_json(snap, ring));
                    resp["ok"] = true;
                } else {
                    resp = json{{"ok", false}, {"error", "Helper not found: #" + std::to_string(request["id"].get<int>())}};
                }
            }
        } else {
            std::vector<std::string> ring;
            for (const auto& listed : list(include_finished)) {
                HelperSnapshot snap = listed;
                get(snap.id, snap, &ring);
                if (static_cast<int>(ring.size()) > tail) {
                    ring.erase(ring.begin(), ring.end() - tail);
                }
                helpers_json.push_back(helper_snapshot_to_json(snap, ring));
            }
            resp["ok"] = true;
        }
        resp["helpers"] = std::move(helpers_json);
    } else if (type == "helper_stop") {
        if (!request.contains("id") || !request["id"].is_number_integer()) {
            resp = json{{"ok", false}, {"error", "helper_stop requires an integer 'id'"}};
        } else {
            auto r = stop(request["id"].get<int>());
            resp["ok"] = r.ok;
            if (r.ok) {
                resp["helper"] = helper_snapshot_to_json(r.snapshot);
            } else {
                resp["error"] = r.error;
            }
        }
    } else {
        resp = json{{"ok", false}, {"error", "Unknown helper RPC type: " + type}};
    }
    return resp;
}

} // namespace ciel