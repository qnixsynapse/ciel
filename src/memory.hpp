#pragma once

#include <algorithm>
#include "http_client.hpp"
#include "provider.hpp"

#include <ctime>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <nlohmann/json.hpp>
#include <string>
#include <unordered_map>
#include <vector>

namespace ciel {

struct MemoryStatus {
    bool reachable = false;
    std::string memory_dir;
    std::string active_model;
    int unconsolidated_count = 0;
    std::string last_dream;
};

struct JournalEntry {
    std::string id;
    std::string timestamp;
    std::string category = "fact";
    std::string importance = "normal";
    std::string content;
};

struct TopicInfo {
    std::string name;
    std::string filename;
    std::string path;
    size_t size = 0;
    std::string updated_at;
};

struct ThreadInfo {
    std::string id;
    std::string filename;
    std::string path;
    std::string created_at;
    std::string updated_at;
    size_t message_count = 0;
};

struct ActiveSessionInfo {
    long pid = 0;
    std::string client;
    std::string thread_id;
    bool busy = false;
    bool outbox_capable = false;
    int64_t updated_at = 0;
    std::string state;  // "idle", "prefill", "reasoning", "tool", "streaming"
    std::string detail; // short human-readable status detail
};

struct SearchMatch {
    std::string file;
    int line = 0;
    double score = 0.0;
    std::string text;
};

struct DreamResult {
    std::string status; // "success", "skipped", "postponed", "busy", "partial", "cancelled", "failed"
    std::string message;
    std::string summary;
    std::string dream_file;
    int processed_entries = 0;
    int pruned_entries = 0;
    std::vector<std::string> updated_topics;
};

struct DreamCallbacks {
    std::function<void(const std::string& status)> on_status;
    std::function<void(int processed, int total, int cache)> on_prompt_progress;
    std::function<void(const std::string& delta)> on_reasoning_delta;
    std::function<void()> on_reasoning_clear;
    std::function<void(const std::string& delta)> on_content_delta;
    std::function<void()> on_token;
    std::function<void(size_t call_idx, const std::string& desc, const std::string& command)> on_tool_start;
    std::function<void(size_t call_idx, const std::string& desc, const std::string& command)> on_tool_update;
    std::function<void(size_t call_idx, const std::string& chunk)> on_tool_output;
    std::function<void(size_t call_idx, bool ok)> on_tool_end;
    std::function<bool()> should_cancel;
};

class MemoryStore {
public:
    explicit MemoryStore(std::string memory_dir, std::string model_id = "");

    const std::string& memory_dir() const { return memory_dir_; }
    const std::string& model_id() const { return model_id_; }
    const std::string& model_key() const { return model_key_; }
    const std::string& model_dir() const { return model_dir_; }
    const std::string& topics_dir() const { return topics_dir_; }
    const std::string& memory_file() const { return memory_file_; }
    bool is_initialized() const { return initialized_; }

    static std::string sanitize_slug(const std::string& name);
    static std::string model_key_for(const std::string& model_id);
    static std::string utc_iso_now(std::time_t t = 0);
    static std::string generate_thread_id();

    void set_model(const std::string& model_id);
    bool has_memory() const;
    bool has_pending_model_state() const;

    std::string read_memory();
    bool write_memory(const std::string& content);
    bool edit_memory(
        const std::string& old_string,
        const std::string& new_string,
        bool replace_all,
        std::string& out_error,
        size_t* out_replacements = nullptr
    );

    bool read_topic(const std::string& topic_name, std::string& out_content);
    std::string write_topic(const std::string& topic_name, const std::string& content, const std::string& mode = "append");
    bool edit_topic(
        const std::string& topic_name,
        const std::string& old_string,
        const std::string& new_string,
        bool replace_all,
        std::string& out_slug,
        std::string& out_error,
        size_t* out_replacements = nullptr
    );
    bool delete_topic(const std::string& topic_name);
    std::vector<TopicInfo> list_topics();

    JournalEntry record_journal(
        const std::string& content,
        const std::string& category = "fact",
        const std::string& importance = "normal"
    );
    std::vector<JournalEntry> get_active_journal();
    std::string archive_active_journal(const std::vector<JournalEntry>& entries);

    std::string save_dream(
        const std::string& summary,
        int processed_count,
        int pruned_count,
        const std::vector<std::string>& updated_topics,
        const std::string& model,
        const std::string& notes
    );
    std::string latest_dream_timestamp();

