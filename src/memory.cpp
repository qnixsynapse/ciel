#include "memory.hpp"
#include "slot_state.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <csignal>
#include <cstdio>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <optional>
#include <random>
#include <sstream>
#include <string_view>
#include <sys/file.h>
#include <unordered_set>
#include <thread>
#include <unistd.h>

namespace ciel {

namespace fs = std::filesystem;
using json = nlohmann::json;

namespace {

constexpr const char* DREAM_SYSTEM_PROMPT =
R"(You are the Subconscious Memory Consolidator ("The Dreamer") for this model.

You have dedicated memory consolidation and housekeeping tools (available only to you).

`memory.md` IS this model's system prompt for future sessions (scoped per model). Once created, it replaces the default onboarding prompt, and every line costs context tokens forever. Treat it as a minimal, high-value system prompt & index, not a notebook.

Rules for memory.md (top priority):
- Keep it as compact as possible: short one-line bullets only, no prose, no narratives, no historical detail.
- Include ONLY what must be visible in every session: model identity/role, user profile, standing directives, essential harness/workflow habits, active project state, key decisions, critical gotchas/caveats, and the Topic Directory index.
- Everything else belongs in `topics/<topic>.md`. Topics are searchable (`memory_read` / `dream_search`) and cost no context until read, so move detail out of memory.md instead of keeping it.
- You can search past conversation threads and the episodic journal at any time, so nothing is lost by pruning. Never keep entries "just in case".
- Prune aggressively: stale, superseded, duplicated, or one-time-only entries must be deleted or moved to a topic. When in doubt, move it out rather than keep it.
- Budget: keep under 50 lines. When `memory.md` exceeds 50 lines, move unused or less-frequently-needed items to the backlog (`topics/backlog.md` or the relevant `topics/<topic>.md`).

Consolidation workflow:
1. Examine `memory.md` (if created), existing topic pages, and the new episodic journal entries.
   - Use `dream_search` to find line numbers (`[file:L123]`), then `dream_read_memory` / `dream_read_topic` with optional `start_line` and `end_line` to pinpoint exact lines before editing.
2. Filter out ephemeral noise; extract only enduring, high-value facts.
3. Integrate findings into `memory.md` and topic files.
   - If `memory.md` does not exist yet (first dream), use `dream_write_memory` to create it cleanly so it serves as a complete, compact system prompt for future sessions.
   - Otherwise, prefer `dream_edit_memory` and `dream_edit_topic` (`old_string` -> `new_string`) for targeted edits instead of rewriting files from scratch.
   - Use `dream_write_topic` to create new topic pages; use `dream_write_memory` or full rewrites only when a structural change is needed.
4. Detect and resolve contradictions: newer observations supersede older facts.
5. Housekeeping: compact memory.md within its budget, move deep details into `topics/<topic>.md` (creating new topics when appropriate), and delete stale or redundant topic files.
6. When finished, call `dream_finish` with a concise `dream_summary` and `pruned_count`.

The user can't see memory contents, so store anything that helps future sessions. But remember: memory.md IS your system prompt while topics are searched on demand. Anything not needed every session goes to topics, not memory.md.
)";

std::string trim_copy(const std::string& s) {
    size_t start = s.find_first_not_of(" \t\r\n");
    if (start == std::string::npos) return "";
    size_t end = s.find_last_not_of(" \t\r\n");
    return s.substr(start, end - start + 1);
}

std::string rtrim_copy(const std::string& s) {
    size_t end = s.find_last_not_of(" \t\r\n");
    if (end == std::string::npos) return "";
    return s.substr(0, end + 1);
}

std::string utc_iso_now(std::time_t t = 0) {
    if (t == 0) t = std::time(nullptr);
    std::tm tm_local{};
    localtime_r(&t, &tm_local);
    char buf[64];
    std::snprintf(
        buf, sizeof(buf), "%04d-%02d-%02dT%02d:%02d:%02d",
        tm_local.tm_year + 1900, tm_local.tm_mon + 1, tm_local.tm_mday,
        tm_local.tm_hour, tm_local.tm_min, tm_local.tm_sec
    );
    const long off = tm_local.tm_gmtoff;
    char off_buf[32];
    std::snprintf(
        off_buf, sizeof(off_buf), "%s%02ld:%02ld",
        off < 0 ? "-" : "+",
        (off < 0 ? -off : off) / 3600,
        ((off < 0 ? -off : off) % 3600) / 60
    );
    return std::string(buf) + off_buf;
}

std::string utc_compact_ts(std::time_t t = 0) {
    if (t == 0) t = std::time(nullptr);
    std::tm tm_local{};
    localtime_r(&t, &tm_local);
    char buf[64];
    std::snprintf(
        buf, sizeof(buf), "%04d%02d%02d_%02d%02d%02d",
        tm_local.tm_year + 1900, tm_local.tm_mon + 1, tm_local.tm_mday,
        tm_local.tm_hour, tm_local.tm_min, tm_local.tm_sec
    );
    return std::string(buf);
}

std::string random_hex_id() {
    thread_local std::mt19937 rng(std::random_device{}());
    std::uniform_int_distribution<uint32_t> dist(0, 0xffffffffu);
    uint32_t val = dist(rng);
    char buf[9];
    std::snprintf(buf, sizeof(buf), "%08x", val);
    return std::string(buf);
}

bool read_file_text(const std::string& path, std::string& out) {
    std::ifstream ifs(path, std::ios::binary);
    if (!ifs.is_open()) return false;
    std::ostringstream ss;
    ss << ifs.rdbuf();
    out = ss.str();
    return true;
}

bool write_file_atomic(const std::string& path, const std::string& content) {
    try {
        fs::path p(path);
        if (p.has_parent_path()) {
            fs::create_directories(p.parent_path());
        }
        fs::path tmp = p;
        tmp += ".tmp";
        {
            std::ofstream ofs(tmp, std::ios::binary | std::ios::trunc);
            if (!ofs.is_open()) return false;
            ofs.write(content.data(), static_cast<std::streamsize>(content.size()));
            if (!ofs.good()) return false;
        }
        fs::rename(tmp, p);
        return true;
    } catch (...) {
        return false;
    }
}

std::string truncate_utf8_snippet(const std::string& s, size_t max_bytes = 300) {
    if (s.size() <= max_bytes) return s;
    size_t cut = max_bytes > 3 ? (max_bytes - 3) : 0;
    // Back up over any UTF-8 continuation bytes (10xxxxxx) so we don't split a codepoint
    while (cut > 0 && (static_cast<unsigned char>(s[cut]) & 0xC0) == 0x80) {
        --cut;
    }
    return s.substr(0, cut) + "...";
}

} // namespace

// ---------------------------------------------------------------------------
// MemoryStore
// ---------------------------------------------------------------------------

MemoryStore::MemoryStore(std::string memory_dir, std::string model_id)
    : memory_dir_(std::move(memory_dir)) {
    fs::path base(memory_dir_);
    threads_dir_ = (base / "threads").string();
    activity_state_file_ = (base / "activity_state.json").string();
    active_sessions_file_ = (base / "active_sessions.json").string();
    dream_lock_file_ = (base / "dream.lock").string();
    apply_model_paths(model_id);
    init_filesystem();
}

std::string MemoryStore::model_key_for(const std::string& model_id) {
    if (trim_copy(model_id).empty()) {
        return "default";
    }
    return sanitize_slug(model_id);
}

void MemoryStore::apply_model_paths(const std::string& model_id) {
    model_id_ = trim_copy(model_id);
    model_key_ = model_key_for(model_id_);
    fs::path model_base = fs::path(memory_dir_) / "models" / model_key_;
    model_dir_ = model_base.string();
    topics_dir_ = (model_base / "topics").string();
    journal_dir_ = (model_base / "journal").string();
    archive_dir_ = (model_base / "journal" / "archive").string();
    dreams_dir_ = (model_base / "dreams").string();
    memory_file_ = (model_base / "memory.md").string();
    active_journal_file_ = (model_base / "journal" / "active.jsonl").string();
    dream_state_file_ = (model_base / "dream_state.json").string();
    dream_checkpoint_file_ = (model_base / "dream_checkpoint.json").string();
}

void MemoryStore::set_model(const std::string& model_id) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    std::string trimmed = trim_copy(model_id);
    if (trimmed == model_id_ && model_key_ == model_key_for(trimmed)) {
        return;
    }
    apply_model_paths(trimmed);
    if (!model_id_.empty()) {
        init_model_filesystem();
    }
}

bool MemoryStore::init_model_filesystem() {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    try {
        fs::create_directories(topics_dir_);
        fs::create_directories(archive_dir_);
        fs::create_directories(dreams_dir_);
        if (!fs::exists(active_journal_file_)) {
            std::ofstream ofs(active_journal_file_, std::ios::app);
        }
        return fs::exists(model_dir_) && fs::is_directory(model_dir_);
    } catch (...) {
        return false;
    }
}

void MemoryStore::init_filesystem() {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    try {
        fs::create_directories(memory_dir_);
        fs::create_directories(threads_dir_);
        if (!model_id_.empty()) {
            init_model_filesystem();
        }
        initialized_ = fs::exists(memory_dir_) && fs::is_directory(memory_dir_);
    } catch (...) {
        initialized_ = false;
    }
}

bool MemoryStore::has_memory() const {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    std::string content;
    if (!read_file_text(memory_file_, content)) {
        return false;
    }
    return !trim_copy(content).empty();
}

bool MemoryStore::has_pending_model_state() const {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (has_memory() || has_dream_checkpoint()) {
        return true;
    }
    auto* self = const_cast<MemoryStore*>(this);
    return !self->get_active_journal().empty() || !self->list_topics().empty();
}

std::string MemoryStore::sanitize_slug(const std::string& name) {
    std::string trimmed = trim_copy(name);
    std::string replaced;
    replaced.reserve(trimmed.size());
    for (unsigned char c : trimmed) {
        if (std::isalnum(c) || c == '-' || c == '_') {
            replaced.push_back(static_cast<char>(std::tolower(c)));
        } else {
            replaced.push_back('_');
        }
    }
    // Collapse consecutive underscores
    std::string collapsed;
    collapsed.reserve(replaced.size());
    bool prev_underscore = false;
    for (char c : replaced) {
        if (c == '_') {
            if (!prev_underscore) collapsed.push_back(c);
            prev_underscore = true;
        } else {
            collapsed.push_back(c);
            prev_underscore = false;
        }
    }
    size_t s = collapsed.find_first_not_of('_');
    if (s == std::string::npos) return "general";
    size_t e = collapsed.find_last_not_of('_');
    std::string out = collapsed.substr(s, e - s + 1);
    return out.empty() ? "general" : out;
}

std::string MemoryStore::utc_iso_now(std::time_t t) {
    return ciel::utc_iso_now(t);
}

std::string MemoryStore::generate_thread_id() {
    return utc_compact_ts() + "_" + random_hex_id();
}

std::string MemoryStore::read_memory() {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    std::string content;
    if (read_file_text(memory_file_, content)) {
        return content;
    }
    return "";
}

bool MemoryStore::write_memory(const std::string& content) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    init_model_filesystem();
    return write_file_atomic(memory_file_, content);
}

bool apply_string_edit(
    const std::string& original,
    const std::string& old_string,
    const std::string& new_string,
    bool replace_all,
    const std::string& target_label,
    std::string& out_updated,
    std::string& out_error,
    size_t* out_replacements = nullptr
) {
    if (old_string.empty()) {
        out_error = "Error: 'old_string' parameter is required and must be non-empty.";
        return false;
    }
    if (old_string == new_string) {
        out_error = "Error: 'new_string' must differ from 'old_string'.";
        return false;
    }

    std::vector<size_t> positions;
    size_t pos = 0;
    while ((pos = original.find(old_string, pos)) != std::string::npos) {
        positions.push_back(pos);
        pos += old_string.size();
    }

    if (positions.empty()) {
        out_error = "Error: 'old_string' not found in " + target_label + ".";
        return false;
    }
    if (positions.size() > 1 && !replace_all) {
        out_error = "Error: 'old_string' matched " + std::to_string(positions.size()) +
                    " times in " + target_label +
                    "; provide more surrounding context to make it unique, or set replace_all=true.";
        return false;
    }

    std::string updated;
    updated.reserve(
        original.size() +
        positions.size() * (new_string.size() > old_string.size() ? new_string.size() - old_string.size() : 0)
    );
    size_t cursor = 0;
    for (size_t match_pos : positions) {
        updated.append(original, cursor, match_pos - cursor);
        updated.append(new_string);
        cursor = match_pos + old_string.size();
    }
    updated.append(original, cursor, original.size() - cursor);

    out_updated = std::move(updated);
    if (out_replacements) {
        *out_replacements = positions.size();
    }
    return true;
}

bool MemoryStore::edit_memory(
    const std::string& old_string,
    const std::string& new_string,
    bool replace_all,
    std::string& out_error,
    size_t* out_replacements
) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    std::string current;
    if (!read_file_text(memory_file_, current)) {
        out_error = "Error: memory.md not found.";
        return false;
    }
    std::string updated;
    if (!apply_string_edit(current, old_string, new_string, replace_all, "memory.md", updated, out_error, out_replacements)) {
        return false;
    }
    if (!write_file_atomic(memory_file_, updated)) {
        out_error = "Error: Failed to write memory.md.";
        return false;
    }
    return true;
}

std::string resolve_topic_slug(const std::string& topic_name) {
    std::string stripped = topic_name;
    if (stripped.rfind("topics/", 0) == 0) {
        stripped = stripped.substr(7);
    }
    if (stripped.size() > 3 && stripped.substr(stripped.size() - 3) == ".md") {
        stripped = stripped.substr(0, stripped.size() - 3);
    }
    return MemoryStore::sanitize_slug(stripped);
}

bool MemoryStore::read_topic(const std::string& topic_name, std::string& out_content) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    std::string slug = resolve_topic_slug(topic_name);
    fs::path path = fs::path(topics_dir_) / (slug + ".md");
    if (!fs::exists(path)) return false;
    return read_file_text(path.string(), out_content);
}

std::string MemoryStore::write_topic(
    const std::string& topic_name,
    const std::string& content,
    const std::string& mode
) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    std::string slug = resolve_topic_slug(topic_name);
    fs::path path = fs::path(topics_dir_) / (slug + ".md");

    std::string new_content;
    if (mode == "append" && fs::exists(path)) {
        std::string existing;
        read_file_text(path.string(), existing);
        existing = rtrim_copy(existing);
        new_content = existing + "\n\n" + trim_copy(content) + "\n";
    } else {
        std::string trimmed = trim_copy(content);
        if (trimmed.empty() || trimmed[0] != '#') {
            new_content = "# Topic: " + slug + "\n\n" + trimmed + "\n";
        } else {
            new_content = trimmed + "\n";
        }
    }

    init_model_filesystem();
    write_file_atomic(path.string(), new_content);
    ensure_topic_in_index(slug);
    return slug;
}

bool MemoryStore::edit_topic(
    const std::string& topic_name,
    const std::string& old_string,
    const std::string& new_string,
    bool replace_all,
    std::string& out_slug,
    std::string& out_error,
    size_t* out_replacements
) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    out_slug = resolve_topic_slug(topic_name);
    fs::path path = fs::path(topics_dir_) / (out_slug + ".md");
    std::string current;
    if (!fs::exists(path) || !read_file_text(path.string(), current)) {
        out_error = "Topic '" + topic_name + "' not found.";
        return false;
    }
    std::string updated;
    std::string label = "topics/" + out_slug + ".md";
    if (!apply_string_edit(current, old_string, new_string, replace_all, label, updated, out_error, out_replacements)) {
        return false;
    }
    if (!write_file_atomic(path.string(), updated)) {
        out_error = "Error: Failed to write " + label + ".";
        return false;
    }
    ensure_topic_in_index(out_slug);
    return true;
}

bool MemoryStore::delete_topic(const std::string& topic_name) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    std::string slug = resolve_topic_slug(topic_name);
    fs::path path = fs::path(topics_dir_) / (slug + ".md");
    std::error_code ec;
    if (!fs::exists(path, ec)) return false;
    if (!fs::remove(path, ec)) return false;
    remove_topic_from_index(slug);
    return true;
}

void MemoryStore::ensure_topic_in_index(const std::string& slug) {
    if (!has_memory()) {
        return;
    }
    std::string mem = read_memory();
    std::string link_str = "topics/" + slug + ".md";
    if (mem.find(link_str) != std::string::npos) {
        return;
    }
    std::string entry = "- [" + slug + "](" + link_str + ")\n";
    const std::string header = "## Topic Directory";
    size_t pos = mem.find(header);
    if (pos != std::string::npos) {
        size_t after_header = pos + header.size();
        while (after_header < mem.size() && mem[after_header] == '\n') {
            ++after_header;
        }
        mem = mem.substr(0, pos) + header + "\n" + entry + mem.substr(after_header);
    } else {
        mem = rtrim_copy(mem) + "\n\n" + header + "\n" + entry;
    }
    write_memory(mem);
}

void MemoryStore::remove_topic_from_index(const std::string& slug) {
    std::string mem = read_memory();
    std::string link_str = "topics/" + slug + ".md";
    if (mem.find(link_str) == std::string::npos) {
        return;
    }
    std::istringstream iss(mem);
    std::ostringstream out;
    std::string line;
    bool first = true;
    while (std::getline(iss, line)) {
        if (line.find(link_str) != std::string::npos) {
            continue;
        }
        if (!first) out << "\n";
        out << line;
        first = false;
    }
    if (!mem.empty() && mem.back() == '\n') {
        out << "\n";
    }
    write_memory(out.str());
}

std::vector<TopicInfo> MemoryStore::list_topics() {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    std::vector<TopicInfo> topics;
    try {
        if (!fs::exists(topics_dir_)) return topics;
        std::vector<fs::path> md_files;
        for (const auto& entry : fs::directory_iterator(topics_dir_)) {
            if (entry.is_regular_file() && entry.path().extension() == ".md") {
                md_files.push_back(entry.path());
            }
        }
        std::sort(md_files.begin(), md_files.end());
        for (const auto& p : md_files) {
            TopicInfo info;
            info.name = p.stem().string();
            info.filename = p.filename().string();
            info.path = p.string();
            std::error_code ec;
            info.size = static_cast<size_t>(fs::file_size(p, ec));
            auto ftime = fs::last_write_time(p, ec);
            if (!ec) {
                auto sctp = std::chrono::time_point_cast<std::chrono::system_clock::duration>(
                    ftime - fs::file_time_type::clock::now() + std::chrono::system_clock::now()
                );
                info.updated_at = utc_iso_now(std::chrono::system_clock::to_time_t(sctp));
            }
            topics.push_back(std::move(info));
        }
    } catch (...) {}
    return topics;
}

JournalEntry MemoryStore::record_journal(
    const std::string& content,
    const std::string& category,
    const std::string& importance
) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    JournalEntry item;
    item.id = random_hex_id();
    item.timestamp = utc_iso_now();
    item.category = category.empty() ? "fact" : category;
    item.importance = importance.empty() ? "normal" : importance;
    item.content = trim_copy(content);

    json j = {
        {"id", item.id},
        {"timestamp", item.timestamp},
        {"category", item.category},
        {"importance", item.importance},
        {"content", item.content}
    };

    try {
        init_model_filesystem();
        fs::create_directories(journal_dir_);
        std::ofstream ofs(active_journal_file_, std::ios::app);
        if (ofs.is_open()) {
            ofs << j.dump() << "\n";
        }
    } catch (...) {}
    return item;
}

std::vector<JournalEntry> MemoryStore::get_active_journal() {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    std::vector<JournalEntry> entries;
    std::ifstream ifs(active_journal_file_);
    if (!ifs.is_open()) return entries;

    std::string line;
    while (std::getline(ifs, line)) {
        std::string trimmed = trim_copy(line);
        if (trimmed.empty()) continue;
        try {
            auto j = json::parse(trimmed);
            JournalEntry e;
            e.id = j.value("id", "");
            e.timestamp = j.value("timestamp", "");
            e.category = j.value("category", "fact");
            e.importance = j.value("importance", "normal");
            e.content = j.value("content", "");
            entries.push_back(std::move(e));
        } catch (...) {
            continue;
        }
    }
    return entries;
}

