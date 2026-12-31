#include "acp_server.hpp"

#include <cctype>
#include <chrono>
#include <random>
#include <sstream>
#include <unordered_map>

namespace ciel {

namespace {

// Upper bound on how long an agent-side permission request waits for the
// client. stdin EOF/cancel wakes it earlier; the timeout is a safety net.
constexpr int kPermissionWaitTimeoutMs = 10 * 60 * 1000;

std::string to_lower_ascii(std::string s) {
    for (char& ch : s) {
        ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    }
    return s;
}

std::string infer_acp_tool_kind(const std::string& desc, const std::string& cmd) {
    const std::string d = to_lower_ascii(desc);
    const std::string c = to_lower_ascii(cmd);
    if (d.rfind("read", 0) == 0 || c.rfind("file.read", 0) == 0) return "read";
    if (d.rfind("edit", 0) == 0 || d.rfind("writ", 0) == 0 || d.rfind("creat", 0) == 0 ||
        d.rfind("patch", 0) == 0 || c.rfind("file.edit", 0) == 0 || c.rfind("file.write", 0) == 0) {
        return "edit";
    }
    if (d.rfind("delet", 0) == 0 || d.rfind("remov", 0) == 0) return "delete";
    if (d.rfind("search", 0) == 0 || d.rfind("grep", 0) == 0 || d.rfind("find", 0) == 0) return "search";
    if (d.rfind("using tool", 0) == 0 || d.rfind("used tool", 0) == 0 || d.rfind("memory", 0) == 0) return "other";
    return "execute";
}

// Extracts plain display text from a stored thread message (string or
// content-block array).
std::string message_display_text(const nlohmann::json& m) {
    if (!m.contains("content")) return {};
    if (m["content"].is_string()) return m["content"].get<std::string>();
    if (m["content"].is_array()) {
        std::ostringstream oss;
        for (const auto& part : m["content"]) {
            if (part.is_object() && part.value("type", "") == "text" &&
                part.contains("text") && part["text"].is_string()) {
                if (oss.tellp() > 0) oss << "\n";
                oss << part["text"].get<std::string>();
            }
        }
        return oss.str();
    }
    return {};
}

// Concrete agent backed by the real ciel::Agent. Streaming callbacks route
// through AcpServer::emit_update(session_id, update); permission confirmations
// route through AcpServer::request_permission; errors set the session's
// turn-error flag.
class RealAcpAgent final : public AcpSessionAgent {
public:
    RealAcpAgent(Config cfg,
                 bool temporary,
                 std::string session_id,
                 std::function<void(const std::string&, const nlohmann::json&)> on_update,
                 std::function<OutsideWorkspaceDecision(const std::string&, const std::string&, const std::string&)> on_confirm,
                 std::function<void(const std::string&)> on_error)
        : config_(std::move(cfg)), temporary_(temporary), session_id_(std::move(session_id)) {
        AgentCallbacks cbs;
        cbs.on_prose_delta = [this, on_update](const std::string& delta) {
            if (on_update) on_update(session_id_, acp_agent_message_chunk(delta));
        };
        cbs.on_reasoning_delta = [this, on_update](const std::string& delta) {
            if (on_update) on_update(session_id_, acp_agent_thought_chunk(delta));
        };
        cbs.on_tool_start = [on_update, this](size_t call_idx, const std::string& desc, const std::string& cmd) {
            if (!on_update) return;
            const std::string kind = infer_acp_tool_kind(desc, cmd);
            const std::string tool_id = allocate_tool_call_id(call_idx, desc, kind, cmd);
            nlohmann::json raw_input = nlohmann::json::object();
            if (!cmd.empty()) raw_input["command"] = cmd;
            on_update(session_id_, acp_tool_call(tool_id, desc, kind, "in_progress", raw_input));
        };
        cbs.on_tool_update = [on_update, this](size_t call_idx, const std::string& desc, const std::string& cmd) {
            if (!on_update) return;
            const std::string kind = infer_acp_tool_kind(desc, cmd);
            std::string tool_id;
            if (!should_emit_tool_update(call_idx, desc, kind, cmd, &tool_id)) {
                return;
            }
            nlohmann::json raw_input = nullptr;
            if (!cmd.empty()) {
                raw_input = nlohmann::json{{"command", cmd}};
            }
            on_update(session_id_, acp_tool_call_update(tool_id, "in_progress", nullptr, nullptr, desc,
                                                        kind, raw_input));
        };
        cbs.on_tool_output = [on_update, this](size_t call_idx, const std::string& chunk) {
            if (!on_update || chunk.empty()) return;
            nlohmann::json content = nlohmann::json::array();
            content.push_back(nlohmann::json{
                {"type", "content"},
                {"content", nlohmann::json{{"type", "text"}, {"text", chunk}}},
            });
            on_update(session_id_, acp_tool_call_update(current_tool_call_id(call_idx), "", content, nullptr));
        };
        cbs.on_tool_end = [on_update, this](size_t call_idx, bool ok) {
            if (!on_update) return;
            std::string pending_title;
            std::string pending_kind;
            std::string pending_cmd;
            const std::string tool_id = finish_tool_call_id(call_idx, &pending_title, &pending_kind, &pending_cmd);
            nlohmann::json raw_input = nullptr;
            if (!pending_cmd.empty()) {
                raw_input = nlohmann::json{{"command", pending_cmd}};
            }
            on_update(session_id_, acp_tool_call_update(tool_id, ok ? "completed" : "failed", nullptr, nullptr,
                                                        pending_title, pending_kind, raw_input));
        };
        cbs.on_confirm_outside_workspace = [on_confirm](const std::string& action,
                                                        const std::string& path,
                                                        const std::string& workspace) {
            if (!on_confirm) return OutsideWorkspaceDecision{};
            return on_confirm(action, path, workspace);
        };
        cbs.on_error = [on_error](const std::string& err) {
            if (on_error) on_error(err);
        };
        agent_ = std::make_unique<Agent>(std::move(config_), std::move(cbs));
    }

