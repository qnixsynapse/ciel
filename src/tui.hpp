#pragma once

#include "provider.hpp"
#include "python_shell.hpp"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

namespace ciel {

enum class BlockKind {
    UserMessage,
    AgentProse,
    ToolAction,
    CompactionMarker,
    Notice,
    Warning,
    Error
};

enum class BgBadgeTone {
    None,
    Running,
    Done,
    Failed,
    Warning
};

struct BgJobsBadge {
    BgBadgeTone tone = BgBadgeTone::None;
    std::string text;
};

struct BgJobBadgeCounts {
    int running = 0;
    int done = 0;
    int failed = 0;
    int warnings = 0;
};

// Live decode-speed estimate (chunk-rate EMA) for the header metrics slot.
// SSE servers stream roughly one token per chunk, so chunk intervals stand in
// for per-token latency. Mirrors the studio orb's throughput tracker.
struct LiveTpsTracker {
    void reset() noexcept;
    void record_chunk() noexcept;
    void decay(double dt_sec) noexcept;
    [[nodiscard]] double tps() const noexcept { return ema_; }

private:
    std::chrono::steady_clock::time_point last_{};
    bool has_last_ = false;
    double ema_ = 0.0;
};

struct VisualLine {
    enum class DiffStyle : uint8_t { None, Header, Hunk, Add, Del, Context };

    std::string prefix;
    std::string text;
    bool is_header = false;
    bool is_last_tool_line = false;
    bool is_command_line = false;
    bool is_compaction_divider = false;
    bool is_compaction_meta = false;
    DiffStyle diff_style = DiffStyle::None;
};

struct DisplayBlock {
    BlockKind kind = BlockKind::Notice;
    std::string text;             // UserMessage, AgentProse, Notice, Error
    std::string task_description; // ToolAction
    std::string command;          // ToolAction
    std::string output;           // ToolAction realtime output
    std::vector<FileDiff> file_diffs; // ToolAction file changes
    std::string compaction_summary;   // CompactionMarker
    std::string compaction_reason;    // CompactionMarker
    std::string compacted_at;         // CompactionMarker
    int covered_count = 0;            // CompactionMarker
    bool tool_running = false;
    bool tool_ok = true;
    bool expanded = false;
    bool meta_collapsible = false; // Notice: hidden while collapsed (dream/meta events)
    bool is_system_event = false;  // Notice: styled system event banner line

    int cached_width = -1;
    std::vector<VisualLine> cached_lines;
};

struct TuiHeaderState {
    std::string model;
    int used_tokens = 0;
    int max_tokens = 32768;
    int cache_tokens = 0;
    double predicted_tps = 0.0;
    bool memory_reachable = false;
    bool busy = false;
    std::string status_text = "Idle";
};

struct UserInput {
    std::string text;
    std::vector<std::string> images; // data:image/...;base64,... URIs
    std::string display;             // text with [image #N] placeholders for UI echo
};

struct ClipboardData {
    enum class Kind { None, Image, Text };
    Kind kind = Kind::None;
    std::string bytes;
    std::string mime;
};

struct ModelPickerItem {
    std::string provider;
    std::string model_id; // empty = auto-detect
    std::string label;
    std::string detail;
    bool is_active = false;
};

struct ModelPickerRow {
    bool is_group_header = false;
    std::string text;
    int item_index = -1; // >= 0 for selectable item rows
};

class Tui {
public:
    Tui();
    ~Tui();

    Tui(const Tui&) = delete;
    Tui& operator=(const Tui&) = delete;

    bool enter_raw_mode();
    void leave_raw_mode();

    // Thread-safe block mutations
    void add_user_message(const std::string& text);
    size_t start_agent_prose();
    void append_agent_prose(size_t block_idx, const std::string& delta);
    size_t start_tool_action(const std::string& task_description, const std::string& command);
    void update_tool_action(size_t block_idx, const std::string& task_description, const std::string& command);
    void append_tool_output(size_t block_idx, const std::string& chunk);
    void set_tool_diffs(size_t block_idx, const std::vector<FileDiff>& diffs);
    void finish_tool_action(size_t block_idx, bool ok);
    void add_notice(const std::string& text);
    // System event notice: styled with a distinct violet badge line.
    void add_system_event_notice(const std::string& text);
    // Dream/meta event notice: hidden in collapsed state, shown (styled)
    // only while expanded; follows the Ctrl+O toggle like tool blocks.
    void add_meta_notice(const std::string& text);
    size_t add_compaction_marker(const std::string& summary, const std::string& reason,
                                 int covered_count, const std::string& compacted_at);
    void add_warning(const std::string& text);
    void add_error(const std::string& text);
    void clear_blocks();
    void toggle_expand_tools();

