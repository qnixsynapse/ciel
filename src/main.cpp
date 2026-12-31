#include "acp_server.hpp"
#include "agent.hpp"
#include "config.hpp"
#include "tui.hpp"
#include "watch/notifier.hpp"
#include "watch/watch_config.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <iostream>
#include <mutex>
#include <queue>
#include <sstream>
#include <string>
#include <thread>
#include <unistd.h>

namespace {

void print_usage(const char* prog) {
    std::cout << "Usage: " << prog << " [options]\n"
              << "Options:\n"
              << "  -p, --prompt <text>        Run non-interactively with the given prompt\n"
              << "  --event <text>             Run non-interactively with a role=system event\n"
              << "  --non-interactive          Read prompt from stdin and run non-interactively\n"
              << "  -c, --continue             Continue the most recent conversation session\n"
              << "  --temporary                Run without saving the thread (chat/testing)\n"
              << "  --resume <id>              Resume a specific conversation session by ID\n"
              << "  open-thread <id>           Open a specific thread ID or ciel://thread/<id> URI\n"
              << "  --llama-url <url>          Provider base URL (default: http://127.0.0.1:8912)\n"
              << "  --provider <name>          Provider: openai, openai-responses, anthropic, llama-remote (default: openai)\n"
              << "  --memory-dir <path>        Memory directory (default: ~/.local/share/ciel/memories)\n"
              << "  --dream                    Run memory consolidation (dreaming) non-interactively and exit\n"
              << "  --jobs                     List background job registry contents and exit\n"
              << "  --dream-times <HH:MM,...>  Scheduled local dream times (default: 03:00)\n"
              << "  --no-auto-dream            Disable scheduled dreaming\n"
              << "  --model <name>             Model ID to use (default: auto-detect)\n"
              << "  --effort <level>           OAI reasoning_effort (default, none, minimal, low, medium, high, xhigh, max)\n"
              << "  --venv-dir <path>          Python venv directory (default: ~/.local/share/ciel/venv)\n"
              << "  --ctx-size <tokens>        Override context size (default: auto-detect)\n"
              << "  --idle-compact-sec <sec>   Idle seconds before >50% compaction (default: 120)\n"
              << "  --idle-event-sec <sec>     Idle seconds before proactive system event (default: 0 = off)\n"
              << "  --no-slot-save             Disable idle KV slot save/restore\n"
              << "  --slot-save-path <dir>     Optional local path matching llama-server --slot-save-path\n"
              << "  --slot-save-min-tokens <n> Minimum tokens before saving slot on idle (default: 2048)\n"
              << "  toolset <cmd> [...]        Manage remote MCP toolsets (list, add, remove, enable, disable, auth)\n"
              << "  --acp, acp                Run as an Agent Client Protocol server (JSON-RPC 2.0 over stdio)\n"
              << "  -h, --help                 Show this help\n";
}

int run_acp_server(ciel::Config cfg, bool temporary) {
    // stdout is reserved for newline-delimited JSON-RPC; diagnostics to stderr.
    ciel::AcpServer server(std::move(cfg), temporary);
    return server.run(std::cin, std::cout);
}

int run_non_interactive(
    const ciel::Config& cfg,
    const std::string& prompt,
    bool is_system_event = false,
    const std::string& resume_id = "",
    bool continue_latest = false,
    bool temporary = false
) {
    std::atomic<bool> had_error{false};
    std::mutex io_mutex;
    std::vector<std::string> last_desc;

    ciel::AgentCallbacks cbs;
    cbs.on_prose_delta = [&](const std::string& delta) {
        std::lock_guard<std::mutex> lock(io_mutex);
        std::cout << delta << std::flush;
    };
    cbs.on_prose_end = [&]() {
        std::lock_guard<std::mutex> lock(io_mutex);
        std::cout << "\n" << std::flush;
    };
    cbs.on_tool_start = [&](size_t call_idx, const std::string& desc, const std::string&) {
        std::lock_guard<std::mutex> lock(io_mutex);
        if (call_idx >= last_desc.size()) last_desc.resize(call_idx + 1);
        last_desc[call_idx] = desc;
    };
    cbs.on_tool_update = [&](size_t call_idx, const std::string& desc, const std::string&) {
        std::lock_guard<std::mutex> lock(io_mutex);
        if (call_idx < last_desc.size()) last_desc[call_idx] = desc;
    };
    cbs.on_tool_end = [&](size_t call_idx, bool ok) {
        std::lock_guard<std::mutex> lock(io_mutex);
        std::string desc = call_idx < last_desc.size() ? last_desc[call_idx] : "Python shell";
        std::cerr << (ok ? "● " : "● [err] ") << desc << "\n" << std::flush;
    };
    cbs.on_notice = [&](const std::string& msg) {
        std::lock_guard<std::mutex> lock(io_mutex);
        std::cerr << "└ " << msg << "\n" << std::flush;
    };
    cbs.on_error = [&](const std::string& err) {
        had_error.store(true);
        std::lock_guard<std::mutex> lock(io_mutex);
        std::cerr << "└ [err] " << err << "\n" << std::flush;
    };

    ciel::Agent agent(cfg, cbs);
    if (temporary) {
        agent.set_temporary_mode(true);
    }
    agent.set_bg_callbacks(
        [&](const ciel::BgJobSnapshot& job) {
            std::lock_guard<std::mutex> lock(io_mutex);
            std::cerr << "└ Background job #" << job.id << " ("
                      << (job.task_description.empty() ? "Background Python job" : job.task_description)
                      << ") " << job.status << " in " << static_cast<int>(job.elapsed_seconds)
                      << "s\n" << std::flush;
        },
        nullptr,
        [&](const ciel::BgJobSnapshot& job, const std::string& message) {
            std::lock_guard<std::mutex> lock(io_mutex);
            std::cerr << "└ ⚠ Background job #" << job.id << " watchdog notice: "
                      << message << "\n" << std::flush;
        }
    );
    agent.initialize();
    if (!resume_id.empty()) {
        std::string err;
        if (!agent.resume_thread(resume_id, &err)) {
            std::cerr << "Failed to resume session '" << resume_id << "': " << err << "\n";
            return 1;
        }
        std::cerr << "└ Resumed session: " << agent.current_thread_id() << "\n" << std::flush;
    } else if (continue_latest) {
        std::string err;
        if (!agent.continue_latest_thread(&err)) {
            std::cerr << "Failed to continue latest session: " << err << "\n";
            return 1;
        }
        std::cerr << "└ Continued session: " << agent.current_thread_id() << "\n" << std::flush;
    }
    std::string slot_err;
    if (!agent.check_llama_slot_available(&slot_err)) {
        std::cerr << "Error: " << slot_err << "\n";
        return 1;
    }
    if (is_system_event) {
        agent.register_session("cli", true, false, "streaming", "Running system event");
        agent.execute_turn(ciel::TurnRequest{ciel::TurnRequest::Kind::SystemEvent, prompt, {}, {}});
    } else {
        agent.register_session("cli", true, false, "streaming", "Running CLI prompt");
        agent.execute_turn(ciel::TurnRequest{ciel::TurnRequest::Kind::User, prompt, {}, {}});
    }
    if (!had_error.load() && !agent.is_cancelled()) {
        agent.schedule_idle_slot_save();
        (void)agent.wait_for_idle_slot_save(3000);
    }
    agent.unregister_session("cli");
    auto bg_jobs = agent.list_jobs();
    if (!bg_jobs.empty()) {
        std::lock_guard<std::mutex> lock(io_mutex);
        std::cerr << ciel::format_non_interactive_bg_jobs_summary(bg_jobs) << std::flush;
    }
    if (!agent.current_thread_path().empty()) {
        std::cerr << "└ Session: " << agent.current_thread_id() << "\n" << std::flush;
    }
    return had_error.load() ? 1 : 0;
}

std::string extract_msg_display_text(const nlohmann::json& m) {
    if (!m.contains("content")) return "";
    if (m["content"].is_string()) return m["content"].get<std::string>();
    if (m["content"].is_array()) {
        std::ostringstream oss;
        for (const auto& part : m["content"]) {
            if (part.is_object() && part.value("type", "") == "text" &&
                part.contains("text") && part["text"].is_string()) {
                if (oss.tellp() > 0) oss << "\n";
                oss << part["text"].get<std::string>();
            }
        }
        return oss.str();
    }
    return "";
}

std::string last_mark_suffix(const std::vector<nlohmann::json>& marks) {
    if (marks.empty()) return "";
    int covered = 0;
    for (const auto& m : marks) {
        covered = std::max(covered, m.value("covered_count", 0));
    }
    return ", compacted at #" + std::to_string(covered);
}

void replay_thread_to_tui(ciel::Tui& tui, const std::vector<nlohmann::json>& msgs,
                          const std::vector<nlohmann::json>& marks = {}) {
    std::vector<std::pair<std::string, size_t>> pending_tools;
    // Compaction markers land between messages: a mark with covered_count N
    // belongs after message N-1 (N == 0 -> before the first message).
    auto sorted_marks = marks;
    std::stable_sort(sorted_marks.begin(), sorted_marks.end(), [](const auto& a, const auto& b) {
        return a.value("covered_count", 0) < b.value("covered_count", 0);
    });
    size_t next_mark = 0;
    auto flush_marks_upto = [&](int limit) {
        while (next_mark < sorted_marks.size()
               && sorted_marks[next_mark].value("covered_count", 0) <= limit) {
            const auto& mk = sorted_marks[next_mark];
            tui.add_compaction_marker(
                mk.value("summary", std::string()),
                mk.value("reason", std::string()),
                mk.value("covered_count", 0),
                mk.value("compacted_at", std::string()));
            ++next_mark;
        }
    };
    int msg_index = -1;
    for (const auto& m : msgs) {
        if (!m.is_object()) continue;
        ++msg_index;
        flush_marks_upto(msg_index);
        std::string role = m.value("role", "");
        std::string text = extract_msg_display_text(m);
        if (role == "user") {
            if (!text.empty()) {
                tui.add_user_message(text);
            }
        } else if (role == "assistant") {
            if (!text.empty()) {
                size_t idx = tui.start_agent_prose();
                tui.append_agent_prose(idx, text);
            }
            if (m.contains("tool_calls") && m["tool_calls"].is_array()) {
                for (const auto& tc : m["tool_calls"]) {
                    if (!tc.is_object()) continue;
                    std::string id = tc.value("id", "");
                    std::string fn = "tool";
                    std::string args;
                    if (tc.contains("function") && tc["function"].is_object()) {
                        fn = tc["function"].value("name", "tool");
                        args = tc["function"].value("arguments", "");
                    }
                    std::string desc, cmd;
                    ciel::Agent::describe_tool_call(fn, args, &desc, &cmd);
                    size_t tidx = tui.start_tool_action(desc, cmd);
                    pending_tools.emplace_back(id, tidx);
                }
            }
        } else if (role == "tool") {
            std::string call_id = m.value("tool_call_id", "");
            for (auto it = pending_tools.begin(); it != pending_tools.end(); ++it) {
                if (it->first == call_id) {
                    if (!text.empty()) {
                        tui.append_tool_output(it->second, text + (text.back() == '\n' ? "" : "\n"));
                    }
                    tui.finish_tool_action(it->second, true);
                    pending_tools.erase(it);
                    break;
                }
            }
        } else if (role == "system") {
            if (!text.empty()) {
                tui.add_notice(text);
            }
        }
    }
    flush_marks_upto(static_cast<int>(msgs.size()));
    for (const auto& pt : pending_tools) {
        tui.finish_tool_action(pt.second, true);
    }
}

int run_dream_cli(const ciel::Config& cfg) {
    std::mutex io_mutex;
    std::vector<std::string> last_desc;

    ciel::MemoryManager memory(
        cfg.memory_dir.empty() ? ciel::default_memory_dir() : cfg.memory_dir,
        cfg.llama_url,
        cfg.dream_times,
        cfg.auto_dream_enabled
    );
    if (!cfg.model.empty()) {
        memory.set_preferred_model(cfg.model);
    } else {
        memory.resolve_active_model(false);
    }
    {
        std::string norm_effort;
        if (ciel::Agent::normalize_reasoning_effort(cfg.reasoning_effort, norm_effort)) {
            memory.set_reasoning_effort(norm_effort);
        }
    }

    auto ms = memory.get_status();
    if (!ms.reachable) {
        std::cerr << "Memory directory unavailable: " << ms.memory_dir << "\n";
        return 1;
    }

    ciel::DreamCallbacks dcb;
    dcb.on_tool_start = [&](size_t call_idx, const std::string& desc, const std::string&) {
        std::lock_guard<std::mutex> lock(io_mutex);
        if (call_idx >= last_desc.size()) last_desc.resize(call_idx + 1);
        last_desc[call_idx] = desc;
    };
    dcb.on_tool_update = [&](size_t call_idx, const std::string& desc, const std::string&) {
        std::lock_guard<std::mutex> lock(io_mutex);
        if (call_idx < last_desc.size()) last_desc[call_idx] = desc;
    };
    dcb.on_tool_end = [&](size_t call_idx, bool ok) {
        std::lock_guard<std::mutex> lock(io_mutex);
        std::string desc = call_idx < last_desc.size() ? last_desc[call_idx] : "Dream tool";
        std::cerr << (ok ? "● " : "● [err] ") << desc << "\n" << std::flush;
    };

    ciel::DreamResult dr = memory.trigger_dream(/*force=*/false, 0, dcb);
    std::cout << (dr.message.empty() ? dr.status : dr.message) << "\n" << std::flush;

    if (dr.status == "success" || dr.status == "partial" ||
        dr.status == "skipped" || dr.status == "postponed") {
        return 0;
    }
    return 1;
}

} // namespace

