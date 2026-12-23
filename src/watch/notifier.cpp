#include "watch/notifier.hpp"
#include "watch/agent_delivery.hpp"

#include "memory.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <map>
#include <nlohmann/json.hpp>
#include <sstream>
#include <sys/stat.h>
#include <sys/wait.h>
#include <system_error>
#include <thread>
#include <unistd.h>

namespace ciel::watch {

namespace fs = std::filesystem;

namespace {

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

std::string trim_copy(std::string_view sv) {
    const size_t first = sv.find_first_not_of(" \t\r\n");
    if (first == std::string_view::npos) return {};
    const size_t last = sv.find_last_not_of(" \t\r\n");
    return std::string(sv.substr(first, last - first + 1));
}

bool executable_in_path(const std::string& name) {
    if (name.find('/') != std::string::npos) {
        return access(name.c_str(), X_OK) == 0;
    }
    const char* path_env = std::getenv("PATH");
    if (!path_env) return false;
    std::istringstream iss(path_env);
    std::string dir;
    while (std::getline(iss, dir, ':')) {
        if (dir.empty()) continue;
        fs::path cand = fs::path(dir) / name;
        if (access(cand.c_str(), X_OK) == 0) {
            return true;
        }
    }
    return false;
}

} // namespace

// ---------------------------------------------------------------------------
// SystemNotifySink
// ---------------------------------------------------------------------------

SystemNotifySink::SystemNotifySink(std::string app_name)
    : app_name_(app_name.empty() ? "Ciel" : std::move(app_name)) {}

bool SystemNotifySink::send(const NotificationPayload& payload, ActionCallback on_action) {
    if (!executable_in_path("notify-send")) {
        return false;
    }

    int pipefd[2]{-1, -1};
    const bool want_actions = !payload.actions.empty() && on_action;
    if (want_actions && pipe(pipefd) != 0) {
        pipefd[0] = pipefd[1] = -1;
    }

    const pid_t pid = fork();
    if (pid < 0) {
        if (pipefd[0] >= 0) close(pipefd[0]);
        if (pipefd[1] >= 0) close(pipefd[1]);
        return false;
    }

    if (pid == 0) {
        if (pipefd[0] >= 0) close(pipefd[0]);
        if (pipefd[1] >= 0) {
            dup2(pipefd[1], STDOUT_FILENO);
            close(pipefd[1]);
        }
        std::vector<std::string> args;
        args.push_back("notify-send");
        args.push_back("-a");
        args.push_back(app_name_);
        args.push_back("-u");
        args.push_back(payload.urgency.empty() ? "normal" : payload.urgency);
        args.push_back("-i");
        args.push_back(payload.icon.empty() ? "ciel-studio" : payload.icon);
        args.push_back("-h");
        args.push_back("string:desktop-entry:ciel-studio");
        if (want_actions) {
            for (const auto& act : payload.actions) {
                args.push_back("-A");
                args.push_back(act.id + "=" + act.label);
            }
        }
        args.push_back(payload.title.empty() ? "Ciel" : payload.title);
        if (!payload.body.empty()) {
            args.push_back(payload.body);
        }

        std::vector<char*> argv;
        argv.reserve(args.size() + 1);
        for (auto& s : args) argv.push_back(s.data());
        argv.push_back(nullptr);
        execvp("notify-send", argv.data());
        _exit(127);
    }

    if (pipefd[1] >= 0) close(pipefd[1]);

    if (want_actions && pipefd[0] >= 0) {
        // Wait for interactive button selection in a detached thread so the daemon loop never stalls.
        const int read_fd = pipefd[0];
        std::thread([pid, read_fd, payload, on_action = std::move(on_action)]() {
            std::string output;
            std::array<char, 256> buf{};
            while (true) {
                const ssize_t n = read(read_fd, buf.data(), buf.size());
                if (n <= 0) break;
                output.append(buf.data(), static_cast<size_t>(n));
            }
            close(read_fd);
            int status = 0;
            waitpid(pid, &status, 0);
            const std::string chosen = trim_copy(output);
            if (!chosen.empty() && on_action) {
                on_action(chosen, payload);
            }
        }).detach();
    } else {
        if (pipefd[0] >= 0) close(pipefd[0]);
        std::thread([pid]() {
            int status = 0;
            waitpid(pid, &status, 0);
        }).detach();
    }
    return true;
}

// ---------------------------------------------------------------------------
// DigestBatcher
// ---------------------------------------------------------------------------

DigestBatcher::DigestBatcher(std::string queue_path, std::string state_path, std::vector<std::string> digest_times)
    : queue_path_(std::move(queue_path))
    , state_path_(std::move(state_path)) {
    std::lock_guard<std::mutex> lock(mutex_);
    load_locked();
    if (last_digest_slot_ == 0 && !digest_times.empty()) {
        const int64_t now_ts = std::chrono::duration_cast<std::chrono::seconds>(
            std::chrono::system_clock::now().time_since_epoch()).count();
        last_digest_slot_ = static_cast<int64_t>(
            ciel::DreamScheduler::latest_passed_slot(digest_times, static_cast<std::time_t>(now_ts)));
        last_digest_epoch_ = now_ts;
        save_state_locked();
    }
}

void DigestBatcher::add(const TriagedEvent& item) {
    std::lock_guard<std::mutex> lock(mutex_);
    items_.push_back(item);
    save_queue_locked();
}

size_t DigestBatcher::pending_count() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return items_.size();
}

