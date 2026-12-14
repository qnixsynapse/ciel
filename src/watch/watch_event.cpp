#include "watch/watch_event.hpp"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <system_error>

#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>

namespace ciel::watch {

namespace fs = std::filesystem;

namespace {

std::string to_lower_copy(std::string_view sv) {
    std::string out(sv);
    for (char& ch : out) {
        ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    }
    return out;
}

std::string normalize_dedup_text(std::string_view sv) {
    std::string out;
    out.reserve(std::min<size_t>(sv.size(), 96));
    bool prev_ws = false;
    for (char ch : sv) {
        if (out.size() >= 96) break;
        const unsigned char uch = static_cast<unsigned char>(ch);
        if (std::isspace(uch)) {
            if (!prev_ws && !out.empty()) {
                out.push_back(' ');
                prev_ws = true;
            }
        } else {
            out.push_back(static_cast<char>(std::tolower(uch)));
            prev_ws = false;
        }
    }
    if (!out.empty() && out.back() == ' ') out.pop_back();
    return out;
}

bool write_json_atomic(const std::string& path, const nlohmann::json& doc) {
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

/// Exclusive cross-process advisory lock on a sidecar ".lock" file.
/// Degrades gracefully to a no-op if the lock cannot be acquired.
class FileLock {
public:
    explicit FileLock(std::string path) {
        if (path.empty()) return;
        try {
            const fs::path p(path);
            if (p.has_parent_path()) {
                std::error_code ec;
                fs::create_directories(p.parent_path(), ec);
            }
            fd_ = ::open(path.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0644);
            if (fd_ < 0) return;
            if (::flock(fd_, LOCK_EX) != 0) {
                ::close(fd_);
                fd_ = -1;
            }
        } catch (...) {
            fd_ = -1;
        }
    }
    ~FileLock() {
        if (fd_ >= 0) {
            ::flock(fd_, LOCK_UN);
            ::close(fd_);
        }
    }
    FileLock(const FileLock&) = delete;
    FileLock& operator=(const FileLock&) = delete;

private:
    int fd_ = -1;
};

} // namespace

const char* severity_to_string(SeverityHint sev) noexcept {
    switch (sev) {
        case SeverityHint::Info: return "info";
        case SeverityHint::Warn: return "warn";
        case SeverityHint::Error: return "error";
        case SeverityHint::Critical: return "critical";
    }
    return "info";
}

SeverityHint severity_from_string(std::string_view raw) noexcept {
    const std::string lower = to_lower_copy(raw);
    if (lower == "warn" || lower == "warning") return SeverityHint::Warn;
    if (lower == "err" || lower == "error") return SeverityHint::Error;
    if (lower == "crit" || lower == "critical" || lower == "alert" || lower == "emerg") {
        return SeverityHint::Critical;
    }
    return SeverityHint::Info;
}

std::string format_epoch_iso(int64_t epoch_sec) {
    if (epoch_sec <= 0) {
        epoch_sec = std::chrono::duration_cast<std::chrono::seconds>(
            std::chrono::system_clock::now().time_since_epoch()).count();
    }
    std::time_t t = static_cast<std::time_t>(epoch_sec);
    std::tm tm_local{};
    localtime_r(&t, &tm_local);
    char buf[64];
    std::snprintf(
        buf, sizeof(buf), "%04d-%02d-%02dT%02d:%02d:%02d",
        tm_local.tm_year + 1900, tm_local.tm_mon + 1, tm_local.tm_mday,
        tm_local.tm_hour, tm_local.tm_min, tm_local.tm_sec
    );
    const long off = tm_local.tm_gmtoff;
    char off_buf[16];
    std::snprintf(off_buf, sizeof(off_buf), "%s%02ld:%02ld", off < 0 ? "-" : "+",
                  (off < 0 ? -off : off) / 3600, ((off < 0 ? -off : off) % 3600) / 60);
    return std::string(buf) + off_buf;
}

int64_t parse_iso_timestamp_epoch(std::string_view iso) {
    if (iso.size() < 19) return 0;
    int yr = 0, mon = 0, day = 0, hr = 0, min = 0, sec = 0;
    if (std::sscanf(std::string(iso.substr(0, 19)).c_str(),
                    "%4d-%2d-%2d%*1[T ]%2d:%2d:%2d",
                    &yr, &mon, &day, &hr, &min, &sec) != 6) {
        return 0;
    }

    std::tm tm_val{};
    tm_val.tm_year = yr - 1900;
    tm_val.tm_mon = mon - 1;
    tm_val.tm_mday = day;
    tm_val.tm_hour = hr;
    tm_val.tm_min = min;
    tm_val.tm_sec = sec;
    tm_val.tm_isdst = -1;

    std::string_view tail = iso.substr(19);
    // Skip fractional seconds like .725647
    if (!tail.empty() && (tail.front() == '.' || tail.front() == ',')) {
        size_t pos = 1;
        while (pos < tail.size() && std::isdigit(static_cast<unsigned char>(tail[pos]))) {
            ++pos;
        }
        tail = tail.substr(pos);
    }

    if (!tail.empty() && (tail.front() == 'Z' || tail.front() == 'z')) {
        tm_val.tm_isdst = 0;
        const std::time_t t = timegm(&tm_val);
        return t >= 0 ? static_cast<int64_t>(t) : 0;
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
        return static_cast<int64_t>(utc_base) - sign * (off_h * 3600 + off_m * 60);
    }

    const std::time_t local_t = mktime(&tm_val);
    return local_t >= 0 ? static_cast<int64_t>(local_t) : 0;
}

void to_json(nlohmann::json& j, const WatchEvent& ev) {
    j = nlohmann::json{
        {"id", ev.id},
        {"source", ev.source},
        {"severity_hint", severity_to_string(ev.severity_hint)},
        {"text", ev.text},
        {"ts", ev.ts},
        {"dedup_key", ev.dedup_key},
        {"metadata", ev.metadata.is_object() ? ev.metadata : nlohmann::json::object()},
        {"collapsed_count", ev.collapsed_count}
    };
}

void from_json(const nlohmann::json& j, WatchEvent& ev) {
    ev.id = j.value("id", "");
    ev.source = j.value("source", "");
    ev.severity_hint = severity_from_string(j.value("severity_hint", "info"));
    ev.text = j.value("text", "");
    ev.ts = j.value("ts", int64_t{0});
    ev.dedup_key = j.value("dedup_key", "");
    if (j.contains("metadata") && j["metadata"].is_object()) {
        ev.metadata = j["metadata"];
    } else {
        ev.metadata = nlohmann::json::object();
    }
    ev.collapsed_count = std::max(1, j.value("collapsed_count", 1));
}

DebouncedEventQueue::DebouncedEventQueue(std::string persist_path, int default_debounce_sec)
    : persist_path_(std::move(persist_path))
    , default_debounce_sec_(std::max(0, default_debounce_sec)) {
    std::lock_guard<std::mutex> lock(mutex_);
    const FileLock fl(lock_path());
    load_locked();
}

std::string DebouncedEventQueue::lock_path() const {
    if (persist_path_.empty()) return {};
    return persist_path_ + ".lock";
}

int DebouncedEventQueue::debounce_for_locked(const std::string& source) const {
    auto it = source_debounce_sec_.find(source);
    if (it != source_debounce_sec_.end()) {
        return std::max(0, it->second);
    }
    return default_debounce_sec_;
}

std::string DebouncedEventQueue::effective_key_locked(const WatchEvent& ev) const {
    if (!ev.dedup_key.empty()) {
        return ev.source + "::" + ev.dedup_key;
    }
    return ev.source + "::" + normalize_dedup_text(ev.text);
}

bool DebouncedEventQueue::push(WatchEvent ev) {
    std::lock_guard<std::mutex> lock(mutex_);
    const FileLock fl(lock_path());
    // Resync with other processes (e.g. `ciel-watch emit`) before mutating.
    load_locked();
    if (ev.ts <= 0) {
        ev.ts = std::chrono::duration_cast<std::chrono::seconds>(
            std::chrono::system_clock::now().time_since_epoch()).count();
    }
    if (ev.id.empty()) {
        ev.id = "ev-" + std::to_string(ev.ts) + "-" + std::to_string(++seq_);
    }
    if (ev.collapsed_count < 1) ev.collapsed_count = 1;
    latest_ts_ = std::max(latest_ts_, ev.ts);

    const int window_sec = debounce_for_locked(ev.source);
    const std::string key = effective_key_locked(ev);
    if (window_sec > 0) {
        auto rec_it = recent_keys_.find(key);
        if (rec_it != recent_keys_.end()) {
            const int64_t age = ev.ts - rec_it->second.last_emit_ts;
            if (age >= 0 && age < window_sec) {
                ++suppressed_duplicates_;
                // If an event with the same key is still sitting in queue_, coalesce into it.
                for (auto& q_ev : queue_) {
                    if (q_ev.id == rec_it->second.last_queued_id) {
                        q_ev.collapsed_count += ev.collapsed_count;
                        if (static_cast<int>(ev.severity_hint) > static_cast<int>(q_ev.severity_hint)) {
                            q_ev.severity_hint = ev.severity_hint;
                        }
                        if (!ev.text.empty()) {
                            q_ev.text = ev.text;
                        }
                        q_ev.ts = std::max(q_ev.ts, ev.ts);
                        rec_it->second.last_emit_ts = q_ev.ts;
                        save_locked();
                        return true;
                    }
                }
                // Already drained inside the cooldown window: suppress completely.
                save_locked();
                return false;
            }
        }
    }

    recent_keys_[key] = DebounceRecord{ev.ts, ev.id};
    queue_.push_back(std::move(ev));
    save_locked();
    return true;
}

std::vector<WatchEvent> DebouncedEventQueue::drain() {
    std::lock_guard<std::mutex> lock(mutex_);
    const FileLock fl(lock_path());
    load_locked();
    std::vector<WatchEvent> out;
    out.swap(queue_);
    bool changed = !out.empty();
    // Prune stale recent_keys_ older than 1 hour relative to the latest seen event timestamp.
    for (auto it = recent_keys_.begin(); it != recent_keys_.end();) {
        if (latest_ts_ > it->second.last_emit_ts && (latest_ts_ - it->second.last_emit_ts) > 3600) {
            it = recent_keys_.erase(it);
            changed = true;
        } else {
            if (!it->second.last_queued_id.empty()) {
                it->second.last_queued_id.clear();
                changed = true;
            }
            ++it;
        }
    }
    if (changed) save_locked();
    return out;
}

std::vector<WatchEvent> DebouncedEventQueue::snapshot() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return queue_;
}

size_t DebouncedEventQueue::size() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return queue_.size();
}