    void append_transient_reasoning(const std::string& delta);
    void clear_transient_reasoning();
    // Feeds the header metrics slot's live speed; call once per streamed token chunk.
    void record_stream_chunk();
    // Counts reasoning chunks separately; accumulated per turn, shown beside the status word.
    void record_reasoning_chunk();
    void set_transient_status(const std::string& text);
    void clear_transient_status();
    void set_input_disabled(bool disabled, const std::string& reason = "");
    bool is_input_disabled() const;

    void set_header(const TuiHeaderState& header);

    // Scrollable, provider-grouped model picker overlay
    void open_model_picker(
        std::vector<ModelPickerItem> items,
        std::function<void(const ModelPickerItem&)> on_select
    );
    void close_model_picker();
    bool is_model_picker_open() const;
    static std::vector<ModelPickerRow> build_model_picker_rows(const std::vector<ModelPickerItem>& items);

    // Parked steering queue banner (single row directly above separator/input)
    void enqueue_steering_preview(const std::string& display);
    std::vector<std::string> take_queued_steering_previews();
    void clear_queued_steering();

    // Background jobs hint (line above input) & live /jobs overlay
    void set_bg_jobs_hint(const std::string& hint);
    void set_bg_jobs_badge(const BgJobsBadge& badge);
    void open_jobs_view(
        std::function<std::vector<BgJobSnapshot>()> fetch_jobs,
        std::function<bool(int)> kill_job
    );
    void close_jobs_view();

    struct TuiToolsetItem {
        std::string name;
        std::string url;
        std::string auth_mode;
        bool enabled = true;
        bool connected = false;
        bool authenticated = false;
        size_t tool_count = 0;
        std::string last_error;
    };
    struct TuiToolsetCallbacks {
        std::function<std::vector<TuiToolsetItem>()> fetch;
        std::function<void(const std::string& name, bool enabled)> set_enabled;
        std::function<void(const std::string& name, const std::string& url, const std::string& auth_mode, const std::string& token)> add;
        std::function<void(const std::string& name)> remove;
        std::function<void(const std::string& name)> auth;
        std::function<void(const std::string& name)> refresh;
    };
    void open_toolsets_view(TuiToolsetCallbacks callbacks);
    void close_toolsets_view();
    void refresh_jobs_view();
    bool is_jobs_view_open() const;
    bool is_jobs_kill_confirm_open() const;

    // Modal confirmation popup for file deletion/modification outside current workspace.
    // Blocks calling thread until user responds (or returns denied if TUI quits).
    OutsideWorkspaceDecision confirm_outside_workspace(
        const std::string& action,
        const std::string& path,
        const std::string& workspace
    );
    bool is_confirm_open() const;

    // Event loop: polls stdin (and wakeup pipe) with 100ms tick.
    // Calls on_submit(input), on_cancel(), on_idle_tick(idle_seconds).
    void run(
        const std::function<void(const UserInput&)>& on_submit,
        const std::function<void()>& on_cancel,
        const std::function<void(int idle_seconds)>& on_idle_tick
    );

    void request_quit();
    void notify_redraw();
    void ring_bell();

    // Modality gating & media attachment helpers (thread-safe)
    void set_input_modalities(const ModelInputModalities& modalities, const std::string& model_name = "");
    [[nodiscard]] ModelInputModalities input_modalities() const;
    bool attach_image_file(const std::string& path);
    bool attach_image_bytes(const std::string& raw_bytes, const std::string& mime, const std::string& label_hint = "");
    bool attach_media_file(const std::string& path, std::optional<AttachmentModality> expected_modality = std::nullopt);
    bool attach_media_bytes(const std::string& raw_bytes, const std::string& mime, AttachmentModality modality, const std::string& label_hint = "");

    using ClipboardReader = std::function<ClipboardData()>;
    void set_clipboard_reader(ClipboardReader reader);

    // Exposed for unit testing visible-only slicing, wrapping, and image helpers
    static std::vector<VisualLine> layout_block(const DisplayBlock& b, int width);
    static std::vector<std::string> layout_transient_reasoning(const std::string& text, int width);
    static std::string resolve_header_status(const TuiHeaderState& header, bool has_transient_reasoning = false);
    [[nodiscard]] static std::string compose_metrics_line(bool busy, const std::string& transient_status, double live_tps, uint64_t reasoning_chunks = 0);
    [[nodiscard]] static BgJobsBadge format_bg_jobs_badge(const BgJobBadgeCounts& counts);
    [[nodiscard]] static std::string format_jobs_overlay_row(const BgJobSnapshot& jb, bool selected);
    [[nodiscard]] static bool is_system_event_notice_text(const std::string& text);
    [[nodiscard]] static std::string format_queued_steering_banner(const std::vector<std::string>& previews, int max_width);
    static std::string truncate_command(const std::string& cmd, int max_chars);
    static std::string base64_encode(const std::string& raw);
    static std::optional<AttachmentModality> classify_media_extension(const std::string& path);
    static std::string infer_image_mime(const std::string& raw, const std::string& path_hint = "");
    static std::string infer_media_mime(const std::string& raw, const std::string& path_hint = "", AttachmentModality* out_modality = nullptr);
    static std::string extract_image_path_from_paste(const std::string& raw);
    static std::string extract_media_path_from_paste(const std::string& raw, AttachmentModality* out_modality = nullptr);