std::vector<TriagedEvent> DigestBatcher::pending_items() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return items_;
}

bool DigestBatcher::is_digest_due(int64_t now_epoch, const WatchConfig& cfg) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (items_.empty()) return false;

    if (last_digest_slot_ == 0) {
        last_digest_slot_ = static_cast<int64_t>(
            ciel::DreamScheduler::latest_passed_slot(cfg.digest_times, static_cast<std::time_t>(now_epoch)));
        if (last_digest_epoch_ == 0) {
            last_digest_epoch_ = now_epoch;
        }
        save_state_locked();
        return false;
    }

    if (cfg.digest_interval_sec > 0 &&
        (now_epoch - last_digest_epoch_) >= cfg.digest_interval_sec) {
        return true;
    }

    std::time_t out_slot = 0;
    if (ciel::DreamScheduler::is_dream_due(
            cfg.digest_times,
            static_cast<std::time_t>(now_epoch),
            static_cast<std::time_t>(last_digest_slot_),
            out_slot)) {
        return true;
    }
    return false;
}

std::optional<NotificationPayload> DigestBatcher::flush_digest(
    int64_t now_epoch,
    const std::vector<std::string>& digest_times
) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (items_.empty()) return std::nullopt;

    std::map<std::string, std::vector<const TriagedEvent*>> by_source;
    for (const auto& it : items_) {
        by_source[it.event.source.empty() ? "system" : it.event.source].push_back(&it);
    }

    std::ostringstream body;
    size_t total_events = 0;
    for (const auto& [src, list] : by_source) {
        total_events += list.size();
        body << "[" << src << ": " << list.size() << "] ";
        const size_t preview_limit = std::min<size_t>(list.size(), 2);
        for (size_t i = 0; i < preview_limit; ++i) {
            if (i > 0) body << "; ";
            std::string t = list[i]->decision.summary.empty()
                ? list[i]->event.text
                : list[i]->decision.summary;
            if (t.size() > 90) t = t.substr(0, 87) + "...";
            body << t;
        }
        if (list.size() > preview_limit) {
            body << " (+" << (list.size() - preview_limit) << " more)";
        }
        body << "\n";
    }

    NotificationPayload payload;
    payload.title = "Ciel Digest (" + std::to_string(total_events) +
        (total_events == 1 ? " event)" : " events)");
    payload.body = trim_copy(body.str());
    payload.urgency = "low";
    payload.source = "digest";
    payload.actions = {
        {"open", "Open in Ciel"},
        {"dismiss", "Dismiss"}
    };

    const std::vector<std::string> slots = digest_times.empty()
        ? std::vector<std::string>{"08:30", "18:00"}
        : digest_times;
    const std::time_t slot = ciel::DreamScheduler::latest_passed_slot(
        slots,
        static_cast<std::time_t>(now_epoch)
    );
    last_digest_slot_ = std::max<int64_t>(last_digest_slot_, static_cast<int64_t>(slot));
    last_digest_epoch_ = now_epoch;

    items_.clear();
    save_queue_locked();
    save_state_locked();
    return payload;
}

