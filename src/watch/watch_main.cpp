#include "watch/feedback.hpp"
#include "watch/notifier.hpp"
#include "watch/tray_sni.hpp"
#include "watch/triage.hpp"
#include "watch/watch_config.hpp"
#include "watch/watch_daemon.hpp"
#include "watch/watch_event.hpp"

#include <atomic>
#include <csignal>
#include <iostream>
#include <nlohmann/json.hpp>
#include <string>
#include <sys/prctl.h>
#include <unistd.h>

namespace {

std::atomic<bool> g_stop_requested{false};

void handle_signal(int /*sig*/) {
    g_stop_requested.store(true);
}

void print_usage(const char* prog) {
    std::cout << "Usage: " << prog << " [command] [options]\n\n"
              << "Commands:\n"
              << "  run                      Run resident proactive watcher daemon (default)\n"
              << "  status                   Print queue, digest, suppression rules, and recent audit status\n"
              << "  emit                     Emit a structured event into the debounced queue\n"
              << "  triage-now               Drain and triage queued events immediately\n"
              << "  digest-now               Flush deferred digest batch immediately\n"
              << "  mute <pattern>           Add user suppression rule and record to memory\n"
              << "  unmute <pattern_or_id>   Remove a suppression rule\n"
              << "  rules                    List active suppression rules\n"
              << "  audit                    Print recent triage audit log entries\n"
              << "  init-config              Write default watch.json config file if absent\n\n"
              << "Options:\n"
              << "  --config <path>          Override watch.json config path\n"
              << "  --once                   Run a single daemon cycle and exit\n"
              << "  --no-tray                Disable StatusNotifierItem D-Bus tray icon\n"
              << "  --source <name>          Event source for emit / mute\n"
              << "  --severity <level>       Event severity: info|warn|error|critical\n"
              << "  --text <message>         Event text for emit\n"
              << "  --dedup <key>            Optional adapter dedup key for emit\n"
              << "  --reason <text>          Reason for mute\n"
              << "  --limit <n>              Max audit entries to show (default: 20)\n"
              << "  -h, --help               Show this help\n";
}

} // namespace

