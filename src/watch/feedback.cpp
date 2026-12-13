#include "watch/feedback.hpp"

#include "memory.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <nlohmann/json.hpp>
#include <system_error>

namespace ciel::watch {

namespace fs = std::filesystem;

namespace {

std::string trim_copy(std::string_view sv) {
    const size_t first = sv.find_first_not_of(" \t\r\n\"'");
    if (first == std::string_view::npos) return {};
    const size_t last = sv.find_last_not_of(" \t\r\n\"'");
    return std::string(sv.substr(first, last - first + 1));
}

std::string to_lower_copy(std::string_view sv) {
    std::string out(sv);
    for (char& ch : out) {
        ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    }
    return out;
}

bool contains_icase(std::string_view haystack, std::string_view needle) {
    if (needle.empty()) return false;
    const std::string h = to_lower_copy(haystack);
    const std::string n = to_lower_copy(needle);
    return h.find(n) != std::string::npos;
}

} // namespace

FeedbackManager::FeedbackManager(std::string rules_path, std::string memory_dir)
    : rules_path_(std::move(rules_path))
    , memory_dir_(std::move(memory_dir)) {
    std::lock_guard<std::mutex> lock(mutex_);
    load_locked();
}

bool FeedbackManager::parse_user_correction(
    std::string_view input,
    std::string& out_pattern,
    std::string& out_source
) {
    out_pattern.clear();
    out_source.clear();
    const std::string lower = to_lower_copy(input);
    static constexpr std::array<std::string_view, 7> kPrefixes = {
        "don't notify me about ",
        "do not notify me about ",
        "stop notifying me about ",
        "never notify me about ",
        "ignore notifications about ",
        "mute ",
        "ignore "
    };

    size_t match_pos = std::string::npos;
    size_t prefix_len = 0;
    for (std::string_view p : kPrefixes) {
        const size_t pos = lower.find(p);
        if (pos != std::string::npos) {
            match_pos = pos;
            prefix_len = p.size();
            break;
        }
    }
    if (match_pos == std::string::npos) return false;

    std::string rest = trim_copy(input.substr(match_pos + prefix_len));
    // Strip trailing period if present
    while (!rest.empty() && (rest.back() == '.' || rest.back() == '!')) {
        rest.pop_back();
    }
    rest = trim_copy(rest);
    if (rest.empty()) return false;

    // Optional "from <source>" suffix, e.g. "mute foo from journal"
    const std::string rest_lower = to_lower_copy(rest);
    const size_t from_pos = rest_lower.rfind(" from ");
    if (from_pos != std::string::npos && from_pos > 0) {
        out_source = trim_copy(rest.substr(from_pos + 6));
        out_pattern = trim_copy(rest.substr(0, from_pos));
    } else {
        out_pattern = std::move(rest);
    }
    return !out_pattern.empty();
}

SuppressionRule FeedbackManager::add_suppression(
    std::string pattern,
    std::string source,
    std::string reason,
    bool record_to_memory
) {
    SuppressionRule rule;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const int64_t now_ts = std::chrono::duration_cast<std::chrono::seconds>(
            std::chrono::system_clock::now().time_since_epoch()).count();
        rule.id = "sup-" + std::to_string(now_ts) + "-" + std::to_string(++seq_);
        rule.pattern = trim_copy(pattern);
        rule.source = trim_copy(source);
        rule.reason = reason.empty() ? "user requested suppression" : std::move(reason);
        rule.created_at = now_ts;

        // Replace existing rule with identical (pattern, source) if already present.
        const std::string pat_l = to_lower_copy(rule.pattern);
        const std::string src_l = to_lower_copy(rule.source);
        auto it = std::find_if(rules_.begin(), rules_.end(), [&](const SuppressionRule& r) {
            return to_lower_copy(r.pattern) == pat_l && to_lower_copy(r.source) == src_l;
        });
        if (it != rules_.end()) {
            *it = rule;
        } else {
            rules_.push_back(rule);
        }
        save_locked();
    }

    if (record_to_memory && !rule.pattern.empty()) {
        record_memory_preference(rule);
    }
    return rule;
}