void DigestBatcher::load_locked() {
    if (!queue_path_.empty()) {
        std::ifstream ifs(queue_path_);
        if (ifs.is_open()) {
            try {
                nlohmann::json j = nlohmann::json::parse(ifs);
                if (j.is_array()) {
                    items_.clear();
                    for (const auto& el : j) {
                        if (!el.is_object()) continue;
                        TriagedEvent te;
                        if (el.contains("event") && el["event"].is_object()) {
                            from_json(el["event"], te.event);
                        }
                        te.raw_action = triage_action_from_string(el.value("raw_action", "defer-to-digest"))
                            .value_or(TriageAction::DeferToDigest);
                        te.decision.action = triage_action_from_string(el.value("action", "defer-to-digest"))
                            .value_or(TriageAction::DeferToDigest);
                        te.decision.reason = el.value("reason", "");
                        te.decision.classifier = el.value("classifier", "");
                        te.decision.summary = el.value("summary", "");
                        te.decision.suggested_action = el.value("suggested_action", "");
                        items_.push_back(std::move(te));
                    }
                }
            } catch (...) {}
        }
    }
    if (!state_path_.empty()) {
        std::ifstream ifs(state_path_);
        if (ifs.is_open()) {
            try {
                nlohmann::json j = nlohmann::json::parse(ifs);
                if (j.is_object()) {
                    last_digest_slot_ = j.value("last_digest_slot", int64_t{0});
                    last_digest_epoch_ = j.value("last_digest_epoch", int64_t{0});
                }
            } catch (...) {}
        }
    }
}

void DigestBatcher::save_queue_locked() const {
    if (queue_path_.empty()) return;
    nlohmann::json arr = nlohmann::json::array();
    for (const auto& te : items_) {
        nlohmann::json ev_json;
        to_json(ev_json, te.event);
        arr.push_back({
            {"event", std::move(ev_json)},
            {"raw_action", triage_action_to_string(te.raw_action)},
            {"action", triage_action_to_string(te.decision.action)},
            {"reason", te.decision.reason},
            {"classifier", te.decision.classifier},
            {"summary", te.decision.summary},
            {"suggested_action", te.decision.suggested_action}
        });
    }
    (void)write_json_atomic(queue_path_, arr);
}

void DigestBatcher::save_state_locked() const {
    if (state_path_.empty()) return;
    nlohmann::json j = {
        {"last_digest_slot", last_digest_slot_},
        {"last_digest_epoch", last_digest_epoch_}
    };
    (void)write_json_atomic(state_path_, j);
}

// ---------------------------------------------------------------------------
// SystemEventOutbox
// ---------------------------------------------------------------------------

SystemEventOutbox::SystemEventOutbox(std::string path, size_t max_bytes, int max_rotations)
    : log_(std::move(path), max_bytes, max_rotations) {}

std::string SystemEventOutbox::format_event_text(const WatchEvent& ev, const TriageDecision& decision) {
    std::ostringstream oss;
    oss << "[Event @ " << format_epoch_iso(ev.ts) << "] "
        << "[source=" << ev.source
        << " severity=" << severity_to_string(ev.severity_hint)
        << " triage=" << triage_action_to_string(decision.action) << "]\n"
        << ev.text;
    if (ev.collapsed_count > 1) {
        oss << "\n(collapsed " << ev.collapsed_count << " occurrences)";
    }
    if (!decision.reason.empty()) {
        oss << "\nTriage reason: " << decision.reason;
    }
    return oss.str();
}

bool SystemEventOutbox::publish(const WatchEvent& ev, const TriageDecision& decision, std::string* out_id) {
    const std::string thread_id = ev.metadata.value("thread_id", "");
    return publish_raw(
        ev.source,
        triage_action_to_string(decision.action),
        format_event_text(ev, decision),
        thread_id,
        out_id
    );
}

