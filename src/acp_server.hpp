#pragma once

// Agent Client Protocol (ACP) server mode for the `ciel` CLI:
// JSON-RPC 2.0 over newline-delimited stdio. stdout is strictly reserved for
// protocol messages; all diagnostics go to stderr.

#include "acp_protocol.hpp"
#include "agent.hpp"
#include "config.hpp"

#include <atomic>
#include <condition_variable>
#include <functional>
#include <iostream>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>

namespace ciel {

// Minimal agent surface the ACP server drives. The default implementation
// wraps ciel::Agent; tests inject fakes without a live LLM endpoint.
class AcpSessionAgent {
public:
    virtual ~AcpSessionAgent() = default;
    virtual bool initialize(std::string* out_error) {
        if (out_error) *out_error = "agent not available";
        return false;
    }
    virtual void run_user_turn(const std::string& user_input, const std::vector<std::string>& images) = 0;
    virtual void request_cancel() = 0;
    virtual void clear_cancel() = 0;
    virtual bool is_busy() const = 0;
    virtual void set_model(const std::string& model) = 0;
    virtual std::string current_thread_id() = 0;
    virtual bool resume_thread(const std::string& thread_id, std::string* out_error) = 0;
    virtual std::vector<nlohmann::json> thread_messages() = 0;
    virtual bool set_working_directory(const std::string& dir) = 0;
    virtual void set_temporary_mode(bool on) = 0;
};

class AcpServer {
public:
    AcpServer(Config cfg, bool temporary = false);
    ~AcpServer();

    // Blocking main loop: reads newline-delimited JSON-RPC from `in`, writes
    // responses/notifications to `out`. Returns a process exit code.
    int run(std::istream& in, std::ostream& out);

    // Processes a single input line (exposed for unit tests).
    void handle_line(const std::string& line, std::ostream& out);

    // Writes one JSON-RPC message (single line + '\n') to the given stream,
    // serialized against concurrent writer threads. nullptr routes to the
    // stream passed to run().
    void write_message(std::ostream* out, const nlohmann::json& message);

    // Agent-side request: asks the connected client to approve an
    // outside-workspace action. Blocks the calling (worker) thread until the
    // client responds, the prompt is cancelled, or stdin closes.
    OutsideWorkspaceDecision request_permission(const std::string& action,
                                                const std::string& path,
                                                const std::string& workspace);

    // Test seam: lock while inspecting the client output stream.
    std::mutex& write_mutex() { return write_mutex_; }

    void set_auto_approve_outside_workspace(bool on) { auto_approve_outside_ = on; }

protected:
    // Test seam: creates the agent that drives a session.
    virtual std::unique_ptr<AcpSessionAgent> create_agent(const std::string& session_id);

    // Emits a session/update notification for a session (test fakes use this
    // to simulate streaming output without a live LLM).
    void emit_session_update(const std::string& session_id, const nlohmann::json& update) {
        emit_update(session_id, update);
    }

private:
    struct SessionState {
        std::unique_ptr<AcpSessionAgent> agent;
        bool prompt_active = false;
        std::string working_dir;
        std::string pending_prompt_id; // JSON-RPC id of the in-flight session/prompt
        bool cancel_requested = false;
        bool turn_error_seen = false;
        std::string turn_error;
    };

    struct PendingPermission {
        std::mutex mutex;
        std::condition_variable cv;
        bool resolved = false;
        std::optional<OutsideWorkspaceDecision> decision;
        std::atomic<bool> aborted{false};

        void resolve(OutsideWorkspaceDecision d) {
            {
                std::lock_guard<std::mutex> lock(mutex);
                if (resolved) return;
                decision = d;
                resolved = true;
            }
            cv.notify_all();
        }
        void abort() {
            aborted.store(true);
            cv.notify_all();
        }
    };

    void handle_request(const nlohmann::json& msg, std::ostream& out);
    void handle_notification(const nlohmann::json& msg);
    void handle_response(const nlohmann::json& msg);
    void handle_session_new(const nlohmann::json& id, const nlohmann::json& params, std::ostream& out);
    void handle_session_load(const nlohmann::json& id, const nlohmann::json& params, std::ostream& out);
    void handle_session_prompt(const nlohmann::json& id, const nlohmann::json& params, std::ostream& out);
    void handle_session_cancel(const std::string& session_id);
    void handle_session_set_model(const nlohmann::json& id, const nlohmann::json& params, std::ostream& out);
    void run_prompt_worker(const std::string& session_id,
                           const std::string& text,
                           const std::vector<std::string>& images);
    void emit_update(const std::string& session_id, const nlohmann::json& update);
    void note_turn_error(const std::string& err);
    void send_client_request(const std::string& perm_id, nlohmann::json tool_call, nlohmann::json options);
    void shutdown_pending();

protected:
    // Test seam: session id generation (fakes may pin a deterministic id).
    [[nodiscard]] virtual std::string generate_session_id();

    [[nodiscard]] static std::string extract_prompt_text(const nlohmann::json& prompt, std::vector<std::string>& images);

private:

    Config config_;
    bool temporary_ = false;
    bool auto_approve_outside_ = false;
    std::atomic<bool> initialized_{false};
    std::atomic<bool> running_{false};

    std::ostream* client_out_ = nullptr; // set by run(); guarded by write_mutex_
    std::string current_prompt_session_; // session with an in-flight prompt

    std::mutex sessions_mutex_;
    std::map<std::string, SessionState> sessions_;
    std::thread prompt_worker_;

protected:
    std::mutex write_mutex_; // guards all writes to the client output stream

    std::mutex perm_mutex_;
    std::map<std::string, std::shared_ptr<PendingPermission>> pending_permissions_;
    std::atomic<int> next_permission_id_{1};

    // Set when stdin EOF arrives so blocked permission waits deny immediately.
    std::atomic<bool> stdin_closed_{false};
};

} // namespace ciel