#include "agent.hpp"
#include "config.hpp"
#include "memory.hpp"
#include "watch/feedback.hpp"
#include "watch/notifier.hpp"
#include "watch/rotating_log.hpp"
#include "watch/sources.hpp"
#include "watch/tray_sni.hpp"
#include "watch/triage.hpp"
#include "watch/watch_config.hpp"
#include "watch/watch_daemon.hpp"
#include "watch/watch_event.hpp"

#include <atomic>
#include <cassert>
#include <chrono>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <nlohmann/json.hpp>
#include <string>
#include <unistd.h>
#include <vector>

namespace fs = std::filesystem;

namespace {

fs::path make_temp_dir(const std::string& prefix) {
    const auto ts = std::chrono::steady_clock::now().time_since_epoch().count();
    fs::path dir = fs::temp_directory_path() / (prefix + "_" + std::to_string(::getpid()) + "_" + std::to_string(ts));
    fs::remove_all(dir);
    fs::create_directories(dir);
    return dir;
}

class RecordingNotifySink final : public ciel::watch::INotifySink {
public:
    bool send(const ciel::watch::NotificationPayload& payload, ciel::watch::ActionCallback on_action) override {
        sent.push_back(payload);
        last_callback = std::move(on_action);
        return true;
    }

    std::vector<ciel::watch::NotificationPayload> sent;
    ciel::watch::ActionCallback last_callback;
};

class CountingStubBackend final : public ciel::watch::ITriageModelBackend {
public:
    ciel::watch::TriageDecision classify(const ciel::watch::WatchEvent& ev, const std::string& prompt) override {
        ++calls;
        last_prompt = prompt;
        ciel::watch::StubTriageBackend stub;
        return stub.classify(ev, prompt);
    }