    bool initialize(std::string*) override {
        if (temporary_) agent_->set_temporary_mode(true);
        agent_->initialize();
        return true;
    }
    void run_user_turn(const std::string& user_input, const std::vector<std::string>& images) override {
        agent_->run_user_turn(user_input, images);
    }
    void request_cancel() override { agent_->request_cancel(); }
    void clear_cancel() override { agent_->clear_cancel(); }
    bool is_busy() const override { return agent_->is_busy(); }
    void set_model(const std::string& model) override { agent_->set_model(model); }
    std::string current_thread_id() override { return agent_->current_thread_id(); }
    bool resume_thread(const std::string& thread_id, std::string* out_error) override {
        return agent_->resume_thread(thread_id, out_error);
    }
    std::vector<nlohmann::json> thread_messages() override { return agent_->thread_messages(); }
    bool set_working_directory(const std::string& dir) override { return agent_->set_working_directory(dir); }
    void set_temporary_mode(bool on) override { agent_->set_temporary_mode(on); }

private:
    static constexpr auto kToolUpdateThrottle = std::chrono::milliseconds(500);

    struct ActiveToolState {
        std::string id;
        std::string last_title;
        std::string last_kind;
        std::string last_cmd;
        std::string pending_title;
        std::string pending_kind;
        std::string pending_cmd;
        std::chrono::steady_clock::time_point last_emit{};
    };

    static bool is_streaming_placeholder_title(const std::string& desc) {
        const std::string d = to_lower_ascii(desc);
        return d == "reading" || d.rfind("reading ", 0) == 0 ||
               d == "writing" || d.rfind("writing ", 0) == 0 ||
               d == "editing" || d.rfind("editing ", 0) == 0 ||
               d == "running" || d.rfind("running ", 0) == 0 ||
               d == "generating" || d.rfind("generating ", 0) == 0;
    }