std::string MemoryStore::archive_active_journal(const std::vector<JournalEntry>& entries) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (entries.empty()) return "";

    std::string ts = utc_compact_ts();
    fs::path archive_path = fs::path(archive_dir_) / ("archive_" + ts + ".jsonl");
    std::ostringstream archive_buf;
    for (const auto& e : entries) {
        json j = {
            {"id", e.id},
            {"timestamp", e.timestamp},
            {"category", e.category},
            {"importance", e.importance},
            {"content", e.content}
        };
        archive_buf << j.dump() << "\n";
    }
    write_file_atomic(archive_path.string(), archive_buf.str());

    auto active = get_active_journal();
    std::vector<std::string> archived_ids;
    archived_ids.reserve(entries.size());
    for (const auto& e : entries) {
        if (!e.id.empty()) archived_ids.push_back(e.id);
    }

    std::ostringstream remaining_buf;
    for (const auto& e : active) {
        if (!e.id.empty() &&
            std::find(archived_ids.begin(), archived_ids.end(), e.id) != archived_ids.end()) {
            continue;
        }
        json j = {
            {"id", e.id},
            {"timestamp", e.timestamp},
            {"category", e.category},
            {"importance", e.importance},
            {"content", e.content}
        };
        remaining_buf << j.dump() << "\n";
    }
    write_file_atomic(active_journal_file_, remaining_buf.str());
    return archive_path.string();
}

std::string MemoryStore::save_dream(
    const std::string& summary,
    int processed_count,
    int pruned_count,
    const std::vector<std::string>& updated_topics,
    const std::string& model,
    const std::string& notes
) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    std::string ts = utc_compact_ts();
    fs::path dream_file = fs::path(dreams_dir_) / ("dream_" + ts + ".md");

    std::string topics_str = "None";
    if (!updated_topics.empty()) {
        topics_str.clear();
        for (size_t i = 0; i < updated_topics.size(); ++i) {
            if (i > 0) topics_str += ", ";
            topics_str += updated_topics[i];
        }
    }

    std::ostringstream content;
    content << "# Dream Consolidation: " << ts << "\n\n"
            << "## Summary\n"
            << trim_copy(summary) << "\n\n"
            << "## Consolidated Statistics\n"
            << "- Processed entries: " << processed_count << "\n"
            << "- Pruned noise items: " << pruned_count << "\n"
            << "- Updated topics: " << topics_str << "\n"
            << "- Model used: " << (model.empty() ? "unknown" : model) << "\n\n"
            << "## Notes & Knowledge Synthesis\n"
            << (notes.empty() ? "Memory.md updated and aligned." : notes) << "\n";

    init_model_filesystem();
    write_file_atomic(dream_file.string(), content.str());
    return dream_file.string();
}

std::string MemoryStore::latest_dream_timestamp() {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    try {
        if (!fs::exists(dreams_dir_)) return "";
        std::vector<fs::path> files;
        for (const auto& entry : fs::directory_iterator(dreams_dir_)) {
            if (entry.is_regular_file()) {
                std::string name = entry.path().filename().string();
                if (name.rfind("dream_", 0) == 0 && entry.path().extension() == ".md") {
                    files.push_back(entry.path());
                }
            }
        }
        if (files.empty()) return "";
        std::sort(files.begin(), files.end(), std::greater<fs::path>());
        std::error_code ec;
        auto ftime = fs::last_write_time(files.front(), ec);
        if (!ec) {
            auto sctp = std::chrono::time_point_cast<std::chrono::system_clock::duration>(
                ftime - fs::file_time_type::clock::now() + std::chrono::system_clock::now()
            );
            return utc_iso_now(std::chrono::system_clock::to_time_t(sctp));
        }
    } catch (...) {}
    return "";
}

namespace {
std::string resolve_thread_filename(const std::string& thread_id_or_filename) {
    std::string s = trim_copy(thread_id_or_filename);
    if (s.rfind("threads/", 0) == 0) {
        s = s.substr(8);
    }
    if (s.size() > 5 && s.substr(s.size() - 5) == ".json") {
        s = s.substr(0, s.size() - 5);
    }
    if (s.rfind("thread_", 0) == 0) {
        s = s.substr(7);
    }
    std::string slug = MemoryStore::sanitize_slug(s);
    return "thread_" + slug + ".json";
}

} // namespace

namespace {

bool is_stopword(std::string_view tok) {
    static constexpr std::array<std::string_view, 30> kStopwords = {
        "about", "and", "are", "but", "can", "for", "from", "had", "has", "have",
        "how", "into", "not", "our", "that", "the", "their", "them", "they", "this",
        "was", "were", "what", "when", "where", "which", "who", "why", "will", "with"
    };
    return std::binary_search(kStopwords.begin(), kStopwords.end(), tok);
}

std::vector<std::string> tokenize_unigrams(const std::string& text, bool drop_stopwords = true) {
    std::vector<std::string> tokens;
    std::string cur;
    cur.reserve(24);
    auto flush = [&]() {
        if (cur.size() >= 2) {
            if (!drop_stopwords || !is_stopword(cur)) {
                tokens.push_back(cur);
            }
        }
        cur.clear();
    };
    for (unsigned char ch : text) {
        if (std::isalnum(ch)) {
            cur.push_back(static_cast<char>(std::tolower(ch)));
        } else {
            flush();
        }
    }
    flush();
    return tokens;
}

std::string collapse_whitespace_snippet(const std::string& s, size_t max_bytes = 300) {
    std::string out;
    out.reserve(std::min(s.size(), max_bytes + 8));
    bool prev_space = true;
    for (unsigned char ch : s) {
        if (ch == '\r' || ch == '\n' || ch == '\t' || ch == ' ') {
            if (!prev_space) {
                out.push_back(' ');
                prev_space = true;
            }
        } else {
            out.push_back(static_cast<char>(ch));
            prev_space = false;
        }
    }
    if (!out.empty() && out.back() == ' ') {
        out.pop_back();
    }
    return truncate_utf8_snippet(out, max_bytes);
}

} // namespace

std::vector<SearchMatch> MemoryStore::search(
    const std::string& query,
    const std::string& exclude_thread_id,
    const std::string& model_filter
) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    std::vector<SearchMatch> results;

    std::vector<std::string> query_terms = tokenize_unigrams(query, true);
    if (query_terms.empty()) {
        query_terms = tokenize_unigrams(query, false);
    }
    if (query_terms.empty()) return results;

    // Deduplicate query terms while preserving order
    std::vector<std::string> unique_q;
    unique_q.reserve(query_terms.size());
    for (const auto& t : query_terms) {
        if (std::find(unique_q.begin(), unique_q.end(), t) == unique_q.end()) {
            unique_q.push_back(t);
        }
    }

    struct SearchChunk {
        std::string file;
        int line = 0;
        std::string snippet;
        std::vector<std::string> tokens;
        double weight = 1.0;
    };
    std::vector<SearchChunk> chunks;

    auto add_chunk = [&](std::string file, int line, std::string snippet, const std::string& raw_text, double weight) {
        auto toks = tokenize_unigrams(raw_text, true);
        if (toks.empty()) {
            toks = tokenize_unigrams(raw_text, false);
        }
        if (toks.empty()) return;
        chunks.push_back(SearchChunk{std::move(file), line, std::move(snippet), std::move(toks), weight});
    };

    // 1. Topics (markdown section/paragraph chunks)
    for (const auto& t : list_topics()) {
        std::string text;
        if (!read_file_text(t.path, text)) continue;
        std::istringstream lines(text);
        std::string line;
        std::string heading;
        std::string buf;
        int chunk_start = 1;
        int line_no = 0;
        int buf_lines = 0;

        auto flush_topic = [&]() {
            std::string trimmed = trim_copy(buf);
            if (!trimmed.empty()) {
                std::string prefix = (!heading.empty() && trimmed.rfind(heading, 0) != 0)
                    ? ("[" + heading + "] ")
                    : "";
                std::string snip = prefix + collapse_whitespace_snippet(trimmed, 280);
                std::string index_text = heading.empty() ? trimmed : (heading + " " + trimmed);
                add_chunk("topics/" + t.filename, chunk_start, std::move(snip), index_text, 1.25);
            }
            buf.clear();
            buf_lines = 0;
        };

        while (std::getline(lines, line)) {
            ++line_no;
            std::string trimmed = trim_copy(line);
            if (trimmed.empty()) {
                flush_topic();
                continue;
            }
            if (!trimmed.empty() && trimmed[0] == '#') {
                flush_topic();
                size_t h_pos = trimmed.find_first_not_of('#');
                heading = (h_pos != std::string::npos) ? trim_copy(trimmed.substr(h_pos)) : "";
                chunk_start = line_no;
                buf = trimmed;
                buf_lines = 1;
                continue;
            }
            if (buf.empty()) {
                chunk_start = line_no;
            } else {
                buf.push_back('\n');
            }
            buf += trimmed;
            ++buf_lines;
            if (buf_lines >= 12) {
                flush_topic();
            }
        }
        flush_topic();
    }

    // 2. Unconsolidated active journal entries
    {
        auto active = get_active_journal();
        for (size_t i = 0; i < active.size(); ++i) {
            const auto& e = active[i];
            std::string snip = "[" + e.timestamp + "] [" + e.category + "/" + e.importance + "] " +
                               collapse_whitespace_snippet(e.content, 260);
            add_chunk("journal/active.jsonl", static_cast<int>(i + 1), std::move(snip), e.content, 1.15);
        }
    }

    // 3. Saved conversation threads (message-paragraph chunks, excluding raw tool JSON noise)
    auto extract_message_text = [](const json& m) -> std::string {
        std::ostringstream out;
        if (m.contains("content")) {
            if (m["content"].is_string()) {
                out << m["content"].get<std::string>();
            } else if (m["content"].is_array()) {
                for (const auto& part : m["content"]) {
                    if (part.is_object() && part.value("type", "") == "text" &&
                        part.contains("text") && part["text"].is_string()) {
                        if (out.tellp() > 0) out << "\n";
                        out << part["text"].get<std::string>();
                    }
                }
            }
        }
        return out.str();
    };

    std::string exclude_tid = trim_copy(exclude_thread_id);
    std::string exclude_filename = exclude_tid.empty() ? "" : resolve_thread_filename(exclude_tid);
    const std::string trimmed_model_filter = trim_copy(model_filter);
    const std::string target_model_key = trimmed_model_filter.empty()
        ? std::string()
        : model_key_for(trimmed_model_filter);

    for (const auto& th : list_threads()) {
        if (!exclude_tid.empty() &&
            (th.id == exclude_tid || th.filename == exclude_tid || th.filename == exclude_filename)) {
            continue;
        }
        std::string raw;
        if (!read_file_text(th.path, raw)) continue;
        try {
            auto doc = json::parse(raw);
            if (!doc.is_object() || !doc.contains("messages") || !doc["messages"].is_array()) {
                continue;
            }
            if (!target_model_key.empty()) {
                const std::string thread_model = (doc.contains("model") && doc["model"].is_string())
                    ? doc["model"].get<std::string>()
                    : std::string();
                if (model_key_for(thread_model) != target_model_key) {
                    continue;
                }
            }
            std::string ts = doc.value("created_at", doc.value("updated_at", ""));
            int msg_idx = 0;
            for (const auto& m : doc["messages"]) {
                ++msg_idx;
                if (!m.is_object()) continue;
                std::string role = m.value("role", "");
                std::string text = extract_message_text(m);
                if (role == "system" && msg_idx == 1) {
                    continue;
                }
                const double role_weight = (role == "tool") ? 0.55 : 1.0;

                // Split message into paragraph chunks separated by blank lines
                std::istringstream lines(text);
                std::string line;
                std::string para;
                int para_lines = 0;
                auto flush_para = [&]() {
                    std::string trimmed = trim_copy(para);
                    if (!trimmed.empty()) {
                        std::string snippet;
                        if (!ts.empty()) snippet += "[" + ts + "] ";
                        if (!role.empty()) snippet += role + ": ";
                        snippet += collapse_whitespace_snippet(trimmed, 280);
                        add_chunk("threads/" + th.filename, msg_idx, std::move(snippet), trimmed, role_weight);
                    }
                    para.clear();
                    para_lines = 0;
                };
                while (std::getline(lines, line)) {
                    std::string trimmed = trim_copy(line);
                    if (trimmed.empty()) {
                        flush_para();
                        continue;
                    }
                    if (!para.empty()) para.push_back('\n');
                    para += trimmed;
                    ++para_lines;
                    if (para_lines >= 12) {
                        flush_para();
                    }
                }
                flush_para();
            }
        } catch (...) {
            continue;
        }
    }

    if (chunks.empty()) return results;

    // 4. BM25 scoring across all chunks
    const double N = static_cast<double>(chunks.size());
    double total_dl = 0.0;
    for (const auto& c : chunks) {
        total_dl += static_cast<double>(c.tokens.size());
    }
    const double avgdl = std::max(1.0, total_dl / N);

    std::vector<int> df(unique_q.size(), 0);
    for (const auto& c : chunks) {
        for (size_t qi = 0; qi < unique_q.size(); ++qi) {
            if (std::find(c.tokens.begin(), c.tokens.end(), unique_q[qi]) != c.tokens.end()) {
                ++df[qi];
            }
        }
    }

    constexpr double k1 = 1.5;
    constexpr double b = 0.75;
    std::vector<double> idf(unique_q.size(), 0.0);
    for (size_t qi = 0; qi < unique_q.size(); ++qi) {
        if (df[qi] > 0) {
            idf[qi] = std::log((N - static_cast<double>(df[qi]) + 0.5) /
                               (static_cast<double>(df[qi]) + 0.5) + 1.0);
        }
    }

    for (const auto& c : chunks) {
        double score = 0.0;
        const double dl = static_cast<double>(c.tokens.size());
        for (size_t qi = 0; qi < unique_q.size(); ++qi) {
            if (idf[qi] <= 0.0) continue;
            int tf = 0;
            for (const auto& tok : c.tokens) {
                if (tok == unique_q[qi]) ++tf;
            }
            if (tf == 0) continue;
            const double tf_d = static_cast<double>(tf);
            const double num = tf_d * (k1 + 1.0);
            const double den = tf_d + k1 * (1.0 - b + b * (dl / avgdl));
            score += idf[qi] * (num / den);
        }
        if (score > 0.0) {
            results.push_back(SearchMatch{c.file, c.line, score * c.weight, c.snippet});
        }
    }

    std::stable_sort(results.begin(), results.end(), [](const SearchMatch& a, const SearchMatch& b_m) {
        return a.score > b_m.score;
    });
    if (results.size() > 20) {
        results.resize(20);
    }
    return results;
}

namespace {

std::string extract_thread_message_text(const json& m, bool summarize_media = true) {
    std::ostringstream out;
    if (m.contains("content")) {
        if (m["content"].is_string()) {
            out << m["content"].get<std::string>();
        } else if (m["content"].is_array()) {
            for (const auto& part : m["content"]) {
                if (!part.is_object()) continue;
                const std::string ptype = part.value("type", "");
                if (ptype == "text" && part.contains("text") && part["text"].is_string()) {
                    if (out.tellp() > 0) out << "\n";
                    out << part["text"].get<std::string>();
                } else if (summarize_media) {
                    if (ptype == "image_url") {
                        if (out.tellp() > 0) out << " ";
                        out << "[image]";
                    } else if (ptype == "input_audio") {
                        if (out.tellp() > 0) out << " ";
                        out << "[audio]";
                    } else if (ptype == "input_video") {
                        if (out.tellp() > 0) out << " ";
                        out << "[video]";
                    }
                }
            }
        }
    }
    return out.str();
}

std::string format_tool_calls_summary(const json& m) {
    if (!m.contains("tool_calls") || !m["tool_calls"].is_array() || m["tool_calls"].empty()) {
        return "";
    }
    std::ostringstream out;
    for (const auto& tc : m["tool_calls"]) {
        if (!tc.is_object()) continue;
        std::string fn_name;
        std::string raw_args;
        if (tc.contains("function") && tc["function"].is_object()) {
            fn_name = tc["function"].value("name", "");
            raw_args = tc["function"].value("arguments", "");
        } else {
            fn_name = tc.value("name", "");
            raw_args = tc.value("arguments", "");
        }
        if (fn_name.empty()) fn_name = "tool";
        std::string summary;
        if (!raw_args.empty()) {
            try {
                auto args_json = json::parse(raw_args);
                if (args_json.is_object()) {
                    if (args_json.contains("brief") && args_json["brief"].is_string()) {
                        summary = "brief=\"" + collapse_whitespace_snippet(args_json["brief"].get<std::string>(), 80) + "\"";
                    } else if (args_json.contains("query") && args_json["query"].is_string()) {
                        summary = "query=\"" + collapse_whitespace_snippet(args_json["query"].get<std::string>(), 80) + "\"";
                    } else {
                        summary = collapse_whitespace_snippet(raw_args, 80);
                    }
                } else {
                    summary = collapse_whitespace_snippet(raw_args, 80);
                }
            } catch (...) {
                summary = collapse_whitespace_snippet(raw_args, 80);
            }
        }
        if (out.tellp() > 0) out << "\n";
        out << "[tool_call: " << fn_name << "(" << summary << ")]";
    }
    return out.str();
}

struct ThreadDisplayMessage {
    int index = 0; // 1-based non-system message index
    std::string role;
    std::string text;
    std::string tool_calls;
};

std::vector<ThreadDisplayMessage> extract_display_messages(const json& doc) {
    std::vector<ThreadDisplayMessage> out;
    if (!doc.is_object() || !doc.contains("messages") || !doc["messages"].is_array()) {
        return out;
    }
    int raw_idx = 0;
    int disp_idx = 0;
    for (const auto& m : doc["messages"]) {
        ++raw_idx;
        if (!m.is_object()) continue;
        std::string role = m.value("role", "");
        if (role == "system" && raw_idx == 1) {
            continue;
        }
        ++disp_idx;
        ThreadDisplayMessage dm;
        dm.index = disp_idx;
        dm.role = role.empty() ? "unknown" : role;
        dm.text = trim_copy(extract_thread_message_text(m, true));
        dm.tool_calls = format_tool_calls_summary(m);
        out.push_back(std::move(dm));
    }
    return out;
}

bool parse_positive_int(const std::string& s, int& out) {
    std::string t = trim_copy(s);
    if (!t.empty() && t[0] == '#') t = trim_copy(t.substr(1));
    if (t.empty()) return false;
    for (unsigned char c : t) {
        if (!std::isdigit(c)) return false;
    }
    try {
        long long v = std::stoll(t);
        if (v < 1 || v > 1000000) return false;
        out = static_cast<int>(v);
        return true;
    } catch (...) {
        return false;
    }
}

} // namespace

static std::time_t parse_journal_iso_sec(const std::string& ts) {
    // Supports ISO-8601 with local offset (e.g. "+05:30"), "Z", "+00:00", or naive local time.
    if (ts.size() < 19) return 0;
    std::tm tm_val{};
    int y = 0, mo = 0, d = 0, h = 0, mi = 0, se = 0;
    if (std::sscanf(ts.c_str(), "%d-%d-%dT%d:%d:%d", &y, &mo, &d, &h, &mi, &se) != 6) {
        return 0;
    }
    tm_val.tm_year = y - 1900;
    tm_val.tm_mon = mo - 1;
    tm_val.tm_mday = d;
    tm_val.tm_hour = h;
    tm_val.tm_min = mi;
    tm_val.tm_sec = se;
    tm_val.tm_isdst = -1;

    std::string_view tail = std::string_view(ts).substr(19);
    if (!tail.empty() && (tail.front() == '.' || tail.front() == ',')) {
        size_t pos = 1;
        while (pos < tail.size() && std::isdigit(static_cast<unsigned char>(tail[pos]))) {
            ++pos;
        }
        tail = tail.substr(pos);
    }

    if (!tail.empty() && (tail.front() == 'Z' || tail.front() == 'z')) {
        tm_val.tm_isdst = 0;
        return timegm(&tm_val);
    }

    if (tail.size() >= 3 && (tail.front() == '+' || tail.front() == '-')) {
        const int sign = (tail.front() == '-') ? -1 : 1;
        int off_h = 0, off_m = 0;
        if (tail.size() >= 6 && tail[3] == ':') {
            std::sscanf(std::string(tail.substr(1, 5)).c_str(), "%2d:%2d", &off_h, &off_m);
        } else if (tail.size() >= 5) {
            std::sscanf(std::string(tail.substr(1, 4)).c_str(), "%2d%2d", &off_h, &off_m);
        } else {
            std::sscanf(std::string(tail.substr(1, 2)).c_str(), "%2d", &off_h);
        }
        tm_val.tm_isdst = 0;
        const std::time_t utc_base = timegm(&tm_val);
        if (utc_base < 0) return 0;
        return utc_base - static_cast<std::time_t>(sign * (off_h * 3600 + off_m * 60));
    }

    return std::mktime(&tm_val);
}