bool DebouncedEventQueue::empty() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return queue_.empty();
}

size_t DebouncedEventQueue::suppressed_duplicates() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return suppressed_duplicates_;
}

void DebouncedEventQueue::set_default_debounce_sec(int sec) {
    std::lock_guard<std::mutex> lock(mutex_);
    default_debounce_sec_ = std::max(0, sec);
}

void DebouncedEventQueue::set_source_debounce_sec(const std::string& source, int sec) {
    std::lock_guard<std::mutex> lock(mutex_);
    source_debounce_sec_[source] = std::max(0, sec);
}

void DebouncedEventQueue::clear() {
    std::lock_guard<std::mutex> lock(mutex_);
    const FileLock fl(lock_path());
    queue_.clear();
    recent_keys_.clear();
    suppressed_duplicates_ = 0;
    save_locked();
}

void DebouncedEventQueue::load_locked() {
    if (persist_path_.empty()) return;
    std::ifstream ifs(persist_path_);
    if (!ifs.is_open()) return;
    try {
        nlohmann::json j = nlohmann::json::parse(ifs);
        if (!j.is_object()) return;
        seq_ = j.value("seq", uint64_t{0});
        latest_ts_ = j.value("latest_ts", int64_t{0});
        suppressed_duplicates_ = j.value("suppressed_duplicates", size_t{0});
        if (j.contains("queue") && j["queue"].is_array()) {
            queue_.clear();
            for (const auto& item : j["queue"]) {
                if (!item.is_object()) continue;
                WatchEvent ev;
                from_json(item, ev);
                if (!ev.source.empty() || !ev.text.empty()) {
                    queue_.push_back(std::move(ev));
                }
            }
        }
        if (j.contains("recent_keys") && j["recent_keys"].is_object()) {
            recent_keys_.clear();
            for (const auto& [k, v] : j["recent_keys"].items()) {
                if (!v.is_object()) continue;
                recent_keys_[k] = DebounceRecord{
                    v.value("last_emit_ts", int64_t{0}),
                    v.value("last_queued_id", std::string())
                };
            }
        }
    } catch (...) {
        // Ignore corrupt persisted state rather than crashing daemon startup.
    }
}

void DebouncedEventQueue::save_locked() const {
    if (persist_path_.empty()) return;
    nlohmann::json j;
    j["seq"] = seq_;
    j["latest_ts"] = latest_ts_;
    j["suppressed_duplicates"] = suppressed_duplicates_;
    j["queue"] = nlohmann::json::array();
    for (const auto& ev : queue_) {
        nlohmann::json item;
        to_json(item, ev);
        j["queue"].push_back(std::move(item));
    }
    nlohmann::json rk = nlohmann::json::object();
    for (const auto& [k, rec] : recent_keys_) {
        rk[k] = {
            {"last_emit_ts", rec.last_emit_ts},
            {"last_queued_id", rec.last_queued_id}
        };
    }
    j["recent_keys"] = std::move(rk);
    (void)write_json_atomic(persist_path_, j);
}

} // namespace ciel::watch