    std::string allocate_tool_call_id(size_t call_idx,
                                      const std::string& desc,
                                      const std::string& kind,
                                      const std::string& cmd) {
        std::lock_guard<std::mutex> lock(tool_ids_mutex_);
        ActiveToolState st;
        st.id = "tool-" + std::to_string(next_tool_seq_++);
        st.last_title = desc;
        st.last_kind = kind;
        st.last_cmd = cmd;
        st.last_emit = std::chrono::steady_clock::now();
        std::string id = st.id;
        active_tools_[call_idx] = std::move(st);
        return id;
    }

    bool should_emit_tool_update(size_t call_idx,
                                 const std::string& desc,
                                 const std::string& kind,
                                 const std::string& cmd,
                                 std::string* out_id) {
        std::lock_guard<std::mutex> lock(tool_ids_mutex_);
        const auto now = std::chrono::steady_clock::now();
        auto it = active_tools_.find(call_idx);
        if (it == active_tools_.end()) {
            ActiveToolState st;
            st.id = "tool-" + std::to_string(next_tool_seq_++);
            st.last_title = desc;
            st.last_kind = kind;
            st.last_cmd = cmd;
            st.last_emit = now;
            *out_id = st.id;
            active_tools_[call_idx] = std::move(st);
            return true;
        }
        ActiveToolState& st = it->second;
        *out_id = st.id;
        if (desc == st.last_title && kind == st.last_kind && cmd == st.last_cmd) {
            return false;
        }
        const bool throttle_ok = (now - st.last_emit) >= kToolUpdateThrottle;
        if (is_streaming_placeholder_title(desc) && !throttle_ok) {
            st.pending_title = desc;
            st.pending_kind = kind;
            st.pending_cmd = cmd;
            return false;
        }
        st.last_title = desc;
        st.last_kind = kind;
        st.last_cmd = cmd;
        st.pending_title.clear();
        st.pending_kind.clear();
        st.pending_cmd.clear();
        st.last_emit = now;
        return true;
    }

    std::string current_tool_call_id(size_t call_idx) {
        std::lock_guard<std::mutex> lock(tool_ids_mutex_);
        auto it = active_tools_.find(call_idx);
        if (it != active_tools_.end()) return it->second.id;
        ActiveToolState st;
        st.id = "tool-" + std::to_string(next_tool_seq_++);
        st.last_emit = std::chrono::steady_clock::now();
        std::string id = st.id;
        active_tools_[call_idx] = std::move(st);
        return id;
    }

    std::string finish_tool_call_id(size_t call_idx,
                                    std::string* out_pending_title,
                                    std::string* out_pending_kind,
                                    std::string* out_pending_cmd) {
        std::lock_guard<std::mutex> lock(tool_ids_mutex_);
        auto it = active_tools_.find(call_idx);
        if (it != active_tools_.end()) {
            if (out_pending_title && !it->second.pending_title.empty() &&
                it->second.pending_title != it->second.last_title) {
                *out_pending_title = it->second.pending_title;
                if (out_pending_kind) *out_pending_kind = it->second.pending_kind;
                if (out_pending_cmd) *out_pending_cmd = it->second.pending_cmd;
            }
            std::string id = std::move(it->second.id);
            active_tools_.erase(it);
            return id;
        }
        return "tool-" + std::to_string(next_tool_seq_++);
    }