// Parses a thread-search date bound. Accepts "YYYY-MM-DD" (start of day
// 00:00:00Z when end_of_day is false, end of day 23:59:59Z when true) or a
// full ISO-8601 timestamp via parse_journal_iso_sec(). An empty input is
// treated as "unbounded" (returns true, sets epoch to 0); invalid non-empty
// input returns false.
static bool parse_search_bound(const std::string& bound, std::time_t& out_epoch, bool end_of_day) {
    const std::string t = trim_copy(bound);
    if (t.empty()) {
        out_epoch = 0;
        return true;
    }
    if (t.size() == 10 && t[4] == '-' && t[7] == '-') {
        auto is_digit = [](char c) { return c >= '0' && c <= '9'; };
        if (is_digit(t[0]) && is_digit(t[1]) && is_digit(t[2]) && is_digit(t[3]) &&
            is_digit(t[5]) && is_digit(t[6]) && is_digit(t[8]) && is_digit(t[9])) {
            const int y = (t[0] - '0') * 1000 + (t[1] - '0') * 100 + (t[2] - '0') * 10 + (t[3] - '0');
            const int mo = (t[5] - '0') * 10 + (t[6] - '0');
            const int d = (t[8] - '0') * 10 + (t[9] - '0');
            if (y > 0 && mo >= 1 && mo <= 12 && d >= 1 && d <= 31) {
                std::tm tv{};
                tv.tm_year = y - 1900;
                tv.tm_mon = mo - 1;
                tv.tm_mday = d;
                tv.tm_hour = end_of_day ? 23 : 0;
                tv.tm_min = end_of_day ? 59 : 0;
                tv.tm_sec = end_of_day ? 59 : 0;
                tv.tm_isdst = 0;
                const std::time_t e = timegm(&tv);
                if (e < 0) return false;
                std::tm rt{};
                if (gmtime_r(&e, &rt) == nullptr ||
                    rt.tm_year != y - 1900 || rt.tm_mon != mo - 1 || rt.tm_mday != d) {
                    return false;
                }
                out_epoch = e;
                return true;
            }
        }
        return false;
    }
    const std::time_t e = parse_journal_iso_sec(t);
    if (e <= 0) return false;
    out_epoch = e;
    return true;
}

std::vector<MemoryStore::ThreadSearchMatch> MemoryStore::search_threads(
    const std::string& query,
    const std::string& exclude_thread_id,
    size_t limit,
    const std::string& model_filter
) {
    return search_threads(query, exclude_thread_id, limit, model_filter, ThreadSearchOptions());
}

std::vector<MemoryStore::ThreadSearchMatch> MemoryStore::search_threads(
    const std::string& query,
    const std::string& exclude_thread_id,
    size_t limit,
    const std::string& model_filter,
    const ThreadSearchOptions& options
) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    std::vector<ThreadSearchMatch> out;
    if (limit == 0) limit = 10;

    std::string exclude_tid = trim_copy(exclude_thread_id);
    std::string exclude_filename = exclude_tid.empty() ? "" : resolve_thread_filename(exclude_tid);
    const std::string trimmed_model_filter = trim_copy(model_filter);
    const std::string target_model_key = trimmed_model_filter.empty()
        ? std::string()
        : model_key_for(trimmed_model_filter);

    // Parse date bounds once. Invalid bounds yield no results; the RPC layer
    // validates and reports a proper error before callers reach this point.
    std::time_t since_epoch = 0;
    std::time_t until_epoch = 0;
    if (!parse_search_bound(options.since, since_epoch, false)) return out;
    if (!parse_search_bound(options.until, until_epoch, true)) return out;
    const bool sort_recent = (trim_copy(options.sort) == "recent");
    auto in_date_range = [&](const std::string& updated_at, const std::string& created_at) {
        if (since_epoch == 0 && until_epoch == 0) return true;
        const std::string ts = !updated_at.empty() ? updated_at : created_at;
        const std::time_t e = parse_journal_iso_sec(ts);
        if (e <= 0) return false;
        if (since_epoch > 0 && e < since_epoch) return false;
        if (until_epoch > 0 && e > until_epoch) return false;
        return true;
    };

    auto all_threads = list_threads();

    std::string trimmed_q = trim_copy(query);
    if (trimmed_q.empty()) {
        for (const auto& th : all_threads) {
            if (!exclude_tid.empty() &&
                (th.id == exclude_tid || th.filename == exclude_tid || th.filename == exclude_filename)) {
                continue;
            }
            if (!in_date_range(th.updated_at, th.created_at)) continue;
            ThreadSearchMatch m;
            m.thread_id = th.id;
            m.filename = th.filename;
            m.timestamp = !th.updated_at.empty() ? th.updated_at : th.created_at;
            m.message_count = th.message_count;

            std::string raw;
            if (!read_file_text(th.path, raw)) {
                if (!target_model_key.empty()) continue;
            } else {
                try {
                    auto doc = json::parse(raw);
                    if (!target_model_key.empty()) {
                        const std::string thread_model = (doc.contains("model") && doc["model"].is_string())
                            ? doc["model"].get<std::string>()
                            : std::string();
                        if (model_key_for(thread_model) != target_model_key) {
                            continue;
                        }
                    }
                    auto msgs = extract_display_messages(doc);
                    m.message_count = msgs.size();
                    for (const auto& dm : msgs) {
                        if (dm.role == "user" && !dm.text.empty()) {
                            m.snippets.emplace_back(dm.index, "user: " + collapse_whitespace_snippet(dm.text, 140));
                            break;
                        }
                    }
                    if (m.snippets.empty() && !msgs.empty()) {
                        const auto& dm = msgs.front();
                        std::string preview = !dm.text.empty() ? dm.text : dm.tool_calls;
                        m.snippets.emplace_back(dm.index, dm.role + ": " + collapse_whitespace_snippet(preview, 140));
                    }
                } catch (...) {
                    if (!target_model_key.empty()) continue;
                }
            }
            out.push_back(std::move(m));
            if (!sort_recent && out.size() >= limit) break;
        }
        if (sort_recent) {
            std::stable_sort(out.begin(), out.end(), [](const ThreadSearchMatch& a, const ThreadSearchMatch& b) {
                const std::time_t ae = parse_journal_iso_sec(a.timestamp);
                const std::time_t be = parse_journal_iso_sec(b.timestamp);
                if (ae != be) return ae > be;
                return a.filename > b.filename;
            });
            if (out.size() > limit) out.resize(limit);
        }
        return out;
    }

    std::vector<std::string> query_terms = tokenize_unigrams(trimmed_q, true);
    if (query_terms.empty()) {
        query_terms = tokenize_unigrams(trimmed_q, false);
    }
    if (query_terms.empty()) return out;

    std::vector<std::string> unique_q;
    for (const auto& t : query_terms) {
        if (std::find(unique_q.begin(), unique_q.end(), t) == unique_q.end()) {
            unique_q.push_back(t);
        }
    }

    struct ThreadChunk {
        size_t thread_idx = 0;
        int msg_idx = 0;
        std::string snippet;
        std::vector<std::string> tokens;
        double weight = 1.0;
    };
    struct ThreadMeta {
        std::string id;
        std::string filename;
        std::string timestamp;
        size_t message_count = 0;
        std::time_t epoch = 0;
    };

    std::vector<ThreadMeta> metas;
    std::vector<ThreadChunk> chunks;

    for (const auto& th : all_threads) {
        if (!exclude_tid.empty() &&
            (th.id == exclude_tid || th.filename == exclude_tid || th.filename == exclude_filename)) {
            continue;
        }
        // Filter on dates before reading/scoring message bodies.
        if (!in_date_range(th.updated_at, th.created_at)) continue;
        std::string raw;
        if (!read_file_text(th.path, raw)) continue;
        try {
            auto doc = json::parse(raw);
            if (!target_model_key.empty()) {
                const std::string thread_model = (doc.contains("model") && doc["model"].is_string())
                    ? doc["model"].get<std::string>()
                    : std::string();
                if (model_key_for(thread_model) != target_model_key) {
                    continue;
                }
            }
            auto msgs = extract_display_messages(doc);
            if (msgs.empty()) continue;

            size_t t_idx = metas.size();
            ThreadMeta meta;
            meta.id = th.id;
            meta.filename = th.filename;
            meta.timestamp = doc.value("updated_at", doc.value("created_at", ""));
            if (meta.timestamp.empty()) {
                meta.timestamp = !th.updated_at.empty() ? th.updated_at : th.created_at;
            }
            meta.epoch = parse_journal_iso_sec(meta.timestamp);
            meta.message_count = msgs.size();
            metas.push_back(std::move(meta));

            for (const auto& dm : msgs) {
                std::string combined = dm.text;
                if (!dm.tool_calls.empty()) {
                    if (!combined.empty()) combined += "\n";
                    combined += dm.tool_calls;
                }
                if (combined.empty()) continue;
                auto toks = tokenize_unigrams(combined, true);
                if (toks.empty()) toks = tokenize_unigrams(combined, false);
                if (toks.empty()) continue;

                const double role_weight = (dm.role == "tool") ? 0.55 : 1.0;
                std::string snip = dm.role + ": " + collapse_whitespace_snippet(combined, 180);
                chunks.push_back(ThreadChunk{t_idx, dm.index, std::move(snip), std::move(toks), role_weight});
            }
        } catch (...) {
            continue;
        }
    }

    if (chunks.empty()) return out;

    const double N = static_cast<double>(chunks.size());
    double total_dl = 0.0;
    for (const auto& c : chunks) total_dl += static_cast<double>(c.tokens.size());
    const double avgdl = std::max(1.0, total_dl / N);

    std::vector<int> df(unique_q.size(), 0);
    for (const auto& c : chunks) {
        for (size_t qi = 0; qi < unique_q.size(); ++qi) {
            if (std::find(c.tokens.begin(), c.tokens.end(), unique_q[qi]) != c.tokens.end()) {
                ++df[qi];
            }
        }
    }

    constexpr double k1 = 1.5;
    constexpr double b = 0.75;
    std::vector<double> idf(unique_q.size(), 0.0);
    for (size_t qi = 0; qi < unique_q.size(); ++qi) {
        if (df[qi] > 0) {
            idf[qi] = std::log((N - static_cast<double>(df[qi]) + 0.5) /
                               (static_cast<double>(df[qi]) + 0.5) + 1.0);
        }
    }

    struct ScoredChunk {
        size_t thread_idx;
        int msg_idx;
        double score;
        std::string snippet;
    };
    std::vector<ScoredChunk> scored;
    for (const auto& c : chunks) {
        double score = 0.0;
        const double dl = static_cast<double>(c.tokens.size());
        for (size_t qi = 0; qi < unique_q.size(); ++qi) {
            if (idf[qi] <= 0.0) continue;
            int tf = 0;
            for (const auto& tok : c.tokens) {
                if (tok == unique_q[qi]) ++tf;
            }
            if (tf == 0) continue;
            const double tf_d = static_cast<double>(tf);
            const double num = tf_d * (k1 + 1.0);
            const double den = tf_d + k1 * (1.0 - b + b * (dl / avgdl));
            score += idf[qi] * (num / den);
        }
        if (score > 0.0) {
            scored.push_back(ScoredChunk{c.thread_idx, c.msg_idx, score * c.weight, c.snippet});
        }
    }

    std::stable_sort(scored.begin(), scored.end(), [](const ScoredChunk& a, const ScoredChunk& c_b) {
        return a.score > c_b.score;
    });

    std::vector<size_t> thread_order;
    std::vector<ThreadSearchMatch> grouped(metas.size());
    std::vector<bool> seen(metas.size(), false);
    for (const auto& sc : scored) {
        if (!seen[sc.thread_idx]) {
            seen[sc.thread_idx] = true;
            thread_order.push_back(sc.thread_idx);
            grouped[sc.thread_idx].thread_id = metas[sc.thread_idx].id;
            grouped[sc.thread_idx].filename = metas[sc.thread_idx].filename;
            grouped[sc.thread_idx].timestamp = metas[sc.thread_idx].timestamp;
            grouped[sc.thread_idx].message_count = metas[sc.thread_idx].message_count;
            grouped[sc.thread_idx].score = sc.score;
        }
        if (grouped[sc.thread_idx].snippets.size() < 3) {
            grouped[sc.thread_idx].snippets.emplace_back(sc.msg_idx, sc.snippet);
        }
    }

    if (sort_recent) {
        // Newest-first by parsed epoch seconds; snippets/scores stay attached.
        std::stable_sort(thread_order.begin(), thread_order.end(), [&](size_t a, size_t b) {
            if (metas[a].epoch != metas[b].epoch) return metas[a].epoch > metas[b].epoch;
            return metas[a].filename > metas[b].filename;
        });
    } else {
        // Mild recency boost so a fresh thread is not buried under slightly
        // higher-TF older threads: score *= 1 + 0.25 / (1 + age_days / 30).
        const std::time_t now = std::time(nullptr);
        for (const auto& idx : thread_order) {
            if (metas[idx].epoch <= 0) continue;
            double age_days = std::difftime(now, metas[idx].epoch) / 86400.0;
            if (age_days < 0.0) age_days = 0.0;
            const double freshness = 1.0 / (1.0 + age_days / 30.0);
            grouped[idx].score *= (1.0 + 0.25 * freshness);
        }
        std::stable_sort(thread_order.begin(), thread_order.end(), [&](size_t a, size_t b) {
            if (grouped[a].score != grouped[b].score) return grouped[a].score > grouped[b].score;
            return metas[a].epoch > metas[b].epoch;
        });
    }

    for (size_t idx : thread_order) {
        out.push_back(std::move(grouped[idx]));
        if (out.size() >= limit) break;
    }
    return out;
}

std::string MemoryStore::format_thread(
    const std::string& thread_id_or_filename,
    const std::string& section
) {
    json doc;
    if (!load_thread(thread_id_or_filename, doc)) {
        return "";
    }

    const std::string tid = doc.value("id", thread_id_or_filename);
    const std::string created_at = doc.value("created_at", "");
    const std::string updated_at = doc.value("updated_at", "");
    const std::string model = doc.value("model", "");
    const std::string workspace = doc.value("workspace_dir", "");
    std::string compaction_summary;
    if (doc.contains("compaction") && doc["compaction"].is_object()) {
        compaction_summary = trim_copy(doc["compaction"].value("summary", ""));
    }

    auto msgs = extract_display_messages(doc);
    const int total = static_cast<int>(msgs.size());

    std::ostringstream hdr;
    hdr << "Thread: " << tid;
    if (!created_at.empty()) hdr << " | Created: " << created_at;
    if (!updated_at.empty() && updated_at != created_at) hdr << " | Updated: " << updated_at;
    if (!model.empty()) hdr << " | Model: " << model;
    hdr << " | Messages: " << total << "\n";
    if (!workspace.empty()) hdr << "Workspace: " << workspace << "\n";

    if (total == 0) {
        return hdr.str() + "(no messages in thread)\n";
    }

    std::string sec = trim_copy(section);
    std::string sec_lower = sec;
    for (char& c : sec_lower) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }

    constexpr size_t kMaxTotalChars = 8000;
    constexpr size_t kAutoFullMaxChars = 5000;
    constexpr int kAutoFullMaxMessages = 10;

    auto format_range = [&](int start_idx, int end_idx, bool single_msg_mode) -> std::string {
        start_idx = std::max(1, start_idx);
        end_idx = std::min(total, end_idx);
        if (start_idx > end_idx) {
            return hdr.str() + "(empty section: thread has " + std::to_string(total) + " messages)\n";
        }
        std::ostringstream out;
        out << hdr.str();
        out << "Showing messages #" << start_idx << "-#" << end_idx << " of " << total << ":\n\n";

        const size_t msg_cap = single_msg_mode ? 6000 : 1500;
        const size_t tool_cap = single_msg_mode ? 6000 : 400;

        for (int i = start_idx; i <= end_idx; ++i) {
            const auto& dm = msgs[static_cast<size_t>(i - 1)];
            std::ostringstream block;
            block << "[#" << dm.index << "] " << dm.role << ":\n";
            std::string body = dm.text;
            if (!dm.tool_calls.empty()) {
                if (!body.empty()) body += "\n";
                body += dm.tool_calls;
            }
            if (body.empty()) {
                body = "(empty)";
            }
            const size_t cap = (dm.role == "tool") ? tool_cap : msg_cap;
            if (body.size() > cap) {
                size_t omitted = body.size() - cap;
                body = truncate_utf8_snippet(body, cap) +
                       "\n... [truncated " + std::to_string(omitted) + " bytes" +
                       (single_msg_mode ? "" : ("; pass section=\"" + std::to_string(dm.index) + "\" for more")) +
                       "]";
            }
            block << body << "\n\n";

            std::string block_str = block.str();
            if (i > start_idx && static_cast<size_t>(out.tellp()) + block_str.size() > kMaxTotalChars) {
                out << "[Stopped at #" << (i - 1) << " of #" << end_idx
                    << " to stay within context budget; pass section=\"" << i << "-" << end_idx
                    << "\" to continue.]\n";
                break;
            }
            out << block_str;
        }
        return out.str();
    };

    auto format_overview = [&]() -> std::string {
        std::ostringstream out;
        out << hdr.str();
        if (!compaction_summary.empty()) {
            out << "Compaction summary: " << collapse_whitespace_snippet(compaction_summary, 400) << "\n";
        }
        out << "\nOutline (" << total << " messages):\n";
        auto emit_line = [&](const ThreadDisplayMessage& dm) {
            std::string preview = !dm.text.empty() ? dm.text : dm.tool_calls;
            if (preview.empty()) preview = "(empty)";
            out << "- [#" << dm.index << "] " << dm.role << ": "
                << collapse_whitespace_snippet(preview, 130) << "\n";
        };
        if (total <= 30) {
            for (const auto& dm : msgs) {
                emit_line(dm);
            }
        } else {
            for (int i = 0; i < 12; ++i) {
                emit_line(msgs[static_cast<size_t>(i)]);
            }
            out << "... (" << (total - 24) << " middle messages omitted) ...\n";
            for (int i = total - 12; i < total; ++i) {
                emit_line(msgs[static_cast<size_t>(i)]);
            }
        }
        out << "\nUse memory.read_thread(\"" << tid << "\", section=\"1-10\") for a range, "
            << "section=\"tail\" for the latest messages, or section=\"<idx>\" for a single message.\n";
        return out.str();
    };

    if (sec_lower.empty() || sec_lower == "auto") {
        if (total <= kAutoFullMaxMessages) {
            std::string full = format_range(1, total, false);
            if (full.size() <= kAutoFullMaxChars) {
                return full;
            }
        }
        return format_overview();
    }
    if (sec_lower == "overview" || sec_lower == "toc" || sec_lower == "index") {
        return format_overview();
    }
    if (sec_lower == "compaction" || sec_lower == "summary") {
        if (compaction_summary.empty()) {
            return hdr.str() + "(no compaction summary in this thread)\n";
        }
        std::string s = compaction_summary;
        if (s.size() > kMaxTotalChars) {
            s = truncate_utf8_snippet(s, kMaxTotalChars) + "\n... [truncated]";
        }
        return hdr.str() + "\nCompaction summary:\n" + s + "\n";
    }
    if (sec_lower == "head" || sec_lower == "start") {
        return format_range(1, std::min(total, 10), false);
    }
    if (sec_lower == "tail" || sec_lower == "end" || sec_lower == "latest") {
        return format_range(std::max(1, total - 9), total, false);
    }
    if (sec_lower == "all" || sec_lower == "full") {
        return format_range(1, total, false);
    }

    int single_idx = 0;
    if (parse_positive_int(sec, single_idx)) {
        if (single_idx > total) {
            return hdr.str() + "(Message #" + std::to_string(single_idx) + " out of range; thread has " +
                   std::to_string(total) + " messages)\n";
        }
        return format_range(single_idx, single_idx, true);
    }

    size_t sep = sec.find_first_of("-:");
    if (sep != std::string::npos) {
        int s_idx = 0;
        int e_idx = 0;
        if (parse_positive_int(sec.substr(0, sep), s_idx) &&
            parse_positive_int(sec.substr(sep + 1), e_idx)) {
            if (s_idx > e_idx) std::swap(s_idx, e_idx);
            if (s_idx > total) {
                return hdr.str() + "(Range #" + std::to_string(s_idx) + "-#" + std::to_string(e_idx) +
                       " out of range; thread has " + std::to_string(total) + " messages)\n";
            }
            return format_range(s_idx, e_idx, false);
        }
    }

    return "Error: invalid section '" + sec +
           "'. Expected None/'overview', 'head', 'tail', 'compaction', '<idx>', or '<start>-<end>'.";
}