    // Exposed for unit testing bracketed paste & input editing
    void feed_input_bytes(const std::string& bytes,
                          const std::function<void(const UserInput&)>& on_submit,
                          const std::function<void()>& on_cancel);
    std::string current_input_display() const;

private:
    struct PasteSpan {
        size_t pos = 0;
        size_t len = 0;
        std::string content;
        bool is_image = false;
    };

    struct HistoryEntry {
        std::string display;
        std::vector<PasteSpan> spans;
    };

    void render_visible();
    void update_terminal_size();
    bool handle_input_byte_seq(const std::string& seq,
                               const std::function<void(const UserInput&)>& on_submit,
                               const std::function<void()>& on_cancel);
    void commit_pasted_text(const std::string& raw_paste);
    void handle_clipboard_paste();
    void insert_text_locked(const std::string& text);
    void insert_paste_locked(const std::string& content);
    bool insert_image_locked(const std::string& data_uri, const std::string& label_hint);
    bool insert_media_locked(const std::string& data_uri, AttachmentModality modality, const std::string& label_hint);
    bool check_modality_allowed(AttachmentModality modality, std::string* out_reason = nullptr) const;
    UserInput build_submit_locked() const;

    bool handle_picker_key_locked(
        const std::string& seq,
        std::function<void(const ModelPickerItem&)>& out_cb,
        ModelPickerItem& out_item,
        bool& out_selected
    );

    mutable std::mutex mutex_;
    std::vector<DisplayBlock> blocks_;
    TuiHeaderState header_;

    bool picker_open_ = false;
    std::vector<ModelPickerItem> picker_items_;
    std::vector<ModelPickerRow> picker_rows_;
    int picker_selected_idx_ = 0; // index into picker_items_
    int picker_scroll_ = 0;       // top row index in picker_rows_
    std::function<void(const ModelPickerItem&)> picker_on_select_;

    std::string input_buf_;
    size_t input_cursor_ = 0; // byte offset in input_buf_
    bool input_disabled_ = false;
    std::string input_disabled_reason_;
    std::vector<PasteSpan> paste_spans_;
    size_t next_image_id_ = 1;
    bool enforce_modalities_ = false;
    ModelInputModalities input_modalities_;
    std::string modality_model_name_;
    ClipboardReader clipboard_reader_;
    std::vector<HistoryEntry> history_;
    int history_idx_ = -1;
    std::string stdin_pending_;
    bool in_bracketed_paste_ = false;
    std::string paste_buf_;
    int scroll_from_bottom_ = 0;
    bool tools_expanded_default_ = false;
    std::string transient_reasoning_;
    std::string transient_status_;
    LiveTpsTracker live_tps_;
    uint64_t reasoning_chunks_ = 0;
    std::chrono::steady_clock::time_point last_render_tp_{};
    BgJobsBadge bg_jobs_badge_;
    std::vector<std::string> queued_steering_previews_;
    int anim_frame_ = 0;

    bool jobs_view_open_ = false;
    int jobs_selected_id_ = 0;
    int jobs_confirm_kill_id_ = 0;
    int jobs_output_scroll_ = 0; // lines scrolled up from bottom
    std::function<std::vector<BgJobSnapshot>()> jobs_fetch_cb_;
    std::function<bool(int)> jobs_kill_cb_;

    int slash_sel_ = 0;
    std::string slash_last_buf_;
    bool slash_dismissed_ = false;

    bool toolsets_view_open_ = false;
    int toolsets_selected_idx_ = 0;
    int toolsets_add_step_ = 0; // 0=list, 1=name, 2=url, 3=auth_mode, 4=bearer_token
    std::string toolsets_add_name_;
    std::string toolsets_add_url_;
    std::string toolsets_add_auth_ = "oauth";
    std::string toolsets_add_input_;
    TuiToolsetCallbacks toolsets_cb_;

    bool confirm_open_ = false;
    std::string confirm_action_;
    std::string confirm_path_;
    std::string confirm_workspace_;
    int confirm_selected_idx_ = 2; // 0=Allow, 1=Allow in thread, 2=Deny
    bool confirm_done_ = false;
    OutsideWorkspaceDecision confirm_result_;
    std::condition_variable confirm_cv_;

    int rows_ = 24;
    int cols_ = 80;
    bool raw_active_ = false;
    int wakeup_pipe_[2]{-1, -1};
    std::atomic<bool> quit_{false};
    std::atomic<bool> dirty_{true};
    std::atomic<bool> bell_pending_{false};
    std::chrono::steady_clock::time_point last_activity_;
};

} // namespace ciel