int run_toolset_cli(ciel::Config& cfg, int argc, char** argv, int start_idx) {
    if (start_idx >= argc || std::string(argv[start_idx]) == "list") {
        ciel::ToolsetManager mgr;
        mgr.set_configs(cfg.toolsets);
        std::cout << mgr.build_compact_index();
        if (cfg.toolsets.empty()) std::cout << "\n";
        for (const auto& st : mgr.statuses()) {
            std::cout << "  auth=" << ciel::toolset_auth_mode_to_string(st.config.auth_mode)
                      << (st.authenticated ? " (authenticated)" : " (not authenticated)")
                      << " url=" << st.config.url << "\n";
        }
        return 0;
    }

    const std::string sub = argv[start_idx];
    if (sub == "add") {
        if (start_idx + 2 >= argc) {
            std::cerr << "Usage: toolset add <name> <url> [--desc TEXT] [--auth oauth|bearer|none] [--token TOKEN]\n";
            return 1;
        }
        ciel::ToolsetConfig ts;
        ts.name = argv[start_idx + 1];
        ts.url = argv[start_idx + 2];
        for (int i = start_idx + 3; i < argc; ++i) {
            std::string opt = argv[i];
            if (opt == "--desc" && i + 1 < argc) ts.description = argv[++i];
            else if (opt == "--auth" && i + 1 < argc) ts.auth_mode = ciel::toolset_auth_mode_from_string(argv[++i]);
            else if (opt == "--token" && i + 1 < argc) {
                ts.bearer_token = argv[++i];
                ts.auth_mode = ciel::ToolsetAuthMode::Bearer;
            }
        }
        bool updated = false;
        for (auto& existing : cfg.toolsets) {
            if (existing.name == ts.name) {
                existing = ts;
                updated = true;
                break;
            }
        }
        if (!updated) cfg.toolsets.push_back(ts);
        if (!ciel::save_settings(cfg)) {
            std::cerr << "Failed to save settings\n";
            return 1;
        }
        std::cout << (updated ? "Updated" : "Added") << " toolset '" << ts.name << "'\n";
        return 0;
    }

    if (sub == "remove" || sub == "rm") {
        if (start_idx + 1 >= argc) {
            std::cerr << "Usage: toolset remove <name>\n";
            return 1;
        }
        const std::string name = argv[start_idx + 1];
        auto it = std::remove_if(cfg.toolsets.begin(), cfg.toolsets.end(),
                                 [&](const auto& t) { return t.name == name; });
        if (it == cfg.toolsets.end()) {
            std::cerr << "Unknown toolset: " << name << "\n";
            return 1;
        }
        cfg.toolsets.erase(it, cfg.toolsets.end());
        if (!ciel::save_settings(cfg)) {
            std::cerr << "Failed to save settings\n";
            return 1;
        }
        std::cout << "Removed toolset '" << name << "'\n";
        return 0;
    }

    if (sub == "enable" || sub == "disable") {
        if (start_idx + 1 >= argc) {
            std::cerr << "Usage: toolset " << sub << " <name>\n";
            return 1;
        }
        const std::string name = argv[start_idx + 1];
        const bool enable = (sub == "enable");
        bool found = false;
        for (auto& ts : cfg.toolsets) {
            if (ts.name == name) {
                ts.enabled = enable;
                found = true;
                break;
            }
        }
        if (!found) {
            std::cerr << "Unknown toolset: " << name << "\n";
            return 1;
        }
        if (!ciel::save_settings(cfg)) {
            std::cerr << "Failed to save settings\n";
            return 1;
        }
        std::cout << "Toolset '" << name << "' " << (enable ? "enabled" : "disabled") << "\n";
        return 0;
    }

    if (sub == "auth") {
        if (start_idx + 1 >= argc) {
            std::cerr << "Usage: toolset auth <name>\n";
            return 1;
        }
        const std::string name = argv[start_idx + 1];
        ciel::ToolsetManager mgr;
        mgr.set_configs(cfg.toolsets);
        ciel::OAuthCallbacks cb;
        cb.on_status = [](ciel::OAuthStatus, const std::string& detail) {
            std::cout << "[oauth] " << detail << "\n" << std::flush;
        };
        cb.on_authorize_url = [](const std::string& url) {
            std::cout << "Authorize in browser:\n  " << url << "\n" << std::flush;
            std::string cmd = "xdg-open '" + url + "' >/dev/null 2>&1 &";
            (void)std::system(cmd.c_str());
        };
        std::string err;
        if (!mgr.authenticate(name, cb, &err)) {
            std::cerr << "OAuth failed: " << err << "\n";
            return 1;
        }
        std::cout << "Authenticated toolset '" << name << "'\n";
        return 0;
    }

    std::cerr << "Unknown toolset subcommand: " << sub << "\n"
              << "Usage: toolset <list|add|remove|enable|disable|auth> [...]\n";
    return 1;
}