    Config config_;
    bool temporary_;
    std::string session_id_;
    std::mutex tool_ids_mutex_;
    uint64_t next_tool_seq_ = 1;
    std::unordered_map<size_t, ActiveToolState> active_tools_;
    std::unique_ptr<Agent> agent_;
};

} // namespace

AcpServer::AcpServer(Config cfg, bool temporary)
    : config_(std::move(cfg)), temporary_(temporary) {}

AcpServer::~AcpServer() {
    if (prompt_worker_.joinable()) {
        prompt_worker_.join();
    }
}

std::unique_ptr<AcpSessionAgent> AcpServer::create_agent(const std::string& session_id) {
    return std::make_unique<RealAcpAgent>(
        config_, temporary_, session_id,
        [this](const std::string& sid, const nlohmann::json& update) {
            emit_update(sid, update);
        },
        [this](const std::string& action, const std::string& path, const std::string& workspace) {
            return request_permission(action, path, workspace);
        },
        [this](const std::string& err) { note_turn_error(err); });
}

std::string AcpServer::generate_session_id() {
    static std::mt19937_64 rng(std::random_device{}());
    std::ostringstream oss;
    oss << std::hex << rng() << rng();
    return oss.str();
}

void AcpServer::write_message(std::ostream* out, const nlohmann::json& message) {
    if (!out) out = client_out_;
    if (!out) return;
    std::lock_guard<std::mutex> lock(write_mutex_);
    (*out) << message.dump() << "\n";
    out->flush();
}

void AcpServer::emit_update(const std::string& session_id, const nlohmann::json& update) {
    write_message(nullptr, nlohmann::json{
        {"jsonrpc", "2.0"},
        {"method", "session/update"},
        {"params", nlohmann::json{{"sessionId", session_id}, {"update", update}}},
    });
}

void AcpServer::note_turn_error(const std::string& err) {
    std::lock_guard<std::mutex> lock(sessions_mutex_);
    for (auto& [sid, session] : sessions_) {
        if (session.prompt_active) {
            session.turn_error = err;
            session.turn_error_seen = true;
            return;
        }
    }
}

void AcpServer::send_client_request(const std::string& perm_id,
                                    nlohmann::json tool_call,
                                    nlohmann::json options) {
    write_message(nullptr, make_request(
        perm_id,
        "session/request_permission",
        nlohmann::json{
            {"sessionId", current_prompt_session_},
            {"toolCall", std::move(tool_call)},
            {"options", std::move(options)},
        }));
}

int AcpServer::run(std::istream& in, std::ostream& out) {
    client_out_ = &out;
    running_.store(true);
    std::string line;
    while (running_.load() && std::getline(in, line)) {
        if (line.empty()) continue;
        handle_line(line, out);
    }
    // Clean shutdown on EOF: cancel the active turn, wake permission waits,
    // and join the worker thread.
    stdin_closed_.store(true);
    shutdown_pending();
    {
        // Snapshot agents under the lock, cancel outside it: a busy worker
        // thread may need sessions_mutex_ to finish its turn. Only prompts
        // that are still active get cancelled; finished turns keep their
        // original stop reason.
        std::vector<AcpSessionAgent*> busy_agents;
        std::lock_guard<std::mutex> lock(sessions_mutex_);
        for (auto& [sid, session] : sessions_) {
            if (!session.prompt_active) continue;
            session.cancel_requested = true;
            if (session.agent && session.agent->is_busy()) {
                busy_agents.push_back(session.agent.get());
            }
        }
        for (auto* agent : busy_agents) {
            agent->request_cancel();
        }
    }
    if (prompt_worker_.joinable()) {
        prompt_worker_.join();
    }
    return 0;
}

void AcpServer::shutdown_pending() {
    std::vector<std::shared_ptr<PendingPermission>> to_abort;
    {
        std::lock_guard<std::mutex> lock(perm_mutex_);
        for (auto& [id, state] : pending_permissions_) {
            to_abort.push_back(state);
        }
    }
    for (auto& state : to_abort) {
        state->abort();
    }
}

void AcpServer::handle_line(const std::string& line, std::ostream& out) {
    auto parsed = parse_message(line);
    if (!parsed.ok) {
        write_message(&out, make_error_response(nullptr, parsed.error_code, parsed.error_message));
        return;
    }
    const nlohmann::json& msg = parsed.message;
    const bool has_method = msg.contains("method") && msg["method"].is_string();
    const bool has_id = msg.contains("id") && (msg["id"].is_number() || msg["id"].is_string());

    if (has_method && has_id) {
        handle_request(msg, out);
    } else if (has_method) {
        handle_notification(msg);
    } else if (has_id) {
        handle_response(msg);
    } else {
        write_message(&out, make_error_response(nullptr, acp_error::kInvalidRequest,
                                                "Invalid Request: message is neither a request, notification, nor response"));
    }
}

void AcpServer::handle_request(const nlohmann::json& msg, std::ostream& out) {
    const std::string method = msg["method"].get<std::string>();
    const nlohmann::json id = msg["id"];
    const nlohmann::json params = msg.contains("params") ? msg["params"] : nlohmann::json::object();

    if (!initialized_ && method != "initialize") {
        write_message(&out, make_error_response(id, acp_error::kInvalidRequest,
                                                 "Invalid Request: not initialized"));
        return;
    }

    if (method == "initialize") {
        if (params.contains("protocolVersion") &&
            !(params["protocolVersion"].is_number_integer() &&
              params["protocolVersion"].get<int>() == kAcpProtocolVersion)) {
            write_message(&out, make_error_response(id, acp_error::kInvalidRequest,
                                                     "Unsupported protocolVersion (expected 1)"));
            return;
        }
        initialized_ = true;
        write_message(&out, make_response(id, nlohmann::json{
            {"protocolVersion", kAcpProtocolVersion},
            {"agentInfo", nlohmann::json{{"name", "ciel"}, {"title", "Ciel"}, {"version", "0.1.0"}}},
            {"agentCapabilities", nlohmann::json{
                {"loadSession", true},
                {"promptCapabilities", nlohmann::json{{"image", true}, {"embeddedContext", true}}},
            }},
            {"authMethods", nlohmann::json::array()},
        }));
        return;
    }

    if (method == "session/new") {
        handle_session_new(id, params, out);
        return;
    }
    if (method == "session/load") {
        handle_session_load(id, params, out);
        return;
    }
    if (method == "session/prompt") {
        handle_session_prompt(id, params, out);
        return;
    }
    if (method == "session/set_model") {
        handle_session_set_model(id, params, out);
        return;
    }
    if (method == "session/set_mode") {
        // Ciel has no switchable permission modes; acknowledge as a no-op.
        write_message(&out, make_response(id, nlohmann::json::object()));
        return;
    }
    write_message(&out, make_error_response(id, acp_error::kMethodNotFound, "Method not found: " + method));
}

void AcpServer::handle_notification(const nlohmann::json& msg) {
    const std::string method = msg["method"].get<std::string>();
    if (method == "session/cancel") {
        const nlohmann::json params = msg.contains("params") ? msg["params"] : nlohmann::json::object();
        handle_session_cancel(params.value("sessionId", ""));
    }
    // Other notifications are ignored.
}

void AcpServer::handle_response(const nlohmann::json& msg) {
    std::shared_ptr<PendingPermission> state;
    {
        std::lock_guard<std::mutex> lock(perm_mutex_);
        // Client responses to session/request_permission carry the permission
        // id in _meta.permissionId; fall back to the single pending entry.
        if (pending_permissions_.empty()) return;
        if (msg.contains("_meta") && msg["_meta"].is_object() &&
            msg["_meta"].contains("permissionId") && msg["_meta"]["permissionId"].is_string()) {
            auto it = pending_permissions_.find(msg["_meta"]["permissionId"].get<std::string>());
            if (it != pending_permissions_.end()) {
                state = it->second;
            }
        } else if (pending_permissions_.size() == 1) {
            state = pending_permissions_.begin()->second;
        }
    }
    if (!state) return;

    OutsideWorkspaceDecision decision; // default: deny
    if (msg.contains("result") && msg["result"].is_object()) {
        const std::string option_id = msg["result"].value("outcome", msg["result"].value("optionId", ""));
        if (option_id == "allow_once") {
            decision = OutsideWorkspaceDecision{true, OutsideWorkspaceScope::Call};
        } else if (option_id == "allow_always") {
            decision = OutsideWorkspaceDecision{true, OutsideWorkspaceScope::Thread};
        }
        // reject_once and anything else stays denied.
    }
    state->resolve(decision);
}

void AcpServer::handle_session_new(const nlohmann::json& id, const nlohmann::json& params, std::ostream& out) {
    const std::string session_id = generate_session_id();
    const bool has_cwd = params.contains("cwd") && params["cwd"].is_string() &&
                         !params["cwd"].get<std::string>().empty();

    SessionState session;
    if (has_cwd) {
        // Create the agent eagerly so an invalid cwd is reported at creation time.
        auto agent = create_agent(session_id);
        if (!agent->set_working_directory(params["cwd"].get<std::string>())) {
            write_message(&out, make_error_response(id, acp_error::kInvalidParams,
                                                     "Invalid cwd: " + params["cwd"].get<std::string>()));
            return;
        }
        session.working_dir = params["cwd"].get<std::string>();
        session.agent = std::move(agent);
    }
    {
        std::lock_guard<std::mutex> lock(sessions_mutex_);
        sessions_[session_id] = std::move(session);
    }
    write_message(&out, make_response(id, nlohmann::json{{"sessionId", session_id}}));
}

void AcpServer::handle_session_load(const nlohmann::json& id, const nlohmann::json& params, std::ostream& out) {
    const std::string session_id = params.value("sessionId", "");
    if (session_id.empty()) {
        write_message(&out, make_error_response(id, acp_error::kInvalidParams,
                                                 "Invalid params: sessionId required"));
        return;
    }
    const std::string thread_id = params.contains("threadId") && params["threadId"].is_string()
                                      ? params["threadId"].get<std::string>()
                                      : session_id;

    auto agent = create_agent(session_id);
    std::string err;
    if (!agent->resume_thread(thread_id, &err)) {
        write_message(&out, make_error_response(id, acp_error::kInvalidParams,
                                                 err.empty() ? "Session not found" : err));
        return;
    }
    if (params.contains("cwd") && params["cwd"].is_string()) {
        agent->set_working_directory(params["cwd"].get<std::string>());
    }

    std::vector<nlohmann::json> history;
    {
        std::lock_guard<std::mutex> lock(sessions_mutex_);
        SessionState session;
        session.agent = std::move(agent);
        sessions_[session_id] = std::move(session);
        auto it = sessions_.find(session_id);
        if (it != sessions_.end() && it->second.agent) {
            history = it->second.agent->thread_messages();
        }
    }

    // Replay prior history as message chunks so the client sees the context.
    for (const auto& m : history) {
        if (!m.is_object()) continue;
        const std::string role = m.value("role", "");
        if (role != "user" && role != "assistant") continue;
        const std::string text = message_display_text(m);
        if (text.empty()) continue;
        emit_update(session_id, acp_agent_message_chunk(text));
    }
    write_message(&out, make_response(id, nlohmann::json::object()));
}

std::string AcpServer::extract_prompt_text(const nlohmann::json& prompt, std::vector<std::string>& images) {
    std::ostringstream oss;
    if (!prompt.is_array()) return {};
    for (const auto& block : prompt) {
        if (!block.is_object()) continue;
        const std::string type = block.value("type", "");
        if (type == "text" && block.contains("text") && block["text"].is_string()) {
            if (oss.tellp() > 0) oss << "\n";
            oss << block["text"].get<std::string>();
        } else if (type == "image" && block.contains("data") && block["data"].is_string()) {
            images.push_back(block["data"].get<std::string>());
        } else if ((type == "resource" || type == "resource_link") &&
                   block.contains("uri") && block["uri"].is_string()) {
            if (oss.tellp() > 0) oss << "\n";
            oss << "[" << type << ": " << block["uri"].get<std::string>() << "]";
        }
    }
    return oss.str();
}

void AcpServer::handle_session_prompt(const nlohmann::json& id, const nlohmann::json& params, std::ostream& out) {
    const std::string session_id = params.value("sessionId", "");
    if (session_id.empty() || !params.contains("prompt") || !params["prompt"].is_array()) {
        write_message(&out, make_error_response(id, acp_error::kInvalidParams,
                                                 "Invalid params: sessionId and prompt array required"));
        return;
    }

    std::vector<std::string> images;
    const std::string text = extract_prompt_text(params["prompt"], images);
    if (text.empty() && images.empty()) {
        write_message(&out, make_error_response(id, acp_error::kInvalidParams,
                                                 "Invalid params: prompt contained no usable content"));
        return;
    }

    // Serialize prompt-id formatting so the worker can reply later.
    nlohmann::json id_json;
    if (id.is_number()) {
        id_json = id;
    } else if (id.is_string()) {
        id_json = id.get<std::string>();
    } else {
        write_message(&out, make_error_response(id, acp_error::kInvalidRequest, "Invalid Request: id must be int or string"));
        return;
    }
    const std::string id_key = id.is_number() ? std::to_string(id.get<int>()) : id.get<std::string>();

    {
        std::lock_guard<std::mutex> lock(sessions_mutex_);
        auto it = sessions_.find(session_id);
        if (it == sessions_.end()) {
            write_message(&out, make_error_response(id, acp_error::kInvalidParams,
                                                     "Session not found: " + session_id));
            return;
        }
        SessionState& session = it->second;
        if (session.prompt_active) {
            write_message(&out, make_error_response(id, acp_error::kInternalError,
                                                     "Session already has an active prompt"));
            return;
        }
        if (!session.agent) {
            // Agent creation is cheap; heavy initialize() runs on the worker
            // thread so the stdin reader stays responsive.
            session.agent = create_agent(session_id);
        }
        session.cancel_requested = false;
        session.turn_error_seen = false;
        session.turn_error.clear();
        session.pending_prompt_id = id_key;
        session.prompt_active = true;
        session.agent->clear_cancel();
        current_prompt_session_ = session_id;
    }

    if (prompt_worker_.joinable()) {
        prompt_worker_.join();
    }
    prompt_worker_ = std::thread([this, session_id, text, images]() {
        run_prompt_worker(session_id, text, images);
    });
}

void AcpServer::run_prompt_worker(const std::string& session_id,
                                  const std::string& text,
                                  const std::vector<std::string>& images) {
    AcpSessionAgent* agent = nullptr;
    std::string working_dir;
    {
        std::lock_guard<std::mutex> lock(sessions_mutex_);
        auto it = sessions_.find(session_id);
        if (it == sessions_.end() || !it->second.agent) return;
        agent = it->second.agent.get();
        working_dir = it->second.working_dir;
    }

    // Heavy initialization (venv, model probe) happens here, off the stdin
    // reader thread.
    {
        std::string err;
        if (!agent->initialize(&err)) {
            std::lock_guard<std::mutex> lock(sessions_mutex_);
            auto it = sessions_.find(session_id);
            if (it != sessions_.end()) {
                it->second.turn_error_seen = true;
                it->second.turn_error = err;
            }
        } else if (!working_dir.empty()) {
            agent->set_working_directory(working_dir);
        }
    }

    bool raised = false;
    try {
        agent->run_user_turn(text, images);
    } catch (const std::exception&) {
        raised = true;
        std::lock_guard<std::mutex> lock(sessions_mutex_);
        auto it = sessions_.find(session_id);
        if (it != sessions_.end()) {
            it->second.turn_error_seen = true;
        }
    }
    (void)raised;

    bool cancelled = false;
    bool had_error = false;
    std::string reply_id;
    {
        std::lock_guard<std::mutex> lock(sessions_mutex_);
        auto it = sessions_.find(session_id);
        if (it != sessions_.end()) {
            SessionState& session = it->second;
            session.prompt_active = false;
            cancelled = session.cancel_requested;
            had_error = session.turn_error_seen;
            reply_id = session.pending_prompt_id;
            session.pending_prompt_id.clear();
            if (current_prompt_session_ == session_id) {
                current_prompt_session_.clear();
            }
        }
    }

    std::string stop_reason = "end_turn";
    if (cancelled) {
        stop_reason = "cancelled";
    } else if (had_error) {
        stop_reason = "refusal";
    }

    if (!reply_id.empty()) {
        nlohmann::json reply_id_json;
        bool numeric = !reply_id.empty();
        for (char c : reply_id) {
            if (c < '0' || c > '9') {
                numeric = false;
                break;
            }
        }
        if (numeric) {
            reply_id_json = std::stoi(reply_id);
        } else {
            reply_id_json = reply_id;
        }
        write_message(nullptr, make_response(reply_id_json, nlohmann::json{{"stopReason", stop_reason}}));
    }
}

void AcpServer::handle_session_cancel(const std::string& session_id) {
    AcpSessionAgent* agent_to_cancel = nullptr;
    {
        std::lock_guard<std::mutex> lock(sessions_mutex_);
        auto it = sessions_.find(session_id);
        if (it == sessions_.end()) return;
        SessionState& session = it->second;
        session.cancel_requested = true;
        if (session.agent && session.agent->is_busy()) {
            agent_to_cancel = session.agent.get();
        }
    }
    // Cancel outside the lock: the worker thread may need sessions_mutex_
    // (e.g. note_turn_error) before it observes the cancel.
    if (agent_to_cancel) {
        agent_to_cancel->request_cancel();
    }
    // A cancelled prompt must not stay blocked on a permission request.
    shutdown_pending();
}

void AcpServer::handle_session_set_model(const nlohmann::json& id, const nlohmann::json& params, std::ostream& out) {
    const std::string session_id = params.value("sessionId", "");
    if (!params.contains("modelId") || !params["modelId"].is_string()) {
        write_message(&out, make_error_response(id, acp_error::kInvalidParams,
                                                 "Invalid params: modelId required"));
        return;
    }
    const std::string model = params["modelId"].get<std::string>();

    {
        std::lock_guard<std::mutex> lock(sessions_mutex_);
        auto it = sessions_.find(session_id);
        if (it != sessions_.end() && it->second.agent) {
            it->second.agent->set_model(model);
        }
    }
    write_message(&out, make_response(id, nlohmann::json::object()));
}

OutsideWorkspaceDecision AcpServer::request_permission(const std::string& action,
                                                       const std::string& path,
                                                       const std::string& workspace) {
    if (auto_approve_outside_) {
        return OutsideWorkspaceDecision{true, OutsideWorkspaceScope::Thread};
    }
    if (stdin_closed_.load()) {
        return OutsideWorkspaceDecision{}; // fail closed when the client is gone
    }

    const std::string perm_id = "perm-" + std::to_string(next_permission_id_.fetch_add(1));
    auto state = std::make_shared<PendingPermission>();
    {
        std::lock_guard<std::mutex> lock(perm_mutex_);
        pending_permissions_[perm_id] = state;
    }

    nlohmann::json tool_call = nlohmann::json{
        {"toolCallId", perm_id},
        {"title", action.empty() ? path : action},
        {"kind", "edit"},
        {"status", "pending"},
        {"rawInput", nlohmann::json{{"action", action}, {"path", path}, {"workspace", workspace}}},
    };
    nlohmann::json options = nlohmann::json::array();
    options.push_back(nlohmann::json{{"optionId", "allow_once"}, {"name", "Allow once"}});
    options.push_back(nlohmann::json{{"optionId", "allow_always"}, {"name", "Always allow (this session)"}});
    options.push_back(nlohmann::json{{"optionId", "reject_once"}, {"name", "Reject"}});

    send_client_request(perm_id, std::move(tool_call), std::move(options));

    std::optional<OutsideWorkspaceDecision> decision;
    {
        std::unique_lock<std::mutex> lock(state->mutex);
        const bool got = state->cv.wait_for(lock, std::chrono::milliseconds(kPermissionWaitTimeoutMs),
                                            [&]() { return state->resolved || state->aborted.load(); });
        if (got && state->resolved) {
            decision = state->decision;
        }
    }
    {
        std::lock_guard<std::mutex> lock(perm_mutex_);
        pending_permissions_.erase(perm_id);
    }
    if (decision && decision->approved) {
        return *decision;
    }
    return OutsideWorkspaceDecision{};
}

} // namespace ciel