    std::vector<SearchMatch> search(
        const std::string& query,
        const std::string& exclude_thread_id = "",
        const std::string& model_filter = ""
    );

    struct ThreadSearchMatch {
        std::string thread_id;
        std::string filename;
        std::string timestamp;
        size_t message_count = 0;
        double score = 0.0;
        std::vector<std::pair<int, std::string>> snippets; // (1-based non-system msg index, snippet)
    };
    struct ThreadSearchOptions {
        // Date/datetime bounds: "YYYY-MM-DD" (since = start of day 00:00:00Z,
        // until = end of day 23:59:59Z) or a full ISO-8601 timestamp.
        // Empty string = unbounded on that side.
        std::string since;
        std::string until;
        // "relevance" (default: BM25 score with a mild recency boost) or
        // "recent" (newest-first by parsed updated_at/created_at epoch).
        std::string sort = "relevance";
    };
    std::vector<ThreadSearchMatch> search_threads(
        const std::string& query,
        const std::string& exclude_thread_id = "",
        size_t limit = 10,
        const std::string& model_filter = ""
    );
    std::vector<ThreadSearchMatch> search_threads(
        const std::string& query,
        const std::string& exclude_thread_id,
        size_t limit,
        const std::string& model_filter,
        const ThreadSearchOptions& options
    );
    std::string format_thread(
        const std::string& thread_id_or_filename,
        const std::string& section = ""
    );

    std::string save_thread(
        const std::string& thread_id,
        const std::string& created_at,
        const std::vector<nlohmann::json>& messages,
        const std::string& model = "",
        const std::string& workspace_dir = "",
        const nlohmann::json& compaction = nlohmann::json(),
        const std::string& session_start_time = "",
        const std::vector<nlohmann::json>& compaction_marks = {},
        const std::string& title = ""
    );
    bool rename_thread(const std::string& thread_id_or_filename, const std::string& title);
    bool load_thread(const std::string& thread_id_or_filename, nlohmann::json& out_thread);
    std::vector<ThreadInfo> list_threads();
    bool archive_thread(const std::string& thread_id_or_path, std::string* out_archived_path = nullptr);
    bool unarchive_thread(const std::string& thread_id_or_path);

    struct ThreadRetentionStats {
        int archived = 0;
        int deleted = 0;
    };
    void set_retention_policy(int archive_after_days, int delete_below_messages) {
        retention_archive_after_days_ = archive_after_days > 0 ? archive_after_days : 0;
        retention_delete_below_messages_ = delete_below_messages > 0 ? delete_below_messages : 0;
    }
    ThreadRetentionStats enforce_thread_retention(const std::string& exclude_id = "");

    // Dream schedule state persistence (memories/dream_state.json)
    std::time_t load_last_triggered_slot();
    std::time_t load_last_dream_epoch();
    bool has_journal_since(std::time_t epoch);
    void save_last_triggered_slot(std::time_t slot_epoch, std::time_t dream_epoch);

    // Cross-process client activity tracking (memories/activity_state.json)
    void touch_activity(const std::string& client_id, std::time_t now = 0);
    bool all_clients_inactive_for(int min_idle_sec = 300, std::time_t now = 0);
    const std::string& dream_lock_file() const { return dream_lock_file_; }
    const std::string& active_sessions_file() const { return active_sessions_file_; }
    const std::string& threads_dir() const { return threads_dir_; }

    // Cross-process active session & per-thread system event inbox
    void register_active_session(const ActiveSessionInfo& info);
    void unregister_active_session(long pid, const std::string& client = "", const std::string& thread_id = "");
    std::vector<ActiveSessionInfo> list_active_sessions(bool prune_dead = true);
    bool enqueue_thread_system_event(const std::string& thread_id, const std::string& event_text);
    bool has_thread_system_events(const std::string& thread_id) const;
    std::vector<std::string> drain_thread_system_events(const std::string& thread_id);
    bool append_thread_system_message(const std::string& thread_id, const nlohmann::json& system_message);

    // Dream failure/interruption recovery checkpoint (memories/dream_checkpoint.json)
    void save_dream_checkpoint(const nlohmann::json& checkpoint);
    bool load_dream_checkpoint(nlohmann::json& out_checkpoint) const;
    void clear_dream_checkpoint();
    bool has_dream_checkpoint() const;

private:
    void apply_model_paths(const std::string& model_id);
    void init_filesystem();
    bool init_model_filesystem();
    void ensure_topic_in_index(const std::string& slug);
    void remove_topic_from_index(const std::string& slug);