int main(int argc, char** argv) {
    ciel::Config cfg;
    cfg.settings_path = ciel::default_cli_settings_path();
    ciel::load_settings(cfg);
    if (argc >= 2 && std::string(argv[1]) == "toolset") {
        return run_toolset_cli(cfg, argc, argv, 2);
    }
    auto last_settings_mtime = ciel::settings_mtime(cfg);
    std::string cli_prompt;
    bool cli_is_system_event = false;
    bool non_interactive = false;
    bool cli_dream = false;
    bool cli_jobs = false;
    std::string resume_id;
    bool continue_latest = false;
    bool temporary = false;
    bool acp_mode = false;

    for (int i = 1; i < argc; ++i) {
        std::string arg = argv[i];
        if (arg == "-h" || arg == "--help") {
            print_usage(argv[0]);
            return 0;
        } else if (arg == "acp" || arg == "--acp") {
            acp_mode = true;
        } else if ((arg == "-p" || arg == "--prompt") && i + 1 < argc) {
            cli_prompt = argv[++i];
            cli_is_system_event = false;
            non_interactive = true;
        } else if (arg == "--event" && i + 1 < argc) {
            cli_prompt = argv[++i];
            cli_is_system_event = true;
            non_interactive = true;
        } else if (arg == "--non-interactive") {
            non_interactive = true;
        } else if (arg == "-c" || arg == "--continue") {
            continue_latest = true;
        } else if (arg == "--temporary") {
            temporary = true;
        } else if (arg == "--resume" || arg == "--open-thread") {
            if (i + 1 >= argc) {
                std::cerr << arg << " requires a session/thread ID.\n";
                return 1;
            }
            const std::string raw_id = argv[++i];
            const std::string uri_id = ciel::parse_ciel_thread_uri(raw_id);
            resume_id = uri_id.empty() ? raw_id : uri_id;
        } else if (arg == "open-thread" && i + 1 < argc) {
            const std::string raw_id = argv[++i];
            const std::string uri_id = ciel::parse_ciel_thread_uri(raw_id);
            resume_id = uri_id.empty() ? raw_id : uri_id;
        } else if (arg.rfind("ciel://", 0) == 0) {
            const std::string uri_id = ciel::parse_ciel_thread_uri(arg);
            if (!uri_id.empty()) {
                resume_id = uri_id;
            }
        } else if (arg == "--llama-url" && i + 1 < argc) {
            cfg.llama_url = argv[++i];
        } else if (arg == "--provider" && i + 1 < argc) {
            cfg.provider = argv[++i];
        } else if (arg == "--memory-dir" && i + 1 < argc) {
            cfg.memory_dir = argv[++i];
        } else if (arg == "--dream") {
            cli_dream = true;
        } else if (arg == "--jobs") {
            cli_jobs = true;
        } else if (arg == "--dream-times" && i + 1 < argc) {
            cfg.dream_times.clear();
            std::stringstream ss(argv[++i]);
            std::string item;
            while (std::getline(ss, item, ',')) {
                if (!item.empty()) cfg.dream_times.push_back(item);
            }
        } else if (arg == "--no-auto-dream") {
            cfg.auto_dream_enabled = false;
        } else if (arg == "--model" && i + 1 < argc) {
            cfg.model = argv[++i];
        } else if ((arg == "--effort" || arg == "--reasoning-effort") && i + 1 < argc) {
            std::string normalized;
            if (!ciel::Agent::normalize_reasoning_effort(argv[++i], normalized)) {
                std::cerr << "Invalid reasoning effort. Valid values: default, none, minimal, low, medium, high, xhigh, max\n";
                return 1;
            }
            cfg.reasoning_effort = normalized;
        } else if (arg == "--venv-dir" && i + 1 < argc) {
            cfg.venv_dir = argv[++i];
        } else if (arg == "--ctx-size" && i + 1 < argc) {
            cfg.context_length = std::stoi(argv[++i]);
        } else if (arg == "--idle-compact-sec" && i + 1 < argc) {
            cfg.idle_compact_sec = std::stoi(argv[++i]);
        } else if (arg == "--idle-event-sec" && i + 1 < argc) {
            cfg.idle_event_sec = std::stoi(argv[++i]);
        } else if (arg == "--no-slot-save") {
            cfg.slot_save_enabled = false;
        } else if (arg == "--slot-save-path" && i + 1 < argc) {
            cfg.slot_save_path = argv[++i];
        } else if (arg == "--slot-save-min-tokens" && i + 1 < argc) {
            cfg.slot_save_min_tokens = std::max(0, std::stoi(argv[++i]));
        } else {
            std::cerr << "Unknown argument: " << arg << "\n";
            print_usage(argv[0]);
            return 1;
        }
    }

    if (cli_jobs) {
        // Read-only registry inspection: must execute and exit before Agent/PythonShell
        // initialization so PythonShell::recover_orphaned_jobs() is never triggered.
        std::cout << ciel::format_jobs_registry_listing(
            ciel::resolve_jobs_registry_dir(cfg.jobs_registry_dir));
        return 0;
    }

    if (cli_dream) {
        return run_dream_cli(cfg);
    }

    if (acp_mode) {
        return run_acp_server(std::move(cfg), temporary);
    }

    if (!non_interactive && !isatty(STDIN_FILENO)) {
        non_interactive = true;
    }

    if (non_interactive) {
        if (cli_prompt.empty()) {
            std::ostringstream ss;
            ss << std::cin.rdbuf();
            cli_prompt = ss.str();
            while (!cli_prompt.empty() && (cli_prompt.back() == '\n' || cli_prompt.back() == '\r')) {
                cli_prompt.pop_back();
            }
        }
        if (cli_prompt.empty()) {
            std::cerr << "No prompt provided for non-interactive mode.\n";
            return 1;
        }
        return run_non_interactive(cfg, cli_prompt, cli_is_system_event, resume_id, continue_latest, temporary);
    }

    ciel::Tui tui;
    if (!tui.enter_raw_mode()) {
        std::cerr << "ciel requires an interactive terminal (TTY).\n";
        return 1;
    }

    std::atomic<bool> busy{false};
    std::atomic<bool> running_user_turn{false};
    std::atomic<bool> dreaming_active{false};
    std::atomic<bool> compacted_this_idle{false};
    std::atomic<bool> idle_event_sent_this_idle{false};
    std::atomic<bool> auto_dream_queued{false};
    auto last_dream_check = std::chrono::steady_clock::now();

    size_t current_prose_idx = 0;
    std::vector<size_t> tool_block_indices;
    std::mutex cb_mutex;
    std::mutex status_mutex;
    std::string current_header_status = "Idle";
    std::string base_header_status = "Working";
    int active_tool_count = 0;

    ciel::Agent* agent_ptr = nullptr;

    auto update_header = [&](const std::string& status_text) {
        if (!agent_ptr) return;
        auto cs = agent_ptr->context_stats();
        auto ms = agent_ptr->memory_status();
        ciel::TuiHeaderState hdr;
        hdr.model = agent_ptr->active_model();
        hdr.used_tokens = cs.used_tokens;
        hdr.max_tokens = cs.max_tokens;
        hdr.cache_tokens = cs.cache_tokens;
        hdr.predicted_tps = cs.predicted_tps;
        hdr.memory_reachable = ms.reachable;
        hdr.busy = busy.load();
        hdr.status_text = status_text;
        tui.set_header(hdr);
    };

    auto set_header_status = [&](const std::string& status_text) {
        {
            std::lock_guard<std::mutex> lock(status_mutex);
            current_header_status = status_text;
        }
        update_header(status_text);
    };

    auto restore_base_status = [&]() {
        std::string target;
        {
            std::lock_guard<std::mutex> lock(status_mutex);
            if (!busy.load()) {
                target = "Idle";
            } else if (active_tool_count > 0) {
                target = "Tool";
            } else {
                target = base_header_status;
            }
            current_header_status = target;
        }
        update_header(target);
    };

    std::mutex session_state_mutex;
    bool last_pub_busy = false;
    std::string last_pub_state;
    std::string last_pub_detail;
    auto publish_session_state = [&](bool is_busy, const std::string& st, const std::string& detail = "") {
        if (!agent_ptr) return;
        std::string clipped = detail;
        if (clipped.size() > 80) {
            clipped = clipped.substr(0, 77) + "...";
        }
        {
            std::lock_guard<std::mutex> lock(session_state_mutex);
            if (last_pub_busy == is_busy && last_pub_state == st && last_pub_detail == clipped) {
                return;
            }
            last_pub_busy = is_busy;
            last_pub_state = st;
            last_pub_detail = clipped;
        }
        agent_ptr->register_session("cli", is_busy, true, st, clipped);
        if (is_busy) {
            agent_ptr->touch_activity("cli");
        }
    };

    ciel::AgentCallbacks cbs;
    cbs.on_prose_start = [&]() {
        tui.clear_transient_status();
        {
            std::lock_guard<std::mutex> lock(cb_mutex);
            current_prose_idx = tui.start_agent_prose();
        }
        set_header_status("Responding");
        publish_session_state(true, "streaming", "Responding");
    };
    cbs.on_prose_delta = [&](const std::string& delta) {
        std::lock_guard<std::mutex> lock(cb_mutex);
        tui.record_stream_chunk();
        tui.append_agent_prose(current_prose_idx, delta);
    };
    cbs.on_prose_end = [&]() {
        restore_base_status();
    };
    cbs.on_reasoning_delta = [&](const std::string& delta) {
        {
            std::lock_guard<std::mutex> lock(status_mutex);
            if (current_header_status == "Reading") {
                current_header_status = base_header_status;
            }
        }
        tui.clear_transient_status();
        tui.record_stream_chunk();
        tui.record_reasoning_chunk();
        tui.append_transient_reasoning(delta);
        publish_session_state(true, "reasoning", "Reasoning");
    };
    cbs.on_reasoning_clear = [&]() {
        tui.clear_transient_reasoning();
    };
    cbs.on_tool_start = [&](size_t call_idx, const std::string& desc, const std::string& cmd) {
        if (dreaming_active.load()) {
            // Dreaming is a separate agent: no transcript blocks. Its activity
            // rides the header metrics slot; status word stays "Dreaming".
            tui.set_transient_status(desc);
            std::lock_guard<std::mutex> lock(status_mutex);
            ++active_tool_count;
            return;
        }
        tui.clear_transient_status();
        {
            std::lock_guard<std::mutex> lock(cb_mutex);
            if (call_idx >= tool_block_indices.size()) {
                tool_block_indices.resize(call_idx + 1, 0);
            }
            tool_block_indices[call_idx] = tui.start_tool_action(desc, cmd);
        }
        {
            std::lock_guard<std::mutex> lock(status_mutex);
            ++active_tool_count;
            current_header_status = "Tool";
        }
        update_header("Tool");
        publish_session_state(true, "tool", desc);
    };
    cbs.on_tool_update = [&](size_t call_idx, const std::string& desc, const std::string& cmd) {
        if (dreaming_active.load()) return; // dream tools have no transcript block
        std::lock_guard<std::mutex> lock(cb_mutex);
        if (call_idx < tool_block_indices.size()) {
            tui.update_tool_action(tool_block_indices[call_idx], desc, cmd);
        }
    };
    cbs.on_tool_output = [&](size_t call_idx, const std::string& chunk) {
        if (dreaming_active.load()) return; // dream tools have no transcript block
        std::lock_guard<std::mutex> lock(cb_mutex);
        if (call_idx < tool_block_indices.size()) {
            tui.append_tool_output(tool_block_indices[call_idx], chunk);
        }
    };
    cbs.on_tool_diffs = [&](size_t call_idx, const std::vector<ciel::FileDiff>& diffs) {
        std::lock_guard<std::mutex> lock(cb_mutex);
        if (call_idx < tool_block_indices.size()) {
            tui.set_tool_diffs(tool_block_indices[call_idx], diffs);
        }
    };
    cbs.on_tool_end = [&](size_t call_idx, bool ok) {
        if (!dreaming_active.load()) {
            std::lock_guard<std::mutex> lock(cb_mutex);
            if (call_idx < tool_block_indices.size()) {
                tui.finish_tool_action(tool_block_indices[call_idx], ok);
            }
        }
        {
            std::lock_guard<std::mutex> lock(status_mutex);
            if (active_tool_count > 0) --active_tool_count;
        }
        restore_base_status();
        if (busy.load()) {
            publish_session_state(true, "reasoning", "Processing tool result");
        }
    };
    cbs.on_confirm_outside_workspace = [&](const std::string& action, const std::string& path, const std::string& workspace) -> ciel::OutsideWorkspaceDecision {
        return tui.confirm_outside_workspace(action, path, workspace);
    };
    cbs.on_steering_applied = [&](const std::string& text, const std::vector<std::string>& images) {
        auto parked = tui.take_queued_steering_previews();
        if (!parked.empty()) {
            std::string combined;
            for (const auto& p : parked) {
                if (!combined.empty()) combined += "\n\n";
                combined += p;
            }
            tui.add_user_message(combined);
        } else if (!text.empty() || !images.empty()) {
            std::string display = text;
            if (!images.empty()) {
                if (!display.empty()) display += " ";
                display += "[" + std::to_string(images.size()) + " image(s)]";
            }
            tui.add_user_message(display);
        }
    };
    auto format_system_event_summary = [](const std::string& raw) -> std::string {
        size_t pos = 0;
        auto skip_ws = [&]() {
            while (pos < raw.size() && (raw[pos] == ' ' || raw[pos] == '\t' || raw[pos] == '\r' || raw[pos] == '\n')) {
                ++pos;
            }
        };
        skip_ws();
        constexpr std::string_view kSysPrefix = "[SYSTEM EVENT]";
        if (raw.compare(pos, kSysPrefix.size(), kSysPrefix) == 0) {
            pos += kSysPrefix.size();
            skip_ws();
        }
        constexpr std::string_view kEventPrefix = "[Event @ ";
        if (raw.compare(pos, kEventPrefix.size(), kEventPrefix) == 0) {
            size_t close = raw.find(']', pos + kEventPrefix.size());
            if (close != std::string::npos) {
                pos = close + 1;
                skip_ws();
            }
        }
        std::string line;
        bool in_ws = false;
        while (pos < raw.size()) {
            char c = raw[pos++];
            if (c == '\r' || c == '\n') {
                if (!line.empty()) break;
                continue;
            }
            if (c == ' ' || c == '\t') {
                if (!line.empty()) in_ws = true;
                continue;
            }
            if (in_ws) {
                line.push_back(' ');
                in_ws = false;
            }
            line.push_back(c);
            if (line.size() >= 120) {
                line += "...";
                break;
            }
        }
        return line;
    };
    cbs.on_system_event_applied = [&](const std::string& text) {
        std::string summary = format_system_event_summary(text);
        if (!summary.empty()) {
            tui.add_system_event_notice(summary);
        }
    };
    cbs.on_notice = [&](const std::string& msg) {
        tui.add_notice(msg);
    };
    cbs.on_error = [&](const std::string& err) {
        tui.add_error(err);
    };
    cbs.on_stats_updated = [&]() {
        if (!busy.load()) {
            tui.clear_transient_status();
            set_header_status("Idle");
            return;
        }
        std::string st;
        {
            std::lock_guard<std::mutex> lock(status_mutex);
            st = current_header_status;
        }
        update_header(st);
    };
    cbs.on_prompt_progress = [&](int processed, int total, int cache) {
        if (total <= 0 || processed >= total) {
            tui.clear_transient_status();
            bool was_reading = false;
            {
                std::lock_guard<std::mutex> lock(status_mutex);
                was_reading = (current_header_status == "Reading");
            }
            if (was_reading) {
                restore_base_status();
            }
            return;
        }
        if (!agent_ptr) return;
        std::string st = agent_ptr->provider().format_prefill_status(processed, total, cache);
        if (st.empty()) {
            // llama-server emits prompt_progress even when using the default "openai" provider.
            int pct = processed * 100 / total;
            st = "prefill " + std::to_string(pct) + "% (" +
                 std::to_string(processed) + "/" + std::to_string(total);
            if (cache > 0) {
                st += ", kv:" + std::to_string(cache);
            }
            st += ")";
        }
        tui.set_transient_status(st);
        publish_session_state(true, "prefill", st);
        bool should_set_reading = false;
        {
            std::lock_guard<std::mutex> lock(status_mutex);
            if (busy.load() && current_header_status != "Compacting" && current_header_status != "Reading") {
                current_header_status = "Reading";
                should_set_reading = true;
            }
        }
        if (should_set_reading) {
            update_header("Reading");
        }
    };
    cbs.on_status = [&](const std::string& status) {
        if (status.empty()) {
            tui.clear_transient_status();
        } else {
            tui.set_transient_status(status);
        }
    };
    cbs.on_compact_start = [&](const std::string& reason) {
        tui.set_transient_status("Compacting context (" + reason + ")...");
        tui.set_input_disabled(true, "Compacting context (" + reason + ")...");
        set_header_status("Compacting");
    };
    cbs.on_compact_end = [&]() {
        tui.set_input_disabled(false);
        tui.clear_transient_status();
        restore_base_status();
    };
    cbs.on_compacted = [&](const std::string& summary, const std::string& reason,
                           int covered_count, const std::string& compacted_at) {
        tui.add_compaction_marker(summary, reason, covered_count, compacted_at);
    };

    ciel::Agent agent(cfg, cbs);
    if (temporary) {
        agent.set_temporary_mode(true);
    }
    agent_ptr = &agent;

    auto sync_settings_if_changed = [&]() {
        if (busy.load()) return;
        auto cur_mtime = ciel::settings_mtime(cfg);
        if (!cur_mtime.has_value() ||
            (last_settings_mtime.has_value() && *cur_mtime == *last_settings_mtime)) {
            return;
        }
        ciel::Config disk_cfg = cfg;
        if (!ciel::load_settings(disk_cfg)) {
            return;
        }
        last_settings_mtime = cur_mtime;

        std::string norm_effort;
        if (ciel::Agent::normalize_reasoning_effort(disk_cfg.reasoning_effort, norm_effort) &&
            norm_effort != agent.reasoning_effort()) {
            agent.set_reasoning_effort(norm_effort);
            cfg.reasoning_effort = agent.reasoning_effort();
        }
        if (!disk_cfg.provider.empty() && disk_cfg.provider != cfg.provider) {
            cfg.provider = disk_cfg.provider;
            agent.set_provider(cfg.provider);
        }
        if (disk_cfg.model != cfg.model) {
            cfg.model = disk_cfg.model;
            if (!cfg.model.empty()) {
                agent.set_model(cfg.model);
            }
        }
        tui.set_input_modalities(agent.active_model_modalities(), agent.active_model());
        cfg.auto_dream_enabled = disk_cfg.auto_dream_enabled;
        cfg.dream_times = disk_cfg.dream_times;
        cfg.hide_sidebar_by_default = disk_cfg.hide_sidebar_by_default;
        cfg.run_watch_daemon = disk_cfg.run_watch_daemon;
        cfg.bg_job_stall_min = disk_cfg.bg_job_stall_min;
        cfg.bg_job_max_runtime_sec = disk_cfg.bg_job_max_runtime_sec;
        cfg.bg_job_auto_kill = disk_cfg.bg_job_auto_kill;
        cfg.slot_save_enabled = disk_cfg.slot_save_enabled;
        cfg.slot_save_path = disk_cfg.slot_save_path;
        cfg.slot_save_min_tokens = disk_cfg.slot_save_min_tokens;
        agent.update_slot_save_config(
            cfg.slot_save_enabled, cfg.slot_save_path, cfg.slot_save_min_tokens);
    };

    struct Task {
        enum Type { UserPrompt, SystemEvent, Compact, Dream };
        Type type;
        std::string payload;
        std::vector<std::string> images;
    };
    std::mutex q_mutex;
    std::condition_variable q_cv;
    std::queue<Task> task_queue;
    bool worker_stop = false;

    auto enqueue = [&](Task::Type type, std::string payload = "", std::vector<std::string> images = {}) {
        {
            std::lock_guard<std::mutex> lock(q_mutex);
            task_queue.push(Task{type, std::move(payload), std::move(images)});
        }
        q_cv.notify_one();
    };

    ciel::watch::WatchConfig initial_watch_cfg;
    (void)ciel::watch::load_watch_config(initial_watch_cfg);
    std::atomic<int> system_event_drain_idle_sec{initial_watch_cfg.agent_drain_idle_sec};
    std::atomic<int64_t> last_activity_sec{
        std::chrono::duration_cast<std::chrono::seconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count()
    };
    std::atomic<int> explicit_wake_pending{0};
    auto touch_activity = [&]() {
        last_activity_sec.store(
            std::chrono::duration_cast<std::chrono::seconds>(
                std::chrono::steady_clock::now().time_since_epoch()).count());
    };
    auto system_event_drain_allowed = [&]() -> bool {
        const int idle_req = system_event_drain_idle_sec.load();
        if (idle_req <= 0) return true;
        if (explicit_wake_pending.load() > 0) return true;
        const int64_t now_sec = std::chrono::duration_cast<std::chrono::seconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count();
        return (now_sec - last_activity_sec.load()) >= idle_req;
    };
    agent.set_system_event_drain_guard(system_event_drain_allowed);

    auto dispatch_system_event = [&](const std::string& ev, bool explicit_wake = false) -> std::string {
        if (explicit_wake) {
            explicit_wake_pending.fetch_add(1);
        }
        std::lock_guard<std::mutex> lock(q_mutex);
        if (busy.load() && running_user_turn.load()) {
            agent.enqueue_system_event(ev);
            return "queued";
        }
        if (!busy.load()) {
            sync_settings_if_changed();
            busy.store(true);
            running_user_turn.store(true);
            task_queue.push(Task{Task::SystemEvent, ev, {}});
            q_cv.notify_one();
            return "started";
        }
        if (dreaming_active.load()) {
            task_queue.push(Task{Task::SystemEvent, ev, {}});
            q_cv.notify_one();
            agent.request_cancel();
            return "paused_dream";
        }
        task_queue.push(Task{Task::SystemEvent, ev, {}});
        q_cv.notify_one();
        return "after_bg";
    };

    std::mutex bg_badge_mutex;
    ciel::BgJobBadgeCounts bg_badge_counts;

    auto update_bg_hint = [&]() {
        int running = agent.running_job_count();
        ciel::BgJobsBadge badge;
        {
            std::lock_guard<std::mutex> lock(bg_badge_mutex);
            bg_badge_counts.running = running;
            badge = ciel::Tui::format_bg_jobs_badge(bg_badge_counts);
        }
        tui.set_bg_jobs_badge(badge);
    };

    auto clear_bg_badge = [&]() {
        {
            std::lock_guard<std::mutex> lock(bg_badge_mutex);
            bg_badge_counts.done = 0;
            bg_badge_counts.failed = 0;
            bg_badge_counts.warnings = 0;
        }
        update_bg_hint();
    };

    agent.set_bg_callbacks(
        [&](const ciel::BgJobSnapshot& job) {
            const std::string ev = ciel::format_bg_job_completion_event(job);
            {
                std::lock_guard<std::mutex> lock(bg_badge_mutex);
                if (job.status == "done") {
                    ++bg_badge_counts.done;
                } else {
                    ++bg_badge_counts.failed;
                }
            }
            update_bg_hint();
            tui.ring_bell();
            tui.refresh_jobs_view();
            dispatch_system_event(ev, /*explicit_wake=*/true);
        },
        [&]() {
            update_bg_hint();
            tui.refresh_jobs_view();
        },
        [&](const ciel::BgJobSnapshot& job, const std::string& message) {
            {
                std::lock_guard<std::mutex> lock(bg_badge_mutex);
                ++bg_badge_counts.warnings;
            }
            update_bg_hint();
            tui.add_warning("⚠ " + message);
            dispatch_system_event(ciel::format_bg_job_watchdog_event(job, message), /*explicit_wake=*/true);
        }
    );

    agent.set_helper_callbacks(
        [&](const ciel::HelperSnapshot& snap) {
            tui.ring_bell();
            dispatch_system_event(ciel::format_helper_completion_event(snap), /*explicit_wake=*/true);
        },
        nullptr,
        [&](const ciel::HelperSnapshot& snap, const std::string& message) {
            const std::string label = snap.task.empty() ? snap.agent_name : snap.task;
            tui.add_warning("⚠ Helper #" + std::to_string(snap.id) + ": " + message);
            dispatch_system_event("Helper notice (#" + std::to_string(snap.id) + " " + label + "): " + message,
                                  /*explicit_wake=*/true);
        }
    );

    std::thread worker([&]() {
        agent.initialize();
        tui.set_input_modalities(agent.active_model_modalities(), agent.active_model());
        if (!resume_id.empty()) {
            std::string err;
            if (agent.resume_thread(resume_id, &err)) {
                auto msgs = agent.thread_messages();
                replay_thread_to_tui(tui, msgs, agent.thread_compaction_marks());
                tui.add_notice("Resumed session " + agent.current_thread_id() +
                               " (" + std::to_string(msgs.size()) + " messages" +
                               last_mark_suffix(agent.thread_compaction_marks()) + ").");
            } else {
                tui.add_error("Failed to resume session '" + resume_id + "': " + err);
            }
        } else if (continue_latest) {
            std::string err;
            if (agent.continue_latest_thread(&err)) {
                auto msgs = agent.thread_messages();
                replay_thread_to_tui(tui, msgs, agent.thread_compaction_marks());
                tui.add_notice("Continued session " + agent.current_thread_id() +
                               " (" + std::to_string(msgs.size()) + " messages" +
                               last_mark_suffix(agent.thread_compaction_marks()) + ").");
            } else {
                tui.add_notice("No previous session found; starting a new session.");
            }
        }
        auto ms = agent.memory_status();
        if (!ms.reachable) {
            tui.add_notice("In-house memory directory unavailable: " + ms.memory_dir);
        }
        set_header_status("Idle");
        agent.touch_activity("cli");
        publish_session_state(false, "idle", "Idle");

        while (true) {
            Task t;
            bool skip_auto_compact = false;
            {
                std::unique_lock<std::mutex> lock(q_mutex);
                q_cv.wait(lock, [&]() { return worker_stop || !task_queue.empty(); });
                if (worker_stop && task_queue.empty()) break;
                t = std::move(task_queue.front());
                task_queue.pop();
                if (t.type == Task::Compact && t.payload == "auto" && !task_queue.empty()) {
                    skip_auto_compact = true;
                }
            }
            if (skip_auto_compact) {
                continue;
            }

            if (t.type == Task::Compact || t.type == Task::Dream) {
                agent.clear_cancel();
            }
            busy.store(true);
            publish_session_state(true,
                                  t.type == Task::Dream ? "reasoning" : "prefill",
                                  t.type == Task::Dream ? "Dreaming" :
                                  (t.type == Task::Compact ? "Compacting" : "Starting turn"));
            if (t.type == Task::UserPrompt) {
                compacted_this_idle.store(false);
                idle_event_sent_this_idle.store(false);
            }
            std::string initial_status =
                t.type == Task::Compact ? "Compacting" :
                (t.type == Task::Dream ? "Dreaming" :
                (t.type == Task::SystemEvent ? "Event" : "Working"));
            {
                std::lock_guard<std::mutex> lock(status_mutex);
                base_header_status = initial_status;
                active_tool_count = 0;
            }
            set_header_status(initial_status);

            if (t.type == Task::UserPrompt || t.type == Task::SystemEvent) {
                std::string slot_err;
                if (!agent.check_llama_slot_available(&slot_err)) {
                    tui.add_error(slot_err);
                } else {
                running_user_turn.store(true);
                if (t.type == Task::UserPrompt) {
                    agent.execute_turn(ciel::TurnRequest{ciel::TurnRequest::Kind::User, t.payload, t.images, {}});
                } else {
                    explicit_wake_pending.store(0);
                    std::string summary = format_system_event_summary(t.payload);
                    if (!summary.empty()) {
                        tui.add_system_event_notice(summary);
                    }
                    agent.execute_turn(ciel::TurnRequest{ciel::TurnRequest::Kind::SystemEvent, t.payload, {}, {}});
                }
                while (!agent.is_cancelled() && (agent.has_pending_steering() || agent.has_pending_system_events())) {
                    if (agent.has_pending_steering()) {
                        std::vector<std::string> leftover_images;
                        std::string leftover = agent.drain_steering_combined(leftover_images);
                        if (!leftover.empty() || !leftover_images.empty()) {
                            auto parked = tui.take_queued_steering_previews();
                            if (!parked.empty()) {
                                std::string combined;
                                for (const auto& p : parked) {
                                    if (!combined.empty()) combined += "\n\n";
                                    combined += p;
                                }
                                tui.add_user_message(combined);
                            } else {
                                tui.add_user_message(leftover);
                            }
                            agent.execute_turn(ciel::TurnRequest{ciel::TurnRequest::Kind::User, leftover, leftover_images, {}});
                            continue;
                        }
                    }
                    if (agent.has_pending_system_events()) {
                        if (!system_event_drain_allowed()) break;
                        std::string sys_ev = agent.drain_system_events_combined();
                        if (!sys_ev.empty()) {
                            explicit_wake_pending.store(0);
                            std::string summary = format_system_event_summary(sys_ev);
                            if (!summary.empty()) {
                                tui.add_system_event_notice(summary);
                            }
                            agent.execute_turn(ciel::TurnRequest{ciel::TurnRequest::Kind::SystemEvent, sys_ev, {}, {}});
                        }
                    }
                }
                {
                    std::lock_guard<std::mutex> lock(q_mutex);
                    running_user_turn.store(false);
                    touch_activity();
                    if (!agent.is_cancelled() && agent.has_pending_system_events() && system_event_drain_allowed()) {
                        std::string sys_ev = agent.drain_system_events_combined();
                        if (!sys_ev.empty()) {
                            explicit_wake_pending.store(0);
                            task_queue.push(Task{Task::SystemEvent, std::move(sys_ev), {}});
                        }
                    }
                }
                }
            } else if (t.type == Task::Compact) {
                bool is_force = (t.payload == "force");
                agent.compact_if_needed(
                    is_force,
                    is_force ? "manual /compact" : "idle efficiency (>50% context)",
                    /*clear_cancel_flag=*/false
                );
            } else if (t.type == Task::Dream) {
                bool is_force = (t.payload != "auto");
                dreaming_active.store(true);
                ciel::DreamResult dr;
                std::string res = agent.trigger_dream(is_force, &dr);
                dreaming_active.store(false);
                if (is_force) {
                    if (dr.status != "cancelled") {
                        tui.add_meta_notice("Dream result: " + res);
                    }
                } else {
                    auto_dream_queued.store(false);
                    if (dr.status == "success" || dr.status == "partial") {
                        tui.add_meta_notice("Scheduled dream: " + res);
                    }
                }
            }

            bool went_idle = false;
            {
                std::lock_guard<std::mutex> lock(q_mutex);
                if (task_queue.empty()) {
                    busy.store(false);
                    went_idle = true;
                }
            }
            publish_session_state(busy.load(), busy.load() ? "prefill" : "idle", busy.load() ? "Working" : "Idle");
            if (t.type == Task::UserPrompt) {
                agent.touch_activity("cli");
            }
            if (went_idle && !agent.is_cancelled() &&
                (t.type == Task::UserPrompt || t.type == Task::SystemEvent)) {
                agent.schedule_idle_slot_save();
            }
            {
                std::lock_guard<std::mutex> lock(status_mutex);
                active_tool_count = 0;
            }
            tui.clear_transient_status();
            set_header_status("Idle");
            if (t.type == Task::UserPrompt && !agent.is_cancelled()) {
                tui.ring_bell();
            }
        }
    });

    tui.run(
        [&](const ciel::UserInput& input) {
            if (input.images.empty()) {
                if (input.text == "/quit" || input.text == "/exit") {
                    tui.request_quit();
                    return;
                }
                if (input.text == "/help") {
                    tui.add_notice("Commands: /help, /jobs [kill <id>], /toolsets [list|add|remove|enable|disable|auth], /new, /expand (or Ctrl+O), /image|/audio|/video <path> (or Ctrl+V / drag-and-drop), /models [id|number|auto], /efforts [level], /compact, /dream, /clear, /quit");
                    return;
                }
                if (input.text == "/toolsets" || input.text.rfind("/toolsets ", 0) == 0) {
                    std::istringstream iss(input.text);
                    std::vector<std::string> toks;
                    std::string tok;
                    while (iss >> tok) toks.push_back(tok);
                    if (toks.size() == 1) {
                        ciel::Tui::TuiToolsetCallbacks tcb;
                        tcb.fetch = [&]() {
                            std::vector<ciel::Tui::TuiToolsetItem> items;
                            for (const auto& st : agent.toolsets().statuses()) {
                                ciel::Tui::TuiToolsetItem it;
                                it.name = st.config.name;
                                it.url = st.config.url;
                                it.auth_mode = ciel::toolset_auth_mode_to_string(st.config.auth_mode);
                                it.enabled = st.config.enabled;
                                it.connected = st.connected;
                                it.authenticated = st.authenticated;
                                it.tool_count = st.tool_count;
                                it.last_error = st.last_error;
                                items.push_back(std::move(it));
                            }
                            return items;
                        };
                        tcb.set_enabled = [&](const std::string& name, bool en) {
                            for (auto& ts : cfg.toolsets) {
                                if (ts.name == name) {
                                    ts.enabled = en;
                                    break;
                                }
                            }
                            ciel::save_settings(cfg);
                            agent.set_toolset_enabled(name, en);
                            if (en) {
                                // Try connecting immediately so auth is only demanded if the server 401s.
                                std::thread([&, name]() {
                                    if (agent.toolsets().connect_toolset(name, ciel::OAuthCallbacks{}, nullptr)) {
                                        agent.invalidate_cached_tools();
                                    }
                                }).detach();
                            }
                        };
                        tcb.add = [&](const std::string& name, const std::string& url, const std::string& auth_mode, const std::string& token) {
                            ciel::ToolsetConfig ts;
                            ts.name = name;
                            ts.url = url;
                            ts.enabled = true;
                            ts.auth_mode = ciel::toolset_auth_mode_from_string(auth_mode);
                            if (ts.auth_mode == ciel::ToolsetAuthMode::Bearer) {
                                ts.bearer_token = token;
                            }
                            bool updated = false;
                            for (auto& existing : cfg.toolsets) {
                                if (existing.name == ts.name) {
                                    existing = ts;
                                    updated = true;
                                    break;
                                }
                            }
                            if (!updated) cfg.toolsets.push_back(ts);
                            ciel::save_settings(cfg);
                            agent.toolsets().set_configs(cfg.toolsets);
                            std::thread([&, name]() {
                                if (agent.toolsets().connect_toolset(name, ciel::OAuthCallbacks{}, nullptr)) {
                                    agent.invalidate_cached_tools();
                                }
                                tui.notify_redraw();
                            }).detach();
                        };
                        tcb.remove = [&](const std::string& name) {
                            auto it = std::remove_if(cfg.toolsets.begin(), cfg.toolsets.end(),
                                                     [&](const auto& t) { return t.name == name; });
                            if (it != cfg.toolsets.end()) {
                                cfg.toolsets.erase(it, cfg.toolsets.end());
                                ciel::save_settings(cfg);
                                agent.toolsets().set_configs(cfg.toolsets);
                            }
                        };
                        tcb.refresh = [&](const std::string& name) {
                            std::thread([&, name]() {
                                std::string err;
                                if (agent.toolsets().connect_toolset(name, ciel::OAuthCallbacks{}, &err)) {
                                    agent.invalidate_cached_tools();
                                    tui.add_notice("Toolset '" + name + "' connected");
                                } else {
                                    tui.add_notice("Toolset '" + name + "' failed: " + err);
                                }
                                tui.notify_redraw();
                            }).detach();
                        };
                        tcb.auth = [&](const std::string& name) {
                            std::thread([&, name]() {
                                ciel::OAuthCallbacks cb;
                                cb.on_status = [&](ciel::OAuthStatus, const std::string& detail) {
                                    tui.add_notice("[oauth:" + name + "] " + detail);
                                };
                                cb.on_authorize_url = [&](const std::string& url) {
                                    tui.add_notice("[oauth:" + name + "] Open URL: " + url);
                                    std::string cmd = "xdg-open '" + url + "' >/dev/null 2>&1 &";
                                    (void)std::system(cmd.c_str());
                                };
                                std::string err;
                                if (agent.toolsets().authenticate(name, cb, &err)) {
                                    agent.toolsets().connect_toolset(name, cb, nullptr);
                                    agent.invalidate_cached_tools();
                                    tui.add_notice("[oauth:" + name + "] Authenticated");
                                } else {
                                    tui.add_notice("[oauth:" + name + "] Failed: " + err);
                                }
                                tui.notify_redraw();
                            }).detach();
                        };
                        tui.open_toolsets_view(std::move(tcb));
                        return;
                    }
                    if (toks[1] == "list") {
                        tui.add_notice(agent.toolsets().build_compact_index());
                        return;
                    }
                    const std::string& sub = toks[1];
                    if (sub == "add" && toks.size() >= 4) {
                        ciel::ToolsetConfig ts;
                        ts.name = toks[2];
                        ts.url = toks[3];
                        bool updated = false;
                        for (auto& existing : cfg.toolsets) {
                            if (existing.name == ts.name) {
                                existing = ts;
                                updated = true;
                                break;
                            }
                        }
                        if (!updated) cfg.toolsets.push_back(ts);
                        ciel::save_settings(cfg);
                        agent.toolsets().set_configs(cfg.toolsets);
                        tui.add_notice(std::string(updated ? "Updated" : "Added") + " toolset '" + ts.name + "'");
                        return;
                    }
                    if ((sub == "remove" || sub == "rm") && toks.size() >= 3) {
                        const std::string& name = toks[2];
                        auto it = std::remove_if(cfg.toolsets.begin(), cfg.toolsets.end(),
                                                 [&](const auto& t) { return t.name == name; });
                        if (it == cfg.toolsets.end()) {
                            tui.add_notice("Unknown toolset: " + name);
                            return;
                        }
                        cfg.toolsets.erase(it, cfg.toolsets.end());
                        ciel::save_settings(cfg);
                        agent.toolsets().set_configs(cfg.toolsets);
                        tui.add_notice("Removed toolset '" + name + "'");
                        return;
                    }
                    if ((sub == "enable" || sub == "disable") && toks.size() >= 3) {
                        const std::string& name = toks[2];
                        const bool en = (sub == "enable");
                        bool found = false;
                        for (auto& ts : cfg.toolsets) {
                            if (ts.name == name) {
                                ts.enabled = en;
                                found = true;
                                break;
                            }
                        }
                        if (!found) {
                            tui.add_notice("Unknown toolset: " + name);
                            return;
                        }
                        ciel::save_settings(cfg);
                        agent.set_toolset_enabled(name, en);
                        tui.add_notice("Toolset '" + name + "' " + (en ? "enabled" : "disabled"));
                        if (en) {
                            std::thread([&, name]() {
                                std::string err;
                                const bool ok = agent.toolsets().connect_toolset(name, ciel::OAuthCallbacks{}, &err);
                                if (ok) {
                                    agent.invalidate_cached_tools();
                                    tui.add_notice("Connected to '" + name + "'");
                                } else {
                                    tui.add_notice("Connect '" + name + "' failed: " + err);
                                }
                            }).detach();
                        }
                        return;
                    }
                    if (sub == "auth" && toks.size() >= 3) {
                        const std::string name = toks[2];
                        std::thread([&, name]() {
                            ciel::OAuthCallbacks cb;
                            cb.on_status = [&](ciel::OAuthStatus, const std::string& detail) {
                                tui.add_notice("[oauth:" + name + "] " + detail);
                            };
                            cb.on_authorize_url = [&](const std::string& url) {
                                tui.add_notice("[oauth:" + name + "] Open URL: " + url);
                                std::string cmd = "xdg-open '" + url + "' >/dev/null 2>&1 &";
                                (void)std::system(cmd.c_str());
                            };
                            std::string err;
                            if (!agent.toolsets().authenticate(name, cb, &err)) {
                                tui.add_notice("[oauth:" + name + "] Failed: " + err);
                            } else {
                                tui.add_notice("[oauth:" + name + "] Authenticated");
                            }
                        }).detach();
                        return;
                    }
                    tui.add_notice("Usage: /toolsets [list | add <name> <url> | remove <name> | enable <name> | disable <name> | auth <name>]");
                    return;
                }
                if (input.text == "/jobs") {
                    clear_bg_badge();
                    tui.open_jobs_view(
                        [&]() { return agent.list_jobs(); },
                        [&](int id) { return agent.kill_job(id); }
                    );
                    return;
                }
                if (input.text.rfind("/jobs kill ", 0) == 0) {
                    std::string id_str = input.text.substr(11);
                    try {
                        int jid = std::stoi(id_str);
                        if (agent.kill_job(jid)) {
                            tui.add_notice("Killed background job #" + std::to_string(jid) + ".");
                        } else {
                            tui.add_notice("No running background job #" + std::to_string(jid) + ".");
                        }
                    } catch (...) {
                        tui.add_notice("Usage: /jobs kill <id>");
                    }
                    return;
                }
                if (input.text == "/expand") {
                    tui.toggle_expand_tools();
                    return;
                }
                if (input.text.rfind("/image ", 0) == 0 || input.text.rfind("/img ", 0) == 0 ||
                    input.text.rfind("/audio ", 0) == 0 || input.text.rfind("/video ", 0) == 0) {
                    std::optional<ciel::AttachmentModality> expected_mod = ciel::AttachmentModality::Image;
                    std::string raw_path;
                    if (input.text.rfind("/image ", 0) == 0) {
                        raw_path = input.text.substr(7);
                    } else if (input.text.rfind("/img ", 0) == 0) {
                        raw_path = input.text.substr(5);
                    } else if (input.text.rfind("/audio ", 0) == 0) {
                        expected_mod = ciel::AttachmentModality::Audio;
                        raw_path = input.text.substr(7);
                    } else {
                        expected_mod = ciel::AttachmentModality::Video;
                        raw_path = input.text.substr(7);
                    }
                    std::string resolved = ciel::Tui::extract_media_path_from_paste(raw_path);
                    if (resolved.empty()) {
                        // Trim quotes/spaces even if extension check didn't match so attach_media_file gives a clear error
                        size_t s = raw_path.find_first_not_of(" \t\r\n");
                        size_t e = raw_path.find_last_not_of(" \t\r\n");
                        resolved = (s == std::string::npos) ? "" : raw_path.substr(s, e - s + 1);
                        if (resolved.size() >= 2 && ((resolved.front() == '\'' && resolved.back() == '\'') ||
                                                      (resolved.front() == '"' && resolved.back() == '"'))) {
                            resolved = resolved.substr(1, resolved.size() - 2);
                        }
                    }
                    tui.attach_media_file(resolved, expected_mod);
                    return;
                }
                if (input.text == "/models" || input.text.rfind("/models ", 0) == 0) {
                    auto trim_ws = [](const std::string& str) -> std::string {
                        size_t s = str.find_first_not_of(" \t\r\n");
                        if (s == std::string::npos) return "";
                        size_t e = str.find_last_not_of(" \t\r\n");
                        return str.substr(s, e - s + 1);
                    };
                    std::string arg = input.text.size() > 7 ? trim_ws(input.text.substr(8)) : "";
                    if (arg.empty()) {
                        std::string models_err;
                        auto infos = agent.available_model_infos(&models_err);
                        tui.set_input_modalities(agent.active_model_modalities(), agent.active_model());
                        std::string active_prov = agent.provider().name();
                        std::string active_mod = agent.active_model();

                        std::vector<ciel::ModelPickerItem> picker_items;
                        picker_items.push_back(ciel::ModelPickerItem{
                            active_prov,
                            "",
                            "auto (server default)",
                            cfg.model.empty() ? "active" : "",
                            cfg.model.empty()
                        });
                        for (const auto& m : infos) {
                            std::string detail;
                            if (m.is_loaded) detail += "loaded";
                            if (m.input_modalities.known) {
                                std::string mods;
                                if (m.input_modalities.image) mods += "image";
                                if (m.input_modalities.audio) { if (!mods.empty()) mods += "/"; mods += "audio"; }
                                if (m.input_modalities.video) { if (!mods.empty()) mods += "/"; mods += "video"; }
                                if (!mods.empty()) {
                                    if (!detail.empty()) detail += " · ";
                                    detail += mods;
                                }
                            }
                            if (m.context_length > 0) {
                                if (!detail.empty()) detail += " · ";
                                if (m.context_length >= 1024 && (m.context_length % 1024) == 0) {
                                    detail += std::to_string(m.context_length / 1024) + "k ctx";
                                } else {
                                    detail += std::to_string(m.context_length) + " ctx";
                                }
                            }
                            bool is_cur = (!cfg.model.empty() && m.id == active_mod);
                            picker_items.push_back(ciel::ModelPickerItem{
                                active_prov,
                                m.id,
                                m.id,
                                detail,
                                is_cur
                            });
                        }
                        // Include secondary initial provider option so providers are grouped & switchable
                        const std::string other_prov = (active_prov == "llama") ? "openai" : "llama";
                        picker_items.push_back(ciel::ModelPickerItem{
                            other_prov,
                            "",
                            "auto (switch to " + other_prov + " provider)",
                            other_prov == "llama" ? "prefill & timings" : "generic OpenAI",
                            false
                        });

                        if (!models_err.empty()) {
                            tui.add_notice("Note: could not fetch models from " + active_prov + " (" + models_err + ").");
                        }
                        tui.open_model_picker(std::move(picker_items), [&](const ciel::ModelPickerItem& chosen) {
                            bool provider_changed = (chosen.provider != agent.provider().name());
                            if (provider_changed) {
                                cfg.provider = chosen.provider;
                                agent.set_provider(chosen.provider);
                            }
                            cfg.model = chosen.model_id;
                            agent.set_model(chosen.model_id);
                            tui.set_input_modalities(agent.active_model_modalities(), agent.active_model());
                            bool saved = ciel::save_settings(cfg);
                            if (saved) last_settings_mtime = ciel::settings_mtime(cfg);
                            std::string now_active = agent.active_model();
                            std::string msg = "Provider: " + agent.provider().name() +
                                              " | Model: " + (chosen.model_id.empty()
                                                  ? ("auto (" + (now_active.empty() ? "none" : now_active) + ")")
                                                  : chosen.model_id) + ".";
                            if (!saved) {
                                msg += " (warning: failed to save settings)";
                            }
                            tui.add_notice(msg);
                        });
                        return;
                    }
                    if (arg == "auto" || arg == "default" || arg == "unset") {
                        cfg.model.clear();
                        bool saved = ciel::save_settings(cfg);
                        if (saved) last_settings_mtime = ciel::settings_mtime(cfg);
                        agent.set_model("");
                        tui.set_input_modalities(agent.active_model_modalities(), agent.active_model());
                        std::string active = agent.active_model();
                        std::string msg = "Default model cleared (auto-detected: " +
                                          (active.empty() ? "none" : active) + ").";
                        if (!saved) {
                            msg += " (warning: failed to save settings)";
                        }
                        tui.add_notice(msg);
                        return;
                    }
                    std::string selected = arg;
                    bool all_digits = !arg.empty() && std::all_of(arg.begin(), arg.end(), [](unsigned char c) {
                        return std::isdigit(c) != 0;
                    });
                    if (all_digits) {
                        std::string models_err;
                        auto models = agent.available_models(&models_err);
                        if (models_err.empty() && !models.empty()) {
                            try {
                                size_t idx = std::stoull(arg);
                                if (idx >= 1 && idx <= models.size()) {
                                    selected = models[idx - 1];
                                } else {
                                    tui.add_error("Model index " + arg + " out of range (1-" + std::to_string(models.size()) + ").");
                                    return;
                                }
                            } catch (...) {}
                        }
                    }
                    agent.set_model(selected);
                    tui.set_input_modalities(agent.active_model_modalities(), agent.active_model());
                    cfg.model = selected;
                    bool saved = ciel::save_settings(cfg);
                    if (saved) last_settings_mtime = ciel::settings_mtime(cfg);
                    std::string msg = "Default model set to " + selected + ".";
                    if (!saved) {
                        msg += " (warning: failed to save settings)";
                    }
                    tui.add_notice(msg);
                    return;
                }
                if (input.text == "/efforts" || input.text == "/effort" ||
                    input.text.rfind("/efforts ", 0) == 0 || input.text.rfind("/effort ", 0) == 0) {
                    size_t sp = input.text.find(' ');
                    if (sp == std::string::npos) {
                        sync_settings_if_changed();
                        std::string cur = agent.reasoning_effort();
                        tui.add_notice(
                            "Reasoning effort: " + (cur.empty() ? "default (unset)" : cur) +
                            " | Usage: /efforts <default|none|minimal|low|medium|high|xhigh|max>"
                        );
                    } else {
                        std::string arg = input.text.substr(sp + 1);
                        if (agent.set_reasoning_effort(arg)) {
                            std::string cur = agent.reasoning_effort();
                            cfg.reasoning_effort = cur;
                            bool saved = ciel::save_settings(cfg);
                            if (saved) last_settings_mtime = ciel::settings_mtime(cfg);
                            std::string msg = cur.empty()
                                ? "Reasoning effort reset to server default."
                                : ("Reasoning effort set to " + cur + ".");
                            if (!saved) {
                                msg += " (warning: failed to save settings)";
                            }
                            tui.add_notice(msg);
                        } else {
                            tui.add_notice("Invalid effort '" + arg + "'. Valid values: default, none, minimal, low, medium, high, xhigh, max");
                        }
                    }
                    return;
                }
                if (input.text == "/compact") {
                    if (!busy.load()) enqueue(Task::Compact, "force");
                    return;
                }
                if (input.text == "/dream") {
                    if (!busy.load()) enqueue(Task::Dream);
                    return;
                }
                if (input.text.rfind("/event ", 0) == 0) {
                    std::string ev = input.text.substr(7);
                    if (!ev.empty()) {
                        std::string how = dispatch_system_event(ev, /*explicit_wake=*/true);
                        if (how == "queued") {
                            tui.add_system_event_notice("System event queued (will be injected with next tool result).");
                        } else if (how == "paused_dream") {
                            tui.add_system_event_notice("Paused background dreaming to handle system event.");
                        } else if (how == "after_bg") {
                            tui.add_system_event_notice("System event queued after current background task.");
                        }
                    }
                    return;
                }
                if (input.text == "/new") {
                    if (busy.load()) {
                        tui.add_notice("Busy - wait for the current turn to finish before starting a new thread.");
                        return;
                    }
                    agent.reset_conversation();
                    agent.register_session("cli", false, true);
                    tui.clear_blocks();
                    tui.add_notice("Started new thread: " + agent.current_thread_id());
                    return;
                }
                if (input.text == "/clear") {
                    if (!busy.load()) {
                        agent.reset_conversation();
                        agent.register_session("cli", false, true);
                        tui.clear_blocks();
                        tui.add_notice("Conversation cleared.");
                    }
                    return;
                }
            }
            agent.touch_activity("cli");
            clear_bg_badge();
            if (busy.load()) {
                if (running_user_turn.load()) {
                    touch_activity();
                    tui.enqueue_steering_preview(input.display);
                    agent.enqueue_steering(input.text, input.images);
                } else if (dreaming_active.load()) {
                    touch_activity();
                    tui.add_user_message(input.display);
                    enqueue(Task::UserPrompt, input.text, input.images);
                    agent.request_cancel();
                    tui.add_notice("Paused background dreaming to handle your message.");
                } else {
                    touch_activity();
                    tui.add_user_message(input.display);
                    enqueue(Task::UserPrompt, input.text, input.images);
                    tui.add_notice("Message queued after current background task.");
                }
                return;
            }
            sync_settings_if_changed();
            touch_activity();
            busy.store(true);
            running_user_turn.store(true);
            compacted_this_idle.store(false);
            idle_event_sent_this_idle.store(false);
            tui.add_user_message(input.display);
            enqueue(Task::UserPrompt, input.text, input.images);
        },
        [&]() {
            tui.clear_queued_steering();
            agent.request_cancel();
        },
        [&](int idle_seconds) {
            if (busy.load()) return;
            sync_settings_if_changed();
            if (system_event_drain_allowed() && agent.has_pending_system_events()) {
                std::string sys_ev = agent.drain_system_events_combined();
                if (!sys_ev.empty()) {
                    explicit_wake_pending.store(0);
                    dispatch_system_event(sys_ev);
                    return;
                }
            }
            if (system_event_drain_allowed()) {
                ciel::watch::WatchConfig watch_cfg;
                (void)ciel::watch::load_watch_config(watch_cfg);
                system_event_drain_idle_sec.store(watch_cfg.agent_drain_idle_sec);
                const std::string outbox_path = watch_cfg.outbox_events_path();
                const std::string cursor_path =
                    (std::filesystem::path(watch_cfg.state_dir()) / "cli_outbox_cursor.json").string();
                const auto recs = ciel::watch::SystemEventOutbox::poll_unseen(outbox_path, cursor_path);
                if (!recs.empty()) {
                    const auto handled = ciel::watch::SystemEventOutbox::load_handled_ids(
                        watch_cfg.handled_events_path());
                    const std::string cur_tid = agent.current_thread_id();
                    for (const auto& rec : recs) {
                        if (!rec.id.empty() && handled.find(rec.id) != handled.end()) continue;
                        if (!rec.thread_id.empty() && !cur_tid.empty() && rec.thread_id != cur_tid) continue;
                        dispatch_system_event(rec.text);
                    }
                    if (busy.load()) return;
                }
            }
            auto now_steady = std::chrono::steady_clock::now();
            if (!auto_dream_queued.load() &&
                idle_seconds >= 300 &&
                std::chrono::duration_cast<std::chrono::seconds>(now_steady - last_dream_check).count() >= 30) {
                last_dream_check = now_steady;
                if (agent.should_auto_dream()) {
                    auto_dream_queued.store(true);
                    enqueue(Task::Dream, "auto");
                    return;
                }
            }
            if (!compacted_this_idle.load() && idle_seconds >= cfg.idle_compact_sec) {
                auto cs = agent.context_stats();
                if (cs.usage_ratio() > cfg.compact_threshold && agent.is_selected_model_loaded()) {
                    compacted_this_idle.store(true);
                    enqueue(Task::Compact, "auto");
                    return;
                }
            }
            if (cfg.idle_event_sec > 0 && !idle_event_sent_this_idle.load() &&
                idle_seconds >= cfg.idle_event_sec) {
                auto cs = agent.context_stats();
                if (cs.usage_ratio() <= cfg.compact_threshold) {
                    idle_event_sent_this_idle.store(true);
                    enqueue(
                        Task::SystemEvent,
                        "Idle check-in (" + std::to_string(idle_seconds) +
                        "s idle): review any pending work, background state, or memory updates. Reply `[NO_OP]` if nothing needs attention."
                    );
                }
            }
        }
    );

    agent.request_cancel();
    {
        std::lock_guard<std::mutex> lock(q_mutex);
        worker_stop = true;
    }
    q_cv.notify_one();
    if (worker.joinable()) worker.join();
    agent.unregister_session("cli");
    tui.leave_raw_mode();
    return 0;
}