bool SystemEventOutbox::publish_raw(
    std::string source,
    std::string action,
    std::string text,
    std::string thread_id,
    std::string* out_id
) {
    std::lock_guard<std::mutex> lock(mutex_);
    const int64_t now_ts = std::chrono::duration_cast<std::chrono::seconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
    const std::string id = "sys-" + std::to_string(now_ts) + "-" + std::to_string(++seq_);
    if (out_id) {
        *out_id = id;
    }
    nlohmann::json row = {
        {"id", id},
        {"ts", now_ts},
        {"source", std::move(source)},
        {"action", std::move(action)},
        {"thread_id", std::move(thread_id)},
        {"text", std::move(text)}
    };
    return log_.append_line(row.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace));
}

bool SystemEventOutbox::mark_handled(const std::string& state_path, const std::string& event_id) {
    if (state_path.empty() || event_id.empty()) {
        return false;
    }
    static std::mutex handled_mu;
    std::lock_guard<std::mutex> lock(handled_mu);
    std::vector<std::string> ids;
    {
        std::ifstream ifs(state_path);
        if (ifs.is_open()) {
            try {
                auto j = nlohmann::json::parse(ifs);
                if (j.is_object() && j.contains("handled_ids") && j["handled_ids"].is_array()) {
                    for (const auto& el : j["handled_ids"]) {
                        if (el.is_string()) {
                            ids.push_back(el.get<std::string>());
                        }
                    }
                }
            } catch (...) {}
        }
    }
    if (std::find(ids.begin(), ids.end(), event_id) != ids.end()) {
        return true;
    }
    ids.push_back(event_id);
    constexpr size_t kMaxHandledIds = 256;
    if (ids.size() > kMaxHandledIds) {
        ids.erase(ids.begin(), ids.begin() + static_cast<std::ptrdiff_t>(ids.size() - kMaxHandledIds));
    }
    nlohmann::json doc = {{"handled_ids", std::move(ids)}};
    return write_json_atomic(state_path, doc);
}

std::unordered_set<std::string> SystemEventOutbox::load_handled_ids(const std::string& state_path) {
    std::unordered_set<std::string> out;
    if (state_path.empty()) {
        return out;
    }
    std::ifstream ifs(state_path);
    if (!ifs.is_open()) {
        return out;
    }
    try {
        auto j = nlohmann::json::parse(ifs);
        if (j.is_object() && j.contains("handled_ids") && j["handled_ids"].is_array()) {
            for (const auto& el : j["handled_ids"]) {
                if (el.is_string()) {
                    out.insert(el.get<std::string>());
                }
            }
        }
    } catch (...) {}
    return out;
}

std::vector<OutboxEventRecord> SystemEventOutbox::poll_unseen(
    const std::string& outbox_path,
    const std::string& cursor_path
) {
    std::vector<OutboxEventRecord> out;
    if (outbox_path.empty()) return out;

    struct stat st {};
    if (stat(outbox_path.c_str(), &st) != 0) return out;
    const uint64_t cur_inode = static_cast<uint64_t>(st.st_ino);
    const uint64_t cur_size = static_cast<uint64_t>(st.st_size);

    uint64_t prev_inode = 0;
    uint64_t prev_offset = 0;
    bool had_cursor = false;
    if (!cursor_path.empty()) {
        std::ifstream cfs(cursor_path);
        if (cfs.is_open()) {
            try {
                nlohmann::json cj = nlohmann::json::parse(cfs);
                if (cj.is_object()) {
                    prev_inode = cj.value("inode", uint64_t{0});
                    prev_offset = cj.value("offset", uint64_t{0});
                    had_cursor = true;
                }
            } catch (...) {}
        }
    }

    if (!had_cursor) {
        // First time reading: start from current end unless cursor is explicitly initialized,
        // or read from 0? Starting from 0 ensures newly emitted events before bridge init aren't lost
        // if outbox was just created; rotation keeps it bounded.
        prev_inode = cur_inode;
        prev_offset = 0;
    } else if (prev_inode != cur_inode || cur_size < prev_offset) {
        prev_inode = cur_inode;
        prev_offset = 0;
    }

    if (cur_size == prev_offset) return out;

    std::ifstream ifs(outbox_path, std::ios::binary);
    if (!ifs.is_open()) return out;
    ifs.seekg(static_cast<std::streamoff>(prev_offset));

    std::string line;
    while (std::getline(ifs, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.empty()) continue;
        try {
            nlohmann::json j = nlohmann::json::parse(line);
            if (!j.is_object()) continue;
            OutboxEventRecord rec;
            rec.id = j.value("id", "");
            rec.ts = j.value("ts", int64_t{0});
            rec.source = j.value("source", "");
            rec.action = j.value("action", "");
            rec.thread_id = j.value("thread_id", "");
            rec.text = j.value("text", "");
            if (!rec.text.empty()) {
                out.push_back(std::move(rec));
            }
        } catch (...) {}
    }

    if (!cursor_path.empty()) {
        nlohmann::json cj = {
            {"inode", cur_inode},
            {"offset", cur_size}
        };
        (void)write_json_atomic(cursor_path, cj);
    }
    return out;
}

