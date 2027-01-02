#pragma once

#include "config.hpp"
#include "helper_manager.hpp"
#include "http_client.hpp"
#include "memory.hpp"
#include "provider.hpp"
#include "python_shell.hpp"
#include "slot_state.hpp"
#include "toolset_manager.hpp"

#include <atomic>
#include <condition_variable>
#include <functional>
#include <memory>
#include <mutex>
#include <nlohmann/json.hpp>
#include <optional>
#include <string>
#include <thread>
#include <unordered_set>
#include <vector>

namespace ciel {

struct AgentCallbacks {
    std::function<void()> on_prose_start;
    std::function<void(const std::string& delta)> on_prose_delta;
    std::function<void()> on_prose_end;

    std::function<void(const std::string& delta)> on_reasoning_delta;
    std::function<void()> on_reasoning_clear;

    std::function<void(size_t call_idx, const std::string& task_description, const std::string& command)> on_tool_start;
    std::function<void(size_t call_idx, const std::string& task_description, const std::string& command)> on_tool_update;
    std::function<void(size_t call_idx, const std::string& chunk)> on_tool_output;
    std::function<void(size_t call_idx, const std::vector<FileDiff>& diffs)> on_tool_diffs;
    std::function<void(size_t call_idx, bool ok)> on_tool_end;
    std::function<OutsideWorkspaceDecision(const std::string& action, const std::string& path, const std::string& workspace)> on_confirm_outside_workspace;

    std::function<void(const std::string& notice)> on_notice;
    std::function<void(const std::string& error)> on_error;
    std::function<void()> on_stats_updated;
    std::function<void(int processed, int total, int cache)> on_prompt_progress;
    std::function<void(const InferenceTimingsSnapshot& timings)> on_timings_ex;
    std::function<void(const std::string& status)> on_status;
    std::function<void(const std::string& reason)> on_compact_start;
    std::function<void()> on_compact_token;
    std::function<void()> on_compact_end;
    // Fired after a successful compaction with the checkpoint data (for TUI markers).
    std::function<void(const std::string& summary, const std::string& reason, int covered_count, const std::string& compacted_at)> on_compacted;
    std::function<void(const std::string& text, const std::vector<std::string>& images)> on_steering_applied;
    std::function<void(const std::string& text)> on_system_event_applied;
    std::function<void()> on_dream_start;
    std::function<void(const std::string& status)> on_dream_status;
    std::function<void()> on_dream_token;
    std::function<void()> on_dream_end;
};

struct ContextStats {
    int used_tokens = 0;
    int max_tokens = 32768;
    int cache_tokens = 0;
    double predicted_tps = 0.0;
    double usage_ratio() const {
        return max_tokens > 0 ? static_cast<double>(used_tokens) / static_cast<double>(max_tokens) : 0.0;
    }
};

struct TurnRequest {
    enum class Kind {
        User,
        SystemEvent,
    };
    Kind kind = Kind::User;
    std::string text;
    std::vector<std::string> images;
    std::vector<std::string> attached_files;
};

class Agent {
public:
    Agent(Config config, AgentCallbacks callbacks);
    ~Agent();

    // Initializes Python venv, queries llama-server models/context, and loads in-house memory.
    void initialize();

    // Runs a user turn (blocking; intended to be called from worker thread).
    void run_user_turn(const std::string& user_input, const std::vector<std::string>& images = {});

    // Runs a proactive harness/system event turn (blocking; intended to be called from worker thread).
    void run_system_event(const std::string& event_text);

    // Unified turn entry point: connects enabled toolsets if needed, injects
    // attached-file notices, then runs the turn via the shared message path.
    void execute_turn(const TurnRequest& req);

    // Injects a system notification into conversation & thread history without running a turn.
    void inject_system_notice(const std::string& notice_text);

    // Checks if context usage > threshold and compacts the ENTIRE conversation into a single
    // top-level system message (summarize request itself is prefix-preserving for KV cache).
    // Returns true if compaction occurred.
    bool compact_if_needed(
        bool force = false,
        const std::string& reason = "idle efficiency (>50% context)",
        bool clear_cancel_flag = true
    );