    std::atomic<uint64_t> calls{0};
    std::string last_prompt;
};

void test_no_new_tools_and_instruction_note() {
    auto schema = ciel::Agent::build_tool_schema();
    assert(schema.is_array());
    assert(schema.size() == 3);
    assert(schema[0]["function"]["name"] == "python_shell");
    assert(schema[1]["function"]["name"] == "memory_read");
    assert(schema[2]["function"]["name"] == "memory_record");

    const std::string prompt = ciel::Agent::build_bootstrap_system_prompt("test-model", true);
    assert(prompt.find("ciel-watch") != std::string::npos);
    assert(prompt.find("ephemeral watches") != std::string::npos);

    assert(ciel::parse_ciel_thread_uri("ciel://thread/abc-123") == "abc-123");
    assert(ciel::parse_ciel_thread_uri("ciel://thread/t1?from=toast") == "t1");
    assert(ciel::parse_ciel_thread_uri("ciel://t2/") == "t2");
    assert(ciel::parse_ciel_thread_uri("https://example.com").empty());
}

void test_rotating_log_cap() {
    const fs::path tmp = make_temp_dir("ciel_watch_log");
    const fs::path log_path = tmp / "watch.log";
    ciel::watch::RotatingLog log(log_path.string(), /*max_bytes=*/256, /*max_rotations=*/2);
    for (int i = 0; i < 25; ++i) {
        assert(log.append_line("line-" + std::to_string(i) + " payload padding 0123456789abcdef"));
    }
    assert(fs::exists(log_path));
    assert(fs::file_size(log_path) <= 256);
    assert(fs::exists(log_path.string() + ".1"));
    assert(!fs::exists(log_path.string() + ".3"));
    fs::remove_all(tmp);
}

void test_debounced_queue_and_restart_persistence() {
    const fs::path tmp = make_temp_dir("ciel_watch_queue");
    const std::string qpath = (tmp / "events_queue.json").string();

    {
        ciel::watch::DebouncedEventQueue q(qpath, /*default_debounce_sec=*/30);
        ciel::watch::WatchEvent e1;
        e1.source = "journal";
        e1.severity_hint = ciel::watch::SeverityHint::Warn;
        e1.text = "disk temperature high";
        e1.dedup_key = "disk-temp";
        e1.ts = 1000;
        assert(q.push(e1));

        // Duplicate within 30s window coalesces in queue instead of creating a second item
        ciel::watch::WatchEvent e2 = e1;
        e2.severity_hint = ciel::watch::SeverityHint::Error;
        e2.ts = 1010;
        assert(q.push(e2));
        assert(q.size() == 1);
        assert(q.suppressed_duplicates() == 1);
        auto snap = q.snapshot();
        assert(snap[0].collapsed_count == 2);
        assert(snap[0].severity_hint == ciel::watch::SeverityHint::Error);
    }

    // Simulate daemon/core restart: queue reloads from disk
    {
        ciel::watch::DebouncedEventQueue q2(qpath, 30);
        assert(q2.size() == 1);
        auto drained = q2.drain();
        assert(drained.size() == 1);
        assert(drained[0].collapsed_count == 2);
        assert(q2.empty());

        // Same dedup key inside cooldown window right after drain is suppressed
        ciel::watch::WatchEvent e3;
        e3.source = "journal";
        e3.severity_hint = ciel::watch::SeverityHint::Warn;
        e3.text = "disk temperature high";
        e3.dedup_key = "disk-temp";
        e3.ts = 1020;
        assert(!q2.push(e3));
        assert(q2.empty());

        // After debounce window expires, event is accepted again
        e3.ts = 1050;
        assert(q2.push(e3));
        assert(q2.size() == 1);
    }
    fs::remove_all(tmp);
}

void test_reminder_fires_toast_and_zero_inference_when_empty() {
    const fs::path tmp = make_temp_dir("ciel_watch_reminders");
    const fs::path reminders_path = tmp / "reminders.json";
    {
        nlohmann::json arr = nlohmann::json::array({
            {
                {"id", "old-fired"},
                {"fire_at", "2026-01-01T10:00:00"},
                {"title", "Old"},
                {"body", "Should not replay"},
                {"state", "fired"},
                {"fired_at", "2026-01-01T10:00:05"}
            },
            {
                {"id", "due-now"},
                {"fire_at", "2026-12-13T10:00:00+00:00"},
                {"title", "Standup"},
                {"body", "Team sync in 5 minutes"},
                {"kind", "notify-send"},
                {"state", "pending"}
            }
        });
        std::ofstream ofs(reminders_path);
        ofs << arr.dump(2) << "\n";
    }

    ciel::watch::WatchConfig cfg;
    cfg.data_dir = (tmp / "watch_data").string();
    cfg.memory_dir = (tmp / "memories").string();
    cfg.reminders_path = reminders_path.string();
    cfg.reminders_enabled = true;
    cfg.journal_enabled = false;
    cfg.systemd_units_enabled = false;
    cfg.engine_health_enabled = false;
    cfg.jobs_enabled = false;
    cfg.interrupt_mode = ciel::watch::InterruptMode::Instant;

    auto sink = std::make_unique<RecordingNotifySink>();
    auto* sink_ptr = sink.get();
    auto backend = std::make_unique<CountingStubBackend>();
    auto* backend_ptr = backend.get();

    ciel::watch::WatchDaemon daemon(cfg, std::move(sink), std::move(backend));

    const int64_t now_after_due = ciel::watch::parse_iso_timestamp_epoch("2026-12-13T10:01:00+00:00");
    const auto rep1 = daemon.run_once(now_after_due);
    assert(rep1.polled_events == 1);
    assert(rep1.triaged_events == 1);
    assert(rep1.interrupt_count == 1);
    assert(sink_ptr->sent.size() == 1);
    assert(sink_ptr->sent[0].title == "Standup");
    assert(sink_ptr->sent[0].body == "Team sync in 5 minutes");
    // Reminder rule pre-filtered deterministically -> zero inference calls!
    assert(backend_ptr->calls.load() == 0);

    // Verify reminders.json was updated to fired
    {
        std::ifstream ifs(reminders_path);
        auto doc = nlohmann::json::parse(ifs);
        assert(doc[1]["state"] == "fired");
    }

    // Empty poll cycles must burn ZERO inference
    const auto rep2 = daemon.run_once(now_after_due + 10);
    assert(rep2.polled_events == 0);
    assert(rep2.triaged_events == 0);
    assert(rep2.model_calls == 0);
    assert(backend_ptr->calls.load() == 0);

    // Audit log must contain the decision with reason
    const auto audit_lines = daemon.audit_log().tail_lines(10);
    assert(audit_lines.size() == 1);
    auto audit_j = nlohmann::json::parse(audit_lines[0]);
    assert(audit_j["final_action"] == "interrupt-now");
    assert(!audit_j["reason"].get<std::string>().empty());

    fs::remove_all(tmp);
}

void test_simulated_log_triage_instant_vs_digest_and_quiet_hours() {
    const fs::path tmp = make_temp_dir("ciel_watch_log_triage");
    const fs::path sim_log = tmp / "sim.log";
    {
        std::ofstream ofs(sim_log);
        ofs << "ERROR: worker pool exhausted on queue alpha\n";
    }

    // 1. Instant mode -> interrupts immediately and logs triage decision
    {
        ciel::watch::WatchConfig cfg;
        cfg.data_dir = (tmp / "data_instant").string();
        cfg.memory_dir = (tmp / "memories").string();
        cfg.reminders_enabled = false;
        cfg.journal_enabled = false;
        cfg.systemd_units_enabled = false;
        cfg.engine_health_enabled = false;
        cfg.jobs_enabled = false;
        cfg.interrupt_mode = ciel::watch::InterruptMode::Instant;
        cfg.custom_log_files.push_back({"simlog", sim_log.string(), "ERROR", "error", 30});

        auto sink = std::make_unique<RecordingNotifySink>();
        auto* sink_ptr = sink.get();
        auto backend = std::make_unique<CountingStubBackend>();
        auto* backend_ptr = backend.get();

        ciel::watch::WatchDaemon daemon(cfg, std::move(sink), std::move(backend));
        const auto rep = daemon.run_once(1700000000);
        assert(rep.triaged_events == 1);
        assert(rep.interrupt_count == 1);
        assert(backend_ptr->calls.load() == 1);
        assert(sink_ptr->sent.size() == 1);
        assert(sink_ptr->sent[0].body.find("worker pool exhausted") != std::string::npos);

        const auto audit_lines = daemon.audit_log().tail_lines(10);
        assert(audit_lines.size() == 1);
        auto aj = nlohmann::json::parse(audit_lines[0]);
        assert(aj["final_action"] == "interrupt-now");
        assert(aj["classifier"] == "small_model_stub");
        assert(!aj["reason"].get<std::string>().empty());
    }

    // 2. Digest mode -> batches into digest instead of interrupting, flushes on digest_now
    {
        ciel::watch::WatchConfig cfg;
        cfg.data_dir = (tmp / "data_digest").string();
        cfg.memory_dir = (tmp / "memories").string();
        cfg.reminders_enabled = false;
        cfg.journal_enabled = false;
        cfg.systemd_units_enabled = false;
        cfg.engine_health_enabled = false;
        cfg.jobs_enabled = false;
        cfg.interrupt_mode = ciel::watch::InterruptMode::Digest;
        cfg.custom_log_files.push_back({"simlog", sim_log.string(), "ERROR", "error", 30});

        auto sink = std::make_unique<RecordingNotifySink>();
        auto* sink_ptr = sink.get();

        ciel::watch::WatchDaemon daemon(cfg, std::move(sink));
        const auto rep = daemon.run_once(1700000000);
        assert(rep.triaged_events == 1);
        assert(rep.deferred_count == 1);
        assert(rep.interrupt_count == 0);
        assert(sink_ptr->sent.empty());
        assert(daemon.digest_batcher().pending_count() == 1);

        assert(daemon.flush_digest_now(1700000100));
        assert(daemon.digest_batcher().pending_count() == 0);
        assert(sink_ptr->sent.size() == 1);
        assert(sink_ptr->sent[0].title.find("Ciel Digest") != std::string::npos);
        assert(sink_ptr->sent[0].body.find("simlog") != std::string::npos);
    }

    // 3. Quiet hours -> defers non-critical interrupts, allows critical
    {
        std::tm local_tm{};
        local_tm.tm_year = 2026 - 1900;
        local_tm.tm_mon = 11;
        local_tm.tm_mday = 13;
        local_tm.tm_hour = 23;
        local_tm.tm_min = 30;
        local_tm.tm_sec = 0;
        local_tm.tm_isdst = -1;
        const int64_t quiet_epoch = static_cast<int64_t>(mktime(&local_tm));

        ciel::watch::WatchConfig cfg;
        cfg.interrupt_mode = ciel::watch::InterruptMode::Instant;
        cfg.quiet_hours_enabled = true;
        cfg.quiet_hours_start = "22:00";
        cfg.quiet_hours_end = "07:00";
        cfg.quiet_hours_allow_critical = true;
        assert(ciel::watch::InterruptPolicy::is_quiet_hours(quiet_epoch, cfg));

        ciel::watch::WatchEvent warn_ev{"1", "reminders", ciel::watch::SeverityHint::Warn, "Bedtime stretch", quiet_epoch, "", {}, 1};
        ciel::watch::TriageDecision d_warn{ciel::watch::TriageAction::InterruptNow, "Reminder due", "rule", "Bedtime stretch", "open"};
        auto applied_warn = ciel::watch::InterruptPolicy::apply(warn_ev, d_warn, cfg, quiet_epoch);
        assert(applied_warn.action == ciel::watch::TriageAction::DeferToDigest);
        assert(applied_warn.reason.find("quiet hours") != std::string::npos);

        ciel::watch::WatchEvent crit_ev{"2", "engine", ciel::watch::SeverityHint::Critical, "OOM crash", quiet_epoch, "", {}, 1};
        ciel::watch::TriageDecision d_crit{ciel::watch::TriageAction::InterruptNow, "Critical", "rule", "OOM crash", "open"};
        auto applied_crit = ciel::watch::InterruptPolicy::apply(crit_ev, d_crit, cfg, quiet_epoch);
        assert(applied_crit.action == ciel::watch::TriageAction::InterruptNow);
    }

    fs::remove_all(tmp);
}

void test_feedback_suppression_and_long_term_memory() {
    const fs::path tmp = make_temp_dir("ciel_watch_feedback");
    ciel::watch::WatchConfig cfg;
    cfg.data_dir = (tmp / "watch_data").string();
    cfg.memory_dir = (tmp / "memories").string();
    cfg.reminders_enabled = false;
    cfg.journal_enabled = false;
    cfg.systemd_units_enabled = false;
    cfg.engine_health_enabled = false;
    cfg.jobs_enabled = false;

    auto sink = std::make_unique<RecordingNotifySink>();
    auto* sink_ptr = sink.get();
    ciel::watch::WatchDaemon daemon(cfg, std::move(sink));

    ciel::watch::SuppressionRule rule;
    assert(daemon.feedback().apply_user_correction("don't notify me about bingwallpaper", &rule));
    assert(rule.pattern == "bingwallpaper");

    // Verify preference was recorded in MemoryStore episodic journal
    ciel::MemoryStore store(cfg.memory_dir);
    const auto journal = store.get_active_journal();
    assert(!journal.empty());
    bool found_pref = false;
    for (const auto& je : journal) {
        if (je.category == "preference" && je.content.find("bingwallpaper") != std::string::npos) {
            found_pref = true;
            break;
        }
    }
    assert(found_pref);

    // Matching event is ignored with explicit user suppression reason
    ciel::watch::WatchEvent noisy;
    noisy.source = "systemd";
    noisy.severity_hint = ciel::watch::SeverityHint::Error;
    noisy.text = "User unit failed: bingwallpaper.service";
    noisy.ts = 1700000000;
    assert(daemon.submit_event(noisy));

    const auto rep = daemon.run_once(1700000001);
    assert(rep.triaged_events == 1);
    assert(rep.ignored_count == 1);
    assert(sink_ptr->sent.empty());

    const auto audit = daemon.audit_log().tail_lines(5);
    assert(audit.size() == 1);
    auto aj = nlohmann::json::parse(audit[0]);
    assert(aj["final_action"] == "ignore");
    assert(aj["classifier"] == "user_suppression");
    assert(aj["reason"].get<std::string>().find("bingwallpaper") != std::string::npos);

    fs::remove_all(tmp);
}

void test_sources_and_outbox_and_sni_pixmap() {
    const fs::path tmp = make_temp_dir("ciel_watch_sources");

    // 1. JournalSystemdSource with mock command runner
    {
        int call_idx = 0;
        auto runner = [&](const std::string& cmd, std::string& out) -> bool {
            if (cmd.find("--failed") != std::string::npos) {
                out = "foo.service loaded failed failed Foo Service\n";
                return true;
            }
            if (cmd.find("is-active") != std::string::npos) {
                out = "failed\n";
                return false;
            }
            if (cmd.find("journalctl") != std::string::npos) {
                if (call_idx++ == 0) {
                    out = R"({"__CURSOR":"c1","MESSAGE":"baseline err","_SYSTEMD_USER_UNIT":"x.service","PRIORITY":"3"})" "\n";
                } else {
                    out = R"({"__CURSOR":"c2","MESSAGE":"new kernel io error","_SYSTEMD_USER_UNIT":"x.service","PRIORITY":"2"})" "\n";
                }
                return true;
            }
            return false;
        };

        ciel::watch::JournalSystemdSource src(
            true, true, {"bar.service"}, {}, (tmp / "jstate.json").string(), runner);
        std::vector<ciel::watch::WatchEvent> evs1;
        src.poll(1000, evs1);
        // Baseline journal cursor establishes c1 without replaying; failed units emit
        assert(evs1.size() == 2);

        std::vector<ciel::watch::WatchEvent> evs2;
        src.poll(1010, evs2);
        // Second poll picks up new journal entry c2 with Critical priority
        assert(evs2.size() == 1);
        assert(evs2[0].source == "journal");
        assert(evs2[0].severity_hint == ciel::watch::SeverityHint::Critical);
        assert(evs2[0].text.find("new kernel io error") != std::string::npos);
    }

    // 2. EngineHealthSource state transition without inference
    {
        bool up = false;
        ciel::watch::EngineHealthSource eng("http://127.0.0.1:1/health", 1, [&](const std::string&, std::string& detail) {
            detail = up ? "ok" : "connection refused";
            return up;
        });
        std::vector<ciel::watch::WatchEvent> evs;
        eng.poll(1000, evs);
        assert(evs.size() == 1);
        assert(evs[0].severity_hint == ciel::watch::SeverityHint::Error);

        evs.clear();
        eng.poll(1002, evs); // Still down -> no duplicate transition spam
        assert(evs.empty());

        up = true;
        eng.poll(1004, evs); // Recovered
        assert(evs.size() == 1);
        assert(evs[0].severity_hint == ciel::watch::SeverityHint::Info);
    }

    // 3. JobsSource + SystemEventOutbox
    {
        const fs::path jobs_dir = tmp / "jobs";
        fs::create_directories(jobs_dir);
        {
            nlohmann::json reg = {
                {"harness_pid", 4242},
                {"jobs", nlohmann::json::array({
                    {
                        {"id", 3},
                        {"task", "ephemeral log watch"},
                        {"status", "error"},
                        {"ok", false},
                        {"ended_epoch", 1700000000},
                        {"log_path", "/tmp/watch3.log"}
                    }
                })}
            };
            std::ofstream ofs(jobs_dir / "4242.json");
            ofs << reg.dump(2) << "\n";
        }

        ciel::watch::WatchConfig cfg;
        cfg.data_dir = (tmp / "wdata").string();
        cfg.memory_dir = (tmp / "memories").string();
        cfg.reminders_enabled = false;
        cfg.journal_enabled = false;
        cfg.systemd_units_enabled = false;
        cfg.engine_health_enabled = false;
        cfg.jobs_enabled = true;
        cfg.jobs_registry_dir = jobs_dir.string();

        auto sink = std::make_unique<RecordingNotifySink>();
        ciel::watch::WatchDaemon daemon(cfg, std::move(sink));
        const auto rep = daemon.run_once(1700000005);
        assert(rep.polled_events == 1);
        assert(rep.act_count == 1);

        const std::string cursor_path = (tmp / "cursor.json").string();
        const auto recs = ciel::watch::SystemEventOutbox::poll_unseen(cfg.outbox_events_path(), cursor_path);
        assert(recs.size() == 1);
        assert(recs[0].action == "act");
        assert(recs[0].text.find("ephemeral log watch") != std::string::npos);

        // Second poll with no new outbox entries returns empty
        const auto recs2 = ciel::watch::SystemEventOutbox::poll_unseen(cfg.outbox_events_path(), cursor_path);
        assert(recs2.empty());
    }

    // 4. StatusNotifierTray orb pixmap rendering for all 4 states
    {
        const auto p_idle = ciel::watch::StatusNotifierTray::render_orb_pixmap(ciel::watch::TrayState::Idle, 0.0, 24);
        const auto p_listen = ciel::watch::StatusNotifierTray::render_orb_pixmap(ciel::watch::TrayState::Listening, 0.5, 24);
        const auto p_think = ciel::watch::StatusNotifierTray::render_orb_pixmap(ciel::watch::TrayState::Thinking, 1.0, 24);
        const auto p_alert_a = ciel::watch::StatusNotifierTray::render_orb_pixmap(ciel::watch::TrayState::Alert, 0.0, 24);
        const auto p_alert_b = ciel::watch::StatusNotifierTray::render_orb_pixmap(ciel::watch::TrayState::Alert, 1.57, 24);
        assert(p_idle.size() == 24 * 24 * 4);
        assert(p_listen.size() == 24 * 24 * 4);
        assert(p_think.size() == 24 * 24 * 4);
        assert(p_alert_a != p_alert_b); // breathing modulation changes pixel brightness
        assert(p_idle != p_alert_a);
        // Corner pixel outside sphere has alpha == 0; center pixel has alpha == 255
        assert(p_idle[0] == 0);
        const size_t center_idx = (12 * 24 + 12) * 4;
        assert(p_idle[center_idx] == 255);
    }

    fs::remove_all(tmp);
}

} // namespace

int main() {
    test_no_new_tools_and_instruction_note();
    test_rotating_log_cap();
    test_debounced_queue_and_restart_persistence();
    test_reminder_fires_toast_and_zero_inference_when_empty();
    test_simulated_log_triage_instant_vs_digest_and_quiet_hours();
    test_feedback_suppression_and_long_term_memory();
    test_sources_and_outbox_and_sni_pixmap();

    std::cout << "All ciel_watch tests passed!\n";
    return 0;
}