// ---------------------------------------------------------------------------
// Notifier
// ---------------------------------------------------------------------------

Notifier::Notifier(
    WatchConfig cfg,
    std::unique_ptr<INotifySink> sink,
    DigestBatcher* digest_batcher,
    SystemEventOutbox* outbox,
    FeedbackManager* feedback,
    RotatingLog* daemon_log
)
    : cfg_(std::move(cfg))
    , sink_(std::move(sink))
    , digest_batcher_(digest_batcher)
    , outbox_(outbox)
    , feedback_(feedback)
    , daemon_log_(daemon_log) {
    if (!sink_) {
        sink_ = std::make_unique<SystemNotifySink>(cfg_.notify_app_name);
    }
}

void Notifier::update_config(const WatchConfig& cfg) {
    cfg_ = cfg;
}

NotificationPayload Notifier::build_toast_payload(const TriagedEvent& item) const {
    NotificationPayload p;
    const auto& ev = item.event;
    if (ev.source == "reminders" || ev.source == "calendar") {
        p.title = ev.metadata.value("title", std::string("Ciel Reminder"));
        p.body = ev.metadata.value("body", ev.text);
    } else {
        p.title = "Ciel · " + (ev.source.empty() ? std::string("Alert") : ev.source);
        p.body = item.decision.summary.empty() ? ev.text : item.decision.summary;
    }
    if (ev.collapsed_count > 1) {
        p.body += " (x" + std::to_string(ev.collapsed_count) + ")";
    }
    if (ev.severity_hint == SeverityHint::Critical) {
        p.urgency = "critical";
    } else if (ev.severity_hint == SeverityHint::Error || ev.severity_hint == SeverityHint::Warn) {
        p.urgency = "normal";
    } else {
        p.urgency = "low";
    }
    p.source = ev.source;
    p.thread_id = ev.metadata.value("thread_id", "");
    p.event_text = ev.text;
    p.actions.push_back({"open", "Open in Ciel"});
    if (item.decision.suggested_action == "retry") {
        p.actions.push_back({"retry", "Retry"});
    } else if (item.decision.suggested_action == "approve") {
        p.actions.push_back({"approve", "Approve"});
    }
    p.actions.push_back({"mute", "Mute similar"});
    p.actions.push_back({"dismiss", "Dismiss"});
    return p;
}

bool Notifier::should_toast_event(const TriagedEvent& item) const {
    if (item.event.source == "reminders") return true;
    if (item.event.source == "calendar") {
        return item.event.metadata.value("notify", true);
    }
    return cfg_.event_toast_enabled;
}