    // Clears conversation history (keeping system prompt + memory).
    void reset_conversation();

    void request_cancel() { cancel_requested_.store(true); }
    void clear_cancel() { cancel_requested_.store(false); }
    bool is_cancelled() const { return cancel_requested_.load(); }
    bool is_busy() const { return is_busy_.load(); }

    void register_session(const std::string& client_id,
                          bool busy,
                          bool outbox_capable,
                          const std::string& state = "",
                          const std::string& detail = "");
    void unregister_session(const std::string& client_id);
    std::vector<ActiveSessionInfo> list_active_sessions(bool prune_dead = true);
    std::string active_sessions_file() const { return memory_.store().active_sessions_file(); }
    std::string threads_dir() const { return memory_.store().threads_dir(); }
    [[nodiscard]] bool check_llama_slot_available(std::string* out_error = nullptr) const;

    void enqueue_steering(const std::string& message, const std::vector<std::string>& images = {});
    bool has_pending_steering() const;
    std::string drain_steering_combined();
    std::string drain_steering_combined(std::vector<std::string>& out_images);
    void clear_steering();

    void enqueue_system_event(const std::string& event_text);
    bool has_pending_system_events() const;
    std::string drain_system_events_combined();
    void clear_system_events();
    void set_system_event_drain_guard(std::function<bool()> guard);
    bool can_drain_system_events() const;
    bool system_events_supported() const { return system_events_supported_.load(); }

    std::string active_model() const;
    ModelInputModalities active_model_modalities() const;
    void set_model(const std::string& model);
    void set_provider(const std::string& provider_name);
    void apply_runtime_config(const Config& cfg);