bool FeedbackManager::apply_user_correction(std::string_view input, SuppressionRule* out_rule) {
    std::string pattern;
    std::string source;
    if (!parse_user_correction(input, pattern, source)) {
        return false;
    }
    SuppressionRule rule = add_suppression(
        std::move(pattern),
        std::move(source),
        "user correction: " + std::string(input),
        /*record_to_memory=*/true
    );
    if (out_rule) *out_rule = std::move(rule);
    return true;
}

bool FeedbackManager::remove_suppression(std::string_view pattern_or_id) {
    std::lock_guard<std::mutex> lock(mutex_);
    const std::string target_l = to_lower_copy(trim_copy(pattern_or_id));
    if (target_l.empty()) return false;
    const size_t before = rules_.size();
    rules_.erase(
        std::remove_if(rules_.begin(), rules_.end(), [&](const SuppressionRule& r) {
            return to_lower_copy(r.id) == target_l || to_lower_copy(r.pattern) == target_l;
        }),
        rules_.end()
    );
    if (rules_.size() != before) {
        save_locked();
        return true;
    }
    return false;
}

std::vector<SuppressionRule> FeedbackManager::list_rules() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return rules_;
}

std::optional<SuppressionRule> FeedbackManager::match(const WatchEvent& ev) const {
    std::lock_guard<std::mutex> lock(mutex_);
    for (const auto& rule : rules_) {
        if (rule.pattern.empty()) continue;
        if (!rule.source.empty() && to_lower_copy(rule.source) != to_lower_copy(ev.source)) {
            continue;
        }
        if (contains_icase(ev.text, rule.pattern) || contains_icase(ev.dedup_key, rule.pattern)) {
            return rule;
        }
    }
    return std::nullopt;
}

void FeedbackManager::record_memory_preference(const SuppressionRule& rule) const {
    if (memory_dir_.empty()) return;
    try {
        ciel::MemoryStore store(memory_dir_);
        std::string entry = "Notification preference: do not notify about \"" + rule.pattern + "\"";
        if (!rule.source.empty()) {
            entry += " (source: " + rule.source + ")";
        }
        if (!rule.reason.empty()) {
            entry += " — " + rule.reason;
        }
        (void)store.record_journal(entry, "preference", "high");
    } catch (...) {}
}

void FeedbackManager::load_locked() {
    if (rules_path_.empty()) return;
    std::ifstream ifs(rules_path_);
    if (!ifs.is_open()) return;
    try {
        nlohmann::json j = nlohmann::json::parse(ifs);
        if (!j.is_object() || !j.contains("rules") || !j["rules"].is_array()) return;
        seq_ = j.value("seq", uint64_t{0});
        rules_.clear();
        for (const auto& item : j["rules"]) {
            if (!item.is_object()) continue;
            SuppressionRule r;
            r.id = item.value("id", "");
            r.pattern = item.value("pattern", "");
            r.source = item.value("source", "");
            r.reason = item.value("reason", "");
            r.created_at = item.value("created_at", int64_t{0});
            if (!r.pattern.empty()) {
                rules_.push_back(std::move(r));
            }
        }
    } catch (...) {}
}

void FeedbackManager::save_locked() const {
    if (rules_path_.empty()) return;
    try {
        fs::path p(rules_path_);
        if (p.has_parent_path()) {
            std::error_code ec;
            fs::create_directories(p.parent_path(), ec);
        }
        nlohmann::json arr = nlohmann::json::array();
        for (const auto& r : rules_) {
            arr.push_back({
                {"id", r.id},
                {"pattern", r.pattern},
                {"source", r.source},
                {"reason", r.reason},
                {"created_at", r.created_at}
            });
        }
        nlohmann::json j = {
            {"seq", seq_},
            {"rules", std::move(arr)}
        };
        const std::string tmp = rules_path_ + ".tmp";
        {
            std::ofstream ofs(tmp, std::ios::binary | std::ios::trunc);
            if (!ofs.is_open()) return;
            ofs << j.dump(2) << "\n";
            ofs.flush();
            if (!ofs.good()) return;
        }
        std::error_code ec;
        fs::rename(tmp, rules_path_, ec);
        if (ec) {
            fs::remove(tmp, ec);
        }
    } catch (...) {}
}

} // namespace ciel::watch
