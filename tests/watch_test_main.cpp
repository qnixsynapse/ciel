#include "agent.hpp"
#include "config.hpp"
#include "memory.hpp"
#include "watch/agent_delivery.hpp"
#include "watch/feedback.hpp"
#include "watch/notifier.hpp"
#include "watch/rotating_log.hpp"
#include "watch/sources.hpp"
#include "watch/tray_sni.hpp"
#include "watch/triage.hpp"
#include "watch/watch_config.hpp"
#include "watch/watch_daemon.hpp"
#include "watch/watch_event.hpp"

#include <arpa/inet.h>
#include <atomic>
#include <cassert>
#include <chrono>
#include <condition_variable>
#include <csignal>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <mutex>
#include <netinet/in.h>
#include <nlohmann/json.hpp>
#include <string>
#include <sys/socket.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
#include <unordered_set>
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

ciel::Config make_isolated_agent_config(std::string url = "", std::string model = "") {
    ciel::Config cfg;
    cfg.provider = "llama";
    cfg.llama_url = std::move(url);
    cfg.remote_url.clear();
    cfg.api_key.clear();
    cfg.remote_api_key.clear();
    cfg.model = std::move(model);
    return cfg;
}

std::unique_ptr<ciel::watch::IAgentDeliveryBackend> make_isolated_delivery_backend(
    std::string url = "",
    std::string model = ""
) {
    return std::make_unique<ciel::watch::CielAgentDeliveryBackend>(
        make_isolated_agent_config(std::move(url), std::move(model))
    );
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
    assert(schema.size() == 5);
    assert(schema[0]["function"]["name"] == "python_shell");
    assert(schema[1]["function"]["name"] == "read");
    assert(schema[2]["function"]["name"] == "edit");
    assert(schema[3]["function"]["name"] == "write");
    assert(schema[4]["function"]["name"] == "memory");

    const std::string py_desc = schema[0]["function"]["description"].get<std::string>();
    // Memory API docs live in the bootstrap prompt now; the python_shell
    // description must point at the native tools + skills.api introspection and
    // no longer list the file/memory globals as preloaded duplicates.
    assert(py_desc.find("skills.api.description") != std::string::npos);
    assert(py_desc.find("native tools") != std::string::npos);
    assert(py_desc.find("`memory`") == std::string::npos);
    assert(py_desc.find("`file`") == std::string::npos);
    const std::string prompt = ciel::Agent::build_bootstrap_system_prompt(true);
    assert(prompt.find("`memory` tool") != std::string::npos);
    assert(prompt.find("mode: \"record\"") != std::string::npos);
    assert(prompt.find("\"read_topic\"") != std::string::npos);
    assert(prompt.find("\"search_threads\"") != std::string::npos);
    assert(prompt.find("\"read_thread\"") != std::string::npos);
    assert(prompt.find("memory.read_topic") == std::string::npos);
    assert(prompt.find("memory.record_note") == std::string::npos);
    assert(prompt.find("## Harness Tools") == std::string::npos);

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

void test_debounced_queue_cross_instance_emit_not_lost() {
    const fs::path tmp = make_temp_dir("ciel_watch_xproc");
    const std::string qpath = (tmp / "events_queue.json").string();

    // "daemon" instance mirrors WatchDaemon: constructed once, loops on drain()
    ciel::watch::DebouncedEventQueue daemon(qpath, 30);

    // "emitter" instance mirrors `ciel-watch emit`: fresh load, push, save, exit
    {
        ciel::watch::DebouncedEventQueue emitter(qpath, 30);
        ciel::watch::WatchEvent e;
        e.source = "manual-test";
        e.severity_hint = ciel::watch::SeverityHint::Warn;
        e.text = "event from another process";
        e.dedup_key = "xproc-1";
        e.ts = 1000;
        assert(emitter.push(e));
    }

    // Regression: drain must see externally pushed events instead of clobbering them
    auto drained = daemon.drain();
    assert(drained.size() == 1);
    assert(drained[0].text == "event from another process");

    // Daemon-queued events survive a later external emit
    {
        ciel::watch::WatchEvent e;
        e.source = "journal";
        e.severity_hint = ciel::watch::SeverityHint::Info;
        e.text = "queued inside daemon";
        e.dedup_key = "self-1";
        e.ts = 1010;
        assert(daemon.push(e));
    }
    {
        ciel::watch::DebouncedEventQueue emitter(qpath, 30);
        ciel::watch::WatchEvent e;
        e.source = "manual-test";
        e.severity_hint = ciel::watch::SeverityHint::Warn;
        e.text = "second external event";
        e.dedup_key = "xproc-2";
        e.ts = 1020;
        assert(emitter.push(e));
    }
    auto drained2 = daemon.drain();
    assert(drained2.size() == 2);

    // Debounce cooldown syncs across instances via the persisted recent_keys
    {
        ciel::watch::DebouncedEventQueue emitter(qpath, 30);
        ciel::watch::WatchEvent e;
        e.source = "journal";
        e.severity_hint = ciel::watch::SeverityHint::Warn;
        e.text = "disk temperature high";
        e.dedup_key = "disk-temp";
        e.ts = 5000;
        assert(emitter.push(e));
    }
    auto drained3 = daemon.drain();
    assert(drained3.size() == 1);
    {
        ciel::watch::WatchEvent e;
        e.source = "journal";
        e.severity_hint = ciel::watch::SeverityHint::Warn;
        e.text = "disk temperature high";
        e.dedup_key = "disk-temp";
        e.ts = 5010;
        assert(!daemon.push(e));
    }

    // Write-amplification guard: empty drains must not create/rewrite the queue file
    {
        const std::string qpath2 = (tmp / "events_queue2.json").string();
        ciel::watch::DebouncedEventQueue q(qpath2, 30);
        assert(q.drain().empty());
        assert(!fs::exists(qpath2));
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
    cfg.agent_llama_url = "http://127.0.0.1:1";
    cfg.triage_llama_url = "http://127.0.0.1:1";

    auto sink = std::make_unique<RecordingNotifySink>();
    auto* sink_ptr = sink.get();
    auto backend = std::make_unique<CountingStubBackend>();
    auto* backend_ptr = backend.get();

    ciel::watch::WatchDaemon daemon(
        cfg, std::move(sink), std::move(backend), {}, true, make_isolated_delivery_backend());

    const int64_t now_after_due = ciel::watch::parse_iso_timestamp_epoch("2026-12-13T10:01:00+00:00");
    const auto rep1 = daemon.run_once(now_after_due);
    assert(rep1.polled_events == 1);
    assert(rep1.triaged_events == 1);
    assert(rep1.interrupt_count == 1);
    assert(rep1.agent_dispatched_count == 1);
    // Raw notification goes to the agent first, not directly to desktop toast.
    assert(sink_ptr->sent.empty());
    // Reminder rule pre-filtered deterministically -> zero triage inference calls!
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
    (void)daemon.wait_for_agent_delivery(2000);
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
        cfg.event_toast_enabled = true;
        cfg.agent_llama_url = "http://127.0.0.1:1";
        cfg.triage_llama_url = "http://127.0.0.1:1";
        cfg.custom_log_files.push_back(ciel::watch::CustomLogWatchConfig{
            .source = "simlog",
            .path = sim_log.string(),
            .pattern = "ERROR",
            .severity = "error",
            .debounce_sec = 30,
            .start_from_end = false
        });

        auto sink = std::make_unique<RecordingNotifySink>();
        auto* sink_ptr = sink.get();
        auto backend = std::make_unique<CountingStubBackend>();
        auto* backend_ptr = backend.get();

        ciel::watch::WatchDaemon daemon(
            cfg, std::move(sink), std::move(backend), {}, true, make_isolated_delivery_backend());
        const auto rep = daemon.run_once(1700000000);
        assert(rep.triaged_events == 1);
        assert(rep.interrupt_count == 1);
        assert(rep.agent_dispatched_count == 1);
        assert(backend_ptr->calls.load() == 1);
        assert(sink_ptr->sent.empty());
        (void)daemon.wait_for_agent_delivery(2000);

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
        cfg.event_toast_enabled = true;
        cfg.agent_llama_url = "http://127.0.0.1:1";
        cfg.triage_llama_url = "http://127.0.0.1:1";
        cfg.custom_log_files.push_back(ciel::watch::CustomLogWatchConfig{
            .source = "simlog",
            .path = sim_log.string(),
            .pattern = "ERROR",
            .severity = "error",
            .debounce_sec = 30,
            .start_from_end = false
        });

        auto sink = std::make_unique<RecordingNotifySink>();
        auto* sink_ptr = sink.get();

        ciel::watch::WatchDaemon daemon(
            cfg, std::move(sink), nullptr, {}, true, make_isolated_delivery_backend());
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
    cfg.agent_llama_url = "http://127.0.0.1:1";
    cfg.triage_llama_url = "http://127.0.0.1:1";

    auto sink = std::make_unique<RecordingNotifySink>();
    auto* sink_ptr = sink.get();
    ciel::watch::WatchDaemon daemon(
        cfg, std::move(sink), nullptr, {}, true, make_isolated_delivery_backend());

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

void test_triage_agent_suppress_pattern_and_drain_idle_config() {
    const fs::path tmp = make_temp_dir("ciel_watch_agent_suppress");

    // Config round-trip preserves agent_drain_idle_sec
    {
        ciel::watch::WatchConfig cfg;
        cfg.agent_drain_idle_sec = 90;
        const std::string cpath = (tmp / "watch_idle.json").string();
        assert(ciel::watch::save_watch_config(cfg, cpath));
        ciel::watch::WatchConfig loaded;
        assert(ciel::watch::load_watch_config(loaded, cpath));
        assert(loaded.agent_drain_idle_sec == 90);
    }

    // Fake small-model backend: ignore + suppress pattern (recurring nuisance events)
    struct FakeBackend final : ciel::watch::ITriageModelBackend {
        int calls = 0;
        [[nodiscard]] ciel::watch::TriageDecision classify(
            const ciel::watch::WatchEvent& ev, const std::string&) override {
            ++calls;
            ciel::watch::TriageDecision d;
            d.action = ciel::watch::TriageAction::Ignore;
            d.reason = "recurring non-actionable failure noise";
            d.summary = ev.text;
            d.suppress_pattern = "ctest";
            return d;
        }
    };

    auto feedback = std::make_unique<ciel::watch::FeedbackManager>(
        (tmp / "rules.json").string(), (tmp / "mem").string());
    ciel::watch::RotatingLog audit((tmp / "audit.log").string(), 64 * 1024, 1);
    auto backend = std::make_unique<FakeBackend>();
    FakeBackend* backend_ptr = backend.get();
    ciel::watch::WatchConfig cfg;
    cfg.triage_mode = ciel::watch::TriageMode::SmallModel;
    ciel::watch::TriageEngine engine(cfg, feedback.get(), &audit, std::move(backend));

    ciel::watch::WatchEvent ev1;
    ev1.source = "jobs";
    ev1.severity_hint = ciel::watch::SeverityHint::Warn;
    ev1.text = "ctest failure: 3 tests failed in ci_suite";
    ev1.ts = 1700000000;
    const auto t1 = engine.triage_one(ev1, 1700000001);
    assert(t1.decision.action == ciel::watch::TriageAction::Ignore);
    assert(backend_ptr->calls == 1);

    // Audit log retains the agent-requested suppress pattern
    const auto audit_lines = audit.tail_lines(5);
    assert(audit_lines.size() == 1);
    const auto aj = nlohmann::json::parse(audit_lines[0]);
    assert(aj["suppress"] == "ctest");

    // Similar event is now suppressed by the recorded rule: zero extra model calls
    ciel::watch::WatchEvent ev2 = ev1;
    ev2.text = "ctest failure again: ci_suite red";
    const auto t2 = engine.triage_one(ev2, 1700000002);
    assert(t2.decision.action == ciel::watch::TriageAction::Ignore);
    assert(t2.decision.classifier == "user_suppression");
    assert(backend_ptr->calls == 1);

    // Suppress patterns only honored on Ignore decisions, never on interrupts
    assert(feedback->list_rules().size() == 1);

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

    // 1b. JournalSystemdSource boot-id validation (stale cursor, current cursor, __BOOT_ID defense)
    {
        const std::string real_boot = ciel::watch::JournalSystemdSource::current_boot_id();
        assert(real_boot.size() == 32);
        std::string stale_boot = real_boot;
        stale_boot[0] = (stale_boot[0] == 'a') ? 'b' : 'a';

        auto make_entry = [](const std::string& cursor, const std::string& boot,
                             const std::string& msg, const std::string& prio) {
            return nlohmann::json{
                {"__CURSOR", cursor},
                {"__BOOT_ID", boot},
                {"MESSAGE", msg},
                {"PRIORITY", prio},
                {"_SYSTEMD_USER_UNIT", "x.service"}
            }.dump();
        };

        auto write_state = [](const fs::path& p, const std::string& cursor) {
            std::ofstream ofs(p);
            ofs << nlohmann::json{
                {"journal_cursor", cursor},
                {"last_failed_units", nlohmann::json::array()},
                {"last_unit_states", nlohmann::json::object()}
            }.dump(2) << "\n";
        };

        auto read_saved_cursor = [](const fs::path& p) {
            std::ifstream ifs(p);
            return nlohmann::json::parse(ifs).at("journal_cursor").get<std::string>();
        };

        // Test A: stale cursor (different b=) triggers silent re-baseline without emitting events
        {
            const fs::path state_path = tmp / "jstate_stale.json";
            write_state(state_path, "s=1111;i=1;b=" + stale_boot + ";m=1;t=1;x=1");
            const std::string c_last = "s=2222;i=11;b=" + real_boot + ";m=11;t=11;x=11";
            bool saw_after_cursor = false;
            auto runner = [&](const std::string& cmd, std::string& out) -> bool {
                if (cmd.find("--after-cursor") != std::string::npos) {
                    saw_after_cursor = true;
                }
                out = make_entry("s=2222;i=10;b=" + real_boot + ";m=10;t=10;x=10", real_boot, "old1", "3") + "\n" +
                      make_entry(c_last, real_boot, "old2", "2") + "\n";
                return true;
            };
            ciel::watch::JournalSystemdSource src(true, false, {}, {}, state_path.string(), runner);
            std::vector<ciel::watch::WatchEvent> evs;
            src.poll(2000, evs);
            assert(!saw_after_cursor);
            assert(evs.empty());
            assert(read_saved_cursor(state_path) == c_last);
        }

        // Test B: current-boot cursor emits entries and advances cursor
        {
            const fs::path state_path = tmp / "jstate_current.json";
            write_state(state_path, "s=2222;i=9;b=" + real_boot + ";m=9;t=9;x=9");
            const std::string c_last = "s=2222;i=11;b=" + real_boot + ";m=11;t=11;x=11";
            auto runner = [&](const std::string&, std::string& out) -> bool {
                out = make_entry("s=2222;i=10;b=" + real_boot + ";m=10;t=10;x=10", real_boot, "err 1", "3") + "\n" +
                      make_entry(c_last, real_boot, "err 2", "2") + "\n";
                return true;
            };
            ciel::watch::JournalSystemdSource src(true, false, {}, {}, state_path.string(), runner);
            std::vector<ciel::watch::WatchEvent> evs;
            src.poll(2010, evs);
            assert(evs.size() == 2);
            assert(evs[0].text.find("err 1") != std::string::npos);
            assert(evs[1].severity_hint == ciel::watch::SeverityHint::Critical);
            assert(read_saved_cursor(state_path) == c_last);
        }

        // Test C: entry with mismatched __BOOT_ID is skipped even when cursor matches
        {
            const fs::path state_path = tmp / "jstate_entry_boot.json";
            write_state(state_path, "s=2222;i=11;b=" + real_boot + ";m=11;t=11;x=11");
            const std::string c_last = "s=2222;i=13;b=" + real_boot + ";m=13;t=13;x=13";
            auto runner = [&](const std::string&, std::string& out) -> bool {
                out = make_entry("s=2222;i=12;b=" + stale_boot + ";m=12;t=12;x=12", stale_boot, "phantom", "2") + "\n" +
                      make_entry(c_last, real_boot, "real err", "3") + "\n";
                return true;
            };
            ciel::watch::JournalSystemdSource src(true, false, {}, {}, state_path.string(), runner);
            std::vector<ciel::watch::WatchEvent> evs;
            src.poll(2020, evs);
            assert(evs.size() == 1);
            assert(evs[0].text.find("real err") != std::string::npos);
            assert(read_saved_cursor(state_path) == c_last);
        }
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
        cfg.agent_llama_url = "http://127.0.0.1:1";
        cfg.triage_llama_url = "http://127.0.0.1:1";
        cfg.reminders_enabled = false;
        cfg.journal_enabled = false;
        cfg.systemd_units_enabled = false;
        cfg.engine_health_enabled = false;
        cfg.jobs_enabled = true;
        cfg.jobs_registry_dir = jobs_dir.string();

        auto sink = std::make_unique<RecordingNotifySink>();
        ciel::watch::WatchDaemon daemon(
            cfg, std::move(sink), nullptr, {}, true, make_isolated_delivery_backend());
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

struct MockWatchServer {
    int fd = -1;
    int port = 0;
    std::atomic<bool> stop{false};
    std::thread thread;

    template <typename Handler>
    void start(Handler handler) {
        fd = ::socket(AF_INET, SOCK_STREAM, 0);
        assert(fd >= 0);
        int opt = 1;
        setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        addr.sin_port = 0;
        assert(::bind(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0);
        assert(::listen(fd, 8) == 0);

        socklen_t len = sizeof(addr);
        int rc = ::getsockname(fd, reinterpret_cast<sockaddr*>(&addr), &len);
        assert(rc == 0);
        (void)rc;
        port = ntohs(addr.sin_port);

        thread = std::thread([this, handler = std::move(handler)]() mutable {
            while (!stop.load()) {
                fd_set rfds;
                FD_ZERO(&rfds);
                FD_SET(fd, &rfds);
                timeval tv{0, 50000};
                int r = ::select(fd + 1, &rfds, nullptr, nullptr, &tv);
                if (r <= 0) continue;
                int cli = ::accept(fd, nullptr, nullptr);
                if (cli < 0) continue;

                std::string req;
                char buf[4096];
                while (true) {
                    ssize_t n = ::recv(cli, buf, sizeof(buf), 0);
                    if (n <= 0) break;
                    req.append(buf, static_cast<size_t>(n));
                    size_t hdr_end = req.find("\r\n\r\n");
                    if (hdr_end != std::string::npos) {
                        size_t cl_pos = req.find("Content-Length:");
                        size_t cl = 0;
                        if (cl_pos != std::string::npos && cl_pos < hdr_end) {
                            cl = static_cast<size_t>(std::stoul(req.substr(cl_pos + 15)));
                        }
                        if (req.size() >= hdr_end + 4 + cl) break;
                    }
                }
                handler(cli, req);
                ::close(cli);
            }
        });
    }

    ~MockWatchServer() {
        stop.store(true);
        if (thread.joinable()) thread.join();
        if (fd >= 0) ::close(fd);
    }
};

class StubAgentDeliveryBackend final : public ciel::watch::IAgentDeliveryBackend {
public:
    ciel::watch::ActiveAgentSession probe_session(const ciel::watch::WatchConfig& /*cfg*/) override {
        std::lock_guard<std::mutex> lock(mu);
        ++probe_calls;
        return session_to_return;
    }

    bool append_to_active_thread(
        const ciel::watch::WatchConfig& /*cfg*/,
        const ciel::watch::ActiveAgentSession& session,
        const ciel::watch::TriagedEvent& item,
        const std::string& formatted_event
    ) override {
        std::lock_guard<std::mutex> lock(mu);
        appended_threads.push_back(session.thread_id);
        appended_events.push_back(formatted_event);
        appended_sources.push_back(item.event.source);
        return append_ok;
    }

    ciel::watch::AgentTurnResult run_new_thread_turn(
        const ciel::watch::WatchConfig& /*cfg*/,
        const ciel::watch::TriagedEvent& /*item*/,
        const std::string& formatted_event,
        const std::atomic<bool>& /*cancel_flag*/,
        const std::function<void(std::function<void()>)>& /*register_cancel*/
    ) override {
        {
            std::unique_lock<std::mutex> lock(mu);
            const int cur = ++in_flight;
            max_in_flight = std::max(max_in_flight, cur);
            new_thread_events.push_back(formatted_event);
            cv.notify_all();
            if (block_new_turns) {
                cv.wait(lock, [this]() { return !block_new_turns; });
            }
            --in_flight;
        }
        return turn_result;
    }

    std::mutex mu;
    std::condition_variable cv;
    ciel::watch::ActiveAgentSession session_to_return;
    bool append_ok = true;
    bool block_new_turns = false;
    ciel::watch::AgentTurnResult turn_result{true, "auto-thread-1", "Mitigated issue", ""};

    int probe_calls = 0;
    int in_flight = 0;
    int max_in_flight = 0;
    std::vector<std::string> appended_threads;
    std::vector<std::string> appended_events;
    std::vector<std::string> appended_sources;
    std::vector<std::string> new_thread_events;
};

void test_watch_agent_delivery_active_and_autonomous() {
    const fs::path tmp = make_temp_dir("ciel_watch_agent_delivery");

    // 1. Active session: all InterruptNow and Act events go to the agent first (no raw desktop toasts).
    {
        ciel::watch::WatchConfig cfg;
        cfg.data_dir = (tmp / "active_data").string();
        cfg.memory_dir = (tmp / "active_mem").string();
        cfg.event_toast_enabled = true;
        cfg.reminders_enabled = false;
        cfg.journal_enabled = false;
        cfg.systemd_units_enabled = false;
        cfg.engine_health_enabled = false;
        cfg.jobs_enabled = false;
        cfg.default_debounce_sec = 0;
        cfg.max_concurrent_agent_threads = 4;

        auto sink = std::make_unique<RecordingNotifySink>();
        auto* sink_ptr = sink.get();
        auto backend = std::make_unique<StubAgentDeliveryBackend>();
        backend->session_to_return.active = true;
        backend->session_to_return.server_slot_busy = true;
        backend->session_to_return.thread_id = "active_t1";
        backend->session_to_return.client = "cli";
        auto* backend_ptr = backend.get();

        ciel::watch::WatchDaemon daemon(cfg, std::move(sink), nullptr, {}, false, std::move(backend));

        // Reminder (Warn, InterruptNow) -> delivered to active thread (no raw toast)
        ciel::watch::WatchEvent rem;
        rem.source = "reminders";
        rem.severity_hint = ciel::watch::SeverityHint::Warn;
        rem.text = "Standup in 5m";
        rem.ts = 1700000100;
        assert(daemon.submit_event(rem));

        // Critical journal event -> InterruptNow + Critical -> delivered to active thread
        ciel::watch::WatchEvent crit;
        crit.source = "journal";
        crit.severity_hint = ciel::watch::SeverityHint::Critical;
        crit.text = "kernel: Out of memory: Killed process 999";
        crit.dedup_key = "oom-999";
        crit.ts = 1700000101;
        assert(daemon.submit_event(crit));

        // Failed job -> Act -> delivered to active thread + outbox
        ciel::watch::WatchEvent job;
        job.source = "jobs";
        job.severity_hint = ciel::watch::SeverityHint::Error;
        job.text = "Background job #4 failed";
        job.dedup_key = "job-4";
        job.metadata = {{"ok", false}, {"harness_pid", 999999L}};
        job.ts = 1700000102;
        assert(daemon.submit_event(job));

        const auto rep = daemon.run_once(1700000103);
        assert(rep.triaged_events == 3);
        assert(rep.interrupt_count == 2);
        assert(rep.act_count == 1);
        assert(rep.agent_dispatched_count == 3);
        assert(daemon.wait_for_agent_delivery(3000));

        assert(sink_ptr->sent.empty());
        assert(backend_ptr->appended_threads.size() == 3);
        assert(backend_ptr->appended_threads[0] == "active_t1");
        assert(backend_ptr->appended_threads[1] == "active_t1");
        assert(backend_ptr->appended_threads[2] == "active_t1");
        assert(backend_ptr->new_thread_events.empty());
        assert(daemon.agent_dispatcher().active_thread_deliveries() == 3);
    }

    // 2. No active thread -> starts NEW autonomous thread, non-blocking poll loop
    {
        ciel::watch::WatchConfig cfg;
        cfg.data_dir = (tmp / "auto_data").string();
        cfg.memory_dir = (tmp / "auto_mem").string();
        cfg.event_toast_enabled = true;
        cfg.reminders_enabled = false;
        cfg.journal_enabled = false;
        cfg.systemd_units_enabled = false;
        cfg.engine_health_enabled = false;
        cfg.jobs_enabled = false;
        cfg.default_debounce_sec = 0;
        cfg.max_concurrent_agent_threads = 4;

        auto sink = std::make_unique<RecordingNotifySink>();
        auto* sink_ptr = sink.get();
        auto backend = std::make_unique<StubAgentDeliveryBackend>();
        backend->session_to_return.active = false;
        backend->block_new_turns = true;
        backend->turn_result = {true, "new_auto_t1", "Killed runaway process", ""};
        auto* backend_ptr = backend.get();

        ciel::watch::WatchDaemon daemon(cfg, std::move(sink), nullptr, {}, false, std::move(backend));

        ciel::watch::WatchEvent crit;
        crit.source = "journal";
        crit.severity_hint = ciel::watch::SeverityHint::Critical;
        crit.text = "kernel: BUG: soft lockup on CPU#2";
        crit.dedup_key = "soft-lockup";
        crit.ts = 1700000200;
        assert(daemon.submit_event(crit));

        const auto t0 = std::chrono::steady_clock::now();
        const auto rep = daemon.run_once(1700000201);
        const auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - t0).count();
        assert(rep.agent_dispatched_count == 1);
        assert(elapsed_ms < 250); // poll loop did not block on blocked inference

        {
            std::unique_lock<std::mutex> lock(backend_ptr->mu);
            backend_ptr->cv.wait_for(lock, std::chrono::seconds(2), [&]() {
                return !backend_ptr->new_thread_events.empty();
            });
            assert(backend_ptr->new_thread_events.size() == 1);
            backend_ptr->block_new_turns = false;
            backend_ptr->cv.notify_all();
        }

        assert(daemon.wait_for_agent_delivery(3000));
        assert(daemon.agent_dispatcher().autonomous_thread_launches() == 1);
        assert(sink_ptr->sent.size() == 1); // only autonomous agent final prose toast (no raw toast)
        assert(sink_ptr->sent[0].thread_id == "new_auto_t1");
        assert(sink_ptr->sent[0].body == "Killed runaway process");
        assert(!sink_ptr->sent[0].actions.empty() && sink_ptr->sent[0].actions[0].id == "open");
    }

    // 3. Feedback-loop guard + delivery dedup
    {
        ciel::watch::WatchConfig cfg;
        cfg.data_dir = (tmp / "guard_data").string();
        cfg.memory_dir = (tmp / "guard_mem").string();
        cfg.reminders_enabled = false;
        cfg.journal_enabled = false;
        cfg.systemd_units_enabled = false;
        cfg.engine_health_enabled = false;
        cfg.jobs_enabled = false;
        cfg.default_debounce_sec = 0;
        cfg.max_concurrent_agent_threads = 4;
        cfg.agent_delivery_dedup_sec = 60;

        auto sink = std::make_unique<RecordingNotifySink>();
        auto backend = std::make_unique<StubAgentDeliveryBackend>();
        auto* backend_ptr = backend.get();
        ciel::watch::WatchDaemon daemon(cfg, std::move(sink), nullptr, {}, false, std::move(backend));

        // Self-spawned background job (harness_pid == getpid()) must not trigger delivery
        ciel::watch::WatchEvent self_job;
        self_job.source = "jobs";
        self_job.severity_hint = ciel::watch::SeverityHint::Error;
        self_job.text = "Background job #1 failed";
        self_job.metadata = {{"ok", false}, {"harness_pid", static_cast<long>(::getpid())}};
        self_job.ts = 1700000300;
        assert(daemon.submit_event(self_job));

        // Event from ciel-watch.service or containing [SYSTEM EVENT] must not re-trigger
        ciel::watch::WatchEvent self_unit;
        self_unit.source = "journal";
        self_unit.severity_hint = ciel::watch::SeverityHint::Critical;
        self_unit.text = "ciel-watch log error";
        self_unit.metadata = {{"unit", "ciel-watch.service"}};
        self_unit.ts = 1700000301;
        assert(daemon.submit_event(self_unit));

        // Valid event delivered once, duplicate within cooldown suppressed
        ciel::watch::WatchEvent ext_job;
        ext_job.source = "jobs";
        ext_job.severity_hint = ciel::watch::SeverityHint::Error;
        ext_job.text = "External job failed";
        ext_job.dedup_key = "ext-job-1";
        ext_job.metadata = {{"ok", false}, {"harness_pid", 123456L}};
        ext_job.ts = 1700000302;
        assert(daemon.submit_event(ext_job));

        const auto rep1 = daemon.run_once(1700000303);
        assert(rep1.agent_dispatched_count == 1);
        assert(rep1.agent_suppressed_count == 2);
        assert(daemon.wait_for_agent_delivery(3000));

        // Repeat same dedup key inside 60s window
        ext_job.ts = 1700000320;
        assert(daemon.submit_event(ext_job));
        const auto rep2 = daemon.run_once(1700000321);
        assert(rep2.agent_dispatched_count == 0);
        assert(rep2.agent_suppressed_count == 1);
        assert(backend_ptr->new_thread_events.size() == 1);
    }

    // 4. Concurrency bound + graceful failure degradation
    {
        ciel::watch::WatchConfig cfg;
        cfg.data_dir = (tmp / "bound_data").string();
        cfg.memory_dir = (tmp / "bound_mem").string();
        cfg.event_toast_enabled = true;
        cfg.reminders_enabled = false;
        cfg.journal_enabled = false;
        cfg.systemd_units_enabled = false;
        cfg.engine_health_enabled = false;
        cfg.jobs_enabled = false;
        cfg.default_debounce_sec = 0;
        cfg.max_concurrent_agent_threads = 2;

        auto sink = std::make_unique<RecordingNotifySink>();
        auto* sink_ptr = sink.get();
        auto backend = std::make_unique<StubAgentDeliveryBackend>();
        backend->block_new_turns = true;
        backend->turn_result = {false, "", "", "simulated failure"};
        auto* backend_ptr = backend.get();

        ciel::watch::WatchDaemon daemon(cfg, std::move(sink), nullptr, {}, false, std::move(backend));

        for (int i = 0; i < 4; ++i) {
            ciel::watch::WatchEvent ev;
            ev.source = "journal";
            ev.severity_hint = ciel::watch::SeverityHint::Critical;
            ev.text = "Critical disk error #" + std::to_string(i);
            ev.dedup_key = "disk-" + std::to_string(i);
            ev.ts = 1700000400 + i;
            assert(daemon.submit_event(ev));
        }

        const auto rep = daemon.run_once(1700000410);
        assert(rep.interrupt_count == 4);
        assert(rep.agent_dispatched_count == 2);
        assert(daemon.agent_dispatcher().concurrency_limited_count() == 2);

        {
            std::unique_lock<std::mutex> lock(backend_ptr->mu);
            backend_ptr->cv.wait_for(lock, std::chrono::seconds(2), [&]() {
                return backend_ptr->in_flight == 2;
            });
            assert(backend_ptr->max_in_flight <= 2);
            backend_ptr->block_new_turns = false;
            backend_ptr->cv.notify_all();
        }

        assert(daemon.wait_for_agent_delivery(3000));
        // All 4 failed or were concurrency-limited -> all 4 degraded to outbox (no raw toasts)
        assert(daemon.agent_dispatcher().fallback_count() == 4);
        assert(sink_ptr->sent.empty());
        const auto recs = ciel::watch::SystemEventOutbox::poll_unseen(
            cfg.outbox_events_path(), (tmp / "bound_cursor.json").string());
        assert(recs.size() == 4);
    }

    fs::remove_all(tmp);
}

void test_watch_real_backend_with_mock_llama_server() {
    const fs::path tmp = make_temp_dir("ciel_watch_mock_srv");
    std::atomic<bool> slots_busy{true};
    std::atomic<int> chat_calls{0};
    std::string captured_messages;
    std::mutex srv_mu;

    MockWatchServer srv;
    srv.start([&](int cli, const std::string& req) {
        if (req.find("GET /health ") == 0) {
            std::string body = R"({"status":"ok"})";
            std::string resp = "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nContent-Length: " +
                               std::to_string(body.size()) + "\r\nConnection: close\r\n\r\n" + body;
            ::send(cli, resp.data(), resp.size(), 0);
            return;
        }
        if (req.find("GET /v1/models ") == 0) {
            std::string body = R"({"data":[{"id":"mock-watch-model","status":{"value":"loaded"}}]})";
            std::string resp = "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nContent-Length: " +
                               std::to_string(body.size()) + "\r\nConnection: close\r\n\r\n" + body;
            ::send(cli, resp.data(), resp.size(), 0);
            return;
        }
        if (req.find("GET /slots") == 0) {
            std::string body = slots_busy.load()
                ? R"([{"id":0,"is_processing":true}])"
                : R"([{"id":0,"is_processing":false}])";
            std::string resp = "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nContent-Length: " +
                               std::to_string(body.size()) + "\r\nConnection: close\r\n\r\n" + body;
            ::send(cli, resp.data(), resp.size(), 0);
            return;
        }
        if (req.find("POST /v1/chat/completions ") == 0) {
            ++chat_calls;
            size_t hdr_end = req.find("\r\n\r\n");
            if (hdr_end != std::string::npos) {
                std::lock_guard<std::mutex> lock(srv_mu);
                captured_messages = req.substr(hdr_end + 4);
            }
            std::string hdr = "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\nCache-Control: no-cache\r\nConnection: close\r\n\r\n";
            std::string sse =
                "data: {\"choices\":[{\"delta\":{\"content\":\"Checked system status.\"},\"finish_reason\":null}]}\n\n"
                "data: {\"choices\":[{\"delta\":{},\"finish_reason\":\"stop\"}],\"usage\":{\"prompt_tokens\":20,\"completion_tokens\":5}}\n\n"
                "data: [DONE]\n\n";
            std::string full = hdr + sse;
            ::send(cli, full.data(), full.size(), 0);
            return;
        }
        std::string resp = "HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
        ::send(cli, resp.data(), resp.size(), 0);
    });

    ciel::watch::WatchConfig cfg;
    cfg.data_dir = (tmp / "wdata").string();
    cfg.memory_dir = (tmp / "memories").string();
    cfg.agent_llama_url = "http://127.0.0.1:" + std::to_string(srv.port);
    cfg.triage_llama_url = cfg.agent_llama_url;
    cfg.reminders_enabled = false;
    cfg.journal_enabled = false;
    cfg.systemd_units_enabled = false;
    cfg.engine_health_enabled = false;
    cfg.jobs_enabled = false;
    cfg.default_debounce_sec = 0;

    // Seed an existing thread on disk so busy /slots appends to it
    {
        ciel::MemoryStore store(cfg.memory_dir);
        std::vector<nlohmann::json> msgs = {
            {{"role", "user"}, {"content", "Working on build"}},
            {{"role", "assistant"}, {"content", "Running checks..."}}
        };
        assert(!store.save_thread("busy_thread_1", "2026-12-13T10:00:00+00:00", msgs, "mock-watch-model").empty());
    }

    auto sink = std::make_unique<RecordingNotifySink>();
    ciel::watch::WatchDaemon daemon(
        cfg,
        std::move(sink),
        nullptr,
        {},
        false,
        make_isolated_delivery_backend(cfg.agent_llama_url, "mock-watch-model")
    );

    // 1. Slot busy -> appends role:system event to active thread conversation without spawning new chat turn
    {
        ciel::watch::WatchEvent ev;
        ev.source = "journal";
        ev.severity_hint = ciel::watch::SeverityHint::Critical;
        ev.text = "kernel oops on nvme0";
        ev.dedup_key = "nvme0-oops";
        ev.ts = 1700000500;
        assert(daemon.submit_event(ev));
        const auto rep = daemon.run_once(1700000501);
        assert(rep.agent_dispatched_count == 1);
        assert(daemon.wait_for_agent_delivery(5000));
        assert(daemon.agent_dispatcher().active_thread_deliveries() == 1);
        assert(chat_calls.load() == 0);

        ciel::MemoryStore store(cfg.memory_dir);
        nlohmann::json doc;
        assert(store.load_thread("busy_thread_1", doc));
        assert(doc["messages"].size() == 3);
        assert(doc["messages"][2]["role"] == "system");
        assert(doc["messages"][2]["content"].get<std::string>().find("kernel oops on nvme0") != std::string::npos);
        assert(store.has_thread_system_events("busy_thread_1"));
    }

    // 2. Slot idle & no active session -> creates NEW autonomous thread and runs role:system turn
    slots_busy.store(false);
    {
        ciel::watch::WatchEvent ev;
        ev.source = "journal";
        ev.severity_hint = ciel::watch::SeverityHint::Critical;
        ev.text = "system thrashing swap exhausted";
        ev.dedup_key = "swap-thrash";
        ev.ts = 1700000600;
        assert(daemon.submit_event(ev));
        const auto rep = daemon.run_once(1700000601);
        assert(rep.agent_dispatched_count == 1);
        assert(daemon.wait_for_agent_delivery(8000));
        assert(daemon.agent_dispatcher().autonomous_thread_launches() == 1);
        assert(chat_calls.load() == 1);

        {
            std::lock_guard<std::mutex> lock(srv_mu);
            auto req_j = nlohmann::json::parse(captured_messages);
            bool found_sys = false;
            for (const auto& m : req_j["messages"]) {
                if (m.value("role", "") == "system" &&
                    m.value("content", "").find("system thrashing swap exhausted") != std::string::npos) {
                    found_sys = true;
                }
            }
            assert(found_sys);
        }

        ciel::MemoryStore store(cfg.memory_dir);
        const auto threads = store.list_threads();
        assert(threads.size() == 2);
    }

    fs::remove_all(tmp);
}

void test_daemon_pidfile_and_spawn_decision_and_escalation() {
    using namespace ciel::watch;

    // 1. Pidfile parsing validation
    assert(!parse_daemon_pidfile("").has_value());
    assert(!parse_daemon_pidfile("not json").has_value());
    assert(!parse_daemon_pidfile("[]").has_value());
    assert(!parse_daemon_pidfile("{\"parent_pid\": 10}").has_value());
    assert(!parse_daemon_pidfile("{\"pid\": 0, \"parent_pid\": 10}").has_value());
    assert(!parse_daemon_pidfile("{\"pid\": -5, \"parent_pid\": 10}").has_value());

    const auto parsed = parse_daemon_pidfile("{\"pid\": 1234, \"parent_pid\": 1000, \"start_time\": 1700000123}");
    assert(parsed.has_value());
    assert(parsed->pid == 1234);
    assert(parsed->parent_pid == 1000);
    assert(parsed->start_time == 1700000123);

    // 2. Atomic write/read and ownership-checked removal
    const fs::path tmp = make_temp_dir("ciel_watch_pidfile");
    const std::string pidfile = (tmp / "daemon.pid").string();
    assert(!read_daemon_pidfile(pidfile).has_value());

    const DaemonPidInfo written{2222, 1111, 1700000500};
    assert(write_daemon_pidfile(pidfile, written));
    const auto read_back = read_daemon_pidfile(pidfile);
    assert(read_back.has_value());
    assert(read_back->pid == 2222);
    assert(read_back->parent_pid == 1111);
    assert(read_back->start_time == 1700000500);

    size_t file_count = 0;
    for (const auto& entry : fs::directory_iterator(tmp)) {
        (void)entry;
        ++file_count;
    }
    assert(file_count == 1);

    assert(!remove_daemon_pidfile_if_owned(pidfile, 9999));
    assert(fs::exists(pidfile));
    assert(remove_daemon_pidfile_if_owned(pidfile, 2222));
    assert(!fs::exists(pidfile));

    // 3. Pure spawn decision logic
    auto check_decision = [](const std::optional<DaemonPidInfo>& info,
                             const std::unordered_set<int64_t>& alive_set) {
        return decide_daemon_spawn(info, 9000, [&](int64_t pid) {
            return alive_set.count(pid) > 0;
        });
    };

    assert(check_decision(std::nullopt, {}).action == DaemonSpawnAction::SpawnFresh);
    assert(check_decision(DaemonPidInfo{200, 100, 1}, {}).action == DaemonSpawnAction::SpawnFresh);
    assert(check_decision(DaemonPidInfo{200, 100, 1}, {100}).action == DaemonSpawnAction::SpawnFresh);
    assert(check_decision(DaemonPidInfo{9000, 100, 1}, {9000, 100}).action == DaemonSpawnAction::SpawnFresh);

    const auto adopt = check_decision(DaemonPidInfo{200, 100, 1}, {200, 100});
    assert(adopt.action == DaemonSpawnAction::AdoptExisting);
    assert(adopt.existing_pid == 200);
    assert(adopt.recorded_parent_pid == 100);

    const auto orphan_dead_parent = check_decision(DaemonPidInfo{200, 100, 1}, {200});
    assert(orphan_dead_parent.action == DaemonSpawnAction::KillOrphanAndSpawn);
    assert(orphan_dead_parent.existing_pid == 200);

    const auto orphan_no_parent = check_decision(DaemonPidInfo{200, 0, 1}, {200});
    assert(orphan_no_parent.action == DaemonSpawnAction::KillOrphanAndSpawn);

    // 4. WatchDaemon::run_loop writes pidfile on startup and removes on clean exit
    {
        WatchConfig cfg;
        cfg.data_dir = tmp.string();
        cfg.memory_dir = (tmp / "mem").string();
        cfg.poll_interval_ms = 200;
        cfg.agent_llama_url = "http://127.0.0.1:1";
        cfg.triage_llama_url = "http://127.0.0.1:1";
        WatchDaemon daemon(
            cfg,
            std::make_unique<RecordingNotifySink>(),
            nullptr,
            {},
            false,
            make_isolated_delivery_backend()
        );

        std::atomic<bool> stop_flag{false};
        std::thread loop_thread([&]() {
            daemon.run_loop(stop_flag, nullptr);
        });

        const std::string loop_pidfile = daemon_pidfile_path(cfg);
        bool saw_pidfile = false;
        for (int i = 0; i < 100; ++i) {
            const auto info = read_daemon_pidfile(loop_pidfile);
            if (info.has_value()) {
                assert(info->pid == static_cast<int64_t>(::getpid()));
                assert(info->parent_pid == static_cast<int64_t>(::getppid()));
                assert(info->start_time > 0);
                saw_pidfile = true;
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        assert(saw_pidfile);
        stop_flag.store(true);
        loop_thread.join();
        assert(!fs::exists(loop_pidfile));
    }

    // 5. Real process termination: SIGTERM path and SIGKILL escalation path
    {
        const pid_t term_child = ::fork();
        assert(term_child >= 0);
        if (term_child == 0) {
            std::signal(SIGTERM, SIG_DFL);
            for (;;) ::pause();
            ::_exit(0);
        }
        assert(is_process_alive(static_cast<int64_t>(term_child)));
        assert(terminate_process_with_escalation(static_cast<int64_t>(term_child), 1000, 300));
        assert(!is_process_alive(static_cast<int64_t>(term_child)));
    }

    {
        const pid_t kill_child = ::fork();
        assert(kill_child >= 0);
        if (kill_child == 0) {
            std::signal(SIGTERM, SIG_IGN);
            for (;;) ::pause();
            ::_exit(0);
        }
        assert(is_process_alive(static_cast<int64_t>(kill_child)));
        assert(terminate_process_with_escalation(static_cast<int64_t>(kill_child), 80, 500));
        assert(!is_process_alive(static_cast<int64_t>(kill_child)));
    }

    fs::remove_all(tmp);
}

void test_event_toast_restriction_routes_to_agent_only() {
    const fs::path tmp = make_temp_dir("ciel_watch_toast_restrict");

    // Config round-trip preserves the flag
    {
        ciel::watch::WatchConfig cfg;
        cfg.event_toast_enabled = true;
        const std::string cpath = (tmp / "watch_toast.json").string();
        assert(ciel::watch::save_watch_config(cfg, cpath));
        ciel::watch::WatchConfig loaded;
        assert(ciel::watch::load_watch_config(loaded, cpath));
        assert(loaded.event_toast_enabled);
        loaded.event_toast_enabled = false;
        assert(ciel::watch::save_watch_config(loaded, cpath));
        ciel::watch::WatchConfig loaded2;
        assert(ciel::watch::load_watch_config(loaded2, cpath));
        assert(!loaded2.event_toast_enabled);
    }

    // Flag off (default): reminders still toast; event toasts are suppressed and
    // the events route to the agent/outbox instead.
    {
        ciel::watch::WatchConfig cfg;
        cfg.data_dir = (tmp / "r_data").string();
        cfg.memory_dir = (tmp / "r_mem").string();
        cfg.reminders_enabled = false;
        cfg.journal_enabled = false;
        cfg.systemd_units_enabled = false;
        cfg.engine_health_enabled = false;
        cfg.jobs_enabled = false;
        cfg.default_debounce_sec = 0;
        cfg.max_concurrent_agent_threads = 4;

        auto sink = std::make_unique<RecordingNotifySink>();
        auto* sink_ptr = sink.get();
        auto backend = std::make_unique<StubAgentDeliveryBackend>();
        backend->session_to_return.active = true;
        backend->session_to_return.thread_id = "toast_t1";
        backend->session_to_return.client = "cli";
        auto* backend_ptr = backend.get();

        ciel::watch::WatchDaemon daemon(cfg, std::move(sink), nullptr, {}, false, std::move(backend));

        ciel::watch::WatchEvent rem;
        rem.source = "reminders";
        rem.severity_hint = ciel::watch::SeverityHint::Warn;
        rem.text = "Standup in 5m";
        rem.metadata = {{"title", "Standup"}, {"body", "Team sync in 5 minutes"}};
        rem.ts = 1700000100;
        assert(daemon.submit_event(rem));

        ciel::watch::WatchEvent crit;
        crit.source = "journal";
        crit.severity_hint = ciel::watch::SeverityHint::Critical;
        crit.text = "kernel: hardware error on nvme0";
        crit.dedup_key = "hw-err-1";
        crit.ts = 1700000101;
        assert(daemon.submit_event(crit));

        ciel::watch::WatchEvent job;
        job.source = "jobs";
        job.severity_hint = ciel::watch::SeverityHint::Error;
        job.text = "Background job #9 failed";
        job.dedup_key = "job-9-fail";
        job.metadata = {{"ok", false}, {"harness_pid", 999999L}};
        job.ts = 1700000102;
        assert(daemon.submit_event(job));

        const auto rep = daemon.run_once(1700000103);
        assert(rep.triaged_events == 3);
        assert(rep.agent_dispatched_count == 3);
        assert(daemon.wait_for_agent_delivery(3000));

        assert(sink_ptr->sent.empty()); // all raw events go to the agent first
        assert(backend_ptr->appended_threads.size() == 3);
        assert(backend_ptr->appended_threads[0] == "toast_t1");
        assert(backend_ptr->appended_threads[1] == "toast_t1");
        assert(backend_ptr->appended_threads[2] == "toast_t1");

        const auto recs = ciel::watch::SystemEventOutbox::poll_unseen(
            cfg.outbox_events_path(), (tmp / "r_cursor.json").string());
        assert(recs.size() == 1); // Act event only
        assert(recs[0].source == "jobs");
    }

    // Digest flush with flag off: no toast, batched digest routes to the agent.
    {
        ciel::watch::WatchConfig cfg;
        cfg.data_dir = (tmp / "d_data").string();
        cfg.memory_dir = (tmp / "d_mem").string();
        cfg.reminders_enabled = false;
        cfg.journal_enabled = false;
        cfg.systemd_units_enabled = false;
        cfg.engine_health_enabled = false;
        cfg.jobs_enabled = false;
        cfg.default_debounce_sec = 0;
        cfg.max_concurrent_agent_threads = 4;
        cfg.interrupt_mode = ciel::watch::InterruptMode::Digest;

        auto sink = std::make_unique<RecordingNotifySink>();
        auto* sink_ptr = sink.get();
        auto backend = std::make_unique<StubAgentDeliveryBackend>();
        backend->session_to_return.active = true;
        backend->session_to_return.thread_id = "digest_t1";
        backend->session_to_return.client = "cli";
        auto* backend_ptr = backend.get();

        ciel::watch::WatchDaemon daemon(cfg, std::move(sink), nullptr, {}, false, std::move(backend));

        ciel::watch::WatchEvent ev;
        ev.source = "journal";
        ev.severity_hint = ciel::watch::SeverityHint::Error;
        ev.text = "system thrashing swap exhausted";
        ev.dedup_key = "swap-exhaust";
        ev.ts = 1700000190;
        assert(daemon.submit_event(ev));

        const auto rep = daemon.run_once(1700000195);
        assert(rep.deferred_count == 1);
        assert(daemon.digest_batcher().pending_count() == 1);
        assert(sink_ptr->sent.empty());

        assert(daemon.flush_digest_now(1700000200));
        assert(daemon.digest_batcher().pending_count() == 0);
        assert(sink_ptr->sent.empty()); // no digest toast when flag off
        assert(daemon.wait_for_agent_delivery(3000));
        assert(backend_ptr->appended_threads.size() == 1);
        assert(backend_ptr->appended_threads[0] == "digest_t1");

        const auto recs = ciel::watch::SystemEventOutbox::poll_unseen(
            cfg.outbox_events_path(), (tmp / "d_cursor.json").string());
        assert(recs.size() == 1);
        assert(recs[0].source == "digest");
    }

    fs::remove_all(tmp);
}

void test_delivery_backend_settings_isolation_and_fail_fast() {
    const fs::path tmp = make_temp_dir("ciel_watch_delivery_isolation");

    ciel::watch::WatchConfig cfg;
    cfg.data_dir = (tmp / "wdata").string();
    cfg.memory_dir = (tmp / "memories").string();
    cfg.jobs_registry_dir = (tmp / "jobs").string();
    // Leave agent_llama_url empty while triage_llama_url keeps its 8912 struct default:
    // delivery must NOT fall back to 127.0.0.1:8912 or read ~/.config/ciel/settings.json.
    assert(cfg.agent_llama_url.empty());
    assert(!cfg.triage_llama_url.empty());

    ciel::watch::TriagedEvent item;
    item.event.source = "journal";
    item.event.severity_hint = ciel::watch::SeverityHint::Error;
    item.event.text = "synthetic disk error";
    item.decision.action = ciel::watch::TriageAction::Act;

    // 1. Injected empty Config fails fast with "No inference server URL configured"
    {
        ciel::watch::CielAgentDeliveryBackend backend(make_isolated_agent_config());
        const auto session = backend.probe_session(cfg);
        assert(!session.server_healthy);
        assert(!session.server_slot_busy);

        std::atomic<bool> cancel{false};
        const auto res = backend.run_new_thread_turn(cfg, item, "formatted event", cancel);
        assert(!res.ok);
        assert(res.error == "No inference server URL configured");
    }

    // 2. SettingsLoader returning false (e.g., missing settings file) clears the
    //    8912 struct default and also fails fast instead of hitting 127.0.0.1:8912.
    {
        int loader_calls = 0;
        ciel::watch::CielAgentDeliveryBackend backend([&](ciel::Config& out) {
            ++loader_calls;
            assert(out.llama_url.empty());
            return false;
        });
        std::atomic<bool> cancel{false};
        const auto res = backend.run_new_thread_turn(cfg, item, "formatted event", cancel);
        assert(loader_calls == 1);
        assert(!res.ok);
        assert(res.error == "No inference server URL configured");
    }

    // 3. SettingsLoader providing an explicit endpoint uses it (and reaches the
    //    unreachable dead port rather than falling back to 8912).
    {
        ciel::watch::CielAgentDeliveryBackend backend([](ciel::Config& out) {
            out.provider = "llama";
            out.llama_url = "http://127.0.0.1:1";
            return true;
        });
        std::atomic<bool> cancel{false};
        const auto res = backend.run_new_thread_turn(cfg, item, "formatted event", cancel);
        assert(!res.ok);
        assert(res.error == "Inference server unreachable");
    }

    fs::remove_all(tmp);
}

std::string raw_http_request(int port, const std::string& req) {
    const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    assert(fd >= 0);
    sockaddr_in addr {};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(static_cast<uint16_t>(port));
    ::inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
    const int rc = ::connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr));
    assert(rc == 0);
    size_t sent = 0;
    while (sent < req.size()) {
        const ssize_t n = ::send(fd, req.data() + sent, req.size() - sent, 0);
        assert(n > 0);
        sent += static_cast<size_t>(n);
    }
    std::string resp;
    char buf[2048];
    while (true) {
        const ssize_t n = ::recv(fd, buf, sizeof(buf), 0);
        if (n <= 0) break;
        resp.append(buf, static_cast<size_t>(n));
    }
    ::close(fd);
    return resp;
}

void test_no_hardcoded_watchers_and_per_model_config_persistence() {
    const fs::path tmp = make_temp_dir("ciel_watch_cfg_new");
    ciel::watch::WatchConfig defaults;
    assert(!defaults.journal_enabled);
    assert(!defaults.systemd_units_enabled);
    assert(defaults.systemd_watch_units.empty());
    assert(!defaults.engine_health_enabled);
    assert(defaults.engine_health_url.empty());
    assert(defaults.calendar_enabled);
    assert(!defaults.webhook_enabled);

    ciel::watch::CustomLogWatchConfig cl;
    cl.id = "log_err";
    cl.enabled = true;
    cl.source = "app_log";
    cl.path = "/tmp/app.log";
    cl.pattern = "FATAL|OOM";
    cl.match_mode = "regex";
    cl.severity = "critical";
    cl.debounce_sec = 10;
    cl.start_from_end = false;
    cl.prompt = "Summarize crash cause";
    cl.model = "qwen3-coder";
    defaults.custom_log_files.push_back(cl);

    ciel::watch::WebhookRouteConfig wh;
    wh.id = "wh_ci";
    wh.enabled = true;
    wh.path = "/hooks/ci";
    wh.source = "ci";
    wh.secret = "s3cr3t";
    wh.severity = "warn";
    wh.debounce_sec = 3;
    wh.prompt = "Check failed workflow";
    wh.model = "gemma-4";
    defaults.webhook_enabled = true;
    defaults.webhook_port = 9123;
    defaults.webhooks.push_back(wh);

    const std::string cfg_path = (tmp / "watch.json").string();
    assert(ciel::watch::save_watch_config(defaults, cfg_path));

    ciel::watch::WatchConfig loaded;
    assert(ciel::watch::load_watch_config(loaded, cfg_path));
    assert(loaded.custom_log_files.size() == 1);
    assert(loaded.custom_log_files[0].id == "log_err");
    assert(loaded.custom_log_files[0].match_mode == "regex");
    assert(loaded.custom_log_files[0].start_from_end == false);
    assert(loaded.custom_log_files[0].prompt == "Summarize crash cause");
    assert(loaded.custom_log_files[0].model == "qwen3-coder");

    assert(loaded.webhook_enabled);
    assert(loaded.webhook_port == 9123);
    assert(loaded.webhooks.size() == 1);
    assert(loaded.webhooks[0].id == "wh_ci");
    assert(loaded.webhooks[0].path == "/hooks/ci");
    assert(loaded.webhooks[0].secret == "s3cr3t");
    assert(loaded.webhooks[0].model == "gemma-4");
    fs::remove_all(tmp);
}

void test_custom_log_condition_match_and_model_metadata() {
    const fs::path tmp = make_temp_dir("ciel_watch_log_cond");
    const fs::path log_file = tmp / "service.log";
    {
        std::ofstream ofs(log_file);
        ofs << "OLD ERROR before monitor started\n";
    }

    ciel::watch::CustomLogWatchConfig cl;
    cl.id = "mon1";
    cl.source = "svc";
    cl.path = log_file.string();
    cl.pattern = "timeout=[0-9]+";
    cl.match_mode = "regex";
    cl.severity = "error";
    cl.start_from_end = true;
    cl.prompt = "Investigate timeout";
    cl.model = "fast-model";

    ciel::watch::FileLogSource src(cl, (tmp / "offset.json").string());
    std::vector<ciel::watch::WatchEvent> evs;
    src.poll(1000, evs);
    // start_from_end skips pre-existing lines on baseline poll
    assert(evs.empty());

    {
        std::ofstream ofs(log_file, std::ios::app);
        ofs << "INFO healthy\n";
        ofs << "ERROR upstream timeout=5000ms\n";
    }
    src.poll(1005, evs);
    assert(evs.size() == 1);
    assert(evs[0].source == "svc");
    assert(evs[0].text.find("timeout=5000ms") != std::string::npos);
    assert(evs[0].text.find("Investigate timeout") != std::string::npos);
    assert(evs[0].metadata.value("model", "") == "fast-model");
    assert(evs[0].metadata.value("monitor_id", "") == "mon1");
    fs::remove_all(tmp);
}

void test_calendar_reminders_and_recurrence() {
    const fs::path tmp = make_temp_dir("ciel_watch_cal");
    const fs::path cal_path = tmp / "calendar.json";
    const int64_t now = 1700000000;
    const std::string soon_iso = ciel::watch::format_epoch_iso(now + 600); // 10 min from now

    {
        nlohmann::json cal = nlohmann::json::array({
            {
                {"id", "standup"},
                {"title", "Daily standup"},
                {"description", "Sync with team"},
                {"start_at", soon_iso},
                {"reminder_minutes_before", 15},
                {"repeat", "daily"},
                {"status", "scheduled"},
                {"notify", true},
                {"prompt", "Draft status bullets"},
                {"model", "calendar-model"}
            },
            {
                {"id", "oneshot"},
                {"title", "Pay rent"},
                {"start_at", ciel::watch::format_epoch_iso(now - 10)},
                {"repeat", "none"},
                {"status", "scheduled"}
            }
        });
        std::ofstream ofs(cal_path);
        ofs << cal.dump(2) << "\n";
    }

    ciel::watch::CalendarSource src(cal_path.string(), (tmp / "cal_seen.json").string());
    std::vector<ciel::watch::WatchEvent> evs;
    src.poll(now, evs);
    assert(evs.size() == 2);
    assert(evs[0].source == "calendar");
    assert(evs[0].metadata.value("title", "") == "Daily standup");
    assert(evs[0].metadata.value("model", "") == "calendar-model");
    assert(evs[0].metadata.value("prompt", "") == "Draft status bullets");
    assert(evs[0].text.find("Starts in 15 min") != std::string::npos);

    // Polling again immediately does not duplicate
    evs.clear();
    src.poll(now + 5, evs);
    assert(evs.empty());

    // Verify daily event advanced and one-shot marked fired
    std::ifstream ifs(cal_path);
    const auto updated = nlohmann::json::parse(ifs);
    assert(updated[0]["status"] == "scheduled");
    assert(ciel::watch::parse_iso_timestamp_epoch(updated[0]["start_at"].get<std::string>()) == now + 600 + 86400);
    assert(updated[1]["status"] == "fired");
    fs::remove_all(tmp);
}

void test_webhook_server_auth_and_event_dispatch() {
    std::mutex mu;
    std::vector<ciel::watch::WatchEvent> received;
    ciel::watch::WebhookServer server([&](ciel::watch::WatchEvent ev) {
        std::lock_guard<std::mutex> lock(mu);
        received.push_back(std::move(ev));
    });

    ciel::watch::WebhookRouteConfig route;
    route.id = "deploy";
    route.enabled = true;
    route.path = "/hooks/deploy";
    route.source = "deploy_hook";
    route.secret = "topsecret";
    route.severity = "warn";
    route.prompt = "Verify rollout health";
    route.model = "ops-model";

    std::string err;
    assert(server.start_or_update("127.0.0.1", 0, {route}, &err));
    const int port = server.bound_port();
    assert(port > 0);

    const std::string health = raw_http_request(
        port, "GET /health HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: close\r\n\r\n");
    assert(health.find("200 OK") != std::string::npos);

    const std::string unauth = raw_http_request(
        port,
        "POST /hooks/deploy HTTP/1.1\r\nHost: 127.0.0.1\r\nContent-Type: application/json\r\n"
        "Content-Length: 15\r\nConnection: close\r\n\r\n{\"msg\":\"hello\"}");
    assert(unauth.find("401 Unauthorized") != std::string::npos);

    const std::string body = R"({"message":"deploy v2.1 done"})";
    const std::string ok_resp = raw_http_request(
        port,
        "POST /hooks/deploy HTTP/1.1\r\nHost: 127.0.0.1\r\nContent-Type: application/json\r\n"
        "X-Webhook-Secret: topsecret\r\nContent-Length: " + std::to_string(body.size()) +
        "\r\nConnection: close\r\n\r\n" + body);
    assert(ok_resp.find("202 Accepted") != std::string::npos);

    const std::string not_found = raw_http_request(
        port,
        "POST /hooks/missing HTTP/1.1\r\nHost: 127.0.0.1\r\nContent-Length: 0\r\nConnection: close\r\n\r\n");
    assert(not_found.find("404 Not Found") != std::string::npos);

    server.stop();
    std::lock_guard<std::mutex> lock(mu);
    assert(received.size() == 1);
    assert(received[0].source == "deploy_hook");
    assert(received[0].text.find("deploy v2.1 done") != std::string::npos);
    assert(received[0].text.find("Verify rollout health") != std::string::npos);
    assert(received[0].metadata.value("model", "") == "ops-model");
}

void test_daemon_hot_reloads_watch_config() {
    const fs::path tmp = make_temp_dir("ciel_watch_hotreload");
    const fs::path cfg_path = tmp / "watch.json";
    const fs::path log_file = tmp / "hot.log";
    {
        std::ofstream ofs(log_file);
        ofs << "line0\n";
    }

    ciel::watch::WatchConfig cfg;
    cfg.config_path = cfg_path.string();
    cfg.data_dir = (tmp / "wdata").string();
    cfg.memory_dir = (tmp / "memories").string();
    cfg.reminders_enabled = false;
    cfg.calendar_enabled = false;
    cfg.jobs_enabled = false;
    cfg.agent_delivery_enabled = false;
    assert(ciel::watch::save_watch_config(cfg, cfg_path.string()));

    auto sink = std::make_unique<RecordingNotifySink>();
    ciel::watch::WatchDaemon daemon(
        cfg, std::move(sink), nullptr, {}, true, make_isolated_delivery_backend());
    auto rep1 = daemon.run_once(1700000000);
    assert(rep1.polled_events == 0);

    // Update config on disk to add a log monitor with start_from_end=false
    ciel::watch::CustomLogWatchConfig cl;
    cl.id = "hot_mon";
    cl.source = "hot";
    cl.path = log_file.string();
    cl.pattern = "line0";
    cl.start_from_end = false;
    cfg.custom_log_files.push_back(cl);
    assert(ciel::watch::save_watch_config(cfg, cfg_path.string()));

    auto rep2 = daemon.run_once(1700000005);
    assert(rep2.polled_events == 1);
    fs::remove_all(tmp);
}

} // namespace

int main() {
    test_no_new_tools_and_instruction_note();
    test_rotating_log_cap();
    test_debounced_queue_and_restart_persistence();
    test_debounced_queue_cross_instance_emit_not_lost();
    test_reminder_fires_toast_and_zero_inference_when_empty();
    test_simulated_log_triage_instant_vs_digest_and_quiet_hours();
    test_feedback_suppression_and_long_term_memory();
    test_triage_agent_suppress_pattern_and_drain_idle_config();
    test_sources_and_outbox_and_sni_pixmap();
    test_watch_agent_delivery_active_and_autonomous();
    test_watch_real_backend_with_mock_llama_server();
    test_daemon_pidfile_and_spawn_decision_and_escalation();
    test_event_toast_restriction_routes_to_agent_only();
    test_delivery_backend_settings_isolation_and_fail_fast();
    test_no_hardcoded_watchers_and_per_model_config_persistence();
    test_custom_log_condition_match_and_model_metadata();
    test_calendar_reminders_and_recurrence();
    test_webhook_server_auth_and_event_dispatch();
    test_daemon_hot_reloads_watch_config();

    std::cout << "All ciel_watch tests passed!\n";
    return 0;
}