    // Endpoint resolution per provider mode: remote modes ("openai", "llama-remote")
    // use remote_* and fall back to the legacy shared fields (llama_url/api_key) when unset.
    // Legacy "llama" mode uses llama_url/api_key/context_length directly.
    static std::string resolve_endpoint_url(const Config& cfg) {
        if (cfg.provider == "llama") return cfg.llama_url;
        return cfg.remote_url.empty() ? cfg.llama_url : cfg.remote_url;
    }
    static std::string resolve_endpoint_api_key(const Config& cfg) {
        if (cfg.provider == "llama") return cfg.api_key;
        return cfg.remote_api_key.empty() ? cfg.api_key : cfg.remote_api_key;
    }
    static int resolve_endpoint_context_length(const Config& cfg) {
        if (cfg.provider == "llama") return cfg.context_length;
        return cfg.remote_context_length; // strict: in-house ctx must not cap remote sessions
    }
    std::string reasoning_effort() const;
    bool set_reasoning_effort(const std::string& effort);
    std::vector<std::string> available_models(std::string* out_error = nullptr);
    std::vector<ProviderModelInfo> available_model_infos(std::string* out_error = nullptr);
    bool load_model(const std::string& model_name, std::string* out_error = nullptr);
    bool unload_model(const std::string& model_name, std::string* out_error = nullptr);
    ContextStats context_stats() const;
    MemoryStatus memory_status() const;
    void touch_activity(const std::string& client_id, std::time_t now = 0);
    bool should_auto_dream();
    bool is_selected_model_loaded();
    std::string trigger_dream(bool force = true, DreamResult* out_result = nullptr);
    void schedule_idle_slot_save();
    bool wait_for_idle_slot_save(int timeout_ms = 5000);
    void update_slot_save_config(bool enabled, std::string slot_save_path, int min_tokens);
    [[nodiscard]] bool has_saved_slot_for_current_thread() const;
    const std::string& venv_dir() const { return shell_.venv_dir(); }
    std::vector<BgJobSnapshot> list_jobs() const { return shell_.list_jobs(); }
    bool kill_job(int job_id) { return shell_.kill_job(job_id); }
    int running_job_count() const { return shell_.running_job_count(); }
    void set_bg_callbacks(
        std::function<void(const BgJobSnapshot& job)> on_job_done,
        std::function<void()> on_jobs_changed = nullptr,
        std::function<void(const BgJobSnapshot& job, const std::string& message)> on_job_notice = nullptr
    ) {
        shell_.set_bg_callbacks(std::move(on_job_done), std::move(on_jobs_changed), std::move(on_job_notice));
    }
    void set_watchdog_limits(int stall_min, int max_runtime_sec, bool auto_kill) {
        shell_.set_watchdog_limits(stall_min, max_runtime_sec, auto_kill);
    }
    std::vector<HelperSnapshot> list_helpers(bool include_finished = true) const {
        return helpers_.list(include_finished);
    }
    bool get_helper(int helper_id, HelperSnapshot& out, std::vector<std::string>* tail_out = nullptr) const {
        return helpers_.get(helper_id, out, tail_out);
    }
    bool stop_helper(int helper_id) { return helpers_.stop(helper_id).ok; }
    // UI-layer observer callbacks, chained AFTER the internal system-event
    // wiring (which stays in Agent); registered once at bridge setup.
    void set_helper_callbacks(
        std::function<void(const HelperSnapshot& snap)> on_helper_done,
        std::function<void(const std::vector<HelperSnapshot>& snaps)> on_helpers_changed = nullptr,
        std::function<void(const HelperSnapshot& snap, const std::string& message)> on_helper_notice = nullptr
    ) {
        std::lock_guard<std::mutex> lock(helpers_cb_mutex_);
        user_on_helper_done_ = std::move(on_helper_done);
        user_on_helpers_changed_ = std::move(on_helpers_changed);
        user_on_helper_notice_ = std::move(on_helper_notice);
    }
    const Provider& provider() const { return *provider_; }
    ToolsetManager& toolsets() { return toolsets_; }
    const ToolsetManager& toolsets() const { return toolsets_; }
    bool set_toolset_enabled(const std::string& name, bool enabled);
    void ensure_toolsets_connected();
    void invalidate_cached_tools();
    std::string current_thread_id() const;
    std::string current_thread_title() const;
    void set_thread_title(const std::string& title);
    std::string current_thread_path() const;
    std::string workspace_dir() const;
    void set_workspace_dir(const std::string& dir);
    bool set_working_directory(const std::string& dir);
    void record_thread_approved_outside_path(const std::string& path);
    bool is_thread_approved_outside_path(const std::string& path) const;
    void clear_thread_outside_approvals();
    std::vector<nlohmann::json> thread_messages() const;
    // Compaction checkpoint marks (display-only; resume uses the latest summary).
    std::vector<nlohmann::json> thread_compaction_marks() const;
    bool rewind_to_user_turn(size_t user_turn_idx);
    bool resume_thread(const std::string& thread_id_or_filename, std::string* out_error = nullptr);
    bool continue_latest_thread(std::string* out_error = nullptr);