void Notifier::deliver(const TriagedEvent& item, int64_t now_epoch) {
    switch (item.decision.action) {
        case TriageAction::Ignore:
            return;
        case TriageAction::DeferToDigest:
            if (digest_batcher_) {
                digest_batcher_->add(item);
            }
            return;
        case TriageAction::InterruptNow: {
            if (agent_dispatcher_ && should_deliver_to_agent(item)) {
                (void)agent_dispatcher_->submit(item, "", now_epoch);
                return;
            }
            if (should_toast_event(item) && sink_) {
                const NotificationPayload payload = build_toast_payload(item);
                (void)sink_->send(payload, [this](const std::string& act, const NotificationPayload& p) {
                    handle_notification_action(act, p);
                });
            }
            return;
        }
        case TriageAction::Act: {
            std::string outbox_id;
            if (outbox_) {
                (void)outbox_->publish(item.event, item.decision, &outbox_id);
            }
            if (agent_dispatcher_) {
                (void)agent_dispatcher_->submit(item, std::move(outbox_id), now_epoch);
                return;
            }
            if (should_toast_event(item) && sink_) {
                const NotificationPayload payload = build_toast_payload(item);
                (void)sink_->send(payload, [this](const std::string& act, const NotificationPayload& p) {
                    handle_notification_action(act, p);
                });
            }
            return;
        }
    }
}

bool Notifier::flush_digest_if_due(int64_t now_epoch, bool force) {
    if (!digest_batcher_) return false;
    if (!force && !digest_batcher_->is_digest_due(now_epoch, cfg_)) {
        return false;
    }
    auto payload = digest_batcher_->flush_digest(now_epoch, cfg_.digest_times);
    if (!payload.has_value()) return false;
    if (cfg_.event_toast_enabled) {
        if (sink_) {
            (void)sink_->send(*payload, [this](const std::string& act, const NotificationPayload& p) {
                handle_notification_action(act, p);
            });
        }
    } else {
        // Toasts disabled: route the digest to the agent as a batched system event.
        WatchEvent ev;
        ev.source = "digest";
        ev.ts = now_epoch;
        ev.text = payload->title + "\n" + payload->body;
        TriageDecision decision;
        decision.action = TriageAction::Act;
        decision.classifier = "policy";
        decision.reason = "digest flush routed to agent (event_toast_enabled=false)";
        decision.summary = payload->title;
        std::string outbox_id;
        if (outbox_) {
            (void)outbox_->publish(ev, decision, &outbox_id);
        }
        if (agent_dispatcher_) {
            TriagedEvent item;
            item.event = std::move(ev);
            item.raw_action = decision.action;
            item.decision = std::move(decision);
            (void)agent_dispatcher_->submit(item, std::move(outbox_id), now_epoch);
        }
    }
    if (daemon_log_) {
        daemon_log_->append_line("Flushed digest notification: " + payload->title);
    }
    return true;
}

void Notifier::handle_notification_action(const std::string& action_id, const NotificationPayload& payload) {
    if (action_id == "open" || action_id == "default") {
        launch_studio(cfg_.studio_command, payload.thread_id);
        return;
    }
    if (action_id == "mute") {
        if (feedback_) {
            const std::string pat = payload.event_text.empty() ? payload.body : payload.event_text;
            if (!pat.empty()) {
                (void)feedback_->add_suppression(
                    pat.substr(0, std::min<size_t>(pat.size(), 80)),
                    payload.source,
                    "Muted via interactive notification",
                    /*record_to_memory=*/true
                );
            }
        }
        return;
    }
    if (action_id == "retry" || action_id == "approve" || action_id == "run") {
        if (outbox_) {
            (void)outbox_->publish_raw(
                payload.source,
                "user_" + action_id,
                "User clicked notification action '" + action_id + "' for: " + payload.body,
                payload.thread_id
            );
        }
        return;
    }
    if (action_id == "dismiss") {
        if (daemon_log_) {
            daemon_log_->append_line("Notification dismissed: " + payload.title);
        }
    }
}

void Notifier::launch_studio(const std::string& studio_cmd, const std::string& thread_id) {
    const std::string bin = studio_cmd.empty() ? "ciel-studio" : studio_cmd;
    const pid_t pid = fork();
    if (pid != 0) {
        if (pid > 0) {
            std::thread([pid]() {
                int status = 0;
                waitpid(pid, &status, 0);
            }).detach();
        }
        return;
    }
    setsid();
    if (!thread_id.empty()) {
        execlp(bin.c_str(), bin.c_str(), "--open-thread", thread_id.c_str(), nullptr);
    } else {
        execlp(bin.c_str(), bin.c_str(), nullptr);
    }
    _exit(127);
}

} // namespace ciel::watch