static std::filesystem::path archived_threads_dir(const std::string& threads_dir) {
    return std::filesystem::path(threads_dir).parent_path() / "archive" / "threads";
}

// Resolve and read a thread doc from any thread directory (active or archive).
static bool try_load_thread_from_dir(const std::filesystem::path& dir, const std::string& query, nlohmann::json& out) {
    if (query.empty() || !std::filesystem::exists(dir)) return false;
    std::filesystem::path direct = dir / std::filesystem::path(query).filename();
    std::filesystem::path resolved = dir / resolve_thread_filename(query);
    std::string raw;
    if (std::filesystem::exists(direct) && read_file_text(direct.string(), raw)) {
        // loaded via direct filename
    } else if (std::filesystem::exists(resolved) && read_file_text(resolved.string(), raw)) {
        // loaded via resolved thread_<slug>.json
    } else {
        std::string q = trim_copy(query);
        if (q.empty()) return false;
        std::vector<std::filesystem::path> matches;
        std::error_code ec;
        for (const auto& entry : std::filesystem::directory_iterator(dir, ec)) {
            if (!entry.is_regular_file() || entry.path().extension() != ".json") continue;
            std::string stem = entry.path().stem().string();
            std::string id = stem.rfind("thread_", 0) == 0 ? stem.substr(7) : stem;
            if (id == q || stem == q) {
                matches.clear();
                matches.push_back(entry.path());
                break;
            }
            if (id.find(q) != std::string::npos || stem.find(q) != std::string::npos) {
                matches.push_back(entry.path());
            }
        }
        if (matches.size() != 1 || !read_file_text(matches[0].string(), raw)) return false;
    }
    try {
        auto parsed = nlohmann::json::parse(raw);
        if (!parsed.is_object()) return false;
        out = std::move(parsed);
        return true;
    } catch (...) {
        return false;
    }
}

// resolve_thread_filename defined above MemoryStore::search

std::string MemoryStore::save_thread(
    const std::string& thread_id,
    const std::string& created_at,
    const std::vector<nlohmann::json>& messages,
    const std::string& model,
    const std::string& workspace_dir,
    const nlohmann::json& compaction,
    const std::string& session_start_time,
    const std::vector<nlohmann::json>& compaction_marks,
    const std::string& title
) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (messages.empty()) return "";

    std::string id = trim_copy(thread_id);
    if (id.empty()) {
        id = generate_thread_id();
    }
    std::string filename = resolve_thread_filename(id);
    fs::path path = fs::path(threads_dir_) / filename;

    std::string created = trim_copy(created_at);
    if (created.empty()) {
        created = utc_iso_now();
    }
    std::string updated = utc_iso_now();

    json doc = {
        {"id", id},
        {"created_at", created},
        {"updated_at", updated},
        {"model", model},
        {"message_count", messages.size()},
        {"messages", messages}
    };
    const std::string clean_title = trim_copy(title);
    if (!clean_title.empty()) {
        doc["title"] = clean_title;
    }
    if (!workspace_dir.empty()) {
        doc["workspace_dir"] = workspace_dir;
    }
    if (!session_start_time.empty()) {
        doc["session_start_time"] = session_start_time;
    }
    // Dual-write: "compactions" is the display history (TUI markers);
    // "compaction" mirrors the latest checkpoint for resume/rollback readers.
    if (!compaction_marks.empty()) {
        json marks_arr = json::array();
        for (const auto& m : compaction_marks) {
            if (!m.is_object() || !m.contains("summary") || !m["summary"].is_string()
                || m["summary"].get<std::string>().empty()) continue;
            marks_arr.push_back(m);
        }
        if (!marks_arr.empty()) {
            doc["compactions"] = marks_arr;
            doc["compaction"] = marks_arr.back();
        }
    }
    if (compaction.is_object() && compaction.contains("summary") &&
        compaction["summary"].is_string() && !compaction["summary"].get<std::string>().empty()) {
        doc["compaction"] = compaction;
    }

    try {
        fs::create_directories(threads_dir_);
    } catch (...) {
        return "";
    }
    if (!write_file_atomic(path.string(), doc.dump(2, ' ', false, json::error_handler_t::replace) + "\n")) {
        return "";
    }

    // LRU promotion: saving a thread un-archives any archived copy of it.
    {
        std::error_code pec;
        fs::remove(archived_threads_dir(threads_dir_) / filename, pec);
    }

    // Throttled deterministic retention sweep (at most once per hour per store).
    const std::time_t now_s = std::time(nullptr);
    if (now_s - last_retention_sweep_ >= 3600) {
        last_retention_sweep_ = now_s;
        enforce_thread_retention(id);
    }

    return path.string();
}

bool MemoryStore::rename_thread(const std::string& thread_id_or_filename, const std::string& title) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    const std::string resolved = resolve_thread_filename(thread_id_or_filename);
    if (resolved.empty()) return false;
    const fs::path path = fs::path(threads_dir_) / resolved;
    std::error_code ec;
    if (!fs::is_regular_file(path, ec)) return false;
    json doc;
    try {
        std::ifstream in(path);
        if (!in.is_open()) return false;
        in >> doc;
    } catch (...) {
        return false;
    }
    if (!doc.is_object()) return false;
    const std::string clean = trim_copy(title);
    if (clean.empty()) {
        doc.erase("title");
    } else {
        doc["title"] = clean;
    }
    return write_file_atomic(path.string(), doc.dump(2, ' ', false, json::error_handler_t::replace) + "\n");
}

bool MemoryStore::load_thread(const std::string& thread_id_or_filename, nlohmann::json& out_thread) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (try_load_thread_from_dir(fs::path(threads_dir_), thread_id_or_filename, out_thread)) {
        return true;
    }
    // Archived threads stay resumable: fall back to the archive directory.
    return try_load_thread_from_dir(archived_threads_dir(threads_dir_), thread_id_or_filename, out_thread);
}

std::vector<ThreadInfo> MemoryStore::list_threads() {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    std::vector<ThreadInfo> threads;
    try {
        if (!fs::exists(threads_dir_)) return threads;
        std::vector<fs::path> json_files;
        for (const auto& entry : fs::directory_iterator(threads_dir_)) {
            if (entry.is_regular_file() && entry.path().extension() == ".json") {
                json_files.push_back(entry.path());
            }
        }
        std::sort(json_files.begin(), json_files.end(), std::greater<fs::path>());
        std::unordered_set<std::string> seen_names;
        for (const auto& p : json_files) {
            const std::string name = p.filename().string();
            seen_names.insert(name);
            ThreadInfo info;
            info.filename = name;
            info.path = p.string();
            info.id = p.stem().string();
            if (info.id.rfind("thread_", 0) == 0) {
                info.id = info.id.substr(7);
            }
            // Stat the file: an unchanged (mtime_ns, size) pair means the
            // cached metadata is still valid, so we skip reading + parsing.
            std::error_code ec;
            const auto size = fs::file_size(p, ec);
            std::int64_t mtime_ns = 0;
            bool have_stat = false;
            if (!ec) {
                const auto lwt = fs::last_write_time(p, ec);
                if (!ec) {
                    mtime_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
                        lwt.time_since_epoch()).count();
                    have_stat = true;
                }
            }
            const auto cached_it = have_stat ? thread_meta_cache_.find(name)
                                             : thread_meta_cache_.end();
            if (cached_it != thread_meta_cache_.end() &&
                cached_it->second.mtime_ns == mtime_ns &&
                cached_it->second.size == size) {
                info.id = cached_it->second.id;
                info.created_at = cached_it->second.created_at;
                info.updated_at = cached_it->second.updated_at;
                info.message_count = cached_it->second.message_count;
            } else {
                std::string raw;
                if (read_file_text(p.string(), raw)) {
                    try {
                        auto doc = json::parse(raw);
                        if (doc.is_object()) {
                            if (doc.contains("id") && doc["id"].is_string()) {
                                info.id = doc["id"].get<std::string>();
                            }
                            info.created_at = doc.value("created_at", "");
                            info.updated_at = doc.value("updated_at", "");
                            if (doc.contains("messages") && doc["messages"].is_array()) {
                                info.message_count = doc["messages"].size();
                            } else {
                                info.message_count = doc.value("message_count", size_t{0});
                            }
                        }
                    } catch (...) {}
                }
                if (have_stat) {
                    ThreadMetaCacheEntry& e = thread_meta_cache_[name];
                    e.mtime_ns = mtime_ns;
                    e.size = size;
                    e.id = info.id;
                    e.created_at = info.created_at;
                    e.updated_at = info.updated_at;
                    e.message_count = info.message_count;
                }
            }
            threads.push_back(std::move(info));
        }
        // Evict cache entries for files that disappeared.
        for (auto it = thread_meta_cache_.begin(); it != thread_meta_cache_.end();) {
            if (seen_names.count(it->first) == 0) {
                it = thread_meta_cache_.erase(it);
            } else {
                ++it;
            }
        }
        std::sort(threads.begin(), threads.end(), [](const ThreadInfo& a, const ThreadInfo& b) {
            // Compare parsed epoch seconds first so mixed timezone offsets
            // (e.g. "+05:30" vs "Z") sort chronologically, not lexicographically.
            const std::time_t ae = parse_journal_iso_sec(a.updated_at);
            const std::time_t be = parse_journal_iso_sec(b.updated_at);
            if (ae != be) return ae > be;
            if (a.updated_at != b.updated_at) return a.updated_at > b.updated_at;
            return a.filename > b.filename;
        });
    } catch (...) {}
    return threads;
}

bool MemoryStore::archive_thread(const std::string& thread_id_or_path, std::string* out_archived_path) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    std::string q = trim_copy(thread_id_or_path);
    if (q.empty()) return false;

    fs::path src;
    fs::path candidate = fs::path(threads_dir_) / fs::path(q).filename();
    if (fs::exists(candidate) && fs::is_regular_file(candidate)) {
        src = candidate;
    } else {
        fs::path resolved = fs::path(threads_dir_) / resolve_thread_filename(q);
        if (fs::exists(resolved) && fs::is_regular_file(resolved)) {
            src = resolved;
        } else {
            for (const auto& t : list_threads()) {
                if (t.id == q || t.filename == q || t.path == q) {
                    src = t.path;
                    break;
                }
            }
        }
    }
    if (src.empty() || !fs::exists(src)) return false;

    std::error_code ec;
    fs::path dest_dir = fs::path(threads_dir_).parent_path() / "archive" / "threads";
    fs::create_directories(dest_dir, ec);
    if (ec) return false;

    fs::path dest = dest_dir / src.filename();
    fs::rename(src, dest, ec);
    if (ec) return false;

    if (out_archived_path) {
        *out_archived_path = dest.string();
    }
    return true;
}

bool MemoryStore::unarchive_thread(const std::string& thread_id_or_path) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    std::string q = trim_copy(thread_id_or_path);
    if (q.empty()) return false;
    fs::path dir = archived_threads_dir(threads_dir_);
    std::error_code ec;
    if (!fs::exists(dir)) return false;

    // Direct or resolved filename first.
    for (const auto& cand : {dir / fs::path(q).filename(), dir / resolve_thread_filename(q)}) {
        if (fs::is_regular_file(cand, ec)) {
            fs::rename(cand, fs::path(threads_dir_) / cand.filename(), ec);
            return !ec;
        }
    }

    // Otherwise match by id/filename substring; require a unique hit.
    std::vector<fs::path> matches;
    for (const auto& entry : fs::directory_iterator(dir, ec)) {
        if (!entry.is_regular_file() || entry.path().extension() != ".json") continue;
        std::string stem = entry.path().stem().string();
        std::string id = stem.rfind("thread_", 0) == 0 ? stem.substr(7) : stem;
        if (id == q || stem == q) {
            matches.clear();
            matches.push_back(entry.path());
            break;
        }
        if (id.find(q) != std::string::npos || stem.find(q) != std::string::npos) {
            matches.push_back(entry.path());
        }
    }
    if (matches.size() != 1) return false;
    fs::rename(matches[0], fs::path(threads_dir_) / matches[0].filename(), ec);
    return !ec;
}

std::time_t MemoryStore::load_last_triggered_slot() {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    std::string raw;
    if (!read_file_text(dream_state_file_, raw)) {
        return 0;
    }
    try {
        auto j = json::parse(raw);
        if (j.is_object() && j.contains("last_triggered_slot") && j["last_triggered_slot"].is_number_integer()) {
            return static_cast<std::time_t>(j["last_triggered_slot"].get<long long>());
        }
    } catch (...) {}
    return 0;
}

void MemoryStore::save_last_triggered_slot(std::time_t slot_epoch, std::time_t dream_epoch) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    init_model_filesystem();
    json j = {
        {"last_triggered_slot", static_cast<long long>(slot_epoch)},
        {"last_dream_epoch", static_cast<long long>(dream_epoch)},
        {"last_dream_utc", utc_iso_now(dream_epoch)}
    };
    write_file_atomic(dream_state_file_, j.dump(2) + "\n");
}

std::time_t MemoryStore::load_last_dream_epoch() {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    std::string raw;
    if (!read_file_text(dream_state_file_, raw)) {
        return 0;
    }
    try {
        auto j = json::parse(raw);
        if (j.is_object() && j.contains("last_dream_epoch") && j["last_dream_epoch"].is_number_integer()) {
            return static_cast<std::time_t>(j["last_dream_epoch"].get<long long>());
        }
    } catch (...) {}
    return 0;
}

bool MemoryStore::has_journal_since(std::time_t epoch) {
    auto entries = get_active_journal();
    if (entries.empty()) return false;
    if (epoch <= 0) return true;
    for (const auto& e : entries) {
        if (parse_journal_iso_sec(e.timestamp) > epoch) {
            return true;
        }
    }
    return false;
}

void MemoryStore::touch_activity(const std::string& client_id, std::time_t now) {
    if (client_id.empty()) return;
    if (now == 0) now = std::time(nullptr);
    std::lock_guard<std::recursive_mutex> lock(mutex_);

    const std::string lock_path = activity_state_file_ + ".lock";
    int lfd = ::open(lock_path.c_str(), O_CREAT | O_RDWR, 0644);
    if (lfd >= 0) {
        ::flock(lfd, LOCK_EX);
    }

    json j = json::object();
    std::string raw;
    if (read_file_text(activity_state_file_, raw)) {
        try {
            auto parsed = json::parse(raw);
            if (parsed.is_object()) j = std::move(parsed);
        } catch (...) {}
    }
    if (!j.contains("clients") || !j["clients"].is_object()) {
        j["clients"] = json::object();
    }
    j["clients"][client_id] = static_cast<long long>(now);
    write_file_atomic(activity_state_file_, j.dump(2) + "\n");

    if (lfd >= 0) {
        ::flock(lfd, LOCK_UN);
        ::close(lfd);
    }
}

bool MemoryStore::all_clients_inactive_for(int min_idle_sec, std::time_t now) {
    if (now == 0) now = std::time(nullptr);
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    std::string raw;
    if (!read_file_text(activity_state_file_, raw)) {
        return true;
    }
    try {
        auto j = json::parse(raw);
        if (!j.is_object() || !j.contains("clients") || !j["clients"].is_object()) {
            return true;
        }
        const auto& clients = j["clients"];
        for (auto it = clients.begin(); it != clients.end(); ++it) {
            if (!it.value().is_number_integer()) continue;
            const std::time_t last_ep = static_cast<std::time_t>(it.value().get<long long>());
            if (now - last_ep < min_idle_sec) {
                return false;
            }
        }
    } catch (...) {
        return true;
    }
    return true;
}

namespace {

bool is_pid_alive(long pid) {
    if (pid <= 0) {
        return true;
    }
    if (::kill(static_cast<pid_t>(pid), 0) == 0) {
        return true;
    }
    return errno != ESRCH;
}

std::string active_session_key(const ActiveSessionInfo& info) {
    if (info.client == "watch_agent" && !info.thread_id.empty()) {
        return "watch_agent:" + info.thread_id;
    }
    if (!info.client.empty()) {
        return std::to_string(info.pid) + ":" + info.client;
    }
    return std::to_string(info.pid);
}

std::string thread_inbox_path(const std::string& threads_dir, const std::string& thread_id) {
    if (threads_dir.empty() || thread_id.empty()) {
        return "";
    }
    return (fs::path(threads_dir) / (".inbox_" + MemoryStore::sanitize_slug(thread_id) + ".jsonl")).string();
}

} // namespace

void MemoryStore::register_active_session(const ActiveSessionInfo& info) {
    if (active_sessions_file_.empty()) {
        return;
    }
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    try {
        fs::create_directories(fs::path(active_sessions_file_).parent_path());
    } catch (...) {}

    const std::string lock_path = active_sessions_file_ + ".lock";
    int lfd = ::open(lock_path.c_str(), O_CREAT | O_RDWR, 0644);
    if (lfd >= 0) {
        ::flock(lfd, LOCK_EX);
    }

    json j = json::object();
    std::string raw;
    if (read_file_text(active_sessions_file_, raw)) {
        try {
            auto parsed = json::parse(raw);
            if (parsed.is_object()) {
                j = std::move(parsed);
            }
        } catch (...) {}
    }
    if (!j.contains("sessions") || !j["sessions"].is_object()) {
        j["sessions"] = json::object();
    }

    auto& sessions = j["sessions"];
    for (auto it = sessions.begin(); it != sessions.end();) {
        if (!it.value().is_object() || !is_pid_alive(it.value().value("pid", 0L))) {
            it = sessions.erase(it);
        } else {
            ++it;
        }
    }

    const int64_t ts = info.updated_at > 0 ? info.updated_at : static_cast<int64_t>(std::time(nullptr));
    sessions[active_session_key(info)] = {
        {"pid", info.pid},
        {"client", info.client},
        {"thread_id", info.thread_id},
        {"busy", info.busy},
        {"outbox_capable", info.outbox_capable},
        {"updated_at", ts},
        {"state", info.state},
        {"detail", info.detail}
    };
    write_file_atomic(active_sessions_file_, j.dump(2) + "\n");

    if (lfd >= 0) {
        ::flock(lfd, LOCK_UN);
        ::close(lfd);
    }
}

void MemoryStore::unregister_active_session(long pid, const std::string& client, const std::string& thread_id) {
    if (active_sessions_file_.empty()) {
        return;
    }
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    const std::string lock_path = active_sessions_file_ + ".lock";
    int lfd = ::open(lock_path.c_str(), O_CREAT | O_RDWR, 0644);
    if (lfd >= 0) {
        ::flock(lfd, LOCK_EX);
    }

    json j = json::object();
    std::string raw;
    if (read_file_text(active_sessions_file_, raw)) {
        try {
            auto parsed = json::parse(raw);
            if (parsed.is_object()) {
                j = std::move(parsed);
            }
        } catch (...) {}
    }
    if (j.contains("sessions") && j["sessions"].is_object()) {
        auto& sessions = j["sessions"];
        for (auto it = sessions.begin(); it != sessions.end();) {
            const bool dead = !it.value().is_object() || !is_pid_alive(it.value().value("pid", 0L));
            bool match = false;
            if (!dead) {
                const long spid = it.value().value("pid", 0L);
                const std::string sclient = it.value().value("client", "");
                const std::string stid = it.value().value("thread_id", "");
                if (spid == pid &&
                    (client.empty() || sclient == client) &&
                    (thread_id.empty() || stid == thread_id)) {
                    match = true;
                }
            }
            if (dead || match) {
                it = sessions.erase(it);
            } else {
                ++it;
            }
        }
        write_file_atomic(active_sessions_file_, j.dump(2) + "\n");
    }

    if (lfd >= 0) {
        ::flock(lfd, LOCK_UN);
        ::close(lfd);
    }
}