    // Exposed for unit testing SSE delta parsing and prefix preservation
    static nlohmann::json build_tool_schema(
        const ModelInputModalities& modalities = ModelInputModalities{}
    );
    struct ToolExecOutcome {
        bool ok = false;
        std::string output;
        std::vector<std::string> media;
        std::vector<FileDiff> file_diffs;
    };
    static ToolExecOutcome execute_file_tool(
        const std::string& name,
        const nlohmann::json& args,
        const std::string& workspace_dir,
        const std::function<OutsideWorkspaceDecision(
            const std::string& action,
            const std::string& path,
            const std::string& workspace
        )>& confirm_outside_workspace = nullptr
    );
    struct MemoryToolOutcome {
        bool ok = false;
        bool recorded = false;      // true when a record succeeded (caller may refresh MemoryStatus)
        std::string output;
        std::string category;       // record mode: effective category
        std::string importance;     // record mode: effective importance
    };
    // Dispatches the native `memory` tool (modes: record, search, read_topic,
    // search_threads, read_thread) onto MemoryManager primitives.
    static MemoryToolOutcome execute_memory_tool(
        MemoryManager& memory,
        const nlohmann::json& args,
        const std::string& current_thread_id = ""
    );
    static bool normalize_reasoning_effort(const std::string& raw, std::string& out_normalized);
    static nlohmann::json build_chat_request(
        const std::vector<nlohmann::json>& messages,
        const nlohmann::json& tools,
        const std::string& model,
        const std::string& reasoning_effort
    );
    static nlohmann::json build_compaction_request(
        const std::vector<nlohmann::json>& summarize_messages,
        const std::string& model,
        const std::string& reasoning_effort = ""
    );
    static nlohmann::json build_user_message(
        const std::string& text,
        const std::vector<std::string>& images = {}
    );
    static nlohmann::json build_system_event_message(
        const std::string& text,
        bool use_system_role = true,
        const std::string& timestamp = ""
    );
    static nlohmann::json build_tool_message(
        const std::string& tool_call_id,
        const std::string& text_output,
        const std::vector<std::string>& images = {}
    );
    static std::vector<nlohmann::json> build_summarize_messages(
        const std::vector<nlohmann::json>& prefix_history,
        bool use_system_role = true
    );
    static bool downgrade_non_initial_system_messages(std::vector<nlohmann::json>& msgs);
    static std::string extract_partial_json_string(const std::string& partial_json, const std::string& key);
    static void describe_tool_call(
        const std::string& name,
        const std::string& args_json,
        std::string* out_desc,
        std::string* out_cmd
    );
    static int estimate_tokens(const std::vector<nlohmann::json>& msgs);
    static int retry_delay_seconds(int retry_attempt, int base_sec = 3);
    static bool sanitize_tool_call_arguments(std::vector<nlohmann::json>& msgs);
    static std::string format_server_error(
        long status,
        const std::string& transport_error,
        const std::string& body
    );
    static bool is_non_retryable_http_status(long status);
    static bool extract_sse_chunk_error(const nlohmann::json& chunk, long& out_status);
    static void apply_compaction_summary(
        std::vector<nlohmann::json>& msgs,
        const std::string& base_system_prompt,
        const std::string& summary,
        const std::string& reason
    );
    [[nodiscard]] static std::string build_compacted_system_content(
        const std::string& base_system_prompt,
        const std::string& summary,
        const std::string& reason
    );
    [[nodiscard]] static std::string build_bootstrap_system_prompt(
        bool memory_reachable = true
    );
    static constexpr size_t kMaxUnconsolidatedPromptEntries = 32;
    static constexpr size_t kMaxUnconsolidatedPromptChars = 6000;
    static constexpr size_t kMaxUnconsolidatedEntryChars = 800;

    [[nodiscard]] static std::string format_owner_profile_section(const UserProfile& owner_profile);
    [[nodiscard]] static std::string format_unconsolidated_memories_section(
        const std::vector<JournalEntry>& entries,
        size_t max_entries = kMaxUnconsolidatedPromptEntries,
        size_t max_chars = kMaxUnconsolidatedPromptChars
    );
    [[nodiscard]] static std::string build_session_system_prompt(
        const std::string& env_info,
        bool memory_reachable,
        const std::string& memory_markdown,
        const UserProfile& owner_profile = {},
        const std::vector<JournalEntry>& unconsolidated_memories = {},
        const std::string& session_start_time = ""
    );
    [[nodiscard]] std::string system_prompt() const;
    void refresh_user_profile();
    // Temporary mode: conversation runs normally but nothing is persisted to
    // thread storage (for chat/testing sessions that should not be saved).
    void set_temporary_mode(bool on);
    void persist_thread();

private:
    void detect_model_and_context(std::string* out_error = nullptr);
    void update_modalities_from_models(const std::vector<ProviderModelInfo>& models, const std::string& list_error);
    void reload_session_memory();
    void refresh_system_prompt();
    void run_turn_with_message(nlohmann::json initial_message);
    bool sleep_with_cancel(int seconds) const;
    bool run_compaction(const std::string& reason, bool clear_cancel_flag);
    void reset_thread_state_locked();
    void record_thread_message_locked(const nlohmann::json& msg, int64_t reasoning_ms = 0);
    // Persists only if at least min_interval_ms elapsed since the last
    // persist (any kind). Used for mid-turn saves so long agentic turns do
    // not dump the whole conversation after every tool-call round.
    void persist_thread_throttled(long min_interval_ms);
    std::mutex persist_mutex_;
    std::int64_t last_persist_ms_ = 0;

