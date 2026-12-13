#pragma once

#include "watch/watch_event.hpp"

#include <cstdint>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

namespace ciel::watch {

struct SuppressionRule {
    std::string id;
    std::string pattern;     // case-insensitive substring match against event text
    std::string source;      // optional source filter (empty = all sources)
    std::string reason;      // user-supplied or inferred explanation
    int64_t created_at = 0;
};

/// Records user notification corrections ("don't notify me about X") into both
/// local suppression rules (for instant RulePreFilter matching) and long-term memory.
class FeedbackManager {
public:
    FeedbackManager(std::string rules_path, std::string memory_dir);

    /// Adds a suppression rule and records the preference in long-term memory journal.
    SuppressionRule add_suppression(
        std::string pattern,
        std::string source = "",
        std::string reason = "user requested suppression",
        bool record_to_memory = true
    );

    /// Parses natural-language feedback such as "don't notify me about X" or "mute X".
    /// Returns true if a correction pattern was extracted.
    static bool parse_user_correction(
        std::string_view input,
        std::string& out_pattern,
        std::string& out_source
    );

    /// Convenience helper: parses natural language and records suppression + memory.
    bool apply_user_correction(std::string_view input, SuppressionRule* out_rule = nullptr);

    bool remove_suppression(std::string_view pattern_or_id);
    [[nodiscard]] std::vector<SuppressionRule> list_rules() const;

    /// Returns the matching rule if this event is suppressed by a user correction.
    [[nodiscard]] std::optional<SuppressionRule> match(const WatchEvent& ev) const;

private:
    void load_locked();
    void save_locked() const;
    void record_memory_preference(const SuppressionRule& rule) const;

    std::string rules_path_;
    std::string memory_dir_;
    std::vector<SuppressionRule> rules_;
    uint64_t seq_ = 0;
    mutable std::mutex mutex_;
};

} // namespace ciel::watch