std::vector<ActiveSessionInfo> MemoryStore::list_active_sessions(bool prune_dead) {
    std::vector<ActiveSessionInfo> out;
    if (active_sessions_file_.empty()) {
        return out;
    }
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    const std::string lock_path = active_sessions_file_ + ".lock";
    int lfd = ::open(lock_path.c_str(), O_CREAT | O_RDWR, 0644);
    if (lfd >= 0) {
        ::flock(lfd, LOCK_EX);
    }

    std::string raw;
    if (read_file_text(active_sessions_file_, raw)) {
        try {
            auto j = json::parse(raw);
            if (j.is_object() && j.contains("sessions") && j["sessions"].is_object()) {
                bool modified = false;
                auto& sessions = j["sessions"];
                for (auto it = sessions.begin(); it != sessions.end();) {
                    if (!it.value().is_object()) {
                        if (prune_dead) {
                            it = sessions.erase(it);
                            modified = true;
                        } else {
                            ++it;
                        }
                        continue;
                    }
                    const long spid = it.value().value("pid", 0L);
                    if (prune_dead && !is_pid_alive(spid)) {
                        it = sessions.erase(it);
                        modified = true;
                        continue;
                    }
                    ActiveSessionInfo info;
                    info.pid = spid;
                    info.client = it.value().value("client", "");
                    info.thread_id = it.value().value("thread_id", "");
                    info.busy = it.value().value("busy", false);
                    info.outbox_capable = it.value().value("outbox_capable", false);
                    info.updated_at = it.value().value("updated_at", int64_t{0});
                    info.state = it.value().value("state", "");
                    info.detail = it.value().value("detail", "");
                    out.push_back(std::move(info));
                    ++it;
                }
                if (modified) {
                    write_file_atomic(active_sessions_file_, j.dump(2) + "\n");
                }
            }
        } catch (...) {}
    }

    if (lfd >= 0) {
        ::flock(lfd, LOCK_UN);
        ::close(lfd);
    }

    std::sort(out.begin(), out.end(), [](const ActiveSessionInfo& a, const ActiveSessionInfo& b) {
        if (a.busy != b.busy) return a.busy > b.busy;
        return a.updated_at > b.updated_at;
    });
    return out;
}

MemoryStore::ThreadRetentionStats MemoryStore::enforce_thread_retention(const std::string& exclude_id) {
    ThreadRetentionStats stats;
    if (retention_archive_after_days_ <= 0) return stats;
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    std::error_code ec;
    if (!fs::exists(threads_dir_)) return stats;

    const std::string excl = trim_copy(exclude_id);
    const std::string excl_file = excl.empty() ? std::string() : resolve_thread_filename(excl);
    constexpr long kDaySec = 86400;
    const std::time_t now_s = std::time(nullptr);

    for (const auto& entry : fs::directory_iterator(threads_dir_, ec)) {
        if (!entry.is_regular_file() || entry.path().extension() != ".json") continue;
        const std::string fname = entry.path().filename().string();
        const std::string stem = entry.path().stem().string();
        const std::string id = stem.rfind("thread_", 0) == 0 ? stem.substr(7) : stem;
        if (!excl.empty() && (id == excl || fname == excl || fname == excl_file)) continue;

        std::string raw;
        if (!read_file_text(entry.path().string(), raw)) continue;
        json doc;
        try {
            doc = json::parse(raw);
        } catch (...) {
            continue;
        }
        if (!doc.is_object()) continue;

        std::time_t last = parse_journal_iso_sec(doc.value("updated_at", ""));
        if (last == 0) last = parse_journal_iso_sec(doc.value("created_at", ""));
        if (last == 0) continue; // unknown age: leave untouched
        const long inactive_days = static_cast<long>((now_s - last) / kDaySec);
        if (inactive_days <= retention_archive_after_days_) continue;

        int msg_count = -1;
        if (doc.contains("message_count") && doc["message_count"].is_number_integer()) {
            msg_count = doc["message_count"].get<int>();
        } else if (doc.contains("messages") && doc["messages"].is_array()) {
            msg_count = static_cast<int>(doc["messages"].size());
        }

        // Never orphan pending system events for a thread.
        const std::string inbox = thread_inbox_path(threads_dir_, id);
        if (!inbox.empty()) {
            std::string content;
            if (fs::exists(inbox) && read_file_text(inbox, content) && !trim_copy(content).empty()) {
                continue;
            }
        }

        const bool delete_it = retention_delete_below_messages_ > 0 && msg_count >= 0 &&
                               msg_count < retention_delete_below_messages_;
        if (delete_it) {
            fs::remove(entry.path(), ec);
            if (ec) continue;
            if (!inbox.empty()) {
                fs::remove(inbox, ec);
                fs::remove(inbox + ".lock", ec);
            }
            stats.deleted++;
            continue;
        }

        fs::path dest_dir = archived_threads_dir(threads_dir_);
        fs::create_directories(dest_dir, ec);
        if (ec) continue;
        fs::rename(entry.path(), dest_dir / fname, ec);
        if (ec) continue;
        if (!inbox.empty()) {
            fs::remove(inbox, ec);
            fs::remove(inbox + ".lock", ec);
        }
        stats.archived++;
    }
    return stats;
}

bool MemoryStore::enqueue_thread_system_event(const std::string& thread_id, const std::string& event_text) {
    if (thread_id.empty() || event_text.empty()) {
        return false;
    }
    const std::string path = thread_inbox_path(threads_dir_, thread_id);
    if (path.empty()) {
        return false;
    }
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    try {
        fs::create_directories(threads_dir_);
    } catch (...) {
        return false;
    }
    const std::string lock_path = path + ".lock";
    int lfd = ::open(lock_path.c_str(), O_CREAT | O_RDWR, 0644);
    if (lfd >= 0) {
        ::flock(lfd, LOCK_EX);
    }
    bool ok = false;
    {
        std::ofstream ofs(path, std::ios::app);
        if (ofs.is_open()) {
            json row = {
                {"ts", static_cast<int64_t>(std::time(nullptr))},
                {"text", event_text}
            };
            ofs << row.dump(-1, ' ', false, json::error_handler_t::replace) << "\n";
            ofs.flush();
            ok = ofs.good();
        }
    }
    if (lfd >= 0) {
        ::flock(lfd, LOCK_UN);
        ::close(lfd);
    }
    return ok;
}

bool MemoryStore::has_thread_system_events(const std::string& thread_id) const {
    const std::string path = thread_inbox_path(threads_dir_, thread_id);
    if (path.empty()) {
        return false;
    }
    std::error_code ec;
    return fs::exists(path, ec) && fs::file_size(path, ec) > 0;
}

std::vector<std::string> MemoryStore::drain_thread_system_events(const std::string& thread_id) {
    std::vector<std::string> out;
    const std::string path = thread_inbox_path(threads_dir_, thread_id);
    if (path.empty()) {
        return out;
    }
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    std::error_code ec;
    if (!fs::exists(path, ec)) {
        return out;
    }
    const std::string lock_path = path + ".lock";
    int lfd = ::open(lock_path.c_str(), O_CREAT | O_RDWR, 0644);
    if (lfd >= 0) {
        ::flock(lfd, LOCK_EX);
    }
    {
        std::ifstream ifs(path);
        std::string line;
        while (std::getline(ifs, line)) {
            if (!line.empty() && line.back() == '\r') {
                line.pop_back();
            }
            if (line.empty()) continue;
            try {
                auto j = json::parse(line);
                if (j.is_object()) {
                    const std::string text = j.value("text", "");
                    if (!text.empty()) {
                        out.push_back(text);
                    }
                }
            } catch (...) {}
        }
    }
    fs::remove(path, ec);
    if (lfd >= 0) {
        ::flock(lfd, LOCK_UN);
        ::close(lfd);
    }
    return out;
}

bool MemoryStore::append_thread_system_message(const std::string& thread_id, const nlohmann::json& system_message) {
    if (thread_id.empty() || !system_message.is_object()) {
        return false;
    }
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    json doc;
    if (!load_thread(thread_id, doc) || !doc.contains("messages") || !doc["messages"].is_array()) {
        return false;
    }
    json msg = system_message;
    if (!msg.contains("timestamp")) {
        msg["timestamp"] = utc_iso_now();
    }
    doc["messages"].push_back(std::move(msg));
    doc["message_count"] = doc["messages"].size();
    doc["updated_at"] = utc_iso_now();

    const fs::path path = fs::path(threads_dir_) / resolve_thread_filename(thread_id);
    return write_file_atomic(path.string(), doc.dump(2, ' ', false, json::error_handler_t::replace) + "\n");
}

void MemoryStore::save_dream_checkpoint(const nlohmann::json& checkpoint) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    init_model_filesystem();
    write_file_atomic(dream_checkpoint_file_, checkpoint.dump(2) + "\n");
}

bool MemoryStore::load_dream_checkpoint(nlohmann::json& out_checkpoint) const {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    std::string raw;
    if (!read_file_text(dream_checkpoint_file_, raw)) {
        return false;
    }
    try {
        auto j = json::parse(raw);
        if (j.is_object()) {
            out_checkpoint = std::move(j);
            return true;
        }
    } catch (...) {}
    return false;
}

void MemoryStore::clear_dream_checkpoint() {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    std::error_code ec;
    fs::remove(dream_checkpoint_file_, ec);
}

bool MemoryStore::has_dream_checkpoint() const {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    std::error_code ec;
    return fs::exists(dream_checkpoint_file_, ec);
}

// ---------------------------------------------------------------------------
// DreamScheduler
// ---------------------------------------------------------------------------

bool DreamScheduler::parse_hhmm(const std::string& hhmm, int& out_hour, int& out_min) {
    std::string s = trim_copy(hhmm);
    size_t colon = s.find(':');
    if (colon == std::string::npos || colon == 0 || colon + 1 >= s.size()) {
        return false;
    }
    std::string h_str = s.substr(0, colon);
    std::string m_str = s.substr(colon + 1);
    for (unsigned char c : h_str) if (!std::isdigit(c)) return false;
    for (unsigned char c : m_str) if (!std::isdigit(c)) return false;
    try {
        int h = std::stoi(h_str);
        int m = std::stoi(m_str);
        if (h < 0 || h > 23 || m < 0 || m > 59) return false;
        out_hour = h;
        out_min = m;
        return true;
    } catch (...) {
        return false;
    }
}

std::time_t DreamScheduler::latest_passed_slot(const std::vector<std::string>& dream_times, std::time_t now) {
    if (dream_times.empty() || now <= 0) return 0;

    std::tm base_tm{};
    localtime_r(&now, &base_tm);

    std::time_t best_slot = 0;
    for (int day_offset = -1; day_offset <= 0; ++day_offset) {
        for (const auto& t_str : dream_times) {
            int hour = 0;
            int min = 0;
            if (!parse_hhmm(t_str, hour, min)) continue;

            std::tm cand = base_tm;
            cand.tm_mday += day_offset;
            cand.tm_hour = hour;
            cand.tm_min = min;
            cand.tm_sec = 0;
            cand.tm_isdst = -1;
            std::time_t slot_epoch = std::mktime(&cand);
            if (slot_epoch != static_cast<std::time_t>(-1) && slot_epoch <= now) {
                if (slot_epoch > best_slot) {
                    best_slot = slot_epoch;
                }
            }
        }
    }
    return best_slot;
}

bool DreamScheduler::is_dream_due(
    const std::vector<std::string>& dream_times,
    std::time_t now,
    std::time_t last_triggered_slot,
    std::time_t& out_slot
) {
    out_slot = latest_passed_slot(dream_times, now);
    if (out_slot == 0) return false;
    return out_slot > last_triggered_slot;
}

// ---------------------------------------------------------------------------
// MemoryManager
// ---------------------------------------------------------------------------

MemoryManager::MemoryManager(
    std::string memory_dir,
    std::string llama_url,
    std::vector<std::string> dream_times,
    bool auto_dream_enabled,
    std::string preferred_model
)
    : store_(std::move(memory_dir), preferred_model),
      llama_url_(std::move(llama_url)),
      preferred_model_(std::move(preferred_model)),
      dream_times_(std::move(dream_times)),
      auto_dream_enabled_(auto_dream_enabled) {
    while (!llama_url_.empty() && llama_url_.back() == '/') {
        llama_url_.pop_back();
    }
    provider_ = Provider::create(llama_url_, "llama");
}

void MemoryManager::set_preferred_model(std::string model) {
    preferred_model_ = std::move(model);
    store_.set_model(preferred_model_);
}

std::string MemoryManager::resolve_active_model(bool allow_unloaded) {
    std::string resolved = get_active_model(allow_unloaded);
    if (!resolved.empty() && preferred_model_.empty()) {
        set_preferred_model(resolved);
    }
    return resolved;
}

void MemoryManager::set_llama_url(std::string url) {
    llama_url_ = std::move(url);
    while (!llama_url_.empty() && llama_url_.back() == '/') {
        llama_url_.pop_back();
    }
    if (provider_) {
        provider_->set_base_url(llama_url_);
    }
}

void MemoryManager::set_provider(std::string provider_name) {
    provider_ = Provider::create(llama_url_, provider_name);
}

void MemoryManager::set_reasoning_effort(std::string effort) {
    reasoning_effort_ = std::move(effort);
}

MemoryStatus MemoryManager::get_status() {
    MemoryStatus st;
    st.reachable = store_.is_initialized();
    st.memory_dir = store_.memory_dir();
    st.active_model = preferred_model_;
    st.unconsolidated_count = static_cast<int>(store_.get_active_journal().size());
    st.last_dream = store_.latest_dream_timestamp();
    return st;
}

std::string MemoryManager::read_memory() {
    return store_.read_memory();
}

std::vector<std::string> MemoryManager::list_topics() {
    std::vector<std::string> out;
    for (const auto& t : store_.list_topics()) {
        out.push_back(t.name);
    }
    return out;
}

std::vector<JournalEntry> MemoryManager::get_active_journal() {
    return store_.get_active_journal();
}

bool MemoryManager::record_journal(
    const std::string& content,
    const std::string& category,
    const std::string& importance
) {
    if (trim_copy(content).empty()) return false;
    store_.record_journal(content, category, importance);
    return true;
}

void MemoryManager::touch_activity(const std::string& client_id, std::time_t now) {
    if (!store_.is_initialized()) return;
    store_.touch_activity(client_id, now);
}

bool MemoryManager::should_auto_dream(std::time_t now) {
    if (!auto_dream_enabled_ || !store_.is_initialized()) return false;
    {
        std::lock_guard<std::mutex> lock(dream_mutex_);
        if (is_dreaming_) return false;
    }
    if (now == 0) now = std::time(nullptr);
    const long self_pid = static_cast<long>(::getpid());
    for (const auto& s : store_.list_active_sessions(true)) {
        if (s.busy && s.pid != self_pid) {
            return false;
        }
    }
    constexpr int kMinDreamIdleSec = 300; // 5 minutes across CLI & Studio
    if (!store_.all_clients_inactive_for(kMinDreamIdleSec, now)) {
        return false;
    }
    // Pure idle trigger (2026-12-13): no clock slots. Anti-thrash cooldown
    // since the last completed dream, plus unconsolidated journal content.
    constexpr std::time_t kDreamMinIntervalSec = 2 * 60 * 60;
    const std::time_t last_dream = store_.load_last_dream_epoch();
    if (last_dream > 0 && now - last_dream < kDreamMinIntervalSec) {
        return false;
    }
    return store_.has_journal_since(last_dream);
}

std::string MemoryManager::get_active_model(bool allow_unloaded) {
    if (llama_url_.empty() || !provider_) return "";
    std::string err;
    auto models = provider_->list_models(http_, 5000, &err);
    if (models.empty() || !err.empty()) {
        return allow_unloaded ? preferred_model_ : "";
    }
    if (!preferred_model_.empty()) {
        for (const auto& m : models) {
            if ((m.id == preferred_model_ || (!m.alias.empty() && m.alias == preferred_model_)) && m.is_loaded) {
                return m.id;
            }
        }
        if (!allow_unloaded) {
            return "";
        }
        return preferred_model_;
    }
    for (const auto& m : models) {
        if (m.is_loaded && !m.id.empty()) {
            return m.id;
        }
    }
    if (allow_unloaded) {
        for (const auto& m : models) {
            if (!m.id.empty()) return m.id;
        }
    }
    return "";
}

bool MemoryManager::is_selected_model_loaded() {
    return !get_active_model(false).empty();
}

bool MemoryManager::is_model_busy(const std::string& model_name) {
    if (llama_url_.empty() || model_name.empty() || !provider_) return false;
    return provider_->is_model_busy(http_, model_name);
}

json MemoryManager::extract_json_block(const std::string& text) {
    std::string trimmed = trim_copy(text);
    if (trimmed.empty()) return json();

    try {
        auto parsed = json::parse(trimmed);
        if (parsed.is_object()) return parsed;
    } catch (...) {}

    // Look for fenced ```json ... ``` or ``` ... ``` block
    size_t fence_start = trimmed.find("```");
    while (fence_start != std::string::npos) {
        size_t line_end = trimmed.find('\n', fence_start);
        if (line_end == std::string::npos) break;
        size_t fence_end = trimmed.find("```", line_end + 1);
        if (fence_end == std::string::npos) break;
        std::string inner = trim_copy(trimmed.substr(line_end + 1, fence_end - (line_end + 1)));
        try {
            auto parsed = json::parse(inner);
            if (parsed.is_object()) return parsed;
        } catch (...) {}
        fence_start = trimmed.find("```", fence_end + 3);
    }

    // Outermost { ... }
    size_t first = trimmed.find('{');
    size_t last = trimmed.rfind('}');
    if (first != std::string::npos && last != std::string::npos && last > first) {
        try {
            auto parsed = json::parse(trimmed.substr(first, last - first + 1));
            if (parsed.is_object()) return parsed;
        } catch (...) {}
    }

    return json();
}

DreamResult MemoryManager::fallback_consolidation(
    const std::vector<JournalEntry>& entries,
    const std::string& current_memory,
    const std::string& reason
) {
    std::ostringstream notes;
    for (const auto& e : entries) {
        notes << "- [" << e.category << "] " << e.content << "\n";
    }
    if (!entries.empty() && current_memory.find("## Unconsolidated Notes") == std::string::npos) {
        std::string base = trim_copy(current_memory).empty() ? "# Core Agent Memory" : rtrim_copy(current_memory);
        std::string updated = base + "\n\n## Unconsolidated Notes (Heuristic Backup)\n" + notes.str();
        store_.write_memory(updated);
    }

    store_.archive_active_journal(entries);
    std::string summary = "Heuristic backup consolidation (LLM offline: " + reason + "). Preserved " +
                          std::to_string(entries.size()) + " items.";
    std::string dream_file = store_.save_dream(
        summary,
        static_cast<int>(entries.size()),
        0,
        {},
        "heuristic-fallback",
        summary
    );

    DreamResult res;
    res.status = "partial";
    res.message = summary;
    res.summary = summary;
    res.dream_file = dream_file;
    res.processed_entries = static_cast<int>(entries.size());
    return res;
}

std::string format_dream_progress(const std::string& stage, size_t tokens, double tps) {
    std::ostringstream oss;
    oss << stage << " (" << tokens << (tokens == 1 ? " token" : " tokens");
    if (tps > 0.0) {
        oss << ", " << std::fixed << std::setprecision(1) << tps << " tok/s";
    }
    oss << ")";
    return oss.str();
}

size_t estimate_delta_tokens(const std::string& tok) {
    if (tok.empty()) return 0;
    if (tok.size() <= 12) return 1;
    return std::max<size_t>(1, (tok.size() + 3) / 4);
}