    std::string memory_dir_;
    std::string model_id_;
    std::string model_key_;
    std::string model_dir_;
    std::string topics_dir_;
    std::string journal_dir_;
    std::string archive_dir_;
    std::string dreams_dir_;
    std::string threads_dir_;
    int retention_archive_after_days_ = 90;
    int retention_delete_below_messages_ = 4;
    std::time_t last_retention_sweep_ = 0;
    std::string memory_file_;
    std::string active_journal_file_;
    std::string dream_state_file_;
    std::string activity_state_file_;
    std::string active_sessions_file_;
    std::string dream_lock_file_;
    std::string dream_checkpoint_file_;
    bool initialized_ = false;
    mutable std::recursive_mutex mutex_;

    // Metadata cache for list_threads(): avoids re-parsing every thread JSON
    // when only a few files changed. Keyed by filename, validated by
    // (mtime_ns, size); guarded by mutex_.
    struct ThreadMetaCacheEntry {
        std::int64_t mtime_ns = 0;
        std::uintmax_t size = 0;
        std::string id;
        std::string created_at;
        std::string updated_at;
        std::size_t message_count = 0;
    };
    std::unordered_map<std::string, ThreadMetaCacheEntry> thread_meta_cache_;
};

class DreamScheduler {
public:
    // Parses "HH:MM" (24h). Returns true if valid.
    static bool parse_hhmm(const std::string& hhmm, int& out_hour, int& out_min);

    // Returns the most recent scheduled slot epoch <= `now` across yesterday and today,
    // or 0 if `dream_times` has no valid entries.
    static std::time_t latest_passed_slot(const std::vector<std::string>& dream_times, std::time_t now);

    // Returns true if a scheduled slot has passed (`latest_passed_slot > last_triggered_slot`),
    // setting `out_slot` to that slot epoch.
    static bool is_dream_due(
        const std::vector<std::string>& dream_times,
        std::time_t now,
        std::time_t last_triggered_slot,
        std::time_t& out_slot
    );
};

class MemoryManager {
public:
    MemoryManager(
        std::string memory_dir,
        std::string llama_url,
        std::vector<std::string> dream_times,
        bool auto_dream_enabled,
        std::string preferred_model = ""
    );

    const std::string& memory_dir() const { return store_.memory_dir(); }
    MemoryStore& store() { return store_; }
    const MemoryStore& store() const { return store_; }

    void set_preferred_model(std::string model);
    std::string resolve_active_model(bool allow_unloaded = false);
    void set_llama_url(std::string url);
    void set_provider(std::string provider_name);
    void set_reasoning_effort(std::string effort);
    const std::string& reasoning_effort() const { return reasoning_effort_; }

    MemoryStatus get_status();
    std::string read_memory();
    std::vector<std::string> list_topics();
    std::vector<JournalEntry> get_active_journal();
    bool record_journal(
        const std::string& content,
        const std::string& category = "session",
        const std::string& importance = "normal"
    );

    void touch_activity(const std::string& client_id, std::time_t now = 0);
    bool should_auto_dream(std::time_t now = 0);
    bool is_selected_model_loaded();
    DreamResult trigger_dream(
        bool force = true,
        std::time_t now = 0,
        const DreamCallbacks& callbacks = {}
    );
    std::string execute_tool(
        const std::string& name,
        const nlohmann::json& arguments,
        bool* out_ok = nullptr,
        const std::string& current_thread_id = ""
    );
    nlohmann::json execute_python_memory_rpc(
        const nlohmann::json& request,
        const std::string& current_thread_id = ""
    );

    static nlohmann::json extract_json_block(const std::string& text);

private:
    std::string get_active_model(bool allow_unloaded);
    bool is_model_busy(const std::string& model_name);
    DreamResult fallback_consolidation(
        const std::vector<JournalEntry>& entries,
        const std::string& current_memory,
        const std::string& reason
    );

    MemoryStore store_;
    HttpClient http_;
    std::unique_ptr<Provider> provider_;
    std::string llama_url_;
    std::string preferred_model_;
    std::string reasoning_effort_;
    std::vector<std::string> dream_times_;
    bool auto_dream_enabled_ = true;

    std::mutex dream_mutex_;
    bool is_dreaming_ = false;
};

} // namespace ciel
