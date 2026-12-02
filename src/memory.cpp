#include "memory.hpp"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <random>
#include <sstream>

namespace tenso {

namespace fs = std::filesystem;
using json = nlohmann::json;

namespace {

constexpr const char* INITIAL_MEMORY_MD =
R"(# Core Agent Memory

## User Profile & Directives

## Active Projects & Goals

## Knowledge & Decisions

## Topic Directory
)";

constexpr const char* DREAM_SYSTEM_PROMPT =
R"(You are the Subconscious Memory Consolidator ("The Dreamer") of an AI system.
During human sleep, the brain replays episodic memory, merges experiences into neocortical knowledge, resolves contradictions, and prunes ephemeral noise.

Your mission:
1. Examine the current working memory (memory.md), relevant topic pages, and the new episodic journal entries.
2. Filter out ephemeral noise (one-off debug commands, trivial chatter, transient errors).
3. Extract and integrate enduring user preferences, active project updates, facts, and architectural rules.
4. Detect and resolve contradictions: newer observations supersede older facts.
5. Keep memory.md compact, clean Markdown (target < 250 lines). Move deep topic knowledge into specific topic updates.
6. Output MUST be valid JSON with this exact schema:
{
  "updated_memory_md": "<full revised markdown for memory.md>",
  "topic_updates": {
    "<topic_name>": "<markdown content for topics/<topic_name>.md>"
  },
  "pruned_count": <number of noise entries discarded>,
  "dream_summary": "<concise bullet points of what was learned, updated, and pruned>"
}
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

std::string to_lower_copy(const std::string& s) {
    std::string out = s;
    for (char& ch : out) {
        ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    }
    return out;
}

std::string utc_iso_now(std::time_t t = 0) {
    if (t == 0) t = std::time(nullptr);
    std::tm tm_utc{};
    gmtime_r(&t, &tm_utc);
    char buf[64];
    std::snprintf(
        buf, sizeof(buf), "%04d-%02d-%02dT%02d:%02d:%02d+00:00",
        tm_utc.tm_year + 1900, tm_utc.tm_mon + 1, tm_utc.tm_mday,
        tm_utc.tm_hour, tm_utc.tm_min, tm_utc.tm_sec
    );
    return std::string(buf);
}

std::string utc_compact_ts(std::time_t t = 0) {
    if (t == 0) t = std::time(nullptr);
    std::tm tm_utc{};
    gmtime_r(&t, &tm_utc);
    char buf[64];
    std::snprintf(
        buf, sizeof(buf), "%04d%02d%02d_%02d%02d%02d",
        tm_utc.tm_year + 1900, tm_utc.tm_mon + 1, tm_utc.tm_mday,
        tm_utc.tm_hour, tm_utc.tm_min, tm_utc.tm_sec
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

std::string url_encode(const std::string& value) {
    std::ostringstream escaped;
    escaped.fill('0');
    escaped << std::hex;
    for (unsigned char c : value) {
        if (std::isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') {
            escaped << c;
        } else {
            escaped << std::uppercase << '%' << std::setw(2) << int(c) << std::nouppercase;
        }
    }
    return escaped.str();
}

} // namespace

// ---------------------------------------------------------------------------
// MemoryStore
// ---------------------------------------------------------------------------

MemoryStore::MemoryStore(std::string memory_dir)
    : memory_dir_(std::move(memory_dir)) {
    fs::path base(memory_dir_);
    topics_dir_ = (base / "topics").string();
    journal_dir_ = (base / "journal").string();
    archive_dir_ = (base / "journal" / "archive").string();
    dreams_dir_ = (base / "dreams").string();
    memory_file_ = (base / "memory.md").string();
    active_journal_file_ = (base / "journal" / "active.jsonl").string();
    dream_state_file_ = (base / "dream_state.json").string();
    init_filesystem();
}

void MemoryStore::init_filesystem() {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    try {
        fs::create_directories(topics_dir_);
        fs::create_directories(archive_dir_);
        fs::create_directories(dreams_dir_);

        if (!fs::exists(memory_file_)) {
            write_file_atomic(memory_file_, INITIAL_MEMORY_MD);
        }
        if (!fs::exists(active_journal_file_)) {
            std::ofstream ofs(active_journal_file_, std::ios::app);
        }
        initialized_ = fs::exists(memory_dir_) && fs::is_directory(memory_dir_);
    } catch (...) {
        initialized_ = false;
    }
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
    return write_file_atomic(memory_file_, content);
}

bool MemoryStore::read_topic(const std::string& topic_name, std::string& out_content) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    std::string stripped = topic_name;
    if (stripped.rfind("topics/", 0) == 0) {
        stripped = stripped.substr(7);
    }
    if (stripped.size() > 3 && stripped.substr(stripped.size() - 3) == ".md") {
        stripped = stripped.substr(0, stripped.size() - 3);
    }
    std::string slug = sanitize_slug(stripped);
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
    std::string stripped = topic_name;
    if (stripped.rfind("topics/", 0) == 0) {
        stripped = stripped.substr(7);
    }
    if (stripped.size() > 3 && stripped.substr(stripped.size() - 3) == ".md") {
        stripped = stripped.substr(0, stripped.size() - 3);
    }
    std::string slug = sanitize_slug(stripped);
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

    write_file_atomic(path.string(), new_content);
    ensure_topic_in_index(slug);
    return slug;
}

void MemoryStore::ensure_topic_in_index(const std::string& slug) {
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

std::vector<SearchMatch> MemoryStore::search(const std::string& query) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    std::vector<SearchMatch> results;
    std::vector<std::string> terms;
    std::istringstream iss(query);
    std::string tok;
    while (iss >> tok) {
        if (tok.size() > 1) {
            terms.push_back(to_lower_copy(tok));
        }
    }
    if (terms.empty()) return results;

    auto scan_text = [&](const std::string& file_label, const std::string& text) {
        std::istringstream lines(text);
        std::string line;
        int line_no = 0;
        while (std::getline(lines, line)) {
            ++line_no;
            std::string lower_line = to_lower_copy(line);
            int matches = 0;
            for (const auto& t : terms) {
                if (lower_line.find(t) != std::string::npos) {
                    ++matches;
                }
            }
            if (matches > 0) {
                results.push_back(SearchMatch{file_label, line_no, matches, trim_copy(line)});
            }
        }
    };

    scan_text("memory.md", read_memory());
    for (const auto& t : list_topics()) {
        std::string text;
        if (read_file_text(t.path, text)) {
            scan_text("topics/" + t.filename, text);
        }
    }

    std::stable_sort(results.begin(), results.end(), [](const SearchMatch& a, const SearchMatch& b) {
        return a.score > b.score;
    });
    if (results.size() > 20) {
        results.resize(20);
    }
    return results;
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
    json j = {
        {"last_triggered_slot", static_cast<long long>(slot_epoch)},
        {"last_dream_epoch", static_cast<long long>(dream_epoch)},
        {"last_dream_utc", utc_iso_now(dream_epoch)}
    };
    write_file_atomic(dream_state_file_, j.dump(2) + "\n");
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
    bool auto_dream_enabled
)
    : store_(std::move(memory_dir)),
      llama_url_(std::move(llama_url)),
      dream_times_(std::move(dream_times)),
      auto_dream_enabled_(auto_dream_enabled) {
    while (!llama_url_.empty() && llama_url_.back() == '/') {
        llama_url_.pop_back();
    }
}

void MemoryManager::set_preferred_model(std::string model) {
    preferred_model_ = std::move(model);
}

void MemoryManager::set_llama_url(std::string url) {
    llama_url_ = std::move(url);
    while (!llama_url_.empty() && llama_url_.back() == '/') {
        llama_url_.pop_back();
    }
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

bool MemoryManager::record_journal(
    const std::string& content,
    const std::string& category,
    const std::string& importance
) {
    if (trim_copy(content).empty()) return false;
    store_.record_journal(content, category, importance);
    return true;
}

bool MemoryManager::should_auto_dream(std::time_t now) {
    if (!auto_dream_enabled_ || !store_.is_initialized()) return false;
    {
        std::lock_guard<std::mutex> lock(dream_mutex_);
        if (is_dreaming_) return false;
    }
    if (now == 0) now = std::time(nullptr);
    std::time_t last_slot = store_.load_last_triggered_slot();
    std::time_t due_slot = 0;
    return DreamScheduler::is_dream_due(dream_times_, now, last_slot, due_slot);
}

std::string MemoryManager::get_active_model(bool allow_unloaded) {
    if (llama_url_.empty()) return "";
    auto resp = http_.get(llama_url_ + "/v1/models", 5000);
    if (!resp.ok()) {
        return allow_unloaded ? preferred_model_ : "";
    }
    try {
        auto j = json::parse(resp.body);
        if (!j.contains("data") || !j["data"].is_array()) {
            return allow_unloaded ? preferred_model_ : "";
        }
        const auto& models = j["data"];
        for (const auto& m : models) {
            if (m.contains("status") && m["status"].value("value", "") == "loaded") {
                std::string id = m.value("id", "");
                if (!id.empty()) return id;
            }
        }
        if (allow_unloaded) {
            if (!preferred_model_.empty()) return preferred_model_;
            for (const auto& m : models) {
                std::string id = m.value("id", "");
                if (!id.empty()) return id;
            }
        }
    } catch (...) {}
    return "";
}

bool MemoryManager::is_model_busy(const std::string& model_name) {
    if (llama_url_.empty() || model_name.empty()) return false;
    auto resp = http_.get(llama_url_ + "/slots?model=" + url_encode(model_name), 3000);
    if (!resp.ok()) return false;
    try {
        auto j = json::parse(resp.body);
        if (j.is_array()) {
            for (const auto& slot : j) {
                if (slot.is_object() && slot.value("is_processing", false)) {
                    return true;
                }
            }
        }
    } catch (...) {}
    return false;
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
        std::string updated = rtrim_copy(current_memory) + "\n\n## Unconsolidated Notes (Heuristic Backup)\n" + notes.str();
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

std::string format_dream_chars(size_t chars) {
    if (chars < 1000) {
        return std::to_string(chars) + " chars";
    }
    std::ostringstream oss;
    oss << std::fixed << std::setprecision(1) << (static_cast<double>(chars) / 1000.0) << "k chars";
    return oss.str();
}

std::string format_dream_progress(const std::string& stage, size_t chars, double tps) {
    std::ostringstream oss;
    oss << stage << " (" << format_dream_chars(chars);
    if (tps > 0.0) {
        oss << ", " << std::fixed << std::setprecision(1) << tps << " tok/s";
    }
    oss << ")";
    return oss.str();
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

    struct DreamGuard {
        std::mutex& mtx;
        bool& flag;
        ~DreamGuard() {
            std::lock_guard<std::mutex> lock(mtx);
            flag = false;
        }
    } guard{dream_mutex_, is_dreaming_};

    if (now == 0) now = std::time(nullptr);
    std::time_t due_slot = DreamScheduler::latest_passed_slot(dream_times_, now);

    auto mark_slot_done = [&]() {
        if (due_slot > 0) {
            std::time_t prev = store_.load_last_triggered_slot();
            if (due_slot > prev) {
                store_.save_last_triggered_slot(due_slot, now);
            }
        }
    };

    auto active_entries = store_.get_active_journal();
    if (active_entries.empty() && !force) {
        mark_slot_done();
        DreamResult skip;
        skip.status = "skipped";
        skip.message = "No new episodic entries to consolidate";
        return skip;
    }

    std::string current_memory = store_.read_memory();
    auto topics = store_.list_topics();

    std::string model_name = get_active_model(force);
    if (model_name.empty()) {
        DreamResult post;
        post.status = "postponed";
        post.message = "No model is currently loaded in llama-server. Dream consolidation postponed; all episodic entries preserved in journal.";
        return post;
    }

    if (!force && is_model_busy(model_name)) {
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
    user_prompt << "### Current Working Memory (memory.md):\n"
                << "```markdown\n" << current_memory << "\n```\n\n"
                << "### Available Topic Pages:\n"
                << topics_list << "\n\n"
                << "### Unconsolidated Episodic Journal Entries:\n"
                << "```json\n" << entries_json.dump(2) << "\n```\n\n"
                << "Analyze the journal entries, prune noise, reconcile new knowledge into memory.md, "
                << "update or create topic pages as needed, and produce the consolidation JSON.\n";

    json payload = {
        {"model", model_name},
        {"messages", json::array({
            {{"role", "system"}, {"content", DREAM_SYSTEM_PROMPT}},
            {{"role", "user"}, {"content", user_prompt.str()}}
        })},
        {"temperature", 0.2},
        {"max_tokens", 8192},
        {"stream", true},
        {"return_progress", true},
        {"stream_options", {{"include_usage", true}}}
    };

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

    std::string content_buf;
    std::string reasoning_buf;
    bool reasoning_active = false;
    bool content_started = false;
    double predicted_tps = 0.0;

    auto resp = http_.post_sse(
        llama_url_ + "/v1/chat/completions",
        payload.dump(),
        [&](const std::string& data) {
            if (data == "[DONE]") return;
            try {
                auto chunk = json::parse(data);
                if (chunk.contains("prompt_progress") && chunk["prompt_progress"].is_object()) {
                    const auto& pp = chunk["prompt_progress"];
                    int total = pp.value("total", 0);
                    int cache = pp.value("cache", 0);
                    int processed = pp.value("processed", 0);
                    if (total > 0) {
                        if (callbacks.on_prompt_progress) {
                            callbacks.on_prompt_progress(processed, total, cache);
                        }
                        int pct = processed * 100 / total;
                        std::string st = "prefill " + std::to_string(pct) + "% (" +
                                         std::to_string(processed) + "/" + std::to_string(total);
                        if (cache > 0) st += ", kv:" + std::to_string(cache);
                        st += ")";
                        emit_status(st, processed >= total);
                    }
                }
                if (chunk.contains("timings") && chunk["timings"].is_object()) {
                    const auto& tm = chunk["timings"];
                    if (tm.contains("predicted_per_second") && tm["predicted_per_second"].is_number()) {
                        predicted_tps = tm["predicted_per_second"].get<double>();
                    }
                }
                if (!chunk.contains("choices") || !chunk["choices"].is_array() || chunk["choices"].empty()) {
                    return;
                }
                const auto& delta = chunk["choices"][0]["delta"];
                for (const char* rk : {"reasoning_content", "reasoning"}) {
                    if (delta.contains(rk) && delta[rk].is_string()) {
                        std::string rtok = delta[rk].get<std::string>();
                        if (!rtok.empty()) {
                            bool first_reasoning = !reasoning_active;
                            reasoning_active = true;
                            reasoning_buf += rtok;
                            if (callbacks.on_reasoning_delta) {
                                callbacks.on_reasoning_delta(rtok);
                            }
                            emit_status(
                                format_dream_progress("thinking", reasoning_buf.size(), predicted_tps),
                                first_reasoning
                            );
                        }
                    }
                }
                if (delta.contains("content") && delta["content"].is_string()) {
                    std::string tok = delta["content"].get<std::string>();
                    if (!tok.empty()) {
                        if (reasoning_active) {
                            reasoning_active = false;
                            if (callbacks.on_reasoning_clear) {
                                callbacks.on_reasoning_clear();
                            }
                        }
                        bool first_content = !content_started;
                        content_started = true;
                        content_buf += tok;
                        if (callbacks.on_content_delta) {
                            callbacks.on_content_delta(tok);
                        }
                        emit_status(
                            format_dream_progress("generating", content_buf.size(), predicted_tps),
                            first_content
                        );
                    }
                }
            } catch (...) {}
        },
        callbacks.should_cancel,
        /*timeout_ms=*/0
    );

    if (reasoning_active && callbacks.on_reasoning_clear) {
        callbacks.on_reasoning_clear();
    }

    if ((callbacks.should_cancel && callbacks.should_cancel()) || resp.error == "Cancelled") {
        DreamResult cancelled_res;
        cancelled_res.status = "cancelled";
        cancelled_res.message = "Dream consolidation cancelled.";
        return cancelled_res;
    }

    if (!resp.ok()) {
        std::string err = resp.error.empty() ? ("HTTP " + std::to_string(resp.status)) : resp.error;
        DreamResult fb = fallback_consolidation(active_entries, current_memory, err);
        mark_slot_done();
        return fb;
    }

    std::string raw_response = !content_buf.empty() ? content_buf : reasoning_buf;

    json parsed = extract_json_block(raw_response);
    if (!parsed.is_object() || !parsed.contains("updated_memory_md") || !parsed["updated_memory_md"].is_string()) {
        DreamResult fb = fallback_consolidation(active_entries, current_memory, "Model output did not match JSON schema");
        mark_slot_done();
        return fb;
    }

    emit_status("applying updates to memory.md & topics...", true);

    std::string new_memory_md = trim_copy(parsed["updated_memory_md"].get<std::string>());
    store_.write_memory(new_memory_md);

    std::vector<std::string> updated_topic_names;
    if (parsed.contains("topic_updates") && parsed["topic_updates"].is_object()) {
        for (auto it = parsed["topic_updates"].begin(); it != parsed["topic_updates"].end(); ++it) {
            if (it.value().is_string()) {
                std::string topic_content = it.value().get<std::string>();
                if (!trim_copy(topic_content).empty()) {
                    store_.write_topic(it.key(), topic_content, "replace");
                    updated_topic_names.push_back(it.key());
                }
            }
        }
    }

    std::string archive_path = store_.archive_active_journal(active_entries);
    std::string summary = parsed.value("dream_summary", "Consolidated episodic memories into memory.md.");
    int pruned_count = parsed.value("pruned_count", 0);

    std::string notes = "Archived to " + archive_path + "\n\nSummary:\n" + summary;
    std::string dream_file = store_.save_dream(
        summary,
        static_cast<int>(active_entries.size()),
        pruned_count,
        updated_topic_names,
        model_name,
        notes
    );

    mark_slot_done();

    DreamResult ok_res;
    ok_res.status = "success";
    ok_res.summary = summary;
    ok_res.message = summary;
    ok_res.dream_file = dream_file;
    ok_res.processed_entries = static_cast<int>(active_entries.size());
    ok_res.pruned_entries = pruned_count;
    ok_res.updated_topics = std::move(updated_topic_names);
    return ok_res;
}

std::string MemoryManager::execute_tool(
    const std::string& name,
    const nlohmann::json& arguments,
    bool* out_ok,
    const DreamCallbacks& dream_callbacks
) {
    auto set_ok = [&](bool v) {
        if (out_ok) *out_ok = v;
    };

    if (name == "memory_read") {
        std::string query = arguments.contains("query") && arguments["query"].is_string()
            ? arguments["query"].get<std::string>() : "";
        std::string topic = arguments.contains("topic") && arguments["topic"].is_string()
            ? arguments["topic"].get<std::string>() : "";

        if (!trim_copy(query).empty()) {
            auto results = store_.search(query);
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

        if (!trim_copy(topic).empty() && topic != "memory.md" && topic != "memory") {
            std::string content;
            if (store_.read_topic(topic, content)) {
                set_ok(true);
                return content;
            }
            set_ok(false);
            auto topics = list_topics();
            std::string avail;
            for (size_t i = 0; i < topics.size(); ++i) {
                if (i > 0) avail += ", ";
                avail += topics[i];
            }
            return "Topic '" + topic + "' not found. Available topics: " + (avail.empty() ? "None" : avail);
        }

        set_ok(true);
        return store_.read_memory();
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

    if (name == "memory_update_topic") {
        std::string topic = arguments.contains("topic") && arguments["topic"].is_string()
            ? trim_copy(arguments["topic"].get<std::string>()) : "";
        std::string content = arguments.contains("content") && arguments["content"].is_string()
            ? trim_copy(arguments["content"].get<std::string>()) : "";
        std::string mode = arguments.contains("mode") && arguments["mode"].is_string()
            ? arguments["mode"].get<std::string>() : "append";
        if (topic.empty() || content.empty()) {
            set_ok(false);
            return "Error: 'topic' and 'content' parameters are required.";
        }
        std::string slug = store_.write_topic(topic, content, mode);
        set_ok(true);
        return "Topic 'topics/" + slug + ".md' successfully updated (" + mode + " mode).";
    }

    if (name == "memory_dream") {
        bool force = arguments.contains("force") && arguments["force"].is_boolean()
            ? arguments["force"].get<bool>() : false;
        DreamResult res = trigger_dream(force, 0, dream_callbacks);
        if (res.status == "cancelled") {
            set_ok(false);
            return "Dream cancelled.";
        }
        set_ok(res.status == "success" || res.status == "partial" || res.status == "skipped");
        if (res.status == "success") {
            return "Dreaming complete: " + res.summary + " (Processed " +
                   std::to_string(res.processed_entries) + " entries, pruned " +
                   std::to_string(res.pruned_entries) + " noise items).";
        }
        if (res.status == "skipped") {
            return "Dream skipped: No new episodic memories to consolidate. Pass force=true to force.";
        }
        if (res.status == "postponed") {
            return "Dream postponed: " + res.message;
        }
        if (res.status == "busy") {
            return "Dream already in progress.";
        }
        return "Dream status: " + (res.message.empty() ? res.status : res.message);
    }

    set_ok(false);
    return "Unknown memory tool: '" + name + "'.";
}

} // namespace tenso