std::pair<std::string, std::string> describe_dream_tool(const std::string& name, const std::string& raw_args) {
    std::string desc = name.empty() ? "Dream: preparing tool call..." : ("Dream: " + name);
    std::string cmd;
    json args;
    bool has_json = false;
    if (!trim_copy(raw_args).empty()) {
        try {
            args = json::parse(raw_args);
            has_json = args.is_object();
        } catch (...) {}
    }

    auto format_range = [&](std::string& base_desc) {
        if (!has_json) return;
        bool has_s = args.contains("start_line") && args["start_line"].is_number_integer();
        bool has_e = args.contains("end_line") && args["end_line"].is_number_integer();
        if (has_s || has_e) {
            int s = has_s ? args["start_line"].get<int>() : 1;
            int e = has_e ? args["end_line"].get<int>() : -1;
            base_desc += " (L" + std::to_string(s) + (e > 0 ? "-L" + std::to_string(e) : "+") + ")";
        }
    };

    if (name == "dream_read_memory") {
        desc = "Dream: read memory.md";
        format_range(desc);
    } else if (name == "dream_write_memory") {
        desc = "Dream: write memory.md";
        if (has_json && args.contains("content") && args["content"].is_string()) {
            cmd = args["content"].get<std::string>();
        }
    } else if (name == "dream_edit_memory") {
        desc = "Dream: edit memory.md";
        if (has_json && args.contains("new_string") && args["new_string"].is_string()) {
            cmd = args["new_string"].get<std::string>();
        }
    } else if (name == "dream_list_topics") {
        desc = "Dream: list topics";
    } else if (name == "dream_read_topic") {
        std::string t = (has_json && args.contains("topic") && args["topic"].is_string())
            ? args["topic"].get<std::string>() : "";
        desc = t.empty() ? "Dream: read topic" : ("Dream: read topic '" + t + "'");
        format_range(desc);
    } else if (name == "dream_write_topic") {
        std::string t = (has_json && args.contains("topic") && args["topic"].is_string())
            ? args["topic"].get<std::string>() : "";
        desc = t.empty() ? "Dream: write topic" : ("Dream: write topic '" + t + "'");
        if (has_json && args.contains("content") && args["content"].is_string()) {
            cmd = args["content"].get<std::string>();
        }
    } else if (name == "dream_edit_topic") {
        std::string t = (has_json && args.contains("topic") && args["topic"].is_string())
            ? args["topic"].get<std::string>() : "";
        desc = t.empty() ? "Dream: edit topic" : ("Dream: edit topic '" + t + "'");
        if (has_json && args.contains("new_string") && args["new_string"].is_string()) {
            cmd = args["new_string"].get<std::string>();
        }
    } else if (name == "dream_delete_topic") {
        std::string t = (has_json && args.contains("topic") && args["topic"].is_string())
            ? args["topic"].get<std::string>() : "";
        desc = t.empty() ? "Dream: delete topic" : ("Dream: delete topic '" + t + "'");
    } else if (name == "dream_search") {
        std::string q = (has_json && args.contains("query") && args["query"].is_string())
            ? args["query"].get<std::string>() : "";
        desc = q.empty() ? "Dream: search" : ("Dream: search \"" + q + "\"");
    } else if (name == "dream_archive_thread") {
        std::string t = (has_json && args.contains("thread") && args["thread"].is_string())
            ? args["thread"].get<std::string>() : "";
        desc = t.empty() ? "Dream: archive thread" : ("Dream: archive thread '" + fs::path(t).filename().string() + "'");
    } else if (name == "dream_finish") {
        desc = "Dream: finish consolidation";
        if (has_json && args.contains("dream_summary") && args["dream_summary"].is_string()) {
            cmd = args["dream_summary"].get<std::string>();
        }
    }
    return {desc, cmd};
}

struct DreamToolCallAcc {
    std::string id;
    std::string name;
    std::string arguments;
    bool started = false;
    size_t call_idx = 0;
};

struct DreamToolState {
    bool wrote_memory = false;
    std::vector<std::string> updated_topics;
    std::vector<std::string> deleted_topics;
    std::vector<std::string> completed_actions;
    std::vector<std::string> seen_search_queries;
    int search_calls = 0;
    bool finished = false;
    std::string summary;
    int pruned_count = 0;

    bool mutated() const {
        return wrote_memory || !updated_topics.empty() || !deleted_topics.empty();
    }

    void record_action(const std::string& action) {
        if (!action.empty()) {
            completed_actions.push_back(action);
        }
    }

    void record_updated_topic(const std::string& slug) {
        if (std::find(updated_topics.begin(), updated_topics.end(), slug) == updated_topics.end()) {
            updated_topics.push_back(slug);
        }
    }

    void record_deleted_topic(const std::string& slug) {
        if (std::find(deleted_topics.begin(), deleted_topics.end(), slug) == deleted_topics.end()) {
            deleted_topics.push_back(slug);
        }
    }
};

json build_dream_tools_schema() {
    return json::array({
        {
            {"type", "function"},
            {"function", {
                {"name", "dream_read_memory"},
                {"description", "Read core memory.md with 1-based line numbers. Optionally pass start_line and end_line to pinpoint a specific range."},
                {"parameters", {
                    {"type", "object"},
                    {"properties", {
                        {"start_line", {
                            {"type", "integer"},
                            {"description", "Optional 1-based starting line number (inclusive)."}
                        }},
                        {"end_line", {
                            {"type", "integer"},
                            {"description", "Optional 1-based ending line number (inclusive)."}
                        }}
                    }}
                }}
            }}
        },
        {
            {"type", "function"},
            {"function", {
                {"name", "dream_write_memory"},
                {"description", "Overwrite core memory.md with updated, consolidated Markdown (as compact as possible: short one-line bullets, keep <= 50 lines; move unused items to topics/backlog.md or relevant topics). Prefer dream_edit_memory for incremental edits."},
                {"parameters", {
                    {"type", "object"},
                    {"properties", {
                        {"content", {
                            {"type", "string"},
                            {"description", "Full revised Markdown content for memory.md."}
                        }}
                    }},
                    {"required", json::array({"content"})}
                }}
            }}
        },
        {
            {"type", "function"},
            {"function", {
                {"name", "dream_edit_memory"},
                {"description", "Edit core memory.md in place by replacing an exact old_string with new_string (preferred over rewriting the whole file)."},
                {"parameters", {
                    {"type", "object"},
                    {"properties", {
                        {"old_string", {
                            {"type", "string"},
                            {"description", "Exact existing text in memory.md to replace (include enough surrounding context to be unique)."}
                        }},
                        {"new_string", {
                            {"type", "string"},
                            {"description", "Replacement text (use empty string to delete old_string)."}
                        }},
                        {"replace_all", {
                            {"type", "boolean"},
                            {"description", "Replace all occurrences of old_string instead of requiring a unique match (default: false)."}
                        }}
                    }},
                    {"required", json::array({"old_string", "new_string"})}
                }}
            }}
        },
        {
            {"type", "function"},
            {"function", {
                {"name", "dream_list_topics"},
                {"description", "List all existing topic files in topics/ with name, size, and last updated timestamp."},
                {"parameters", {
                    {"type", "object"},
                    {"properties", json::object()}
                }}
            }}
        },
        {
            {"type", "function"},
            {"function", {
                {"name", "dream_read_topic"},
                {"description", "Read a specific topic file in topics/<topic>.md with 1-based line numbers. Optionally pass start_line and end_line to pinpoint a specific range."},
                {"parameters", {
                    {"type", "object"},
                    {"properties", {
                        {"topic", {
                            {"type", "string"},
                            {"description", "Topic slug or filename (e.g. 'server_config')."}
                        }},
                        {"start_line", {
                            {"type", "integer"},
                            {"description", "Optional 1-based starting line number (inclusive)."}
                        }},
                        {"end_line", {
                            {"type", "integer"},
                            {"description", "Optional 1-based ending line number (inclusive)."}
                        }}
                    }},
                    {"required", json::array({"topic"})}
                }}
            }}
        },
        {
            {"type", "function"},
            {"function", {
                {"name", "dream_write_topic"},
                {"description", "Create or overwrite/append a topic file in topics/<topic>.md. Prefer dream_edit_topic for targeted edits to existing topics."},
                {"parameters", {
                    {"type", "object"},
                    {"properties", {
                        {"topic", {
                            {"type", "string"},
                            {"description", "Topic slug or title (e.g. 'server_config', 'project_architecture')."}
                        }},
                        {"content", {
                            {"type", "string"},
                            {"description", "Markdown content to write to the topic file."}
                        }},
                        {"mode", {
                            {"type", "string"},
                            {"enum", json::array({"replace", "append"})},
                            {"description", "Whether to replace the topic file or append to it (default: 'replace')."}
                        }}
                    }},
                    {"required", json::array({"topic", "content"})}
                }}
            }}
        },
        {
            {"type", "function"},
            {"function", {
                {"name", "dream_edit_topic"},
                {"description", "Edit an existing topic file in topics/<topic>.md in place by replacing an exact old_string with new_string (preferred over rewriting the whole file)."},
                {"parameters", {
                    {"type", "object"},
                    {"properties", {
                        {"topic", {
                            {"type", "string"},
                            {"description", "Topic slug or filename (e.g. 'server_config', 'topics/server_config.md')."}
                        }},
                        {"old_string", {
                            {"type", "string"},
                            {"description", "Exact existing text in the topic file to replace (include enough surrounding context to be unique)."}
                        }},
                        {"new_string", {
                            {"type", "string"},
                            {"description", "Replacement text (use empty string to delete old_string)."}
                        }},
                        {"replace_all", {
                            {"type", "boolean"},
                            {"description", "Replace all occurrences of old_string instead of requiring a unique match (default: false)."}
                        }}
                    }},
                    {"required", json::array({"topic", "old_string", "new_string"})}
                }}
            }}
        },
        {
            {"type", "function"},
            {"function", {
                {"name", "dream_delete_topic"},
                {"description", "Housekeeping: delete an obsolete, empty, or merged topic file from topics/ and remove it from memory.md's Topic Directory."},
                {"parameters", {
                    {"type", "object"},
                    {"properties", {
                        {"topic", {
                            {"type", "string"},
                            {"description", "Topic slug or filename to delete."}
                        }}
                    }},
                    {"required", json::array({"topic"})}
                }}
            }}
        },
        {
            {"type", "function"},
            {"function", {
                {"name", "dream_search"},
                {"description", "Search across topics/ and saved conversation threads/ for matching lines by keyword."},
                {"parameters", {
                    {"type", "object"},
                    {"properties", {
                        {"query", {
                            {"type", "string"},
                            {"description", "Search terms to find relevant lines across memory files."}
                        }}
                    }},
                    {"required", json::array({"query"})}
                }}
            }}
        },
        {
            {"type", "function"},
            {"function", {
                {"name", "dream_archive_thread"},
                {"description", "Move a low-importance or ephemeral conversation thread from threads/ into archive/threads/."},
                {"parameters", {
                    {"type", "object"},
                    {"properties", {
                        {"thread", {
                            {"type", "string"},
                            {"description", "Thread path, filename, or ID to archive."}
                        }}
                    }},
                    {"required", json::array({"thread"})}
                }}
            }}
        },
        {
            {"type", "function"},
            {"function", {
                {"name", "dream_finish"},
                {"description", "Signal that memory consolidation and housekeeping are complete."},
                {"parameters", {
                    {"type", "object"},
                    {"properties", {
                        {"dream_summary", {
                            {"type", "string"},
                            {"description", "Concise summary of what was learned, updated, and pruned."}
                        }},
                        {"pruned_count", {
                            {"type", "integer"},
                            {"description", "Number of ephemeral or noise journal entries discarded (default: 0)."}
                        }}
                    }},
                    {"required", json::array({"dream_summary"})}
                }}
            }}
        }
    });
}

std::string format_lines_with_numbers(
    const std::string& content,
    std::optional<int> start_line,
    std::optional<int> end_line
) {
    std::vector<std::string> lines;
    std::istringstream iss(content);
    std::string line;
    while (std::getline(iss, line)) {
        if (!line.empty() && line.back() == '\r') {
            line.pop_back();
        }
        lines.push_back(std::move(line));
    }
    if (lines.empty()) {
        return "(empty file)";
    }
    const int total = static_cast<int>(lines.size());
    int s = start_line.has_value() ? std::max(1, *start_line) : 1;
    int e = end_line.has_value() ? std::min(total, *end_line) : total;
    if (s > total || e < s) {
        return "(File has " + std::to_string(total) + " line(s); requested range L" +
               std::to_string(s) + "-L" + std::to_string(end_line.value_or(total)) + " is empty)";
    }
    std::ostringstream oss;
    if (start_line.has_value() || end_line.has_value()) {
        oss << "(Showing lines " << s << "-" << e << " of " << total << ")\n";
    }
    for (int i = s; i <= e; ++i) {
        oss << "L" << i << ": " << lines[static_cast<size_t>(i - 1)] << "\n";
    }
    return oss.str();
}

