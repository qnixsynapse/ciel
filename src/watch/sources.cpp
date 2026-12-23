#include "watch/sources.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <cstdio>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <nlohmann/json.hpp>
#include <regex>
#include <sstream>
#include <sys/stat.h>
#include <system_error>

namespace ciel::watch {

namespace fs = std::filesystem;

namespace {

bool write_json_file_atomic(const std::string& path, const nlohmann::json& doc) {
    if (path.empty()) return false;
    try {
        fs::path p(path);
        if (p.has_parent_path()) {
            std::error_code ec;
            fs::create_directories(p.parent_path(), ec);
        }
        const std::string tmp = path + ".tmp";
        {
            std::ofstream ofs(tmp, std::ios::binary | std::ios::trunc);
            if (!ofs.is_open()) return false;
            ofs << doc.dump(2, ' ', false, nlohmann::json::error_handler_t::replace) << "\n";
            ofs.flush();
            if (!ofs.good()) return false;
        }
        std::error_code ec;
        fs::rename(tmp, path, ec);
        if (ec) {
            fs::remove(tmp, ec);
            return false;
        }
        return true;
    } catch (...) {
        return false;
    }
}

bool default_run_command(const std::string& cmd, std::string& out_stdout) {
    out_stdout.clear();
    FILE* pipe = popen(cmd.c_str(), "r");
    if (!pipe) return false;
    std::array<char, 4096> buf{};
    while (true) {
        const size_t n = std::fread(buf.data(), 1, buf.size(), pipe);
        if (n > 0) {
            out_stdout.append(buf.data(), n);
        }
        if (n < buf.size()) break;
    }
    const int rc = pclose(pipe);
    return rc == 0;
}

std::string trim_copy(std::string_view sv) {
    const size_t first = sv.find_first_not_of(" \t\r\n");
    if (first == std::string_view::npos) return {};
    const size_t last = sv.find_last_not_of(" \t\r\n");
    return std::string(sv.substr(first, last - first + 1));
}

std::string sanitize_key_filename(std::string_view s) {
    std::string out;
    out.reserve(s.size());
    for (char ch : s) {
        if (std::isalnum(static_cast<unsigned char>(ch)) || ch == '-' || ch == '_') {
            out.push_back(ch);
        } else {
            out.push_back('_');
        }
    }
    return out.empty() ? "log" : out;
}

std::string normalize_boot_id(std::string_view sv) {
    std::string out;
    out.reserve(32);
    for (char ch : sv) {
        const unsigned char uc = static_cast<unsigned char>(ch);
        if (ch == '-' || std::isspace(uc)) continue;
        out.push_back(static_cast<char>(std::tolower(uc)));
    }
    return out;
}

std::string extract_cursor_boot_id(std::string_view cursor) {
    size_t pos = 0;
    while (pos < cursor.size()) {
        const size_t semi = cursor.find(';', pos);
        const std::string_view token = (semi == std::string_view::npos)
            ? cursor.substr(pos)
            : cursor.substr(pos, semi - pos);
        if (token.size() > 2 && token[0] == 'b' && token[1] == '=') {
            return normalize_boot_id(token.substr(2));
        }
        if (semi == std::string_view::npos) break;
        pos = semi + 1;
    }
    return {};
}

} // namespace

// ---------------------------------------------------------------------------
// RemindersSource
// ---------------------------------------------------------------------------

RemindersSource::RemindersSource(std::string reminders_path, std::string state_path, bool mark_due_fired)
    : reminders_path_(std::move(reminders_path))
    , state_path_(std::move(state_path))
    , mark_due_fired_(mark_due_fired) {
    load_seen();
}

void RemindersSource::load_seen() {
    if (state_path_.empty()) return;
    std::ifstream ifs(state_path_);
    if (!ifs.is_open()) return;
    try {
        nlohmann::json j = nlohmann::json::parse(ifs);
        if (j.is_object() && j.contains("seen_fired_ids") && j["seen_fired_ids"].is_array()) {
            seen_fired_ids_.clear();
            for (const auto& item : j["seen_fired_ids"]) {
                if (item.is_string()) {
                    seen_fired_ids_.insert(item.get<std::string>());
                }
            }
            state_initialized_ = true;
        }
    } catch (...) {}
}

void RemindersSource::save_seen() const {
    if (state_path_.empty()) return;
    nlohmann::json arr = nlohmann::json::array();
    for (const auto& id : seen_fired_ids_) {
        arr.push_back(id);
    }
    nlohmann::json j = {{"seen_fired_ids", std::move(arr)}};
    (void)write_json_file_atomic(state_path_, j);
}

void RemindersSource::poll(int64_t now_epoch, std::vector<WatchEvent>& out_events) {
    if (reminders_path_.empty()) return;
    std::ifstream ifs(reminders_path_);
    if (!ifs.is_open()) return;

    nlohmann::json doc;
    try {
        doc = nlohmann::json::parse(ifs);
    } catch (...) {
        return;
    }
    ifs.close();
    if (!doc.is_array()) return;

    bool reminders_modified = false;
    bool seen_modified = false;
    const bool first_baseline = !state_initialized_;

    for (auto& item : doc) {
        if (!item.is_object()) continue;
        const std::string id = item.value("id", "");
        if (id.empty()) continue;

        std::string state = item.value("state", "pending");
        const std::string title = item.value("title", "Ciel reminder");
        const std::string body = item.value("body", "");
        const std::string kind = item.value("kind", "notify-send");
        const std::string fire_at_str = item.value("fire_at", "");
        const int64_t fire_at_epoch = parse_iso_timestamp_epoch(fire_at_str);

        const bool is_pending = (state == "pending" || state == "scheduled" || state == "armed");
        if (is_pending && fire_at_epoch > 0 && fire_at_epoch <= now_epoch) {
            if (mark_due_fired_) {
                item["state"] = "fired";
                item["fired_at"] = format_epoch_iso(now_epoch);
                reminders_modified = true;
            }
            if (seen_fired_ids_.insert(id).second) {
                seen_modified = true;
                WatchEvent ev;
                ev.source = "reminders";
                ev.severity_hint = SeverityHint::Warn;
                ev.text = body.empty() ? title : (title + ": " + body);
                ev.ts = now_epoch;
                ev.dedup_key = "reminder:" + id;
                ev.metadata = {
                    {"reminder_id", id},
                    {"title", title},
                    {"body", body},
                    {"kind", kind},
                    {"fire_at", fire_at_str},
                    {"trigger", "due"}
                };
                out_events.push_back(std::move(ev));
            }
            continue;
        }

        if (state == "fired" && seen_fired_ids_.find(id) == seen_fired_ids_.end()) {
            const std::string fired_at_str = item.value("fired_at", "");
            const int64_t fired_epoch = parse_iso_timestamp_epoch(fired_at_str);
            // On very first startup without a state file, avoid replaying stale historical reminders.
            const bool stale_historical = first_baseline && (fired_epoch > 0 && (now_epoch - fired_epoch) > 300);
            seen_fired_ids_.insert(id);
            seen_modified = true;
            if (!stale_historical) {
                WatchEvent ev;
                ev.source = "reminders";
                ev.severity_hint = SeverityHint::Warn;
                ev.text = body.empty() ? title : (title + ": " + body);
                ev.ts = fired_epoch > 0 ? fired_epoch : now_epoch;
                ev.dedup_key = "reminder:" + id;
                ev.metadata = {
                    {"reminder_id", id},
                    {"title", title},
                    {"body", body},
                    {"kind", kind},
                    {"fire_at", fire_at_str},
                    {"fired_at", fired_at_str},
                    {"trigger", "external_fired"}
                };
                out_events.push_back(std::move(ev));
            }
        }
    }

    if (first_baseline) {
        state_initialized_ = true;
        seen_modified = true;
    }
    if (reminders_modified) {
        (void)write_json_file_atomic(reminders_path_, doc);
    }
    if (seen_modified) {
        save_seen();
    }
}

// ---------------------------------------------------------------------------
// CalendarSource
// ---------------------------------------------------------------------------

namespace {

int64_t advance_recurrence_epoch(int64_t start_epoch, const std::string& repeat) {
    if (repeat == "daily") {
        return start_epoch + 86400;
    }
    if (repeat == "weekly") {
        return start_epoch + 7 * 86400;
    }
    if (repeat == "monthly") {
        std::time_t tt = static_cast<std::time_t>(start_epoch);
        std::tm tm_local{};
        localtime_r(&tt, &tm_local);
        tm_local.tm_mon += 1;
        tm_local.tm_isdst = -1;
        return static_cast<int64_t>(std::mktime(&tm_local));
    }
    return 0;
}

bool match_log_condition(const std::string& line, const std::string& pattern, const std::string& match_mode) {
    if (pattern.empty()) return true;
    if (match_mode == "regex") {
        try {
            const std::regex re(pattern, std::regex::ECMAScript | std::regex::optimize);
            return std::regex_search(line, re);
        } catch (...) {
            return line.find(pattern) != std::string::npos;
        }
    }
    if (match_mode == "icase") {
        std::string lower_line = line;
        std::string lower_pat = pattern;
        std::transform(lower_line.begin(), lower_line.end(), lower_line.begin(),
            [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        std::transform(lower_pat.begin(), lower_pat.end(), lower_pat.begin(),
            [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        return lower_line.find(lower_pat) != std::string::npos;
    }
    return line.find(pattern) != std::string::npos;
}

} // namespace

CalendarSource::CalendarSource(std::string calendar_path, std::string state_path)
    : calendar_path_(std::move(calendar_path))
    , state_path_(std::move(state_path)) {
    load_seen();
}

void CalendarSource::load_seen() {
    if (state_path_.empty()) return;
    std::ifstream ifs(state_path_);
    if (!ifs.is_open()) return;
    try {
        nlohmann::json j = nlohmann::json::parse(ifs);
        if (j.is_object() && j.contains("seen_occurrences") && j["seen_occurrences"].is_array()) {
            seen_occurrence_keys_.clear();
            for (const auto& item : j["seen_occurrences"]) {
                if (item.is_string()) {
                    seen_occurrence_keys_.insert(item.get<std::string>());
                }
            }
        }
    } catch (...) {}
}

void CalendarSource::save_seen() const {
    if (state_path_.empty()) return;
    nlohmann::json arr = nlohmann::json::array();
    for (const auto& key : seen_occurrence_keys_) {
        arr.push_back(key);
    }
    nlohmann::json j = {{"seen_occurrences", std::move(arr)}};
    (void)write_json_file_atomic(state_path_, j);
}

void CalendarSource::poll(int64_t now_epoch, std::vector<WatchEvent>& out_events) {
    if (calendar_path_.empty()) return;
    std::ifstream ifs(calendar_path_);
    if (!ifs.is_open()) return;

    nlohmann::json doc;
    try {
        doc = nlohmann::json::parse(ifs);
    } catch (...) {
        return;
    }
    ifs.close();
    if (!doc.is_array()) return;

    bool modified = false;
    bool seen_modified = false;

    for (auto& item : doc) {
        if (!item.is_object()) continue;
        const std::string id = item.value("id", "");
        if (id.empty()) continue;

        const std::string status = item.value("status", "scheduled");
        if (status != "scheduled" && status != "pending" && status != "armed") {
            continue;
        }

        const std::string start_at_str = item.value("start_at", item.value("fire_at", ""));
        const int64_t start_epoch = parse_iso_timestamp_epoch(start_at_str);
        if (start_epoch <= 0) continue;

        const int lead_min = std::max(0, item.value("reminder_minutes_before", 0));
        const int64_t remind_epoch = start_epoch - static_cast<int64_t>(lead_min) * 60;
        if (remind_epoch > now_epoch) continue;

        const std::string occ_key = id + "@" + start_at_str;
        const std::string title = item.value("title", "Scheduled Event");
        const std::string desc = item.value("description", item.value("body", ""));
        const std::string location = item.value("location", "");
        const std::string category = item.value("category", "schedule");
        const std::string repeat = item.value("repeat", "none");
        const std::string prompt = item.value("prompt", "");
        const std::string model = item.value("model", "");
        const bool notify = item.value("notify", true);

        if (seen_occurrence_keys_.insert(occ_key).second) {
            seen_modified = true;
            std::string body_text = desc;
            if (!location.empty()) {
                body_text = body_text.empty() ? ("Location: " + location) : (body_text + " · Location: " + location);
            }
            if (lead_min > 0) {
                const std::string lead_note = "Starts in " + std::to_string(lead_min) + " min (" + start_at_str + ")";
                body_text = body_text.empty() ? lead_note : (lead_note + " — " + body_text);
            }
            std::string ev_text = body_text.empty() ? title : (title + ": " + body_text);
            if (!prompt.empty()) {
                ev_text += "\nInstruction: " + prompt;
            }

            WatchEvent ev;
            ev.source = "calendar";
            ev.severity_hint = SeverityHint::Warn;
            ev.text = std::move(ev_text);
            ev.ts = now_epoch;
            ev.dedup_key = "calendar:" + occ_key;
            ev.metadata = {
                {"calendar_id", id},
                {"title", title},
                {"body", body_text},
                {"start_at", start_at_str},
                {"end_at", item.value("end_at", "")},
                {"location", location},
                {"category", category},
                {"repeat", repeat},
                {"reminder_minutes_before", lead_min},
                {"notify", notify},
                {"prompt", prompt},
                {"model", model}
            };
            out_events.push_back(std::move(ev));
        }

        const int64_t next_epoch = advance_recurrence_epoch(start_epoch, repeat);
        if (next_epoch > start_epoch) {
            int64_t advanced = next_epoch;
            int guard = 0;
            while (advanced - static_cast<int64_t>(lead_min) * 60 <= now_epoch && guard < 366) {
                const int64_t step = advance_recurrence_epoch(advanced, repeat);
                if (step <= advanced) break;
                advanced = step;
                ++guard;
            }
            item["start_at"] = format_epoch_iso(advanced);
            item["last_fired_at"] = format_epoch_iso(now_epoch);
            item["status"] = "scheduled";
        } else {
            item["status"] = "fired";
            item["fired_at"] = format_epoch_iso(now_epoch);
        }
        modified = true;
    }

    if (modified) {
        (void)write_json_file_atomic(calendar_path_, doc);
    }
    if (seen_modified) {
        save_seen();
    }
}

// ---------------------------------------------------------------------------
// JobsSource
// ---------------------------------------------------------------------------

JobsSource::JobsSource(std::string jobs_dir, std::string state_path)
    : jobs_dir_(std::move(jobs_dir))
    , state_path_(std::move(state_path)) {
    load_seen();
}

void JobsSource::load_seen() {
    if (state_path_.empty()) return;
    std::ifstream ifs(state_path_);
    if (!ifs.is_open()) return;
    try {
        nlohmann::json j = nlohmann::json::parse(ifs);
        if (j.is_object() && j.contains("seen_terminal") && j["seen_terminal"].is_array()) {
            seen_terminal_keys_.clear();
            for (const auto& item : j["seen_terminal"]) {
                if (item.is_string()) {
                    seen_terminal_keys_.insert(item.get<std::string>());
                }
            }
            state_initialized_ = true;
        }
    } catch (...) {}
}

void JobsSource::save_seen() const {
    if (state_path_.empty()) return;
    nlohmann::json arr = nlohmann::json::array();
    for (const auto& k : seen_terminal_keys_) {
        arr.push_back(k);
    }
    nlohmann::json j = {{"seen_terminal", std::move(arr)}};
    (void)write_json_file_atomic(state_path_, j);
}

void JobsSource::poll(int64_t now_epoch, std::vector<WatchEvent>& out_events) {
    std::error_code ec;
    if (jobs_dir_.empty() || !fs::is_directory(jobs_dir_, ec)) return;

    bool seen_modified = false;
    const bool first_baseline = !state_initialized_;

    for (const auto& entry : fs::directory_iterator(jobs_dir_, ec)) {
        if (ec || !entry.is_regular_file()) continue;
        const std::string fname = entry.path().filename().string();
        if (fname.size() < 6 || fname.compare(fname.size() - 5, 5, ".json") != 0) continue;

        std::ifstream ifs(entry.path());
        if (!ifs.is_open()) continue;
        nlohmann::json j;
        try {
            j = nlohmann::json::parse(ifs);
        } catch (...) {
            continue;
        }
        if (!j.is_object() || !j.contains("jobs") || !j["jobs"].is_array()) continue;

        const long harness_pid = j.value("harness_pid", 0L);
        for (const auto& r : j["jobs"]) {
            if (!r.is_object()) continue;
            const int job_id = r.value("id", 0);
            const std::string status = r.value("status", "");
            if (status != "done" && status != "error" && status != "killed") continue;

            const std::string key = std::to_string(harness_pid) + ":" + std::to_string(job_id) + ":" + status;
            if (seen_terminal_keys_.find(key) != seen_terminal_keys_.end()) continue;

            const int64_t ended_epoch = r.value("ended_epoch", int64_t{0});
            const bool stale_historical = first_baseline && (ended_epoch > 0 && (now_epoch - ended_epoch) > 300);
            seen_terminal_keys_.insert(key);
            seen_modified = true;

            if (!stale_historical) {
                const bool ok = r.value("ok", status == "done");
                const std::string task = r.value("task", "Background job");
                const std::string log_path = r.value("log_path", "");
                WatchEvent ev;
                ev.source = "jobs";
                ev.severity_hint = ok ? SeverityHint::Info : SeverityHint::Error;
                ev.text = "Background job #" + std::to_string(job_id) + " (" + task + ") " + status;
                if (!log_path.empty()) {
                    ev.text += " [log: " + log_path + "]";
                }
                ev.ts = ended_epoch > 0 ? ended_epoch : now_epoch;
                ev.dedup_key = "job:" + key;
                ev.metadata = {
                    {"harness_pid", harness_pid},
                    {"job_id", job_id},
                    {"status", status},
                    {"ok", ok},
                    {"task", task},
                    {"log_path", log_path}
                };
                out_events.push_back(std::move(ev));
            }
        }
    }

    if (first_baseline) {
        state_initialized_ = true;
        seen_modified = true;
    }
    if (seen_modified) {
        save_seen();
    }
}

// ---------------------------------------------------------------------------
// JournalSystemdSource
// ---------------------------------------------------------------------------

JournalSystemdSource::JournalSystemdSource(
    bool watch_journal,
    bool watch_systemd_units,
    std::vector<std::string> watch_units,
    std::vector<std::string> journal_units,
    std::string state_path,
    CommandRunner runner
)
    : watch_journal_(watch_journal)
    , watch_systemd_units_(watch_systemd_units)
    , watch_units_(std::move(watch_units))
    , journal_units_(std::move(journal_units))
    , state_path_(std::move(state_path))
    , runner_(runner ? std::move(runner) : CommandRunner(default_run_command)) {
    load_state();
}

std::string JournalSystemdSource::current_boot_id() {
    std::ifstream ifs("/proc/sys/kernel/random/boot_id");
    if (!ifs.is_open()) return {};
    std::string line;
    std::getline(ifs, line);
    return normalize_boot_id(line);
}

void JournalSystemdSource::load_state() {
    if (state_path_.empty()) return;
    std::ifstream ifs(state_path_);
    if (!ifs.is_open()) return;
    try {
        nlohmann::json j = nlohmann::json::parse(ifs);
        if (!j.is_object()) return;
        journal_cursor_ = j.value("journal_cursor", "");
        if (!journal_cursor_.empty()) {
            const std::string boot_id = current_boot_id();
            if (!boot_id.empty()) {
                const std::string cursor_boot = extract_cursor_boot_id(journal_cursor_);
                if (cursor_boot.empty() || cursor_boot != boot_id) {
                    journal_cursor_.clear();
                }
            }
        }
        if (j.contains("last_failed_units") && j["last_failed_units"].is_array()) {
            last_failed_units_.clear();
            for (const auto& u : j["last_failed_units"]) {
                if (u.is_string()) {
                    last_failed_units_.insert(u.get<std::string>());
                }
            }
        }
        if (j.contains("last_unit_states") && j["last_unit_states"].is_object()) {
            last_unit_states_.clear();
            for (const auto& [k, v] : j["last_unit_states"].items()) {
                if (v.is_string()) {
                    last_unit_states_[k] = v.get<std::string>();
                }
            }
        }
    } catch (...) {}
}

void JournalSystemdSource::save_state() const {
    if (state_path_.empty()) return;
    nlohmann::json failed_arr = nlohmann::json::array();
    for (const auto& u : last_failed_units_) {
        failed_arr.push_back(u);
    }
    nlohmann::json states_obj = nlohmann::json::object();
    for (const auto& [k, v] : last_unit_states_) {
        states_obj[k] = v;
    }
    nlohmann::json j = {
        {"journal_cursor", journal_cursor_},
        {"last_failed_units", std::move(failed_arr)},
        {"last_unit_states", std::move(states_obj)}
    };
    (void)write_json_file_atomic(state_path_, j);
}

void JournalSystemdSource::poll(int64_t now_epoch, std::vector<WatchEvent>& out_events) {
    bool state_dirty = false;

    if (watch_systemd_units_) {
        std::string failed_out;
        if (runner_("systemctl --user --failed --plain --no-legend 2>/dev/null", failed_out)) {
            std::istringstream iss(failed_out);
            std::string line;
            std::unordered_set<std::string> currently_failed;
            while (std::getline(iss, line)) {
                const std::string trimmed = trim_copy(line);
                if (trimmed.empty()) continue;
                std::istringstream ls(trimmed);
                std::string unit;
                ls >> unit;
                if (unit.empty()) continue;
                currently_failed.insert(unit);
                if (last_failed_units_.find(unit) == last_failed_units_.end()) {
                    last_failed_units_.insert(unit);
                    state_dirty = true;
                    WatchEvent ev;
                    ev.source = "systemd";
                    ev.severity_hint = SeverityHint::Error;
                    ev.text = "User unit failed: " + trimmed;
                    ev.ts = now_epoch;
                    ev.dedup_key = "systemd:failed:" + unit;
                    ev.metadata = {{"unit", unit}, {"state", "failed"}};
                    out_events.push_back(std::move(ev));
                }
            }
            for (auto it = last_failed_units_.begin(); it != last_failed_units_.end();) {
                if (currently_failed.find(*it) == currently_failed.end()) {
                    it = last_failed_units_.erase(it);
                    state_dirty = true;
                } else {
                    ++it;
                }
            }
        }

        for (const auto& unit : watch_units_) {
            if (unit.empty()) continue;
            std::string active_out;
            // Escape simple unit names cleanly; only allow safe unit characters.
            bool safe = std::all_of(unit.begin(), unit.end(), [](unsigned char c) {
                return std::isalnum(c) || c == '-' || c == '_' || c == '.' || c == '@';
            });
            if (!safe) continue;
            (void)runner_("systemctl --user is-active " + unit + " 2>/dev/null", active_out);
            const std::string st = trim_copy(active_out);
            if (!st.empty()) {
                auto it = last_unit_states_.find(unit);
                const std::string prev = (it == last_unit_states_.end()) ? "" : it->second;
                if (prev != st) {
                    last_unit_states_[unit] = st;
                    state_dirty = true;
                    if (st == "failed" || (prev == "active" && st == "inactive")) {
                        WatchEvent ev;
                        ev.source = "systemd";
                        ev.severity_hint = (st == "failed") ? SeverityHint::Error : SeverityHint::Warn;
                        ev.text = "Watched unit " + unit + " transitioned to " + st;
                        ev.ts = now_epoch;
                        ev.dedup_key = "systemd:unit:" + unit + ":" + st;
                        ev.metadata = {{"unit", unit}, {"state", st}, {"previous_state", prev}};
                        out_events.push_back(std::move(ev));
                    }
                }
            }
        }
    }

    if (watch_journal_) {
        std::ostringstream cmd;
        cmd << "journalctl --user -p err -n 20 --no-pager -o json";
        for (const auto& u : journal_units_) {
            bool safe = !u.empty() && std::all_of(u.begin(), u.end(), [](unsigned char c) {
                return std::isalnum(c) || c == '-' || c == '_' || c == '.' || c == '@';
            });
            if (safe) {
                cmd << " -u " << u;
            }
        }
        if (!journal_cursor_.empty()) {
            bool safe_cursor = std::all_of(journal_cursor_.begin(), journal_cursor_.end(), [](unsigned char c) {
                return std::isalnum(c) || c == '-' || c == '_' || c == ';' || c == '=' || c == ':';
            });
            if (safe_cursor) {
                cmd << " --after-cursor='" << journal_cursor_ << "'";
            }
        }
        cmd << " 2>/dev/null";

        std::string j_out;
        if (runner_(cmd.str(), j_out) && !j_out.empty()) {
            const bool is_baseline = journal_cursor_.empty();
            const std::string boot_id = is_baseline ? std::string{} : current_boot_id();
            std::istringstream iss(j_out);
            std::string line;
            std::string latest_cursor = journal_cursor_;
            while (std::getline(iss, line)) {
                const std::string trimmed = trim_copy(line);
                if (trimmed.empty()) continue;
                try {
                    auto j = nlohmann::json::parse(trimmed);
                    if (!j.is_object()) continue;
                    const std::string cursor = j.value("__CURSOR", "");
                    if (!cursor.empty()) {
                        latest_cursor = cursor;
                    }
                    if (is_baseline) {
                        // On first run without a cursor, establish baseline at current tail.
                        continue;
                    }
                    if (!boot_id.empty()) {
                        // journalctl -o json emits _BOOT_ID; also honor __BOOT_ID.
                        auto boot_mismatch = [&](const char* key) {
                            if (!j.contains(key) || !j[key].is_string()) return false;
                            const std::string eb = normalize_boot_id(j[key].get<std::string>());
                            return !eb.empty() && eb != boot_id;
                        };
                        if (boot_mismatch("_BOOT_ID") || boot_mismatch("__BOOT_ID")) {
                            continue;
                        }
                    }
                    const std::string unit = j.value("_SYSTEMD_USER_UNIT", j.value("SYSLOG_IDENTIFIER", "journal"));
                    const std::string msg = j.value("MESSAGE", "");
                    if (msg.empty()) continue;
                    const int prio = [&]() {
                        if (j.contains("PRIORITY")) {
                            if (j["PRIORITY"].is_string()) {
                                try { return std::stoi(j["PRIORITY"].get<std::string>()); } catch (...) {}
                            } else if (j["PRIORITY"].is_number_integer()) {
                                return j["PRIORITY"].get<int>();
                            }
                        }
                        return 3;
                    }();
                    WatchEvent ev;
                    ev.source = "journal";
                    ev.severity_hint = (prio <= 2) ? SeverityHint::Critical : SeverityHint::Error;
                    ev.text = "[" + unit + "] " + msg;
                    ev.ts = now_epoch;
                    ev.dedup_key = "journal:" + unit + ":" + msg.substr(0, 48);
                    ev.metadata = {{"unit", unit}, {"priority", prio}};
                    out_events.push_back(std::move(ev));
                } catch (...) {}
            }
            if (!latest_cursor.empty() && latest_cursor != journal_cursor_) {
                journal_cursor_ = latest_cursor;
                state_dirty = true;
            }
        }
    }

    if (state_dirty) {
        save_state();
    }
}

// ---------------------------------------------------------------------------
// EngineHealthSource
// ---------------------------------------------------------------------------

EngineHealthSource::EngineHealthSource(
    std::string health_url,
    int poll_interval_sec,
    HealthProbe probe
)
    : health_url_(std::move(health_url))
    , poll_interval_sec_(std::max(1, poll_interval_sec))
    , probe_(std::move(probe)) {}

void EngineHealthSource::poll(int64_t now_epoch, std::vector<WatchEvent>& out_events) {
    if (health_url_.empty()) return;
    if (last_poll_epoch_ > 0 && (now_epoch - last_poll_epoch_) < poll_interval_sec_) {
        return;
    }
    last_poll_epoch_ = now_epoch;

    std::string detail;
    bool healthy = false;
    if (probe_) {
        healthy = probe_(health_url_, detail);
    } else {
        auto resp = http_.get(health_url_, 1500);
        healthy = resp.ok();
        if (!healthy) {
            detail = !resp.error.empty()
                ? resp.error
                : ("HTTP " + std::to_string(resp.status));
        }
    }

    const HealthState next = healthy ? HealthState::Up : HealthState::Down;
    if (state_ == HealthState::Unknown) {
        state_ = next;
        if (next == HealthState::Down) {
            WatchEvent ev;
            ev.source = "engine";
            ev.severity_hint = SeverityHint::Error;
            ev.text = "Inference engine health check failed (" + health_url_ + "): " + detail;
            ev.ts = now_epoch;
            ev.dedup_key = "engine:down:" + health_url_;
            ev.metadata = {{"url", health_url_}, {"healthy", false}, {"detail", detail}};
            out_events.push_back(std::move(ev));
        }
        return;
    }

    if (state_ != next) {
        state_ = next;
        WatchEvent ev;
        ev.source = "engine";
        ev.severity_hint = healthy ? SeverityHint::Info : SeverityHint::Error;
        ev.text = healthy
            ? ("Inference engine recovered (" + health_url_ + ")")
            : ("Inference engine unreachable (" + health_url_ + "): " + detail);
        ev.ts = now_epoch;
        ev.dedup_key = std::string(healthy ? "engine:up:" : "engine:down:") + health_url_;
        ev.metadata = {{"url", health_url_}, {"healthy", healthy}, {"detail", detail}};
        out_events.push_back(std::move(ev));
    }
}

// ---------------------------------------------------------------------------
// FileLogSource
// ---------------------------------------------------------------------------

FileLogSource::FileLogSource(CustomLogWatchConfig cfg, std::string state_path)
    : cfg_(std::move(cfg))
    , state_path_(std::move(state_path)) {
    load_offset();
}

void FileLogSource::load_offset() {
    if (state_path_.empty()) return;
    std::ifstream ifs(state_path_);
    if (!ifs.is_open()) return;
    try {
        nlohmann::json j = nlohmann::json::parse(ifs);
        if (j.is_object()) {
            last_inode_ = j.value("inode", uint64_t{0});
            last_offset_ = j.value("offset", uint64_t{0});
            offset_loaded_ = true;
        }
    } catch (...) {}
}

void FileLogSource::save_offset() const {
    if (state_path_.empty()) return;
    nlohmann::json j = {
        {"path", cfg_.path},
        {"inode", last_inode_},
        {"offset", last_offset_}
    };
    (void)write_json_file_atomic(state_path_, j);
}

void FileLogSource::poll(int64_t now_epoch, std::vector<WatchEvent>& out_events) {
    if (!cfg_.enabled || cfg_.path.empty()) return;
    struct stat st {};
    if (stat(cfg_.path.c_str(), &st) != 0) return;

    const uint64_t cur_inode = static_cast<uint64_t>(st.st_ino);
    const uint64_t cur_size = static_cast<uint64_t>(st.st_size);

    if (!offset_loaded_) {
        last_inode_ = cur_inode;
        last_offset_ = cfg_.start_from_end ? cur_size : 0;
        offset_loaded_ = true;
        save_offset();
        if (cfg_.start_from_end) {
            return;
        }
    } else if (cur_inode != last_inode_ || cur_size < last_offset_) {
        last_inode_ = cur_inode;
        last_offset_ = 0;
    }

    if (cur_size == last_offset_) {
        return;
    }

    std::ifstream ifs(cfg_.path, std::ios::binary);
    if (!ifs.is_open()) return;
    ifs.seekg(static_cast<std::streamoff>(last_offset_));

    std::string line;
    size_t emitted = 0;
    constexpr size_t kMaxLinesPerPoll = 50;
    const SeverityHint sev = severity_from_string(cfg_.severity);

    while (emitted < kMaxLinesPerPoll && std::getline(ifs, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.empty()) continue;
        if (!match_log_condition(line, cfg_.pattern, cfg_.match_mode)) {
            continue;
        }
        WatchEvent ev;
        ev.source = cfg_.source.empty() ? "log" : cfg_.source;
        ev.severity_hint = sev;
        ev.text = line;
        if (!cfg_.prompt.empty()) {
            ev.text += "\nInstruction: " + cfg_.prompt;
        }
        ev.ts = now_epoch;
        ev.dedup_key = ev.source + ":" + line.substr(0, 64);
        ev.metadata = {
            {"log_path", cfg_.path},
            {"monitor_id", cfg_.id},
            {"pattern", cfg_.pattern},
            {"match_mode", cfg_.match_mode},
            {"prompt", cfg_.prompt},
            {"model", cfg_.model}
        };
        out_events.push_back(std::move(ev));
        ++emitted;
    }

    if (ifs.eof()) {
        ifs.clear();
        last_offset_ = cur_size;
    } else {
        const std::streampos pos = ifs.tellg();
        if (pos >= 0) {
            last_offset_ = static_cast<uint64_t>(pos);
        }
    }
    save_offset();
}

// ---------------------------------------------------------------------------
// Factory
// ---------------------------------------------------------------------------

std::vector<std::unique_ptr<ISourceAdapter>> build_default_sources(const WatchConfig& cfg) {
    std::vector<std::unique_ptr<ISourceAdapter>> sources;
    const fs::path state_base(cfg.state_dir());

    if (cfg.reminders_enabled) {
        sources.push_back(std::make_unique<RemindersSource>(
            cfg.resolved_reminders_path(),
            (state_base / "reminders_seen.json").string(),
            /*mark_due_fired=*/true
        ));
    }
    if (cfg.calendar_enabled) {
        sources.push_back(std::make_unique<CalendarSource>(
            cfg.resolved_calendar_path(),
            (state_base / "calendar_seen.json").string()
        ));
    }
    if (cfg.jobs_enabled) {
        sources.push_back(std::make_unique<JobsSource>(
            cfg.resolved_jobs_registry_dir(),
            (state_base / "jobs_seen.json").string()
        ));
    }
    if (cfg.journal_enabled || cfg.systemd_units_enabled) {
        sources.push_back(std::make_unique<JournalSystemdSource>(
            cfg.journal_enabled,
            cfg.systemd_units_enabled,
            cfg.systemd_watch_units,
            cfg.journal_units,
            (state_base / "journal_systemd_state.json").string()
        ));
    }
    if (cfg.engine_health_enabled) {
        sources.push_back(std::make_unique<EngineHealthSource>(
            cfg.engine_health_url,
            cfg.engine_poll_sec
        ));
    }
    for (size_t i = 0; i < cfg.custom_log_files.size(); ++i) {
        const auto& cl = cfg.custom_log_files[i];
        if (!cl.enabled || cl.path.empty()) continue;
        const std::string key = !cl.id.empty() ? cl.id : (std::to_string(i) + "_" + fs::path(cl.path).filename().string());
        const std::string fname = "log_offset_" + sanitize_key_filename(key) + ".json";
        sources.push_back(std::make_unique<FileLogSource>(
            cl,
            (state_base / fname).string()
        ));
    }
    return sources;
}

} // namespace ciel::watch