    struct SlotSaveSnapshot {
        std::string thread_id;
        std::string model;
        std::string provider_name;
        std::string base_url;
        std::string reasoning_effort;
        std::vector<nlohmann::json> messages;
        int used_tokens = 0;
        int preferred_slot_id = -1;
        std::string prefix_hash;
    };
    void slot_save_worker_loop();
    void cancel_and_wait_idle_slot_save();
    void invalidate_current_thread_slot_state();
    [[nodiscard]] nlohmann::json get_or_init_cached_tools();
    std::optional<int> maybe_restore_slot_before_inference();
    bool execute_idle_slot_save(const SlotSaveSnapshot& snap);
    [[nodiscard]] bool is_slot_save_unsupported_locked(const std::string& prov, const std::string& url) const;
    void mark_slot_save_unsupported(const std::string& prov, const std::string& url);

    Config config_;
    AgentCallbacks callbacks_;
    HttpClient http_;
    HttpClient slot_http_;
    std::unique_ptr<Provider> provider_;
    MemoryManager memory_;
    PythonShell shell_;
    HelperManager helpers_;
    mutable std::mutex helpers_cb_mutex_;
    std::function<void(const HelperSnapshot&)> user_on_helper_done_;
    std::function<void(const std::vector<HelperSnapshot>&)> user_on_helpers_changed_;
    std::function<void(const HelperSnapshot&, const std::string&)> user_on_helper_notice_;
    SlotStateStore slot_store_;
    ToolsetManager toolsets_;

    mutable std::mutex state_mutex_;
    std::vector<nlohmann::json> messages_;
    std::string active_model_;
    ModelInputModalities active_model_modalities_;
    std::string cached_mod_provider_;
    std::string cached_mod_base_url_;
    std::string cached_mod_model_;
    bool cached_mod_has_status_ = false;
    bool cached_mod_is_loaded_ = false;
    std::string cached_mod_status_;
    std::optional<nlohmann::json> cached_tools_;
    std::string reasoning_effort_;
    int max_tokens_ = 32768;
    int used_tokens_ = 0;
    int cache_tokens_ = 0;
    double predicted_tps_ = 0.0;
    MemoryStatus mem_status_;
    std::string memory_markdown_;
    std::vector<std::string> memory_topics_;
    std::vector<JournalEntry> unconsolidated_memories_;
    std::string base_system_prompt_;
    std::string conversation_start_time_;
    std::string thread_id_;
    std::string thread_created_at_;
    std::string thread_title_;
    std::string current_thread_path_;
    std::string workspace_dir_;
    std::vector<nlohmann::json> thread_messages_;
    nlohmann::json thread_compaction_;
    std::vector<nlohmann::json> thread_compaction_marks_;
    std::atomic<bool> cancel_requested_{false};
    std::atomic<bool> temporary_mode_{false};
    std::atomic<bool> is_busy_{false};
    std::atomic<bool> system_events_supported_{true};
    struct SteeringItem {
        std::string text;
        std::vector<std::string> images;
    };
    mutable std::mutex steering_mutex_;
    std::vector<SteeringItem> steering_queue_;
    mutable std::mutex system_event_mutex_;
    std::vector<std::string> system_event_queue_;
    std::function<bool()> system_event_drain_guard_;

    mutable std::mutex slot_mu_;
    std::condition_variable slot_cv_;
    std::thread slot_save_thread_;
    bool slot_worker_stopping_ = false;
    bool slot_save_pending_ = false;
    bool slot_save_in_flight_ = false;
    std::atomic<bool> slot_save_cancel_{false};
    std::optional<SlotSaveSnapshot> pending_slot_snapshot_;

    bool slot_evaluated_on_server_ = false;
    bool resumed_from_disk_ = false;
    int last_used_slot_id_ = -1;
    std::string last_saved_prefix_hash_;
    std::unordered_set<std::string> thread_approved_outside_paths_;
    bool slot_save_unsupported_ = false;
    std::string slot_support_checked_provider_;
    std::string slot_support_checked_url_;
};

} // namespace ciel