std::string execute_dream_tool(
    MemoryStore& store,
    const std::string& name,
    const json& arguments,
    DreamToolState& state,
    bool* out_ok = nullptr
) {
    auto set_ok = [&](bool v) {
        if (out_ok) *out_ok = v;
    };

    auto parse_line_range = [&]() -> std::pair<std::optional<int>, std::optional<int>> {
        std::optional<int> s;
        std::optional<int> e;
        if (arguments.contains("start_line") && arguments["start_line"].is_number_integer()) {
            s = arguments["start_line"].get<int>();
        }
        if (arguments.contains("end_line") && arguments["end_line"].is_number_integer()) {
            e = arguments["end_line"].get<int>();
        }
        return {s, e};
    };

    if (name == "dream_read_memory") {
        auto [s, e] = parse_line_range();
        set_ok(true);
        return format_lines_with_numbers(store.read_memory(), s, e);
    }

    if (name == "dream_write_memory") {
        std::string content = arguments.contains("content") && arguments["content"].is_string()
            ? trim_copy(arguments["content"].get<std::string>()) : "";
        if (content.empty()) {
            set_ok(false);
            return "Error: 'content' parameter is required and must be non-empty.";
        }
        if (!store.write_memory(content + "\n")) {
            set_ok(false);
            return "Error: Failed to write memory.md.";
        }
        state.wrote_memory = true;
        set_ok(true);
        return "Updated memory.md (" + std::to_string(content.size()) + " bytes).";
    }

    if (name == "dream_edit_memory") {
        if (!arguments.contains("old_string") || !arguments["old_string"].is_string() ||
            !arguments.contains("new_string") || !arguments["new_string"].is_string()) {
            set_ok(false);
            return "Error: 'old_string' and 'new_string' string parameters are required.";
        }
        std::string old_str = arguments["old_string"].get<std::string>();
        std::string new_str = arguments["new_string"].get<std::string>();
        bool replace_all = arguments.contains("replace_all") && arguments["replace_all"].is_boolean()
            ? arguments["replace_all"].get<bool>() : false;

        std::string err;
        size_t count = 0;
        if (!store.edit_memory(old_str, new_str, replace_all, err, &count)) {
            set_ok(false);
            return err;
        }
        state.wrote_memory = true;
        set_ok(true);
        return "Edited memory.md (" + std::to_string(count) + " replacement(s)).";
    }

    if (name == "dream_list_topics") {
        auto topics = store.list_topics();
        set_ok(true);
        if (topics.empty()) {
            return "No topic files exist in topics/.";
        }
        std::ostringstream oss;
        oss << "Topics (" << topics.size() << "):\n";
        for (const auto& t : topics) {
            oss << "- " << t.name << " (" << t.filename << ", " << t.size << " bytes, updated " << t.updated_at << ")\n";
        }
        return oss.str();
    }

    if (name == "dream_read_topic") {
        std::string topic = arguments.contains("topic") && arguments["topic"].is_string()
            ? trim_copy(arguments["topic"].get<std::string>()) : "";
        if (topic.empty()) {
            set_ok(false);
            return "Error: 'topic' parameter is required.";
        }
        std::string content;
        if (!store.read_topic(topic, content)) {
            set_ok(false);
            return "Topic '" + topic + "' not found.";
        }
        auto [s, e] = parse_line_range();
        set_ok(true);
        return format_lines_with_numbers(content, s, e);
    }

    if (name == "dream_write_topic") {
        std::string topic = arguments.contains("topic") && arguments["topic"].is_string()
            ? trim_copy(arguments["topic"].get<std::string>()) : "";
        std::string content = arguments.contains("content") && arguments["content"].is_string()
            ? trim_copy(arguments["content"].get<std::string>()) : "";
        std::string mode = arguments.contains("mode") && arguments["mode"].is_string()
            ? arguments["mode"].get<std::string>() : "replace";
        if (topic.empty() || content.empty()) {
            set_ok(false);
            return "Error: 'topic' and 'content' parameters are required.";
        }
        if (mode != "replace" && mode != "append") {
            mode = "replace";
        }
        std::string slug = store.write_topic(topic, content, mode);
        state.record_updated_topic(slug);
        set_ok(true);
        return "Topic 'topics/" + slug + ".md' updated (" + mode + " mode).";
    }

    if (name == "dream_edit_topic") {
        std::string topic = arguments.contains("topic") && arguments["topic"].is_string()
            ? trim_copy(arguments["topic"].get<std::string>()) : "";
        if (topic.empty()) {
            set_ok(false);
            return "Error: 'topic' parameter is required.";
        }
        if (!arguments.contains("old_string") || !arguments["old_string"].is_string() ||
            !arguments.contains("new_string") || !arguments["new_string"].is_string()) {
            set_ok(false);
            return "Error: 'old_string' and 'new_string' string parameters are required.";
        }
        std::string old_str = arguments["old_string"].get<std::string>();
        std::string new_str = arguments["new_string"].get<std::string>();
        bool replace_all = arguments.contains("replace_all") && arguments["replace_all"].is_boolean()
            ? arguments["replace_all"].get<bool>() : false;

        std::string slug;
        std::string err;
        size_t count = 0;
        if (!store.edit_topic(topic, old_str, new_str, replace_all, slug, err, &count)) {
            set_ok(false);
            return err;
        }
        state.record_updated_topic(slug);
        set_ok(true);
        return "Edited topic 'topics/" + slug + ".md' (" + std::to_string(count) + " replacement(s)).";
    }

    if (name == "dream_delete_topic") {
        std::string topic = arguments.contains("topic") && arguments["topic"].is_string()
            ? trim_copy(arguments["topic"].get<std::string>()) : "";
        if (topic.empty()) {
            set_ok(false);
            return "Error: 'topic' parameter is required.";
        }
        if (!store.delete_topic(topic)) {
            set_ok(false);
            return "Topic '" + topic + "' not found or could not be deleted.";
        }
        std::string slug = resolve_topic_slug(topic);
        state.record_deleted_topic(slug);
        set_ok(true);
        return "Deleted topic 'topics/" + slug + ".md' and removed it from Topic Directory.";
    }

    if (name == "dream_search") {
        constexpr int MAX_DREAM_SEARCHES = 12;
        std::string query = arguments.contains("query") && arguments["query"].is_string()
            ? trim_copy(arguments["query"].get<std::string>()) : "";
        if (query.empty()) {
            set_ok(false);
            return "Error: 'query' parameter is required.";
        }
        std::string norm_query = query;
        std::transform(norm_query.begin(), norm_query.end(), norm_query.begin(),
                       [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        if (std::find(state.seen_search_queries.begin(), state.seen_search_queries.end(), norm_query)
            != state.seen_search_queries.end()) {
            set_ok(false);
            return "Duplicate query: you already searched for '" + query +
                   "' in this dream cycle. Do not search for it again; proceed to edit memory.md or topics/, or call dream_finish.";
        }
        if (state.search_calls >= MAX_DREAM_SEARCHES) {
            set_ok(false);
            return "Search budget reached (" + std::to_string(MAX_DREAM_SEARCHES) +
                   " searches in this dream cycle). Stop searching and proceed to edit memory.md or topics/ with what you have, or call dream_finish.";
        }
        state.seen_search_queries.push_back(std::move(norm_query));
        ++state.search_calls;
        auto results = store.search(query, "", store.model_id());
        set_ok(true);
        if (results.empty()) {
            return "No matches found for '" + query + "'.";
        }
        std::ostringstream oss;
        oss << "Found " << results.size() << " matches for '" << query << "':\n";
        for (const auto& r : results) {
            oss << "- [" << r.file << ":L" << r.line << "] " << r.text << "\n";
        }
        return oss.str();
    }

    if (name == "dream_archive_thread") {
        std::string thread = arguments.contains("thread") && arguments["thread"].is_string()
            ? trim_copy(arguments["thread"].get<std::string>()) : "";
        if (thread.empty()) {
            set_ok(false);
            return "Error: 'thread' parameter is required.";
        }
        std::string archived_path;
        if (!store.archive_thread(thread, &archived_path)) {
            set_ok(false);
            return "Thread '" + thread + "' not found or could not be archived.";
        }
        state.completed_actions.push_back("archived thread " + fs::path(archived_path).filename().string());
        set_ok(true);
        return "Archived thread to '" + archived_path + "'.";
    }

    if (name == "dream_finish") {
        std::string summary = arguments.contains("dream_summary") && arguments["dream_summary"].is_string()
            ? trim_copy(arguments["dream_summary"].get<std::string>()) : "";
        if (summary.empty()) {
            summary = "Consolidated episodic memories.";
        }
        int pruned = 0;
        if (arguments.contains("pruned_count") && arguments["pruned_count"].is_number_integer()) {
            pruned = std::max(0, arguments["pruned_count"].get<int>());
        }
        state.finished = true;
        state.summary = summary;
        state.pruned_count = pruned;
        set_ok(true);
        return "Dream consolidation finalized.";
    }

    set_ok(false);
    return "Unknown dream tool: '" + name + "'.";
}

bool needs_memory_housekeeping(const std::string& memory_md) {
    if (memory_md.find("## Unconsolidated Notes") != std::string::npos) {
        return true;
    }
    if (memory_md.size() > 12288) {
        return true;
    }
    size_t lines = 0;
    for (char c : memory_md) {
        if (c == '\n') ++lines;
    }
    return lines > 150;
}

size_t dream_compaction_tail_start(const std::vector<json>& msgs) {
    if (msgs.size() <= 2) return msgs.size();
    // Keep the most recent assistant(+tool_calls) + tool results exchange intact
    size_t idx = msgs.size();
    while (idx > 1 && msgs[idx - 1].value("role", "") == "tool") {
        --idx;
    }
    if (idx > 1 && msgs[idx - 1].value("role", "") == "assistant") {
        --idx;
    }
    return idx > 1 ? idx : msgs.size();
}

int estimate_dream_messages_tokens(const std::vector<json>& msgs) {
    size_t chars = 0;
    for (const auto& m : msgs) {
        chars += m.dump().size();
    }
    return static_cast<int>(chars / 3) + 64;
}

json build_dream_system_note(const Provider* provider, const std::string& text) {
    const bool use_system_role = !provider || provider->capabilities().supports_mid_system_role;
    if (use_system_role) {
        return {{"role", "system"}, {"content", text}};
    }
    return {{"role", "user"}, {"content", "[SYSTEM EVENT]\n" + text}};
}

bool compact_dream_messages(
    Provider& provider,
    HttpClient& http,
    const std::string& model_name,
    const json& dream_tools,
    const DreamToolState& tool_state,
    std::vector<json>& messages,
    const DreamCallbacks& callbacks,
    const std::string& reasoning_effort = ""
) {
    const size_t tail_start = dream_compaction_tail_start(messages);
    if (tail_start <= 1) {
        return false;
    }

    std::vector<json> sum_prefix(messages.begin(), messages.begin() + static_cast<ptrdiff_t>(tail_start));
    std::string summary;
    bool llm_ok = false;

    while (sum_prefix.size() >= 2) {
        std::vector<json> summarize_msgs = sum_prefix;
        summarize_msgs.push_back(build_dream_system_note(
            &provider,
            "[DREAM COMPACTION]\nSummarize the dream consolidation progress so far so we can continue in a fresh context window. "
            "Include: (1) which journal entries have already been consolidated or discarded, "
            "(2) which files (`memory.md` / `topics/<name>.md`) were read, edited, written, or deleted, and "
            "(3) what remaining journal items or housekeeping tasks still need to be completed before calling `dream_finish`."
        ));

        json req = provider.build_compaction_request(summarize_msgs, dream_tools, model_name, reasoning_effort);
        summary.clear();
        ProviderStreamCallbacks scbs;
        scbs.on_content_delta = [&](const std::string& tok) {
            summary += tok;
            if (callbacks.on_token) callbacks.on_token();
        };
        auto stream_res = provider.stream_chat_completion(http, req, scbs, callbacks.should_cancel);
        if (callbacks.should_cancel && callbacks.should_cancel()) {
            return false;
        }
        if (stream_res.response.ok() && !trim_copy(summary).empty()) {
            llm_ok = true;
            break;
        }
        if (provider.is_context_exceeded_error(stream_res.response) && sum_prefix.size() > 2) {
            // Pop from the tail instead of index 1 to preserve the KV-cached prefix.
            if (sum_prefix.back().is_object() && sum_prefix.back().value("role", "") == "tool") {
                while (sum_prefix.size() > 2 &&
                       sum_prefix.back().is_object() &&
                       sum_prefix.back().value("role", "") == "tool") {
                    sum_prefix.pop_back();
                }
                if (sum_prefix.size() > 2 &&
                    sum_prefix.back().is_object() &&
                    sum_prefix.back().value("role", "") == "assistant" &&
                    sum_prefix.back().contains("tool_calls")) {
                    sum_prefix.pop_back();
                }
            } else {
                sum_prefix.pop_back();
            }
            continue;
        }
        break;
    }

    if (!llm_ok) {
        std::ostringstream fb;
        fb << "Dream context compacted (deterministic fallback).\n";
        if (!tool_state.completed_actions.empty()) {
            fb << "Completed tool actions so far:\n";
            for (const auto& act : tool_state.completed_actions) {
                fb << "- " << act << "\n";
            }
        }
        fb << "Please inspect current `memory.md` / `topics/` as needed, finish consolidating any remaining entries, and call `dream_finish`.";
        summary = fb.str();
    }

    std::vector<json> compacted;
    compacted.push_back(messages[0]);
    compacted.push_back(build_dream_system_note(
        &provider,
        "[COMPACTED DREAM CONTEXT]\n" + trim_copy(summary)
    ));
    for (size_t i = tail_start; i < messages.size(); ++i) {
        compacted.push_back(std::move(messages[i]));
    }
    messages = std::move(compacted);
    return true;
}

DreamResult MemoryManager::trigger_dream(
    bool force,
    std::time_t now,
    const DreamCallbacks& callbacks
) {
    {
        std::lock_guard<std::mutex> lock(dream_mutex_);
        if (is_dreaming_) {
            DreamResult busy_res;
            busy_res.status = "busy";
            busy_res.message = "A dream consolidation cycle is already in progress";
            return busy_res;
        }
        is_dreaming_ = true;
    }

    int dream_lock_fd = -1;
    if (!store_.dream_lock_file().empty()) {
        dream_lock_fd = ::open(store_.dream_lock_file().c_str(), O_CREAT | O_RDWR, 0644);
        if (dream_lock_fd >= 0 && ::flock(dream_lock_fd, LOCK_EX | LOCK_NB) != 0) {
            ::close(dream_lock_fd);
            DreamResult busy_res;
            busy_res.status = "busy";
            busy_res.message = "A dream consolidation cycle is already in progress in another instance";
            return busy_res;
        }
    }

    struct DreamGuard {
        std::mutex& mtx;
        bool& flag;
        int lock_fd;
        ~DreamGuard() {
            if (lock_fd >= 0) {
                ::flock(lock_fd, LOCK_UN);
                ::close(lock_fd);
            }
            std::lock_guard<std::mutex> lock(mtx);
            flag = false;
        }
    } guard{dream_mutex_, is_dreaming_, dream_lock_fd};

    if (now == 0) now = std::time(nullptr);
    // Only a completed consolidation stamps last_dream_epoch; skips and
    // postponements leave it untouched so the idle trigger can retry.
    auto mark_dream_done = [&]() {
        store_.save_last_triggered_slot(store_.load_last_triggered_slot(), now);
    };

    if (preferred_model_.empty() && !store_.has_pending_model_state()) {
        std::string detected = get_active_model(force);
        if (!detected.empty()) {
            store_.set_model(detected);
        }
    }

    auto active_entries = store_.get_active_journal();
    std::string current_memory = store_.read_memory();
    bool needs_housekeeping = needs_memory_housekeeping(current_memory);
    json prev_checkpoint;
    bool has_prev_checkpoint = store_.load_dream_checkpoint(prev_checkpoint);
    if (active_entries.empty() && !force && !needs_housekeeping  && !has_prev_checkpoint) {
        store_.clear_dream_checkpoint();
        DreamResult skip;
        skip.status = "skipped";
        skip.message = "No new episodic entries to consolidate";
        return skip;
    }

    auto topics = store_.list_topics();

    std::string model_name = get_active_model(force);
    if (model_name.empty()) {
        DreamResult post;
        post.status = "postponed";
        post.message = "No model is currently loaded in llama-server. Dream consolidation postponed; all episodic entries preserved in journal.";
        return post;
    }

    if (!force) {
        const long self_pid = static_cast<long>(::getpid());
        for (const auto& s : store_.list_active_sessions(true)) {
            if (s.busy && s.pid != self_pid) {
                DreamResult post;
                post.status = "postponed";
                post.message = "Another Ciel session (" + (s.client.empty() ? std::string("unknown") : s.client) +
                               ") is currently busy. Postponing dream consolidation until idle.";
                return post;
            }
        }
    }

    std::optional<int> probed_dream_slot_id;
    if (!force && provider_ && provider_->capabilities().supports_slots) {
        const ServerSlotProbe sp = provider_->probe_server_slots(http_, model_name, 3000);
        if (sp.slots_endpoint_supported && sp.reachable && sp.healthy && sp.total_slots > 0) {
            if (!sp.idle_slot_id.has_value()) {
                DreamResult post;
                post.status = "postponed";
                post.message = "All " + std::to_string(sp.total_slots) + " slot(s) for model '" + model_name +
                               "' are currently busy. Postponing dream consolidation until a slot is free.";
                return post;
            }
            probed_dream_slot_id = sp.idle_slot_id;
        } else if (is_model_busy(model_name)) {
            DreamResult post;
            post.status = "postponed";
            post.message = "Model '" + model_name + "' is currently busy generating tokens. Postponing dream consolidation until idle.";
            return post;
        }
    } else if (!force && is_model_busy(model_name)) {
        DreamResult post;
        post.status = "postponed";
        post.message = "Model '" + model_name + "' is currently busy generating tokens. Postponing dream consolidation until idle.";
        return post;
    }

    std::string topics_list = "None";
    if (!topics.empty()) {
        topics_list.clear();
        for (size_t i = 0; i < topics.size(); ++i) {
            if (i > 0) topics_list += ", ";
            topics_list += topics[i].name;
        }
    }

    json entries_json = json::array();
    for (const auto& e : active_entries) {
        entries_json.push_back({
            {"id", e.id},
            {"timestamp", e.timestamp},
            {"category", e.category},
            {"importance", e.importance},
            {"content", e.content}
        });
    }

    std::ostringstream user_prompt;
    user_prompt << "### Target Model:\n" << model_name << " (key: `" << store_.model_key() << "`)\n\n"
                << "### Current Working Memory (memory.md):\n";
    if (trim_copy(current_memory).empty()) {
        user_prompt << "(not yet created — this is this model's first dream consolidation; "
                    << "use `dream_write_memory` to create `memory.md`, which will replace the default "
                    << "onboarding prompt and become this model's system prompt in future sessions)\n\n";
    } else {
        user_prompt << "```markdown\n" << current_memory << "\n```\n\n";
    }
    user_prompt << "### Available Topic Pages:\n"
                << topics_list << "\n\n";
    user_prompt << "### Unconsolidated Episodic Journal Entries:\n"
                << "```json\n" << entries_json.dump(2) << "\n```\n\n";
    if (active_entries.empty() && needs_housekeeping) {
        user_prompt << "Note: The active episodic journal is empty, but memory.md needs consolidation/housekeeping "
                    << "(it exceeds the housekeeping budget (> 150 lines / > 12KB) or contains '## Unconsolidated Notes' from a prior fallback).\n";
    }
    if (has_prev_checkpoint) {
        user_prompt << "\n### Recovery from Previous Interrupted/Failed Dream Cycle:\n";
        if (prev_checkpoint.contains("error") && prev_checkpoint["error"].is_string()) {
            user_prompt << "- Previous error: " << prev_checkpoint["error"].get<std::string>() << "\n";
        }
        if (prev_checkpoint.contains("completed_actions") && prev_checkpoint["completed_actions"].is_array() &&
            !prev_checkpoint["completed_actions"].empty()) {
            user_prompt << "- Actions already applied to disk in the interrupted attempt:\n";
            for (const auto& act : prev_checkpoint["completed_actions"]) {
                if (act.is_string()) {
                    user_prompt << "  - " << act.get<std::string>() << "\n";
                }
            }
        }
        user_prompt << "Verify the current contents of memory.md / topics/, complete any remaining consolidation, and call `dream_finish`.\n\n";
    }
    user_prompt << "Use your dream tools to inspect relevant topics, consolidate enduring knowledge into "
                << "memory.md and topic files, perform housekeeping (e.g. compact memory.md, merge/delete obsolete topics), "
                << "and call `dream_finish` when done.\n";

    std::vector<json> messages = {
        {{"role", "system"}, {"content", DREAM_SYSTEM_PROMPT}},
        {{"role", "user"}, {"content", user_prompt.str()}}
    };
    const json dream_tools = build_dream_tools_schema();

    auto last_status_emit = std::chrono::steady_clock::now() - std::chrono::seconds(1);
    auto emit_status = [&](const std::string& st, bool force_emit = false) {
        if (!callbacks.on_status) return;
        auto now_tp = std::chrono::steady_clock::now();
        if (!force_emit &&
            std::chrono::duration_cast<std::chrono::milliseconds>(now_tp - last_status_emit).count() < 150) {
            return;
        }
        last_status_emit = now_tp;
        callbacks.on_status(st);
    };

    emit_status(
        "sending " + std::to_string(active_entries.size()) + " journal " +
        (active_entries.size() == 1 ? "entry" : "entries") + "...",
        true
    );

    constexpr int MAX_DREAM_ITERS = 16;
    DreamToolState tool_state;
    int prose_nudges = 0;
    constexpr int MAX_PROSE_NUDGES = 3;
    std::string last_error;
    size_t next_call_idx = 0;

    int dream_max_tokens = 32768;
    if (provider_) {
        for (const auto& m : provider_->list_models(http_, 3000)) {
            if (m.id == model_name && m.context_length > 0) {
                dream_max_tokens = m.context_length;
                break;
            }
        }
    }
    int last_used_tokens = estimate_dream_messages_tokens(messages);

    std::optional<int> dream_slot_id;
    const std::string dream_slot_file = "ciel_dream_" + MemoryStore::sanitize_slug(model_name) + ".bin";
    if (provider_ && provider_->capabilities().supports_slots) {
        dream_slot_id = probed_dream_slot_id.has_value()
            ? probed_dream_slot_id
            : provider_->find_idle_slot(http_, model_name);
        if (dream_slot_id.has_value() && has_prev_checkpoint &&
            prev_checkpoint.contains("slot_file") && prev_checkpoint["slot_file"].is_string()) {
            const std::string prev_slot_file = prev_checkpoint["slot_file"].get<std::string>();
            if (!prev_slot_file.empty() &&
                provider_->restore_slot(http_, model_name, *dream_slot_id, prev_slot_file)) {
                emit_status("restored dream KV slot...", true);
            }
        }
    }
    SlotStateStore(store_.memory_dir()).claim_slot_owner(
        llama_url_, model_name, "__dream__", "dream", dream_slot_id.value_or(0));

    auto save_failure_checkpoint = [&](const std::string& status_str, const std::string& err_str) {
        json cp = {
            {"status", status_str},
            {"error", err_str},
            {"timestamp", utc_iso_now(now)},
            {"wrote_memory", tool_state.wrote_memory},
            {"updated_topics", tool_state.updated_topics},
            {"deleted_topics", tool_state.deleted_topics},
            {"completed_actions", tool_state.completed_actions}
        };
        if (dream_slot_id.has_value() && provider_ && provider_->capabilities().supports_slots) {
            if (provider_->save_slot(http_, model_name, *dream_slot_id, dream_slot_file)) {
                cp["slot_file"] = dream_slot_file;
                cp["slot_id"] = *dream_slot_id;
            }
        }
        store_.save_dream_checkpoint(cp);
    };

    auto sleep_with_cancel = [&](int seconds) -> bool {
        for (int s = 0; s < seconds * 10; ++s) {
            if (callbacks.should_cancel && callbacks.should_cancel()) return false;
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
        return true;
    };

    for (int iter = 0; iter < MAX_DREAM_ITERS; ++iter) {
        if (callbacks.should_cancel && callbacks.should_cancel()) {
            if (tool_state.mutated() || !tool_state.completed_actions.empty()) {
                save_failure_checkpoint("cancelled", "Dream consolidation cancelled.");
            }
            DreamResult cancelled_res;
            cancelled_res.status = "cancelled";
            cancelled_res.message = "Dream consolidation cancelled.";
            return cancelled_res;
        }

        // Proactive context compaction (mirrors main agent's auto_compact_threshold = 0.80)
        int est_tokens = std::max(last_used_tokens, estimate_dream_messages_tokens(messages));
        if (iter > 0 && dream_max_tokens > 0 &&
            est_tokens > static_cast<int>(dream_max_tokens * 0.80) &&
            dream_compaction_tail_start(messages) > 1 && provider_) {
            emit_status("compacting dream context...", true);
            if (compact_dream_messages(*provider_, http_, model_name, dream_tools, tool_state, messages, callbacks, reasoning_effort_)) {
                last_used_tokens = estimate_dream_messages_tokens(messages);
            }
        }

        int error_retries = 0;
        std::string content_buf;
        std::string reasoning_buf;
        std::string reasoning_key;
        std::vector<DreamToolCallAcc> tool_calls;
        HttpResponse resp;
        std::string sse_error_msg;

        while (true) {
            content_buf.clear();
            reasoning_buf.clear();
            reasoning_key.clear();
            tool_calls.clear();

            json payload = {
                {"model", model_name},
                {"messages", messages},
                {"tools", dream_tools},
                {"tool_choice", "auto"},
                {"temperature", 0.2},
                {"max_tokens", 8192},
                {"stream", true},
                {"stream_options", {{"include_usage", true}}}
            };
            if (provider_ && provider_->capabilities().supports_prefill_progress) {
                payload["return_progress"] = true;
            }
            if (dream_slot_id.has_value() && provider_ && provider_->capabilities().supports_slots) {
                payload["id_slot"] = *dream_slot_id;
            }
            if (!reasoning_effort_.empty() && provider_ && provider_->capabilities().supports_reasoning_effort) {
                payload["reasoning_effort"] = reasoning_effort_;
            }

            size_t reasoning_tokens = 0;
            size_t content_tokens = 0;
            size_t reported_predicted_n = 0;
            bool reasoning_active = false;
            bool content_started = false;
            double predicted_tps = 0.0;

            ProviderStreamCallbacks stream_cbs;
            stream_cbs.on_prefill_progress = [&](int processed, int total, int cache) {
                if (total > 0) {
                    if (callbacks.on_prompt_progress) {
                        callbacks.on_prompt_progress(processed, total, cache);
                    }
                    std::string st = provider_->format_prefill_status(processed, total, cache);
                    if (!st.empty()) {
                        emit_status(st, processed >= total);
                    }
                }
            };
            stream_cbs.on_timings = [&](int /*cache*/, double tps, int pn) {
                if (tps > 0.0) predicted_tps = tps;
                if (pn > 0) reported_predicted_n = static_cast<size_t>(pn);
            };
            stream_cbs.on_reasoning_delta = [&](const std::string& rk, const std::string& rtok) {
                if (reasoning_key.empty()) reasoning_key = rk;
                bool first_reasoning = !reasoning_active;
                reasoning_active = true;
                reasoning_buf += rtok;
                reasoning_tokens += estimate_delta_tokens(rtok);
                size_t shown_tokens = reported_predicted_n > 0 ? reported_predicted_n : reasoning_tokens;
                if (callbacks.on_token) {
                    callbacks.on_token();
                }
                if (callbacks.on_reasoning_delta) {
                    callbacks.on_reasoning_delta(rtok);
                }
                emit_status(
                    format_dream_progress("thinking", shown_tokens, predicted_tps),
                    first_reasoning
                );
            };
            stream_cbs.on_content_delta = [&](const std::string& tok) {
                if (reasoning_active) {
                    reasoning_active = false;
                    if (callbacks.on_reasoning_clear) {
                        callbacks.on_reasoning_clear();
                    }
                }
                bool first_content = !content_started;
                content_started = true;
                content_buf += tok;
                content_tokens += estimate_delta_tokens(tok);
                size_t shown_tokens = reported_predicted_n > 0 ? reported_predicted_n : content_tokens;
                if (callbacks.on_token) {
                    callbacks.on_token();
                }
                if (callbacks.on_content_delta) {
                    callbacks.on_content_delta(tok);
                }
                emit_status(
                    format_dream_progress("generating", shown_tokens, predicted_tps),
                    first_content
                );
            };
            stream_cbs.on_tool_call_delta = [&](size_t idx, const std::string& id, const std::string& name, const std::string& args) {
                if (reasoning_active) {
                    reasoning_active = false;
                    if (callbacks.on_reasoning_clear) {
                        callbacks.on_reasoning_clear();
                    }
                }
                if (idx >= tool_calls.size()) {
                    tool_calls.resize(idx + 1);
                }
                if (!id.empty()) tool_calls[idx].id = id;
                if (!name.empty()) tool_calls[idx].name += name;
                if (!args.empty()) tool_calls[idx].arguments += args;
                auto [p_desc, p_cmd] = describe_dream_tool(tool_calls[idx].name, tool_calls[idx].arguments);
                if (!tool_calls[idx].started) {
                    tool_calls[idx].started = true;
                    tool_calls[idx].call_idx = next_call_idx++;
                    if (callbacks.on_tool_start) {
                        callbacks.on_tool_start(tool_calls[idx].call_idx, p_desc, p_cmd);
                    }
                } else if (callbacks.on_tool_update) {
                    callbacks.on_tool_update(tool_calls[idx].call_idx, p_desc, p_cmd);
                }
                if (!tool_calls[idx].name.empty()) {
                    emit_status("calling " + tool_calls[idx].name + "...");
                }
            };

            auto stream_res = provider_->stream_chat_completion(
                http_,
                payload,
                stream_cbs,
                callbacks.should_cancel
            );
            resp = std::move(stream_res.response);
            sse_error_msg = stream_res.sse_error_message;
            if (stream_res.prompt_tokens > 0 || stream_res.completion_tokens > 0) {
                last_used_tokens = stream_res.prompt_tokens + stream_res.completion_tokens;
            }

            if (reasoning_active && callbacks.on_reasoning_clear) {
                callbacks.on_reasoning_clear();
            }

            if ((callbacks.should_cancel && callbacks.should_cancel()) || resp.error == "Cancelled") {
                for (const auto& tc : tool_calls) {
                    if (tc.started && callbacks.on_tool_end) {
                        callbacks.on_tool_end(tc.call_idx, false);
                    }
                }
                if (tool_state.mutated() || !tool_state.completed_actions.empty()) {
                    save_failure_checkpoint("cancelled", "Dream consolidation cancelled.");
                }
                DreamResult cancelled_res;
                cancelled_res.status = "cancelled";
                cancelled_res.message = "Dream consolidation cancelled.";
                return cancelled_res;
            }

            if (!sse_error_msg.empty() && resp.error.empty()) {
                resp.error = sse_error_msg;
            }

            if (resp.ok()) {
                break;
            }

            int server_ctx = 0;
            if (provider_->is_context_exceeded_error(resp, &server_ctx)) {
                if (server_ctx > 0) dream_max_tokens = server_ctx;
                if (dream_compaction_tail_start(messages) > 1) {
                    emit_status("context exceeded; compacting dream context...", true);
                    if (compact_dream_messages(*provider_, http_, model_name, dream_tools, tool_state, messages, callbacks, reasoning_effort_)) {
                        last_used_tokens = estimate_dream_messages_tokens(messages);
                        continue;
                    }
                }
            }

            last_error = resp.error.empty() ? ("HTTP " + std::to_string(resp.status)) : resp.error;
            const bool retryable = (resp.status == 0 || resp.status == 429 || resp.status >= 500);
            if (retryable && error_retries < 2) {
                ++error_retries;
                emit_status("dream request failed (" + last_error + "); retrying...", true);
                if (!sleep_with_cancel(error_retries)) {
                    if (tool_state.mutated() || !tool_state.completed_actions.empty()) {
                        save_failure_checkpoint("cancelled", "Dream consolidation cancelled.");
                    }
                    DreamResult cancelled_res;
                    cancelled_res.status = "cancelled";
                    cancelled_res.message = "Dream consolidation cancelled.";
                    return cancelled_res;
                }
                continue;
            }

            save_failure_checkpoint("failed", last_error);
            DreamResult fail_res;
            fail_res.status = "failed";
            fail_res.message = "Dream cycle failed (" + last_error + "); checkpoint saved and journal preserved for recovery.";
            fail_res.updated_topics = tool_state.updated_topics;
            return fail_res;
        }

        if (!tool_calls.empty()) {
            json tc_json = json::array();
            for (size_t i = 0; i < tool_calls.size(); ++i) {
                if (tool_calls[i].id.empty()) {
                    tool_calls[i].id = "dream_call_" + std::to_string(iter) + "_" + std::to_string(i);
                }
                const std::string& raw_args = tool_calls[i].arguments;
                std::string safe_args = (!raw_args.empty() && json::accept(raw_args))
                    ? raw_args
                    : (raw_args.empty() ? std::string("{}") : json({{"_invalid_arguments", raw_args}}).dump());
                tc_json.push_back({
                    {"id", tool_calls[i].id},
                    {"type", "function"},
                    {"function", {
                        {"name", tool_calls[i].name},
                        {"arguments", std::move(safe_args)}
                    }}
                });
            }

            json amsg = {{"role", "assistant"}, {"tool_calls", tc_json}};
            if (!content_buf.empty()) {
                amsg["content"] = content_buf;
            } else {
                amsg["content"] = nullptr;
            }
            if (!reasoning_buf.empty()) {
                amsg[reasoning_key.empty() ? "reasoning_content" : reasoning_key] = reasoning_buf;
            }
            messages.push_back(std::move(amsg));

            for (auto& tc : tool_calls) {
                bool was_started = tc.started;
                if (!tc.started) {
                    tc.started = true;
                    tc.call_idx = next_call_idx++;
                }
                auto [t_desc, t_cmd] = describe_dream_tool(tc.name, tc.arguments);
                if (!was_started && callbacks.on_tool_start) {
                    callbacks.on_tool_start(tc.call_idx, t_desc, t_cmd);
                } else if (was_started && callbacks.on_tool_update) {
                    callbacks.on_tool_update(tc.call_idx, t_desc, t_cmd);
                }
                emit_status("running " + tc.name + "...", true);
                json parsed_args = json::object();
                std::string tool_output;
                bool parse_ok = true;
                bool tool_ok = false;
                if (!trim_copy(tc.arguments).empty()) {
                    try {
                        parsed_args = json::parse(tc.arguments);
                        if (!parsed_args.is_object()) {
                            parse_ok = false;
                            tool_output = "Error: Tool arguments must be a JSON object.";
                        }
                    } catch (const std::exception& e) {
                        parse_ok = false;
                        tool_output = std::string("Error: Invalid JSON arguments: ") + e.what();
                    }
                }
                if (parse_ok) {
                    tool_output = execute_dream_tool(store_, tc.name, parsed_args, tool_state, &tool_ok);
                    const bool is_mutating_tool =
                        tc.name == "dream_write_memory" ||
                        tc.name == "dream_edit_memory" ||
                        tc.name == "dream_write_topic" ||
                        tc.name == "dream_edit_topic" ||
                        tc.name == "dream_delete_topic";
                    if (tool_ok && is_mutating_tool) {
                        tool_state.record_action(t_desc);
                    }
                }
                if (callbacks.on_tool_output && !tool_output.empty()) {
                    callbacks.on_tool_output(tc.call_idx, tool_output + "\n");
                }
                if (callbacks.on_tool_end) {
                    callbacks.on_tool_end(tc.call_idx, tool_ok);
                }
                messages.push_back({
                    {"role", "tool"},
                    {"tool_call_id", tc.id},
                    {"content", tool_output}
                });
            }

            if (tool_state.finished) {
                break;
            }
            if (!tool_state.mutated() && iter == MAX_DREAM_ITERS - 3) {
                messages.push_back(build_dream_system_note(
                    provider_.get(),
                    "You have only 3 iterations left and have not made any updates yet. Stop searching now; either apply your consolidation edits to memory.md / topics/ or call dream_finish."
                ));
            }
            continue;
        }

        // No tool calls returned in this turn.
        if (tool_state.mutated()) {
            tool_state.finished = true;
            std::string trimmed_content = trim_copy(content_buf);
            if (!trimmed_content.empty()) {
                tool_state.summary = trimmed_content;
            } else if (tool_state.summary.empty()) {
                tool_state.summary = "Consolidated episodic memories into memory.md and topics.";
            }
            break;
        }

        // Legacy single-shot JSON fallback for models/mocks that output JSON directly.
        std::string raw_response = !content_buf.empty() ? content_buf : reasoning_buf;
        json parsed = extract_json_block(raw_response);
        if (parsed.is_object() && parsed.contains("updated_memory_md") && parsed["updated_memory_md"].is_string()) {
            emit_status("applying updates to memory.md & topics...", true);
            std::string new_memory_md = trim_copy(parsed["updated_memory_md"].get<std::string>());
            store_.write_memory(new_memory_md);
            tool_state.wrote_memory = true;

            if (parsed.contains("topic_updates") && parsed["topic_updates"].is_object()) {
                for (auto it = parsed["topic_updates"].begin(); it != parsed["topic_updates"].end(); ++it) {
                    if (it.value().is_string()) {
                        std::string topic_content = it.value().get<std::string>();
                        if (!trim_copy(topic_content).empty()) {
                            std::string slug = store_.write_topic(it.key(), topic_content, "replace");
                            tool_state.record_updated_topic(slug);
                        }
                    }
                }
            }

            tool_state.summary = parsed.value("dream_summary", "Consolidated episodic memories into memory.md.");
            tool_state.pruned_count = parsed.value("pruned_count", 0);
            tool_state.finished = true;
            break;
        }

        if (prose_nudges < MAX_PROSE_NUDGES && iter + 1 < MAX_DREAM_ITERS) {
            ++prose_nudges;
            if (!content_buf.empty()) {
                messages.push_back({{"role", "assistant"}, {"content", content_buf}});
            }
            messages.push_back(build_dream_system_note(
                provider_.get(),
                "The user cannot see this output — you are on your own during dreaming, and plain text responses are neither shown nor saved. "
                "Please use your dream tools (dream_edit_memory, dream_edit_topic, dream_write_memory, dream_write_topic, dream_delete_topic, etc.) to consolidate memory and then call dream_finish."
            ));
            continue;
        }

        save_failure_checkpoint("failed", "Model output did not use dream tools or match JSON schema");
        DreamResult fail_res;
        fail_res.status = "failed";
        fail_res.message = "Dream cycle failed (model output did not use dream tools); checkpoint saved and journal preserved.";
        fail_res.updated_topics = tool_state.updated_topics;
        return fail_res;
    }

    if (!tool_state.finished && !tool_state.mutated()) {
        save_failure_checkpoint("failed", "Dream loop reached max iterations without updates");
        DreamResult fail_res;
        fail_res.status = "failed";
        fail_res.message = "Dream cycle failed (reached max iterations without updates); checkpoint saved and journal preserved.";
        fail_res.updated_topics = tool_state.updated_topics;
        return fail_res;
    }

    emit_status("archiving journal & saving dream log...", true);

    std::string archive_path = store_.archive_active_journal(active_entries);
    std::string summary = tool_state.summary.empty()
        ? "Consolidated episodic memories into memory.md."
        : tool_state.summary;
    int pruned_count = tool_state.pruned_count;

    std::string notes = "Archived to " + archive_path + "\n\nSummary:\n" + summary;
    if (!tool_state.deleted_topics.empty()) {
        notes += "\n\nDeleted topics:";
        for (const auto& dt : tool_state.deleted_topics) {
            notes += " " + dt;
        }
    }
    std::string dream_file = store_.save_dream(
        summary,
        static_cast<int>(active_entries.size()),
        pruned_count,
        tool_state.updated_topics,
        model_name,
        notes
    );

    mark_dream_done();
    store_.clear_dream_checkpoint();

    DreamResult ok_res;
    ok_res.status = "success";
    ok_res.summary = summary;
    ok_res.message = summary;
    ok_res.dream_file = dream_file;
    ok_res.processed_entries = static_cast<int>(active_entries.size());
    ok_res.pruned_entries = pruned_count;
    ok_res.updated_topics = std::move(tool_state.updated_topics);
    return ok_res;
}

std::string MemoryManager::execute_tool(
    const std::string& name,
    const nlohmann::json& arguments,
    bool* out_ok,
    const std::string& current_thread_id
) {
    auto set_ok = [&](bool v) {
        if (out_ok) *out_ok = v;
    };

    if (name == "memory_read") {
        std::string query = arguments.contains("query") && arguments["query"].is_string()
            ? trim_copy(arguments["query"].get<std::string>()) : "";
        if (query.empty()) {
            set_ok(false);
            return "Error: 'query' parameter is required for memory_read.";
        }
        auto results = store_.search(query, current_thread_id);
        set_ok(true);
        if (results.empty()) {
            return "No memories found matching query '" + query + "'.";
        }
        std::ostringstream oss;
        oss << "Found " << results.size() << " matches for '" << query << "':\n";
        for (const auto& r : results) {
            oss << "- [" << r.file << ":L" << r.line << "] " << r.text << "\n";
        }
        return oss.str();
    }

    if (name == "memory_record") {
        std::string content = arguments.contains("content") && arguments["content"].is_string()
            ? trim_copy(arguments["content"].get<std::string>()) : "";
        if (content.empty()) {
            set_ok(false);
            return "Error: 'content' parameter is required.";
        }
        std::string cat = arguments.contains("category") && arguments["category"].is_string()
            ? arguments["category"].get<std::string>() : "fact";
        std::string imp = arguments.contains("importance") && arguments["importance"].is_string()
            ? arguments["importance"].get<std::string>() : "normal";

        auto entry = store_.record_journal(content, cat, imp);
        set_ok(true);
        return "Recorded episodic memory [" + entry.category + " | " + entry.importance + "]: " +
               entry.content + " (ID: " + entry.id + "). Will be consolidated during the next dream cycle.";
    }

    set_ok(false);
    return "Unknown memory tool: '" + name + "'.";
}

nlohmann::json MemoryManager::execute_python_memory_rpc(
    const nlohmann::json& request,
    const std::string& current_thread_id
) {
    const std::string op = request.value("op", "");
    if (op == "search") {
        std::string query = request.contains("query") && request["query"].is_string()
            ? trim_copy(request["query"].get<std::string>()) : "";
        if (query.empty()) {
            return {{"ok", false}, {"error", "'query' must be a non-empty string"}};
        }
        auto results = store_.search(query, current_thread_id, store_.model_id());
        if (results.empty()) {
            return {{"ok", true}, {"result", "No memories found matching query '" + query + "'."}};
        }
        std::ostringstream oss;
        oss << "Found " << results.size() << " matches for '" << query << "':\n";
        for (const auto& r : results) {
            oss << "- [" << r.file << ":L" << r.line << "] " << r.text << "\n";
        }
        return {{"ok", true}, {"result", oss.str()}};
    }

    if (op == "read_topic") {
        std::string filename = request.contains("filename") && request["filename"].is_string()
            ? trim_copy(request["filename"].get<std::string>()) : "";
        if (filename.empty()) {
            return {{"ok", false}, {"error", "'filename' must be a non-empty string"}};
        }
        std::string content;
        if (!store_.read_topic(filename, content)) {
            auto topics = store_.list_topics();
            std::string msg = "Topic '" + filename + "' not found.";
            if (!topics.empty()) {
                msg += " Available topics: ";
                for (size_t i = 0; i < topics.size(); ++i) {
                    if (i > 0) msg += ", ";
                    msg += topics[i].filename;
                }
            }
            return {{"ok", false}, {"error", msg}};
        }
        std::optional<int> start_line;
        std::optional<int> end_line;
        if (request.contains("start_line") && request["start_line"].is_number_integer()) {
            start_line = request["start_line"].get<int>();
        }
        if (request.contains("end_line") && request["end_line"].is_number_integer()) {
            end_line = request["end_line"].get<int>();
        }
        std::string formatted = format_lines_with_numbers(content, start_line, end_line);
        if (formatted.size() > 12000) {
            formatted = truncate_utf8_snippet(formatted, 12000) +
                        "\n... [truncated; pass start_line/end_line to read further]";
        }
        return {{"ok", true}, {"result", formatted}};
    }

    if (op == "record_note") {
        std::string content = request.contains("content") && request["content"].is_string()
            ? trim_copy(request["content"].get<std::string>()) : "";
        if (content.empty()) {
            return {{"ok", false}, {"error", "'content' must be a non-empty string"}};
        }
        std::string cat = request.contains("category") && request["category"].is_string()
            ? trim_copy(request["category"].get<std::string>()) : "fact";
        if (cat.empty()) cat = "fact";
        std::string imp = request.contains("importance") && request["importance"].is_string()
            ? trim_copy(request["importance"].get<std::string>()) : "normal";
        if (imp.empty()) imp = "normal";

        auto entry = store_.record_journal(content, cat, imp);
        return {
            {"ok", true},
            {"result", "Recorded episodic memory [" + entry.category + " | " + entry.importance + "]: " +
                       entry.content + " (ID: " + entry.id + "). Will be consolidated during the next dream cycle."}
        };
    }

    if (op == "search_threads") {
        std::string query = request.contains("query") && request["query"].is_string()
            ? trim_copy(request["query"].get<std::string>()) : "";
        size_t limit = 10;
        if (request.contains("limit") && request["limit"].is_number_integer()) {
            int lim = request["limit"].get<int>();
            if (lim > 0) limit = static_cast<size_t>(std::min(lim, 50));
        }
        std::string since = request.contains("since") && request["since"].is_string()
            ? trim_copy(request["since"].get<std::string>()) : "";
        std::string until = request.contains("until") && request["until"].is_string()
            ? trim_copy(request["until"].get<std::string>()) : "";
        std::string sort = request.contains("sort") && request["sort"].is_string()
            ? trim_copy(request["sort"].get<std::string>()) : "";
        std::time_t since_epoch = 0;
        std::time_t until_epoch = 0;
        if (!since.empty() && !parse_search_bound(since, since_epoch, false)) {
            return {{"ok", false}, {"error", "'since' must be YYYY-MM-DD or a full ISO-8601 timestamp"}};
        }
        if (!until.empty() && !parse_search_bound(until, until_epoch, true)) {
            return {{"ok", false}, {"error", "'until' must be YYYY-MM-DD or a full ISO-8601 timestamp"}};
        }
        if (!sort.empty() && sort != "relevance" && sort != "recent") {
            return {{"ok", false}, {"error", "'sort' must be 'relevance' or 'recent'"}};
        }
        MemoryStore::ThreadSearchOptions opts;
        opts.since = since;
        opts.until = until;
        opts.sort = sort.empty() ? "relevance" : sort;
        auto matches = store_.search_threads(query, current_thread_id, limit, store_.model_id(), opts);
        if (matches.empty()) {
            return {{"ok", true}, {"result", query.empty()
                ? "No saved conversation threads found."
                : "No conversation threads found matching '" + query + "'."}};
        }
        std::ostringstream oss;
        if (query.empty()) {
            oss << "Recent threads (" << matches.size() << "):\n";
        } else {
            oss << "Found " << matches.size() << " thread(s) matching '" << query << "':\n";
        }
        for (const auto& m : matches) {
            oss << "- id=" << m.thread_id << " (" << m.message_count << " msgs";
            if (!m.timestamp.empty()) oss << ", " << m.timestamp;
            oss << ")\n";
            for (const auto& [msg_idx, snip] : m.snippets) {
                oss << "    [#" << msg_idx << "] " << snip << "\n";
            }
        }
        return {{"ok", true}, {"result", oss.str()}};
    }

    if (op == "read_thread") {
        std::string id = request.contains("id") && request["id"].is_string()
            ? trim_copy(request["id"].get<std::string>()) : "";
        if (id.empty()) {
            return {{"ok", false}, {"error", "'id' must be a non-empty string"}};
        }
        std::string section = request.contains("section") && request["section"].is_string()
            ? request["section"].get<std::string>() : "";
        std::string formatted = store_.format_thread(id, section);
        if (formatted.empty()) {
            return {{"ok", false}, {"error", "Thread '" + id + "' not found."}};
        }
        return {{"ok", true}, {"result", formatted}};
    }

    return {{"ok", false}, {"error", "Unknown memory operation: '" + op + "'"}};
}

} // namespace ciel