int main(int argc, char** argv) {
    const pid_t startup_ppid = ::getppid();
    std::string command = "run";
    std::string config_path;
    bool once = false;
    bool no_tray = false;
    std::string source = "custom";
    std::string severity = "info";
    std::string text;
    std::string dedup_key;
    std::string reason = "user CLI mute";
    std::string positional_arg;
    size_t limit = 20;

    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        if (arg == "-h" || arg == "--help") {
            print_usage(argv[0]);
            return 0;
        } else if (arg == "--config" && i + 1 < argc) {
            config_path = argv[++i];
        } else if (arg == "--once") {
            once = true;
        } else if (arg == "--no-tray") {
            no_tray = true;
        } else if (arg == "--source" && i + 1 < argc) {
            source = argv[++i];
        } else if (arg == "--severity" && i + 1 < argc) {
            severity = argv[++i];
        } else if (arg == "--text" && i + 1 < argc) {
            text = argv[++i];
        } else if (arg == "--dedup" && i + 1 < argc) {
            dedup_key = argv[++i];
        } else if (arg == "--reason" && i + 1 < argc) {
            reason = argv[++i];
        } else if (arg == "--limit" && i + 1 < argc) {
            try { limit = std::stoull(argv[++i]); } catch (...) {}
        } else if (i == 1 && !arg.empty() && arg[0] != '-') {
            command = arg;
        } else if (!arg.empty() && arg[0] != '-' && positional_arg.empty()) {
            positional_arg = arg;
        } else {
            std::cerr << "Unknown argument: " << arg << "\n";
            print_usage(argv[0]);
            return 1;
        }
    }

    ciel::watch::WatchConfig cfg;
    if (!config_path.empty()) cfg.config_path = config_path;
    (void)ciel::watch::load_watch_config(cfg, config_path);

    if (command == "init-config") {
        const std::string target = config_path.empty() ? ciel::watch::default_watch_config_path() : config_path;
        if (!ciel::watch::save_watch_config(cfg, target)) {
            std::cerr << "Failed to write config to " << target << "\n";
            return 1;
        }
        std::cout << "Wrote watch configuration to " << target << "\n";
        return 0;
    }

    if (command == "emit") {
        if (text.empty()) text = positional_arg;
        if (text.empty()) {
            std::cerr << "emit requires --text <message>\n";
            return 1;
        }
        ciel::watch::DebouncedEventQueue queue(cfg.queue_path(), cfg.default_debounce_sec);
        ciel::watch::WatchEvent ev;
        ev.source = source;
        ev.severity_hint = ciel::watch::severity_from_string(severity);
        ev.text = text;
        ev.dedup_key = dedup_key;
        const bool accepted = queue.push(std::move(ev));
        std::cout << (accepted ? "Event queued\n" : "Event debounced (within cooldown window)\n");
        return 0;
    }

    if (command == "mute") {
        const std::string pattern = !positional_arg.empty() ? positional_arg : text;
        if (pattern.empty()) {
            std::cerr << "mute requires <pattern>\n";
            return 1;
        }
        ciel::watch::FeedbackManager fb(cfg.suppression_rules_path(), cfg.resolved_memory_dir());
        const auto rule = fb.add_suppression(pattern, source == "custom" ? "" : source, reason, true);
        std::cout << "Added suppression rule " << rule.id << ": \"" << rule.pattern << "\"\n";
        return 0;
    }

    if (command == "unmute") {
        if (positional_arg.empty()) {
            std::cerr << "unmute requires <pattern_or_id>\n";
            return 1;
        }
        ciel::watch::FeedbackManager fb(cfg.suppression_rules_path(), cfg.resolved_memory_dir());
        const bool ok = fb.remove_suppression(positional_arg);
        std::cout << (ok ? "Removed suppression rule.\n" : "No matching suppression rule found.\n");
        return ok ? 0 : 1;
    }

    if (command == "rules") {
        ciel::watch::FeedbackManager fb(cfg.suppression_rules_path(), cfg.resolved_memory_dir());
        const auto rules = fb.list_rules();
        if (rules.empty()) {
            std::cout << "No suppression rules configured.\n";
            return 0;
        }
        for (const auto& r : rules) {
            std::cout << r.id << " | pattern=\"" << r.pattern << "\""
                      << (r.source.empty() ? "" : (" | source=" + r.source))
                      << " | reason=" << r.reason << "\n";
        }
        return 0;
    }

    if (command == "audit") {
        ciel::watch::RotatingLog audit(cfg.audit_log_path(), cfg.max_log_bytes, cfg.max_log_rotations);
        const auto lines = audit.tail_lines(limit);
        if (lines.empty()) {
            std::cout << "No triage audit entries yet (" << cfg.audit_log_path() << ").\n";
            return 0;
        }
        for (const auto& l : lines) {
            std::cout << l << "\n";
        }
        return 0;
    }

    if (command == "status") {
        ciel::watch::DebouncedEventQueue queue(cfg.queue_path(), cfg.default_debounce_sec);
        ciel::watch::DigestBatcher digest(cfg.digest_queue_path(), cfg.digest_state_path());
        ciel::watch::FeedbackManager fb(cfg.suppression_rules_path(), cfg.resolved_memory_dir());
        ciel::watch::RotatingLog audit(cfg.audit_log_path(), cfg.max_log_bytes, cfg.max_log_rotations);
        nlohmann::json st = {
            {"enabled", cfg.enabled},
            {"interrupt_mode", ciel::watch::interrupt_mode_to_string(cfg.interrupt_mode)},
            {"quiet_hours_enabled", cfg.quiet_hours_enabled},
            {"quiet_hours", cfg.quiet_hours_start + " - " + cfg.quiet_hours_end},
            {"triage_mode", ciel::watch::triage_mode_to_string(cfg.triage_mode)},
            {"triage_model_enabled", cfg.triage_model_enabled},
            {"queued_events", queue.size()},
            {"suppressed_duplicates", queue.suppressed_duplicates()},
            {"digest_pending", digest.pending_count()},
            {"suppression_rules", fb.list_rules().size()},
            {"audit_log", cfg.audit_log_path()},
            {"outbox_events", cfg.outbox_events_path()},
            {"recent_audit_count", audit.tail_lines(limit).size()}
        };
        std::cout << st.dump(2) << "\n";
        return 0;
    }

    if (command == "triage-now") {
        ciel::watch::WatchDaemon daemon(cfg, nullptr, nullptr, {}, /*use_default_sources=*/false);
        const auto rep = daemon.run_once();
        std::cout << "Triaged " << rep.triaged_events << " event(s): "
                  << rep.ignored_count << " ignored, "
                  << rep.deferred_count << " deferred, "
                  << rep.interrupt_count << " interrupts, "
                  << rep.act_count << " actions.\n";
        return 0;
    }

    if (command == "digest-now") {
        ciel::watch::WatchDaemon daemon(cfg, nullptr, nullptr, {}, /*use_default_sources=*/false);
        const bool flushed = daemon.flush_digest_now();
        std::cout << (flushed ? "Digest flushed.\n" : "No deferred events to flush.\n");
        return 0;
    }

    if (command != "run") {
        std::cerr << "Unknown command: " << command << "\n";
        print_usage(argv[0]);
        return 1;
    }

    if (!once) {
        std::signal(SIGINT, handle_signal);
        std::signal(SIGTERM, handle_signal);
        (void)::prctl(PR_SET_PDEATHSIG, SIGTERM);
        if (::getppid() != startup_ppid || g_stop_requested.load()) {
            return 0;
        }
    }

    ciel::watch::WatchDaemon daemon(cfg);
    if (once) {
        const auto rep = daemon.run_once();
        std::cout << "Poll complete: " << rep.polled_events << " polled, "
                  << rep.queued_events << " queued, "
                  << rep.triaged_events << " triaged.\n";
        return 0;
    }

    ciel::watch::StatusNotifierTray tray([&cfg]() {
        ciel::watch::Notifier::launch_studio(cfg.studio_command);
    });
    if (!no_tray) {
        (void)tray.start();
    }

    daemon.run_loop(g_stop_requested, no_tray ? nullptr : &tray, static_cast<int64_t>(startup_ppid));
    tray.stop();
    return 0;
}
