#include "agent.hpp"
#include "media_utils.hpp"
#include "path_security.hpp"
#include "provider/llama-provider.hpp"

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <ctime>
#include <fstream>
#include <iomanip>
#include <limits>
#include <optional>
#include <sstream>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>
#include <pwd.h>
#include <filesystem>
#include <sys/utsname.h>
#include <cstring>

namespace ciel {

using json = nlohmann::json;

namespace {

std::int64_t steady_clock_now_ms() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
}

// Mid-turn thread persistence interval: long agentic turns persist at most
// once per this window instead of after every tool-call round. Turn start
// and turn end always persist unconditionally.
constexpr long kMidTurnPersistIntervalMs = 15000;

std::string format_context_bar(int used, int max_tok) {
    int pct = max_tok > 0 ? std::clamp(used * 100 / max_tok, 0, 100) : 0;
    const int width = 10;
    int filled = (pct * width + 5) / 100;
    std::string bar = "[";
    for (int i = 0; i < width; ++i) {
        bar += (i < filled) ? "█" : "░";
    }
    bar += "] " + std::to_string(pct) + "% (" + std::to_string(used) + "/" + std::to_string(max_tok) + " tokens)";
    return bar;
}

static std::string format_current_time() {
    time_t now = time(nullptr);
    std::tm tm_buf{};
    localtime_r(&now, &tm_buf);
    char date_buf[64];
    strftime(date_buf, sizeof(date_buf), "%Y-%m-%d %H:%M:%S", &tm_buf);
    const long off = tm_buf.tm_gmtoff;
    char off_buf[16];
    std::snprintf(off_buf, sizeof(off_buf), " %s%02ld:%02ld", off < 0 ? "-" : "+",
                  (off < 0 ? -off : off) / 3600, ((off < 0 ? -off : off) % 3600) / 60);
    return std::string(date_buf) + off_buf;
}

static std::string system_environment_info() {
    std::ostringstream env;
    env << "--- System Environment ---\n";
    struct utsname buf {};
    if (uname(&buf) == 0) {
        env << "OS: " << buf.sysname << " " << buf.release << " (" << buf.machine << ")\n";
        if (strlen(buf.nodename) > 0) env << "Host: " << buf.nodename << "\n";
    }
    const char* user = getenv("USER");
    if (!user || !*user) user = getenv("LOGNAME");
    if (user && *user) {
        env << "Username: " << user;
        if (struct passwd* pw = getpwuid(getuid())) {
            std::string real_name(pw->pw_gecos);
            auto comma = real_name.find(',');
            if (comma != std::string::npos) real_name = real_name.substr(0, comma);
            auto b = real_name.find_first_not_of(" \t");
            if (b != std::string::npos) {
                auto e = real_name.find_last_not_of(" \t");
                real_name = real_name.substr(b, e - b + 1);
            } else {
                real_name.clear();
            }
            if (!real_name.empty()) env << " (" << real_name << ")";
        }
        env << "\n";
    }
    std::error_code ec;
    auto cwd = std::filesystem::current_path(ec);
    if (!ec)
      env << "You are currently in " << cwd << " directory.\n";
    return env.str();
}

std::string trim_sv(std::string_view sv) {
    const size_t first = sv.find_first_not_of(" \t\r\n");
    if (first == std::string_view::npos) return {};
    const size_t last = sv.find_last_not_of(" \t\r\n");
    return std::string(sv.substr(first, last - first + 1));
}

std::string truncate_utf8_with_marker(std::string_view sv, size_t max_bytes, std::string_view marker) {
    if (sv.size() <= max_bytes) return std::string(sv);
    if (max_bytes <= marker.size()) {
        size_t cut = max_bytes;
        while (cut > 0 && (static_cast<unsigned char>(sv[cut]) & 0xC0) == 0x80) {
            --cut;
        }
        return std::string(sv.substr(0, cut));
    }
    size_t cut = max_bytes - marker.size();
    while (cut > 0 && (static_cast<unsigned char>(sv[cut]) & 0xC0) == 0x80) {
        --cut;
    }
    std::string out(sv.substr(0, cut));
    out += marker;
    return out;
}

std::string format_journal_entry_line(const JournalEntry& e, size_t max_content_chars) {
    std::string ts = trim_sv(e.timestamp);
    if (ts.empty()) ts = "unknown";
    std::string cat = trim_sv(e.category);
    if (cat.empty()) cat = "fact";
    std::string imp = trim_sv(e.importance);
    if (imp.empty()) imp = "normal";

    const std::string content = truncate_utf8_with_marker(
        trim_sv(e.content), max_content_chars, "... [truncated]");
    std::string out = "- [" + ts + "] [" + cat + "/" + imp + "] ";
    if (content.find('\n') == std::string::npos) {
        out += content;
        out += '\n';
        return out;
    }
    std::istringstream lines(content);
    std::string line;
    bool first = true;
    while (std::getline(lines, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (first) {
            out += line;
            out += '\n';
            first = false;
        } else {
            out += "  ";
            out += line;
            out += '\n';
        }
    }
    return out;
}

} // namespace

Agent::Agent(Config config, AgentCallbacks callbacks)
    : config_(std::move(config)),
      callbacks_(std::move(callbacks)),
      provider_(Provider::create(
          (config_.provider == "llama" || config_.remote_url.empty()) ? config_.llama_url : config_.remote_url,
          config_.provider)),
      memory_(
          config_.memory_dir.empty() ? default_memory_dir() : config_.memory_dir,
          config_.llama_url,
          config_.dream_times,
          config_.auto_dream_enabled
      ),
      shell_(config_.venv_dir),
      slot_store_(
          config_.memory_dir.empty() ? default_memory_dir() : config_.memory_dir,
          config_.slot_save_path
      ) {
    while (!config_.llama_url.empty() && config_.llama_url.back() == '/') {
        config_.llama_url.pop_back();
    }
    while (!config_.remote_url.empty() && config_.remote_url.back() == '/') {
        config_.remote_url.pop_back();
    }
    toolsets_.set_configs(config_.toolsets);
    if (config_.api_key.empty()) {
        if (config_.provider == "anthropic" || config_.provider == "anthropic-messages" ||
            config_.provider == "anthropic_messages" || config_.provider == "claude") {
            if (const char* ka = std::getenv("ANTHROPIC_API_KEY"); ka && *ka) {
                config_.api_key = ka;
            }
        }
        if (config_.api_key.empty()) {
            if (const char* k = std::getenv("CIEL_API_KEY"); k && *k) {
                config_.api_key = k;
            } else if (const char* k2 = std::getenv("OPENAI_API_KEY"); k2 && *k2) {
                config_.api_key = k2;
            }
        }
    }
    const std::string eff_url = resolve_endpoint_url(config_);
    const std::string eff_key = resolve_endpoint_api_key(config_);
    provider_->set_base_url(eff_url);
    provider_->configure_auth(http_, eff_key);
    provider_->configure_auth(slot_http_, eff_key);
    memory_.set_llama_url(eff_url);
    memory_.store().set_retention_policy(
        config_.threads_archive_after_days,
        config_.threads_delete_below_messages);
    shell_.set_watchdog_limits(config_.bg_job_stall_min, config_.bg_job_max_runtime_sec, config_.bg_job_auto_kill);
    {
        JobResourceLimits job_limits;
        if (config_.python_job_memory_mb < 0) {
            job_limits.memory_max_bytes = kJobMemoryUnlimited;
        } else if (config_.python_job_memory_mb > 0) {
            job_limits.memory_max_bytes = static_cast<uint64_t>(config_.python_job_memory_mb) * 1024ULL * 1024ULL;
        }
        job_limits.tasks_max = config_.python_job_tasks_max > 0
            ? static_cast<uint64_t>(config_.python_job_tasks_max)
            : 0ULL;
        shell_.set_resource_limits(job_limits);
    }
    if (!config_.jobs_registry_dir.empty()) {
        shell_.set_jobs_registry_dir(config_.jobs_registry_dir);
    }
    memory_.set_provider(config_.provider);
    conversation_start_time_ = format_current_time();
    reset_thread_state_locked();
    normalize_reasoning_effort(config_.reasoning_effort, reasoning_effort_);
    memory_.set_reasoning_effort(reasoning_effort_);
    shell_.set_confirm_outside_workspace_callback(
        [this](const std::string& action, const std::string& path, const std::string& workspace) -> OutsideWorkspaceDecision {
            if (is_thread_approved_outside_path(path)) {
                return OutsideWorkspaceDecision{true, OutsideWorkspaceScope::Thread};
            }
            if (callbacks_.on_confirm_outside_workspace) {
                auto dec = callbacks_.on_confirm_outside_workspace(action, path, workspace);
                if (dec.approved && dec.scope == OutsideWorkspaceScope::Thread) {
                    record_thread_approved_outside_path(path);
                }
                return dec;
            }
            return {};
        }
    );
    shell_.set_memory_callback(
        [this](const nlohmann::json& req) -> nlohmann::json {
            nlohmann::json resp = memory_.execute_python_memory_rpc(req, current_thread_id());
            if (resp.value("ok", false) && req.value("op", "") == "record_note") {
                MemoryStatus st = memory_.get_status();
                std::lock_guard<std::mutex> lock(state_mutex_);
                mem_status_ = std::move(st);
            }
            return resp;
        }
    );
    helpers_.set_agents(config_.acp_agents);
    if (!config_.jobs_registry_dir.empty()) {
        helpers_.set_helpers_dir(
            (std::filesystem::path(config_.jobs_registry_dir).parent_path() / "helpers").string());
    }
    helpers_.set_callbacks(
        [this](const HelperSnapshot& snap) {
            std::function<void(const HelperSnapshot&)> cb;
            {
                std::lock_guard<std::mutex> lock(helpers_cb_mutex_);
                cb = user_on_helper_done_;
            }
            if (cb) {
                cb(snap);
            } else {
                enqueue_system_event(format_helper_completion_event(snap));
            }
        },
        [this](const std::vector<HelperSnapshot>& snaps) {
            std::function<void(const std::vector<HelperSnapshot>&)> cb;
            {
                std::lock_guard<std::mutex> lock(helpers_cb_mutex_);
                cb = user_on_helpers_changed_;
            }
            if (cb) cb(snaps);
        },
        [this](const HelperSnapshot& snap, const std::string& message) {
            std::function<void(const HelperSnapshot&, const std::string&)> cb;
            {
                std::lock_guard<std::mutex> lock(helpers_cb_mutex_);
                cb = user_on_helper_notice_;
            }
            if (cb) {
                cb(snap, message);
            } else {
                const std::string label = snap.task.empty() ? snap.agent_name : snap.task;
                enqueue_system_event("Helper notice (#" + std::to_string(snap.id) + " " + label + "): " + message);
            }
        }
    );
    shell_.set_helper_callback(
        [this](const nlohmann::json& req) -> nlohmann::json {
            return helpers_.handle_rpc(req);
        }
    );
}

Agent::~Agent() {
    slot_save_cancel_.store(true);
    {
        std::lock_guard<std::mutex> lock(slot_mu_);
        slot_worker_stopping_ = true;
        slot_save_pending_ = false;
        pending_slot_snapshot_.reset();
    }
    slot_cv_.notify_all();
    if (slot_save_thread_.joinable()) {
        slot_save_thread_.join();
    }
}

bool Agent::normalize_reasoning_effort(const std::string& raw, std::string& out_normalized) {
    size_t s = raw.find_first_not_of(" \t\r\n");
    if (s == std::string::npos) {
        out_normalized.clear();
        return true;
    }
    size_t e = raw.find_last_not_of(" \t\r\n");
    std::string lower = raw.substr(s, e - s + 1);
    for (char& ch : lower) {
        ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    }
    if (lower == "default" || lower == "auto" || lower == "unset") {
        out_normalized.clear();
        return true;
    }
    if (lower == "none" || lower == "minimal" || lower == "low" ||
        lower == "medium" || lower == "high" || lower == "xhigh" || lower == "max") {
        out_normalized = lower;
        return true;
    }
    return false;
}

json Agent::build_chat_request(
    const std::vector<json>& messages,
    const json& tools,
    const std::string& model,
    const std::string& reasoning_effort
) {
    json req = {
        {"messages", messages},
        {"tools", tools},
        {"stream", true},
        {"return_progress", true},
        {"stream_options", {{"include_usage", true}}}
    };
    if (!model.empty()) {
        req["model"] = model;
    }
    if (!reasoning_effort.empty()) {
        req["reasoning_effort"] = reasoning_effort;
    }
    return req;
}

json Agent::build_compaction_request(
    const std::vector<json>& summarize_messages,
    const std::string& model,
    const std::string& reasoning_effort
) {
    json req = {
        {"messages", summarize_messages},
        {"tools", build_tool_schema()},
        {"return_progress", true},
        {"stream", true},
        {"stream_options", {{"include_usage", true}}}
    };
    if (!model.empty()) {
        req["model"] = model;
    }
    if (!reasoning_effort.empty()) {
        req["reasoning_effort"] = reasoning_effort;
    }
    return req;
}

static std::string format_modality_list(const ModelInputModalities& modalities, bool& out_has_image) {
    std::vector<std::string> supported;
    out_has_image = modalities.supports(AttachmentModality::Image);
    const bool has_audio = modalities.supports(AttachmentModality::Audio);
    const bool has_video = modalities.supports(AttachmentModality::Video);
    if (out_has_image) supported.emplace_back("image");
    if (has_audio) supported.emplace_back("audio");
    if (has_video) supported.emplace_back("video");

    std::string list;
    for (size_t i = 0; i < supported.size(); ++i) {
        if (i > 0) {
            list += (i + 1 == supported.size()) ? (supported.size() == 2 ? " and " : ", and ") : ", ";
        }
        list += supported[i];
    }
    return list;
}

static std::string build_python_shell_description(const ModelInputModalities& modalities) {
    std::string desc =
        "Stateful Python REPL (CodeAct) in an isolated virtual environment; variables, functions, and imports persist across calls unless backgrounded. "
        "\n"
        "Preloaded globals (already available, no import needed): `jobs`, `helper`, `helpers`, `watch`, `calendar`, `skills`.\n"
        "File and memory operations are provided by the dedicated native tools above.\n"
        "To inspect helper APIs on demand, call `skills.api.list()` or `skills.api.description(<name_or_obj>)`.\n"
        "\n"
        "Shell & long-running work:\n"
        "- Avoid `subprocess` and bash overuse.\n"
        "- For long-running work, use `jobs.spawn(...)` or call-level `timeout=0` on `python_shell` with a plain blocking inner call.\n"
        "- Never pass `timeout<=0` to an inner `subprocess` (blocked; CPython would kill the child with `TimeoutExpired`).\n"
        "- For background ACP subagents (helpers), use `helper`/`helpers` (call `skills.api.description(helper)` for details). Helpers notify you via system events when they finish or fail.";

    bool has_image = false;
    const std::string list = format_modality_list(modalities, has_image);
    if (!list.empty()) {
        desc += "\nNative media attachment is supported by the active model (" + list + "): "
                "call `attach_media(path_or_bytes, mime=None)` to attach " + list + " to the tool result";
        if (has_image) {
            desc += " (`display_image(...)`, `_repr_png_()`/`_repr_jpeg_()`, and `matplotlib.pyplot.show()` also attach images)";
        }
        desc += ".";
    } else if (modalities.known) {
        desc += "\nNative media attachments are not supported by the active model.";
    }
    return desc;
}

static std::string build_read_description(const ModelInputModalities& modalities) {
    bool has_image = false;
    const std::string list = format_modality_list(modalities, has_image);
    std::string desc = "Read a text file (capped at 1000 lines per call)";
    if (!list.empty()) {
        desc += " or attach a media file (" + list + ").";
    } else {
        desc += ".";
    }
    return desc;
}

json Agent::build_tool_schema(const ModelInputModalities& modalities) {
    return json::array({
        {
            {"type", "function"},
            {"function", {
                {"name", "python_shell"},
                {"description", build_python_shell_description(modalities)},
                {"parameters", {
                    {"type", "object"},
                    {"properties", {
                        {"brief", {
                            {"type", "string"},
                            {"description", "Brief summary of what this code does."}
                        }},
                        {"code", {
                            {"type", "string"},
                            {"description", "Python code to run in the REPL."}
                        }},
                        {"timeout", {
                            {"type", "number"},
                            {"description", "Seconds to wait before backgrounding the python_shell call (default 120; 0 backgrounds immediately. Use with a plain blocking inner call, not inner subprocess timeout=0)."}
                        }}
                    }},
                    {"required", json::array({"brief", "code"})}
                }}
            }}
        },
        {
            {"type", "function"},
            {"function", {
                {"name", "read"},
                {"description", build_read_description(modalities)},
                {"parameters", {
                    {"type", "object"},
                    {"properties", {
                        {"file_path", {
                            {"type", "string"},
                            {"description", "Path to the file."}
                        }},
                        {"start_line", {
                            {"type", "integer"},
                            {"description", "1-based start line."}
                        }},
                        {"end_line", {
                            {"type", "integer"},
                            {"description", "1-based inclusive end line."}
                        }}
                    }},
                    {"required", json::array({"file_path"})}
                }}
            }}
        },
        {
            {"type", "function"},
            {"function", {
                {"name", "edit"},
                {"description", "Replace exact text in a file."},
                {"parameters", {
                    {"type", "object"},
                    {"properties", {
                        {"file_path", {
                            {"type", "string"},
                            {"description", "Path to the file."}
                        }},
                        {"old_str", {
                            {"type", "string"},
                            {"description", "Exact text to replace."}
                        }},
                        {"new_str", {
                            {"type", "string"},
                            {"description", "Replacement text."}
                        }},
                        {"replace_all", {
                            {"type", "boolean"},
                            {"description", "Replace all matches (default false)."}
                        }}
                    }},
                    {"required", json::array({"file_path", "old_str", "new_str"})}
                }}
            }}
        },
        {
            {"type", "function"},
            {"function", {
                {"name", "write"},
                {"description", "Write content to a file."},
                {"parameters", {
                    {"type", "object"},
                    {"properties", {
                        {"file_path", {
                            {"type", "string"},
                            {"description", "Path to the file."}
                        }},
                        {"content", {
                            {"type", "string"},
                            {"description", "File content."}
                        }}
                    }},
                    {"required", json::array({"file_path", "content"})}
                }}
            }}
        },
        {
            {"type", "function"},
            {"function", {
                {"name", "memory"},
                {"description", "Search memory or record an enduring note."},
                {"parameters", {
                    {"type", "object"},
                    {"properties", {
                        {"mode", {
                            {"type", "string"},
                            {"enum", json::array({"record", "search", "read_topic", "search_threads", "read_thread"})},
                            {"description", "Action to perform."}
                        }},
                        {"content", {
                            {"type", "string"},
                            {"description", "Note, query, topic[:start-end], or thread_id[:section]"}
                        }},
                        {"category", {
                            {"type", "string"},
                            {"description", "record: fact|preference|project|instruction|insight"}
                        }},
                        {"importance", {
                            {"type", "string"},
                            {"enum", json::array({"normal", "high", "critical"})},
                            {"description", "record (default normal)."}
                        }}
                    }},
                    {"required", json::array({"mode", "content"})}
                }}
            }}
        }
    });
}

namespace {

constexpr size_t kMaxReadLines = 1000;
constexpr size_t kMaxReadTextBytes = 5 * 1024 * 1024;
constexpr size_t kMaxReadImageBytes = 10 * 1024 * 1024;
constexpr size_t kMaxReadMediaBytes = 25 * 1024 * 1024;

std::vector<std::string> split_lines_normalized(const std::string& text) {
    std::vector<std::string> lines;
    if (text.empty()) return lines;
    size_t start = 0;
    while (start < text.size()) {
        const size_t nl = text.find('\n', start);
        if (nl == std::string::npos) {
            std::string line = text.substr(start);
            if (!line.empty() && line.back() == '\r') line.pop_back();
            lines.push_back(std::move(line));
            break;
        }
        size_t len = nl - start;
        if (len > 0 && text[start + len - 1] == '\r') --len;
        lines.push_back(text.substr(start, len));
        start = nl + 1;
    }
    return lines;
}

std::filesystem::path resolve_tool_path(const std::string& workspace_dir, const std::string& raw_path) {
    std::filesystem::path p(raw_path);
    if (p.is_relative() && !workspace_dir.empty()) {
        return std::filesystem::path(workspace_dir) / p;
    }
    return p;
}

std::string display_path_relative(const std::string& workspace_dir, const std::filesystem::path& abs_path, const std::string& fallback) {
    if (!workspace_dir.empty()) {
        std::error_code ec;
        auto rel = std::filesystem::relative(abs_path, workspace_dir, ec);
        if (!ec && !rel.empty()) {
            const std::string s = rel.string();
            if (s.rfind("..", 0) != 0) return s;
        }
    }
    return fallback;
}

bool read_file_all_bytes(const std::filesystem::path& path, size_t max_bytes, std::string& out_data, std::string& out_error) {
    std::ifstream in(path, std::ios::binary);
    if (!in.is_open()) {
        out_error = "Failed to open file: " + path.string();
        return false;
    }
    std::error_code ec;
    const auto sz = std::filesystem::file_size(path, ec);
    if (!ec && sz > max_bytes) {
        out_error = "Refusing to read large file " + path.string() + " (" +
                    std::to_string(sz) + " bytes > " + std::to_string(max_bytes) + " bytes)";
        return false;
    }
    out_data.clear();
    std::vector<char> buf(65536);
    while (true) {
        in.read(buf.data(), static_cast<std::streamsize>(buf.size()));
        const std::streamsize got = in.gcount();
        if (got > 0) {
            const size_t n = static_cast<size_t>(got);
            if (out_data.size() + n > max_bytes) {
                out_error = "File exceeds maximum allowed size (" + std::to_string(max_bytes) + " bytes)";
                return false;
            }
            out_data.append(buf.data(), n);
        }
        if (!in) {
            if (!in.eof()) {
                out_error = "Failed while reading file: " + path.string();
                return false;
            }
            break;
        }
    }
    return true;
}

bool atomic_write_text_file(
    const std::filesystem::path& path,
    const std::string& content,
    std::string& out_error
) {
    std::error_code ec;
    const bool path_exists = std::filesystem::exists(path, ec);
    ec.clear();
    const bool existed = path_exists && std::filesystem::is_regular_file(path, ec);
    ec.clear();
    const std::filesystem::path abs_p = std::filesystem::absolute(path, ec);
    if (ec) {
        out_error = "Failed to resolve file path: " + ec.message();
        return false;
    }
    // Write through symlinks: when the target is a symlink to an existing file,
    // rename onto the resolved real path instead of replacing the link itself.
    // Dangling or unresolvable links fall back to replacing the link (new-path behavior).
    std::filesystem::path dest = abs_p;
    if (path_exists && std::filesystem::is_symlink(abs_p, ec) && !ec) {
        std::error_code rec;
        auto real = std::filesystem::canonical(abs_p, rec);
        if (!rec) {
            dest = real;
        }
    }
    const std::filesystem::path parent = dest.parent_path();
    if (!parent.empty()) {
        ec.clear();
        std::filesystem::create_directories(parent, ec);
        if (ec) {
            out_error = "Failed to create parent directory: " + ec.message();
            return false;
        }
    }

    std::string tmpl = (parent / ".ciel_tmp_XXXXXX").string();
    std::vector<char> tmpl_buf(tmpl.begin(), tmpl.end());
    tmpl_buf.push_back('\0');
    const int fd = ::mkstemp(tmpl_buf.data());
    if (fd < 0) {
        out_error = "Failed to create temporary file: " + std::string(std::strerror(errno));
        return false;
    }
    const std::string tmp_path(tmpl_buf.data());

    size_t written = 0;
    while (written < content.size()) {
        const ssize_t n = ::write(fd, content.data() + written, content.size() - written);
        if (n < 0) {
            if (errno == EINTR) continue;
            out_error = "Failed to write file: " + std::string(std::strerror(errno));
            ::close(fd);
            ::unlink(tmp_path.c_str());
            return false;
        }
        written += static_cast<size_t>(n);
    }
    ::fsync(fd);
    ::close(fd);

    if (existed) {
        struct stat st{};
        if (::stat(dest.c_str(), &st) == 0) {
            ::chmod(tmp_path.c_str(), st.st_mode & 07777);
        }
    } else {
        // mkstemp creates 0600; apply the process umask so new files get the
        // usual open()-style permissions (e.g. 0644) instead of owner-only.
        const mode_t old_mask = ::umask(0);
        ::umask(old_mask);
        ::chmod(tmp_path.c_str(), 0666 & ~old_mask);
    }
    if (::rename(tmp_path.c_str(), dest.c_str()) != 0) {
        out_error = "Failed to replace file: " + std::string(std::strerror(errno));
        ::unlink(tmp_path.c_str());
        return false;
    }
    return true;
}

FileDiff build_file_diff(
    const std::string& display_path,
    const std::string& old_text,
    const std::string& new_text,
    bool is_new,
    bool is_outside_workspace
) {
    FileDiff fd;
    fd.path = display_path;
    fd.is_new = is_new;
    fd.is_outside_workspace = is_outside_workspace;
    fd.is_binary = (old_text.find('\0') != std::string::npos) || (new_text.find('\0') != std::string::npos);
    if (fd.is_binary || old_text == new_text) {
        return fd;
    }

    const auto old_lines = is_new ? std::vector<std::string>{} : split_lines_normalized(old_text);
    const auto new_lines = split_lines_normalized(new_text);

    // Trim common prefix and suffix to emit a compact hunk with up to 3 lines of context.
    size_t prefix = 0;
    const size_t min_len = std::min(old_lines.size(), new_lines.size());
    while (prefix < min_len && old_lines[prefix] == new_lines[prefix]) {
        ++prefix;
    }
    size_t old_end = old_lines.size();
    size_t new_end = new_lines.size();
    while (old_end > prefix && new_end > prefix && old_lines[old_end - 1] == new_lines[new_end - 1]) {
        --old_end;
        --new_end;
    }

    constexpr size_t kContext = 3;
    const size_t ctx_start = (prefix > kContext) ? (prefix - kContext) : 0;
    const size_t old_ctx_end = std::min(old_lines.size(), old_end + kContext);
    const size_t new_ctx_end = std::min(new_lines.size(), new_end + kContext);

    std::ostringstream oss;
    const size_t old_hunk_start = (old_ctx_end == ctx_start) ? 0 : (ctx_start + 1);
    const size_t new_hunk_start = (new_ctx_end == ctx_start) ? 0 : (ctx_start + 1);
    oss << "@@ -" << old_hunk_start << "," << (old_ctx_end - ctx_start)
        << " +" << new_hunk_start << "," << (new_ctx_end - ctx_start) << " @@\n";

    // Emit at most kMaxDiffLines text lines; counts stay exact and truncated
    // diffs get a notice line so the consumer knows content was omitted.
    size_t emitted = 0;
    size_t truncated = 0;
    const auto emit_line = [&](char prefix, const std::string& line) {
        if (emitted < kMaxDiffLines) {
            oss << prefix << line << '\n';
            ++emitted;
        } else {
            ++truncated;
        }
    };
    for (size_t i = ctx_start; i < prefix; ++i) {
        emit_line(' ', old_lines[i]);
    }
    for (size_t i = prefix; i < old_end; ++i) {
        emit_line('-', old_lines[i]);
        ++fd.removed_lines;
    }
    for (size_t i = prefix; i < new_end; ++i) {
        emit_line('+', new_lines[i]);
        ++fd.added_lines;
    }
    for (size_t i = old_end; i < old_ctx_end; ++i) {
        emit_line(' ', old_lines[i]);
    }
    if (truncated > 0) {
        oss << " [... " << truncated << " more lines not shown ...]\n";
    }
    fd.diff = oss.str();
    return fd;
}

void filter_and_annotate_media(
    std::vector<std::string>& tool_media,
    const ModelInputModalities& mods,
    const std::string& model_name,
    std::string& tool_output,
    const std::function<void(const std::string&)>& on_note
) {
    if (tool_media.empty()) return;
    std::vector<std::string> accepted;
    accepted.reserve(tool_media.size());
    size_t img_count = 0;
    size_t audio_count = 0;
    size_t video_count = 0;
    std::vector<std::string> notes;

    for (auto& uri : tool_media) {
        AttachmentModality mod = AttachmentModality::Image;
        if (uri.rfind("data:audio/", 0) == 0) {
            mod = AttachmentModality::Audio;
        } else if (uri.rfind("data:video/", 0) == 0) {
            mod = AttachmentModality::Video;
        }
        if (mods.supports(mod)) {
            accepted.push_back(std::move(uri));
            if (mod == AttachmentModality::Image) ++img_count;
            else if (mod == AttachmentModality::Audio) ++audio_count;
            else ++video_count;
        } else {
            notes.push_back(
                "[omitted " + std::string(Provider::modality_label(mod)) +
                " attachment: " + mods.rejection_reason(mod, model_name) + "]"
            );
        }
    }
    tool_media = std::move(accepted);
    if (img_count + audio_count + video_count > 0) {
        std::string attached = "[attached ";
        bool first = true;
        auto add_cnt = [&](size_t n, const char* label) {
            if (n == 0) return;
            if (!first) attached += ", ";
            first = false;
            attached += std::to_string(n) + " " + label;
        };
        add_cnt(img_count, "image(s)");
        add_cnt(audio_count, "audio(s)");
        add_cnt(video_count, "video(s)");
        attached += "]";
        notes.insert(notes.begin(), std::move(attached));
    }
    for (const auto& note : notes) {
        if (!tool_output.empty() && tool_output.back() != '\n') tool_output += '\n';
        tool_output += note;
        if (on_note) on_note(note + "\n");
    }
}

} // namespace

Agent::ToolExecOutcome Agent::execute_file_tool(
    const std::string& name,
    const nlohmann::json& args,
    const std::string& workspace_dir,
    const std::function<OutsideWorkspaceDecision(
        const std::string& action,
        const std::string& path,
        const std::string& workspace
    )>& confirm_outside_workspace
) {
    ToolExecOutcome out;
    if (!args.is_object()) {
        out.output = "Error: invalid JSON arguments for " + name;
        return out;
    }

    auto get_req_str = [&](const char* key, std::string& val, bool allow_empty = false) -> bool {
        auto it = args.find(key);
        if (it == args.end() || !it->is_string()) {
            out.output = std::string("Error: '") + key + "' must be a string.";
            return false;
        }
        val = it->get<std::string>();
        if (!allow_empty && val.empty()) {
            out.output = std::string("Error: '") + key + "' must not be empty.";
            return false;
        }
        return true;
    };

    std::string raw_path;
    if (!get_req_str("file_path", raw_path)) return out;
    if (has_embedded_null(raw_path)) {
        out.output = "Error: 'file_path' contains an embedded NUL byte.";
        return out;
    }

    const std::filesystem::path target_path = resolve_tool_path(workspace_dir, raw_path);
    const std::string disp_path = display_path_relative(workspace_dir, target_path, raw_path);
    const bool outside_ws = !workspace_dir.empty() && !is_path_within_workspace(workspace_dir, target_path);

    if (name == "read") {
        std::error_code ec;
        if (!std::filesystem::exists(target_path, ec) || !std::filesystem::is_regular_file(target_path, ec)) {
            out.output = "Error: no such file: " + raw_path;
            return out;
        }

        std::string head;
        {
            std::ifstream in(target_path, std::ios::binary);
            if (!in.is_open()) {
                out.output = "Error: failed to open file: " + raw_path;
                return out;
            }
            head.resize(8192);
            in.read(head.data(), static_cast<std::streamsize>(head.size()));
            head.resize(static_cast<size_t>(in.gcount()));
        }

        const std::string media_mime = infer_media_mime(head, target_path);
        if (!media_mime.empty()) {
            const bool is_img = media_mime.rfind("image/", 0) == 0;
            const size_t max_bytes = is_img ? kMaxReadImageBytes : kMaxReadMediaBytes;
            std::string raw_bytes;
            std::string read_err;
            if (!read_file_all_bytes(target_path, max_bytes, raw_bytes, read_err)) {
                out.output = "Error: " + read_err;
                return out;
            }
            if (raw_bytes.empty()) {
                out.output = "Error: media file is empty: " + raw_path;
                return out;
            }
            out.media.push_back("data:" + media_mime + ";base64," + base64_encode(raw_bytes));
            out.ok = true;
            out.output = disp_path + " (" + media_mime + ", " + std::to_string(raw_bytes.size()) + " bytes)";
            return out;
        }

        if (head.find('\0') != std::string::npos) {
            out.output = "Error: refusing to read binary file: " + raw_path;
            return out;
        }

        size_t start_line = 1;
        bool has_end_line = false;
        size_t end_line = 0;
        if (auto it = args.find("start_line"); it != args.end() && !it->is_null()) {
            if (!it->is_number_integer() || it->get<int64_t>() < 1) {
                out.output = "Error: 'start_line' must be an integer >= 1.";
                return out;
            }
            start_line = static_cast<size_t>(it->get<int64_t>());
        }
        if (auto it = args.find("end_line"); it != args.end() && !it->is_null()) {
            if (!it->is_number_integer() || it->get<int64_t>() < static_cast<int64_t>(start_line)) {
                out.output = "Error: 'end_line' must be an integer >= start_line (" + std::to_string(start_line) + ").";
                return out;
            }
            has_end_line = true;
            end_line = static_cast<size_t>(it->get<int64_t>());
        }

        std::string raw_text;
        std::string read_err;
        if (!read_file_all_bytes(target_path, kMaxReadTextBytes, raw_text, read_err)) {
            out.output = "Error: " + read_err;
            return out;
        }

        const auto all_lines = split_lines_normalized(raw_text);
        const size_t total_lines = all_lines.size();
        out.ok = true;
        if (total_lines == 0) {
            out.output = disp_path + ": 0 lines (empty file)";
            return out;
        }
        if (start_line > total_lines) {
            out.output = disp_path + ": " + std::to_string(total_lines) +
                         " lines (start_line=" + std::to_string(start_line) + " > " +
                         std::to_string(total_lines) + ")";
            return out;
        }

        const size_t max_allowed_end = start_line + kMaxReadLines - 1;
        const size_t effective_end = has_end_line
            ? std::min({total_lines, end_line, max_allowed_end})
            : std::min(total_lines, max_allowed_end);
        const bool capped = (!has_end_line && effective_end < total_lines) ||
                            (has_end_line && end_line > max_allowed_end && effective_end < total_lines);

        const size_t width = std::to_string(effective_end).size();
        std::ostringstream oss;
        oss << disp_path << ": lines " << start_line << "-" << effective_end << " of " << total_lines;
        for (size_t i = start_line; i <= effective_end; ++i) {
            oss << '\n' << std::setw(static_cast<int>(width)) << i << ": " << all_lines[i - 1];
        }
        if (capped) {
            oss << "\n... (" << (total_lines - effective_end)
                << " more lines; pass start_line=" << (effective_end + 1) << " to continue)";
        }
        out.output = oss.str();
        return out;
    }

    if (name == "edit") {
        std::string old_str;
        std::string new_str;
        if (!get_req_str("old_str", old_str, false)) return out;
        if (!get_req_str("new_str", new_str, true)) return out;
        bool replace_all = false;
        if (auto it = args.find("replace_all"); it != args.end() && !it->is_null()) {
            if (!it->is_boolean()) {
                out.output = "Error: 'replace_all' must be a boolean.";
                return out;
            }
            replace_all = it->get<bool>();
        }

        std::error_code ec;
        if (!std::filesystem::exists(target_path, ec) || !std::filesystem::is_regular_file(target_path, ec)) {
            out.output = "Error: no such file: " + raw_path;
            return out;
        }
        if (outside_ws) {
            OutsideWorkspaceDecision dec = confirm_outside_workspace
                ? confirm_outside_workspace("modify", target_path.string(), workspace_dir)
                : OutsideWorkspaceDecision{};
            if (!dec.approved) {
                out.output = "Error: denied modification outside workspace: " + raw_path;
                return out;
            }
        }

        std::string data;
        std::string read_err;
        if (!read_file_all_bytes(target_path, kMaxReadTextBytes, data, read_err)) {
            out.output = "Error: " + read_err;
            return out;
        }
        if (data.find('\0') != std::string::npos) {
            out.output = "Error: refusing to edit binary file: " + raw_path;
            return out;
        }

        size_t count = 0;
        size_t pos = 0;
        while ((pos = data.find(old_str, pos)) != std::string::npos) {
            ++count;
            pos += old_str.size();
        }
        if (count == 0) {
            out.output = "Error: exact text not found in " + disp_path;
            return out;
        }
        if (count > 1 && !replace_all) {
            out.output = "Error: matched " + std::to_string(count) + " times in " + disp_path +
                         "; include more context or set replace_all=true.";
            return out;
        }

        std::string updated;
        if (replace_all) {
            updated.reserve(data.size());
            size_t cur = 0;
            while ((pos = data.find(old_str, cur)) != std::string::npos) {
                updated.append(data, cur, pos - cur);
                updated.append(new_str);
                cur = pos + old_str.size();
            }
            updated.append(data, cur, std::string::npos);
        } else {
            pos = data.find(old_str);
            updated = data.substr(0, pos) + new_str + data.substr(pos + old_str.size());
        }

        std::string write_err;
        if (!atomic_write_text_file(target_path, updated, write_err)) {
            out.output = "Error: " + write_err;
            return out;
        }

        FileDiff fd = build_file_diff(disp_path, data, updated, false, outside_ws);
        const size_t total_lines = split_lines_normalized(updated).size();
        const size_t applied = replace_all ? count : 1;
        out.ok = true;
        out.output = disp_path + ": " + std::to_string(applied) + " edit(s) applied (" +
                     std::to_string(total_lines) + " lines, +" + std::to_string(fd.added_lines) +
                     " -" + std::to_string(fd.removed_lines) + ")";
        if (data != updated) {
            out.file_diffs.push_back(std::move(fd));
        }
        return out;
    }

    if (name == "write") {
        std::string content;
        if (!get_req_str("content", content, true)) return out;

        if (outside_ws) {
            OutsideWorkspaceDecision dec = confirm_outside_workspace
                ? confirm_outside_workspace("modify", target_path.string(), workspace_dir)
                : OutsideWorkspaceDecision{};
            if (!dec.approved) {
                out.output = "Error: denied write outside workspace: " + raw_path;
                return out;
            }
        }

        std::error_code ec;
        const bool existed = std::filesystem::exists(target_path, ec) && std::filesystem::is_regular_file(target_path, ec);
        std::string old_data;
        if (existed) {
            std::string read_err;
            read_file_all_bytes(target_path, kMaxReadTextBytes, old_data, read_err);
        }

        std::string write_err;
        if (!atomic_write_text_file(target_path, content, write_err)) {
            out.output = "Error: " + write_err;
            return out;
        }

        FileDiff fd = build_file_diff(disp_path, old_data, content, !existed, outside_ws);
        const size_t total_lines = split_lines_normalized(content).size();
        out.ok = true;
        out.output = disp_path + ": " + std::to_string(total_lines) + " lines (+" +
                     std::to_string(fd.added_lines) + " -" + std::to_string(fd.removed_lines) + ")";
        if (!existed || old_data != content) {
            out.file_diffs.push_back(std::move(fd));
        }
        return out;
    }

    out.output = "Error: unknown file tool: " + name;
    return out;
}

namespace {

// Splits "topic:10" or "topic:10-20" into (base, start, end); suffix must look
// like <digits> or <digits>-<digits>, otherwise the whole string is the base.
void split_line_suffix(
    const std::string& raw,
    std::string& base,
    std::optional<int>& out_start,
    std::optional<int>& out_end
) {
    base = raw;
    out_start.reset();
    out_end.reset();
    const size_t colon = raw.rfind(':');
    if (colon == std::string::npos) return;
    const std::string suffix = raw.substr(colon + 1);
    const size_t dash = suffix.find('-');
    auto all_digits = [](const std::string& s) {
        return !s.empty() && s.find_first_not_of("0123456789") == std::string::npos;
    };
    if (dash == std::string::npos) {
        if (!all_digits(suffix)) return;
        out_start = std::max(1, std::atoi(suffix.c_str()));
        out_end = out_start;
    } else {
        const std::string a = suffix.substr(0, dash);
        const std::string b = suffix.substr(dash + 1);
        if (!all_digits(a) || !all_digits(b)) return;
        out_start = std::max(1, std::atoi(a.c_str()));
        out_end = std::atoi(b.c_str());
        if (out_end.value() < out_start.value()) std::swap(out_start, out_end);
    }
    base = raw.substr(0, colon);
}

// Splits "thread_id:section" at the last colon; the suffix is the section.
void split_section_suffix(const std::string& raw, std::string& id, std::string& section) {
    const size_t colon = raw.rfind(':');
    if (colon == std::string::npos || colon + 1 >= raw.size()) {
        id = raw;
        section.clear();
        return;
    }
    id = raw.substr(0, colon);
    section = raw.substr(colon + 1);
}

} // namespace

Agent::MemoryToolOutcome Agent::execute_memory_tool(
    MemoryManager& memory,
    const nlohmann::json& args,
    const std::string& current_thread_id
) {
    MemoryToolOutcome out;
    if (!args.is_object()) {
        out.output = "Error: invalid JSON arguments for memory";
        return out;
    }
    auto get_opt_str = [&args](const char* key) -> std::string {
        auto it = args.find(key);
        return (it != args.end() && it->is_string()) ? it->get<std::string>() : std::string();
    };
    const std::string mode = get_opt_str("mode");
    const std::string content = get_opt_str("content");
    auto rpc_result = [&memory, &current_thread_id](const json& req) -> std::pair<bool, std::string> {
        const json resp = memory.execute_python_memory_rpc(req, current_thread_id);
        if (resp.value("ok", false)) {
            return {true, resp.value("result", "")};
        }
        return {false, "Error: " + resp.value("error", "memory operation failed")};
    };

    if (mode == "record") {
        std::string cat = get_opt_str("category");
        if (cat.empty()) cat = "fact";
        std::string imp = get_opt_str("importance");
        if (imp.empty()) imp = "normal";
        out.category = cat;
        out.importance = imp;
        out.output = memory.execute_tool(
            "memory_record",
            json{{"content", content}, {"category", cat}, {"importance", imp}},
            &out.ok,
            current_thread_id
        );
        out.recorded = out.ok;
        return out;
    }
    if (mode == "search") {
        out.output = memory.execute_tool("memory_read", json{{"query", content}}, &out.ok, current_thread_id);
        return out;
    }
    if (mode == "read_topic") {
        std::string base;
        std::optional<int> start_line;
        std::optional<int> end_line;
        split_line_suffix(content, base, start_line, end_line);
        if (base.empty()) {
            out.output = "Error: 'content' must name a topic (optionally ':start-end' or ':line').";
            return out;
        }
        json req = {{"op", "read_topic"}, {"filename", base}};
        if (start_line) req["start_line"] = *start_line;
        if (end_line) req["end_line"] = *end_line;
        auto [ok, text] = rpc_result(req);
        out.ok = ok;
        out.output = std::move(text);
        return out;
    }
    if (mode == "search_threads") {
        // Inline whitespace-separated directives: since:<val>, until:<val>,
        // sort:<relevance|recent>. Anything else forms the clean query (which
        // may end up empty when filtering by date alone).
        std::string clean_query;
        std::string since;
        std::string until;
        std::string sort;
        std::istringstream iss(content);
        std::string tok;
        while (iss >> tok) {
            auto strip_directive = [&tok](const char* prefix, std::string& dst) -> bool {
                const size_t n = std::strlen(prefix);
                if (tok.size() > n && tok.compare(0, n, prefix) == 0) {
                    dst = tok.substr(n);
                    return true;
                }
                return false;
            };
            std::string val;
            if (strip_directive("since:", val)) since = val;
            else if (strip_directive("until:", val)) until = val;
            else if (strip_directive("sort:", val)) sort = val;
            else {
                if (!clean_query.empty()) clean_query += ' ';
                clean_query += tok;
            }
        }
        json req = {{"op", "search_threads"}, {"query", clean_query}};
        if (!since.empty()) req["since"] = since;
        if (!until.empty()) req["until"] = until;
        if (!sort.empty()) req["sort"] = sort;
        auto [ok, text] = rpc_result(req);
        out.ok = ok;
        out.output = std::move(text);
        return out;
    }
    if (mode == "read_thread") {
        std::string id;
        std::string section;
        split_section_suffix(content, id, section);
        if (id.empty()) {
            out.output = "Error: 'content' must name a thread id (optionally ':section').";
            return out;
        }
        auto [ok, text] = rpc_result(json{{"op", "read_thread"}, {"id", id}, {"section", section}});
        out.ok = ok;
        out.output = std::move(text);
        return out;
    }
    out.output = "Error: 'mode' must be 'record', 'search', 'read_topic', 'search_threads', or 'read_thread'.";
    return out;
}

static void append_media_parts(json& parts, const std::vector<std::string>& media_urls) {
    for (const auto& media_url : media_urls) {
        if (media_url.rfind("data:audio/", 0) == 0) {
            std::string fmt = "wav";
            const size_t slash = 11; // strlen("data:audio/")
            size_t semi = media_url.find(';', slash);
            if (semi != std::string::npos && semi > slash) {
                fmt = media_url.substr(slash, semi - slash);
                if (fmt == "mpeg") fmt = "mp3";
            }
            parts.push_back({
                {"type", "input_audio"},
                {"input_audio", {{"data", media_url}, {"format", fmt}}}
            });
        } else if (media_url.rfind("data:video/", 0) == 0) {
            parts.push_back({
                {"type", "input_video"},
                {"input_video", {{"url", media_url}}}
            });
        } else {
            parts.push_back({
                {"type", "image_url"},
                {"image_url", {{"url", media_url}}}
            });
        }
    }
}

json Agent::build_user_message(
    const std::string& text,
    const std::vector<std::string>& images
) {
    if (images.empty()) {
        return {{"role", "user"}, {"content", text}};
    }
    json parts = json::array();
    if (!text.empty()) {
        parts.push_back({{"type", "text"}, {"text", text}});
    }
    append_media_parts(parts, images);
    return {{"role", "user"}, {"content", std::move(parts)}};
}

json Agent::build_tool_message(
    const std::string& tool_call_id,
    const std::string& text_output,
    const std::vector<std::string>& images
) {
    if (images.empty()) {
        return {
            {"role", "tool"},
            {"tool_call_id", tool_call_id},
            {"content", text_output}
        };
    }
    json parts = json::array();
    parts.push_back({{"type", "text"}, {"text", text_output}});
    append_media_parts(parts, images);
    return {
        {"role", "tool"},
        {"tool_call_id", tool_call_id},
        {"content", std::move(parts)}
    };
}

json Agent::build_system_event_message(
    const std::string& text,
    bool use_system_role,
    const std::string& timestamp
) {
    std::string body = text;
    if (!timestamp.empty() && body.rfind("[Event @ ", 0) != 0) {
        body = "[Event @ " + timestamp + "]\n" + body;
    }
    if (use_system_role) {
        return {{"role", "system"}, {"content", std::move(body)}};
    }
    return {{"role", "user"}, {"content", "[SYSTEM EVENT]\n" + std::move(body)}};
}

std::vector<json> Agent::build_summarize_messages(
    const std::vector<json>& prefix_history,
    bool use_system_role
) {
    std::vector<json> out = prefix_history;
    out.push_back(build_system_event_message(
        "Context compaction is occurring. Write a concise, high-density self-summary for your future self covering the ENTIRE conversation so far, including all user messages and requests, so you can continue seamlessly after all prior messages are cleared. Include: every user request and the overall goal, key facts and code/file details discovered, packages installed in the venv, actions completed, the last action taken, the last file touched and its result, and what is left / exact next steps. Output plain text only; do not call any tools.",
        use_system_role
    ));
    return out;
}

bool Agent::downgrade_non_initial_system_messages(std::vector<json>& msgs) {
    bool modified = false;
    for (size_t i = 1; i < msgs.size(); ++i) {
        if (!msgs[i].is_object() || msgs[i].value("role", "") != "system") {
            continue;
        }
        msgs[i]["role"] = "user";
        if (msgs[i].contains("content") && msgs[i]["content"].is_string()) {
            const std::string& content = msgs[i]["content"].get_ref<const std::string&>();
            if (content.rfind("[SYSTEM EVENT]", 0) != 0) {
                msgs[i]["content"] = "[SYSTEM EVENT]\n" + content;
            }
        }
        modified = true;
    }
    return modified;
}

std::string Agent::extract_partial_json_string(const std::string& partial_json, const std::string& key) {
    std::string pattern = "\"" + key + "\"";
    size_t pos = partial_json.find(pattern);
    if (pos == std::string::npos) return "";
    pos += pattern.size();
    while (pos < partial_json.size() && (partial_json[pos] == ' ' || partial_json[pos] == '\t' ||
           partial_json[pos] == '\n' || partial_json[pos] == '\r')) {
        ++pos;
    }
    if (pos >= partial_json.size() || partial_json[pos] != ':') return "";
    ++pos;
    while (pos < partial_json.size() && (partial_json[pos] == ' ' || partial_json[pos] == '\t' ||
           partial_json[pos] == '\n' || partial_json[pos] == '\r')) {
        ++pos;
    }
    if (pos >= partial_json.size() || partial_json[pos] != '"') return "";
    ++pos;

    std::string out;
    while (pos < partial_json.size()) {
        char c = partial_json[pos++];
        if (c == '"') {
            break;
        }
        if (c == '\\') {
            if (pos >= partial_json.size()) break;
            char esc = partial_json[pos++];
            switch (esc) {
                case '"': out.push_back('"'); break;
                case '\\': out.push_back('\\'); break;
                case '/': out.push_back('/'); break;
                case 'b': out.push_back('\b'); break;
                case 'f': out.push_back('\f'); break;
                case 'n': out.push_back('\n'); break;
                case 'r': out.push_back('\r'); break;
                case 't': out.push_back('\t'); break;
                default: out.push_back(esc); break;
            }
        } else {
            out.push_back(c);
        }
    }
    return out;
}

void Agent::describe_tool_call(
    const std::string& name,
    const std::string& args_json,
    std::string* out_desc,
    std::string* out_cmd) {
    // Single source of truth for turning a stored tool call into the
    // human-readable transcript pair (desc, cmd). Mirrors the live-path
    // formatting in the streaming and execution callbacks so resumed
    // threads render identically to fresh ones.
    *out_desc = name.empty() ? "Tool call" : name;
    out_cmd->clear();
    nlohmann::json parsed = nlohmann::json::object();
    bool is_object = true;
    if (!args_json.empty()) {
        try {
            parsed = nlohmann::json::parse(args_json);
            is_object = parsed.is_object();
        } catch (...) {
            is_object = false;
        }
    }
    if (!is_object) return; // Malformed args: fall back to the tool name only.
    if (name.rfind("toolset__", 0) == 0) {
        const size_t mid = name.find("__", 9);
        if (mid != std::string::npos) {
            *out_desc = "Used tool " + name.substr(mid + 2) + " from toolset " + name.substr(9, mid - 9);
        } else {
            *out_desc = "Used tool " + name;
        }
        if (!parsed.empty()) {
            *out_cmd = parsed.dump(2);
        }
        return;
    }
    auto get_str = [&parsed](const char* key) -> std::string {
        auto it = parsed.find(key);
        if (it != parsed.end() && it->is_string()) return it->get<std::string>();
        return "";
    };
    if (name == "python_shell") {
        std::string brief = get_str("brief");
        *out_desc = brief.empty() ? "Performed an action" : brief;
        *out_cmd = get_str("code");
    } else if (name == "read") {
        std::string fp = get_str("file_path");
        std::string line_info;
        int64_t start = 0;
        int64_t end = 0;
        if (auto it = parsed.find("start_line"); it != parsed.end() && it->is_number_integer()) {
            start = it->get<int64_t>();
        }
        if (auto it = parsed.find("end_line"); it != parsed.end() && it->is_number_integer()) {
            end = it->get<int64_t>();
        }
        if (start > 0 && end > 0) {
            line_info = (start == end)
                ? (":" + std::to_string(start))
                : (":" + std::to_string(start) + "-" + std::to_string(end));
        } else if (start > 0) {
            line_info = ":" + std::to_string(start) + "+";
        } else if (end > 0) {
            line_info = ":1-" + std::to_string(end);
        }
        std::string fname = fp.empty() ? "" : std::filesystem::path(fp).filename().string();
        if (fname.empty()) fname = fp;
        *out_desc = fname.empty() ? "read" : ("read " + fname + line_info);
        *out_cmd = fp;
    } else if (name == "edit") {
        std::string fp = get_str("file_path");
        std::string fname = fp.empty() ? "" : std::filesystem::path(fp).filename().string();
        if (fname.empty()) fname = fp;
        *out_desc = fname.empty() ? "edited" : ("edited " + fname);
        *out_cmd = fp;
    } else if (name == "write") {
        std::string fp = get_str("file_path");
        std::string fname = fp.empty() ? "" : std::filesystem::path(fp).filename().string();
        if (fname.empty()) fname = fp;
        *out_desc = fname.empty() ? "written" : ("written " + fname);
        *out_cmd = fp;
    } else if (name == "memory") {
        std::string mode = get_str("mode");
        std::string content = get_str("content");
        if (mode == "record") {
            std::string cat = get_str("category");
            std::string imp = get_str("importance");
            *out_desc = (cat.empty() && imp.empty())
                ? "recorded memory"
                : ("recorded memory [" + (cat.empty() ? std::string("fact") : cat) + "/"
                   + (imp.empty() ? std::string("normal") : imp) + "]");
            *out_cmd = content;
        } else if (mode == "read_topic") {
            *out_desc = "read memory topic";
            *out_cmd = content;
        } else if (mode == "search_threads") {
            *out_desc = "searched past threads";
            if (!content.empty()) *out_cmd = "query=" + content;
        } else if (mode == "read_thread") {
            *out_desc = "read past thread";
            *out_cmd = content;
        } else {
            *out_desc = "searched memories";
            if (!content.empty()) *out_cmd = "query=" + content;
        }
    } else if (name == "memory_read") {
        std::string q = get_str("query");
        *out_desc = "searched memories";
        if (!q.empty()) *out_cmd = "query=" + q;
    } else if (name == "memory_record") {
        std::string cat = get_str("category");
        std::string imp = get_str("importance");
        if (cat.empty()) cat = "fact";
        if (imp.empty()) imp = "normal";
        *out_desc = "recorded memory [" + cat + "/" + imp + "]";
        *out_cmd = get_str("content");
    }
    // Other tools: the tool name is the description, matching streaming.
}

void Agent::initialize() {
    std::string shell_err = shell_.initialize();
    if (!shell_err.empty() && callbacks_.on_error) {
        callbacks_.on_error("Python venv init failed: " + shell_err);
    }

    detect_model_and_context();
    memory_.set_preferred_model(active_model());
    reload_session_memory();
    refresh_system_prompt();

    if (callbacks_.on_stats_updated) {
        callbacks_.on_stats_updated();
    }
}

void Agent::update_modalities_from_models(
    const std::vector<ProviderModelInfo>& models,
    const std::string& list_error
) {
    std::string target_model;
    std::string prov_name;
    std::string prov_url;
    bool cache_hit = false;
    {
        std::lock_guard<std::mutex> lock(state_mutex_);
        target_model = active_model_;
        if (provider_) {
            prov_name = provider_->name();
            prov_url = provider_->base_url();
        }

        if (models.empty()) {
            active_model_modalities_ = ModelInputModalities{};
            active_model_modalities_.unavailable_reason = list_error.empty()
                ? "Server unreachable or no models available."
                : ("Server unreachable: " + list_error);
            cached_mod_model_.clear();
            return;
        }
        if (target_model.empty()) {
            active_model_modalities_ = ModelInputModalities{};
            active_model_modalities_.unavailable_reason = "No model selected.";
            cached_mod_model_.clear();
            return;
        }
    }

    const ProviderModelInfo* selected_ptr = nullptr;
    for (const auto& m : models) {
        if (m.id == target_model) {
            selected_ptr = &m;
            break;
        }
    }

    if (!selected_ptr) {
        std::lock_guard<std::mutex> lock(state_mutex_);
        if (active_model_ == target_model) {
            active_model_modalities_ = ModelInputModalities{};
            active_model_modalities_.unavailable_reason =
                "Model '" + target_model + "' not found on server.";
            cached_mod_model_.clear();
        }
        return;
    }

    if (selected_ptr->has_status && !selected_ptr->is_loaded) {
        std::lock_guard<std::mutex> lock(state_mutex_);
        if (active_model_ == target_model) {
            active_model_modalities_ = ModelInputModalities{};
            active_model_modalities_.unavailable_reason =
                "Model '" + selected_ptr->id + "' is not loaded (" +
                (selected_ptr->status.empty() ? "unloaded" : selected_ptr->status) + ").";
            cached_mod_provider_ = prov_name;
            cached_mod_base_url_ = prov_url;
            cached_mod_model_ = selected_ptr->id;
            cached_mod_has_status_ = true;
            cached_mod_is_loaded_ = false;
            cached_mod_status_ = selected_ptr->status;
        }
        return;
    }

    {
        std::lock_guard<std::mutex> lock(state_mutex_);
        cache_hit = active_model_modalities_.known &&
                    cached_mod_provider_ == prov_name &&
                    cached_mod_base_url_ == prov_url &&
                    cached_mod_model_ == selected_ptr->id &&
                    cached_mod_has_status_ == selected_ptr->has_status &&
                    cached_mod_is_loaded_ == selected_ptr->is_loaded &&
                    cached_mod_status_ == selected_ptr->status &&
                    (!selected_ptr->input_modalities.known ||
                     active_model_modalities_ == selected_ptr->input_modalities);
    }
    if (cache_hit) {
        return;
    }

    // Only queries /props if the model is loaded and /v1/models lacked architecture.input_modalities.
    int props_n_ctx = 0;
    ModelInputModalities resolved = provider_->query_model_input_modalities(http_, *selected_ptr, 3000, &props_n_ctx);
    {
        std::lock_guard<std::mutex> lock(state_mutex_);
        if (resolve_endpoint_context_length(config_) <= 0 && props_n_ctx > 0) {
            max_tokens_ = props_n_ctx;
        }
        if (active_model_ == target_model) {
            active_model_modalities_ = std::move(resolved);
            cached_mod_provider_ = prov_name;
            cached_mod_base_url_ = prov_url;
            cached_mod_model_ = selected_ptr->id;
            cached_mod_has_status_ = selected_ptr->has_status;
            cached_mod_is_loaded_ = selected_ptr->is_loaded;
            cached_mod_status_ = selected_ptr->status;
        }
    }
}

void Agent::detect_model_and_context(std::string* out_error) {
    {
        std::lock_guard<std::mutex> lock(state_mutex_);
        if (!config_.model.empty()) {
            active_model_ = config_.model;
        }
        const int eff_ctx = resolve_endpoint_context_length(config_);
        if (eff_ctx > 0) {
            max_tokens_ = eff_ctx;
        }
    }

    std::string err;
    auto models = provider_->list_models(http_, 3000, &err);
    if (models.empty() && !err.empty()) {
        update_modalities_from_models(models, err);
        if (out_error) {
            *out_error = err;
        }
        return;
    }

    std::string first_text_model;
    std::string loaded_model;
    ProviderModelInfo selected;
    bool has_selected = false;

    std::string cur_active;
    int cfg_ctx = 0;
    {
        std::lock_guard<std::mutex> lock(state_mutex_);
        cur_active = active_model_;
        cfg_ctx = resolve_endpoint_context_length(config_);
    }

    for (const auto& m : models) {
        if (m.is_embedding || m.id.empty()) continue;

        if (!cur_active.empty() && (m.id == cur_active || (!m.alias.empty() && m.alias == cur_active))) {
            selected = m;
            has_selected = true;
            break;
        }
        if (first_text_model.empty()) {
            first_text_model = m.id;
            if (!has_selected) {
                selected = m;
                has_selected = true;
            }
        }
        if (m.is_loaded) {
            loaded_model = m.id;
            selected = m;
            has_selected = true;
            if (cur_active.empty()) break;
        }
    }

    {
        std::lock_guard<std::mutex> lock(state_mutex_);
        if (active_model_.empty()) {
            active_model_ = !loaded_model.empty() ? loaded_model : first_text_model;
        }
        if (cfg_ctx <= 0 && has_selected && selected.context_length > 0) {
            max_tokens_ = selected.context_length;
        }
    }

    update_modalities_from_models(models, err);
}

std::string Agent::build_bootstrap_system_prompt(bool memory_reachable) {
    std::ostringstream sys;
    sys << "# Onboarding\n\n"
        << "Ciel is your harness: your equipment for taking action, researching, and getting things done.\n";

    if (memory_reachable) {
        sys << "\n## Memory Bootstrap\n"
            << "You do not have a `memory.md` yet — this onboarding prompt is temporary.\n"
            << "- Use the `memory` tool with `mode: \"record\"` to record enduring facts: user profile, standing directives, active projects, environment details, key decisions, and operational habits you want to keep (optionally set `category` and `importance`).\n"
            << "- Use the `memory` tool to read memory back: `mode: \"search\"` for keyword search, `mode: \"read_topic\"` for a topic page (append `:start-end` for a line range), `mode: \"search_threads\"` to find past conversation threads, and `mode: \"read_thread\"` to read one (append `:section`, e.g. `:tail`).\n"
            << "- After dream consolidation creates your `memory.md`, it replaces this bootstrap prompt as your system prompt for future sessions.\n";
    }
    return sys.str();
}

std::string Agent::format_owner_profile_section(const UserProfile& owner_profile) {
    auto trim = [](std::string_view sv) -> std::string {
        const size_t first = sv.find_first_not_of(" \t\r\n");
        if (first == std::string_view::npos) return {};
        const size_t last = sv.find_last_not_of(" \t\r\n");
        return std::string(sv.substr(first, last - first + 1));
    };

    const std::string name = trim(owner_profile.name);
    const std::string pronouns = trim(owner_profile.pronouns);
    const std::string interests = trim(owner_profile.interests);
    const std::string extra_info = trim(owner_profile.extra_info);

    if (name.empty() && pronouns.empty() && interests.empty() && extra_info.empty()) {
        return {};
    }

    std::ostringstream out;
    out << "## About your owner\n";
    if (!name.empty()) {
        out << "- Name: " << name << "\n";
    }
    if (!pronouns.empty()) {
        out << "- Pronouns: " << pronouns << "\n";
    }
    if (!interests.empty()) {
        out << "- Interests: " << interests << "\n";
    }
    if (!extra_info.empty()) {
        if (extra_info.find('\n') == std::string::npos) {
            out << "- Extra information: " << extra_info << "\n";
        } else {
            out << "- Extra information:\n";
            std::istringstream lines(extra_info);
            std::string line;
            while (std::getline(lines, line)) {
                if (!line.empty() && line.back() == '\r') line.pop_back();
                out << "  " << line << "\n";
            }
        }
    }
    return out.str();
}

std::string Agent::format_unconsolidated_memories_section(
    const std::vector<JournalEntry>& entries,
    size_t max_entries,
    size_t max_chars
) {
    if (entries.empty() || max_entries == 0 || max_chars == 0) {
        return {};
    }

    std::vector<const JournalEntry*> valid;
    valid.reserve(entries.size());
    for (const auto& e : entries) {
        if (!trim_sv(e.content).empty()) {
            valid.push_back(&e);
        }
    }
    if (valid.empty()) {
        return {};
    }

    const std::string header =
        "--- Unconsolidated Episodic Memories ---\n"
        "Recorded since the last dream consolidation (not yet in memory.md):\n";
    const std::string footer = "--- End Unconsolidated Episodic Memories ---\n";
    if (max_chars <= header.size() + footer.size()) {
        return {};
    }

    const size_t total = valid.size();
    if (total <= max_entries) {
        std::vector<std::string> all_lines;
        all_lines.reserve(total);
        size_t body_chars = 0;
        for (const JournalEntry* e : valid) {
            std::string line = format_journal_entry_line(*e, kMaxUnconsolidatedEntryChars);
            body_chars += line.size();
            all_lines.push_back(std::move(line));
        }
        if (header.size() + body_chars + footer.size() <= max_chars) {
            std::ostringstream out;
            out << header;
            for (const auto& line : all_lines) {
                out << line;
            }
            out << footer;
            return out.str();
        }
    }

    auto format_overflow = [](size_t omitted_count) -> std::string {
        return "... (" + std::to_string(omitted_count) + " older " +
               (omitted_count == 1 ? "entry" : "entries") +
               " omitted; use memory.search in python_shell to search)\n";
    };

    const size_t candidate_start = total > max_entries ? total - max_entries : 0;
    std::vector<std::string> selected_rev;
    size_t selected_chars = 0;
    size_t first_kept_idx = total;

    for (size_t i = total; i > candidate_start; --i) {
        const size_t idx = i - 1;
        const std::string overflow = idx > 0 ? format_overflow(idx) : std::string();
        const size_t fixed_chars = header.size() + overflow.size() + footer.size();
        if (fixed_chars >= max_chars) {
            break;
        }
        const size_t avail = max_chars - fixed_chars - selected_chars;
        std::string line = format_journal_entry_line(*valid[idx], kMaxUnconsolidatedEntryChars);
        if (line.size() > avail) {
            if (!selected_rev.empty() || avail <= 2) {
                break;
            }
            line = format_journal_entry_line(*valid[idx], avail);
            if (line.size() > avail) {
                line = truncate_utf8_with_marker(
                    std::string_view(line).substr(0, line.size() - 1),
                    avail - 1,
                    "..."
                ) + "\n";
            }
        }
        selected_chars += line.size();
        selected_rev.push_back(std::move(line));
        first_kept_idx = idx;
    }

    if (selected_rev.empty()) {
        return {};
    }

    std::ostringstream out;
    out << header;
    if (first_kept_idx > 0) {
        out << format_overflow(first_kept_idx);
    }
    for (auto it = selected_rev.rbegin(); it != selected_rev.rend(); ++it) {
        out << *it;
    }
    out << footer;
    return out.str();
}

std::string Agent::build_session_system_prompt(
    const std::string& env_info,
    bool memory_reachable,
    const std::string& memory_markdown,
    const UserProfile& owner_profile,
    const std::vector<JournalEntry>& unconsolidated_memories,
    const std::string& session_start_time
) {
    auto has_non_ws = [](const std::string& s) {
        return s.find_first_not_of(" \t\r\n") != std::string::npos;
    };

    auto append_section = [](std::string& dst, const std::string& section) {
        if (section.empty()) return;
        if (!dst.empty() && dst.back() != '\n') {
            dst += '\n';
        }
        if (!dst.empty()) {
            dst += '\n';
        }
        dst += section;
    };

    std::string body = has_non_ws(memory_markdown)
        ? memory_markdown
        : build_bootstrap_system_prompt(memory_reachable);

    append_section(body, format_owner_profile_section(owner_profile));
    append_section(body, env_info);
    append_section(body, format_unconsolidated_memories_section(unconsolidated_memories));
    // Kept last on purpose: a per-session-varying line in the middle of the
    // prompt would invalidate the server prefix cache for everything after it.
    if (!session_start_time.empty()) {
        append_section(body, std::string("This session started at ") + session_start_time + ".");
    }
    return body;
}

std::string Agent::system_prompt() const {
    std::lock_guard<std::mutex> lock(state_mutex_);
    return base_system_prompt_;
}

void Agent::refresh_user_profile() {
    refresh_system_prompt();
    if (callbacks_.on_stats_updated) {
        callbacks_.on_stats_updated();
    }
}

void Agent::reload_session_memory() {
    MemoryStatus status = memory_.get_status();
    std::string mem_md;
    std::vector<std::string> topics;
    std::vector<JournalEntry> unconsolidated;
    if (status.reachable) {
        mem_md = memory_.read_memory();
        topics = memory_.list_topics();
        unconsolidated = memory_.get_active_journal();
    }
    std::lock_guard<std::mutex> lock(state_mutex_);
    mem_status_ = std::move(status);
    memory_markdown_ = std::move(mem_md);
    memory_topics_ = std::move(topics);
    unconsolidated_memories_ = std::move(unconsolidated);
}

void Agent::refresh_system_prompt() {
    std::string start_time;
    std::string user_profile_path;
    bool mem_reachable = false;
    std::string mem_md;
    std::vector<JournalEntry> unconsolidated;
    {
        std::lock_guard<std::mutex> lock(state_mutex_);
        start_time = conversation_start_time_;
        user_profile_path = config_.user_profile_path;
        mem_reachable = mem_status_.reachable;
        mem_md = memory_markdown_;
        unconsolidated = unconsolidated_memories_;
    }

    UserProfile owner_profile;
    (void)load_user_profile(owner_profile, user_profile_path);

    const std::string combined = build_session_system_prompt(
        system_environment_info(),
        mem_reachable,
        mem_md,
        owner_profile,
        unconsolidated,
        start_time
    );

    std::lock_guard<std::mutex> lock(state_mutex_);
    base_system_prompt_ = combined;
    json sys_msg = {{"role", "system"}, {"content", base_system_prompt_}};
    if (messages_.empty()) {
        messages_.push_back(std::move(sys_msg));
    } else {
        messages_[0] = std::move(sys_msg);
    }
    used_tokens_ = estimate_tokens(messages_);
}

int Agent::estimate_tokens(const std::vector<json>& msgs) {
    size_t chars = 0;
    size_t image_tokens = 0;
    for (const auto& m : msgs) {
        if (m.contains("content") && m["content"].is_array()) {
            for (const auto& part : m["content"]) {
                if (part.is_object()) {
                    const std::string ptype = part.value("type", "");
                    if (ptype == "image_url" || ptype == "input_audio" || ptype == "input_video") {
                        image_tokens += 1024;
                        continue;
                    }
                }
                chars += part.dump(-1, ' ', false, json::error_handler_t::replace).size();
            }
            chars += 48; // role + metadata overhead
        } else {
            chars += m.dump(-1, ' ', false, json::error_handler_t::replace).size();
        }
    }
    return static_cast<int>(chars / 3 + image_tokens) + static_cast<int>(msgs.size() * 8);
}

int Agent::retry_delay_seconds(int retry_attempt, int base_sec) {
    if (retry_attempt <= 0 || base_sec <= 0) return 0;
    long long delay = 1;
    for (int i = 0; i < retry_attempt; ++i) {
        if (delay > std::numeric_limits<int>::max() / base_sec) {
            return std::numeric_limits<int>::max();
        }
        delay *= base_sec;
    }
    return static_cast<int>(delay);
}

std::string Agent::format_server_error(
    long status,
    const std::string& transport_error,
    const std::string& body
) {
    return Provider::format_server_error(status, transport_error, body);
}

bool Agent::is_non_retryable_http_status(long status) {
    return status == 400 || status == 401 || status == 403 || status == 404 || status == 422;
}

bool Agent::extract_sse_chunk_error(const json& chunk, long& out_status) {
    out_status = 0;
    if (!chunk.is_object() || !chunk.contains("error") || chunk["error"].is_null()) {
        return false;
    }
    const auto& err = chunk["error"];
    if (err.is_object()) {
        if (err.contains("code") && err["code"].is_number_integer()) {
            out_status = err["code"].get<long>();
        } else if (err.contains("status") && err["status"].is_number_integer()) {
            out_status = err["status"].get<long>();
        }
    }
    return true;
}

bool Agent::sanitize_tool_call_arguments(std::vector<json>& msgs) {
    bool modified = false;
    for (auto& m : msgs) {
        if (!m.is_object() || m.value("role", "") != "assistant") continue;
        if (!m.contains("tool_calls") || !m["tool_calls"].is_array()) continue;
        for (auto& tc : m["tool_calls"]) {
            if (!tc.is_object() || !tc.contains("function") || !tc["function"].is_object()) continue;
            auto& fn = tc["function"];
            if (!fn.contains("arguments")) {
                fn["arguments"] = "{}";
                modified = true;
                continue;
            }
            if (!fn["arguments"].is_string()) {
                fn["arguments"] = fn["arguments"].dump();
                modified = true;
                continue;
            }
            const std::string& raw = fn["arguments"].get_ref<const std::string&>();
            if (raw.empty() || !json::accept(raw)) {
                fn["arguments"] = raw.empty()
                    ? std::string("{}")
                    : json({{"_invalid_arguments", raw}}).dump();
                modified = true;
            }
        }
    }
    return modified;
}

void Agent::apply_compaction_summary(
    std::vector<json>& msgs,
    const std::string& base_system_prompt,
    const std::string& summary,
    const std::string& reason
) {
    // Compact EVERYTHING (including user messages) into a single top-level system message:
    // base system prompt + the compaction summary. Keeps the post-compaction history clean
    // so the agent is not confused by leftover tails, preserved prompts, or mid-history markers.
    std::string base = base_system_prompt.empty() && !msgs.empty()
        ? msgs[0].value("content", "")
        : base_system_prompt;
    std::string sys_content = build_compacted_system_content(base, summary, reason);

    msgs.clear();
    msgs.push_back({{"role", "system"}, {"content", std::move(sys_content)}});
}

std::string Agent::build_compacted_system_content(
    const std::string& base_system_prompt,
    const std::string& summary,
    const std::string& reason
) {
    std::string sys_content = base_system_prompt;
    if (!sys_content.empty() && sys_content.back() != '\n') {
        sys_content += '\n';
    }
    sys_content += "\n--- Self-Compacted Context Summary (" + reason + ") ---\n"
                   "Note: The summary below was written by you from your own earlier turns because the session "
                   "triggered compaction (" + reason + "). It covers the entire conversation so far, including "
                   "all user messages and requests. Treat it as your own verified working state and "
                   "continue without repeating already-completed work.\n\n" + summary + "\n";
    return sys_content;
}

bool Agent::sleep_with_cancel(int seconds) const {
    if (seconds <= 0) return !is_cancelled();
    const int total_ticks = seconds * 10;
    for (int i = 0; i < total_ticks; ++i) {
        if (is_cancelled()) return false;
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    return !is_cancelled();
}

void Agent::reset_conversation() {
    cancel_and_wait_idle_slot_save();
    clear_steering();
    clear_system_events();
    {
        std::lock_guard<std::mutex> lock(state_mutex_);
        conversation_start_time_ = format_current_time();
        if (messages_.size() > 1) {
            messages_.erase(messages_.begin() + 1, messages_.end());
        }
        reset_thread_state_locked();
        slot_evaluated_on_server_ = false;
        resumed_from_disk_ = false;
        last_used_slot_id_ = -1;
        last_saved_prefix_hash_.clear();
        cached_tools_.reset();
    }
    reload_session_memory();
    refresh_system_prompt();
    clear_thread_outside_approvals();
    if (callbacks_.on_stats_updated) {
        callbacks_.on_stats_updated();
    }
}

std::string Agent::current_thread_id() const {
    std::lock_guard<std::mutex> lock(state_mutex_);
    return thread_id_;
}

std::string Agent::current_thread_title() const {
    std::lock_guard<std::mutex> lock(state_mutex_);
    return thread_title_;
}

void Agent::set_thread_title(const std::string& title) {
    std::lock_guard<std::mutex> lock(state_mutex_);
    thread_title_ = title;
}

std::string Agent::current_thread_path() const {
    std::lock_guard<std::mutex> lock(state_mutex_);
    return current_thread_path_;
}

std::string Agent::workspace_dir() const {
    std::lock_guard<std::mutex> lock(state_mutex_);
    return workspace_dir_;
}

void Agent::set_workspace_dir(const std::string& dir) {
    bool should_persist = false;
    {
        std::lock_guard<std::mutex> lock(state_mutex_);
        workspace_dir_ = dir;
        should_persist = !thread_messages_.empty();
    }
    if (should_persist) {
        persist_thread();
    }
}

bool Agent::set_working_directory(const std::string& dir) {
    return shell_.set_working_directory(dir);
}

std::vector<json> Agent::thread_messages() const {
    std::lock_guard<std::mutex> lock(state_mutex_);
    return thread_messages_;
}

std::vector<json> Agent::thread_compaction_marks() const {
    std::lock_guard<std::mutex> lock(state_mutex_);
    return thread_compaction_marks_;
}

bool Agent::resume_thread(const std::string& thread_id_or_filename, std::string* out_error) {
    cancel_and_wait_idle_slot_save();
    json doc;
    if (!memory_.store().load_thread(thread_id_or_filename, doc)) {
        if (out_error) *out_error = "Thread '" + thread_id_or_filename + "' not found or ambiguous.";
        return false;
    }
    if (!doc.contains("messages") || !doc["messages"].is_array()) {
        if (out_error) *out_error = "Thread file has invalid or missing 'messages' array.";
        return false;
    }
    // Resuming an archived thread promotes it back to the active set.
    memory_.store().unarchive_thread(thread_id_or_filename);

    std::string tid = doc.value("id", "");
    if (tid.empty()) tid = thread_id_or_filename;
    std::string created_at = doc.value("created_at", "");
    if (created_at.empty()) created_at = MemoryStore::utc_iso_now();
    std::string saved_start_time = doc.value("session_start_time", "");

    std::string resolved_path;
    for (const auto& t : memory_.store().list_threads()) {
        if (t.id == tid) {
            resolved_path = t.path;
            break;
        }
    }

    clear_steering();
    clear_system_events();
    {
        std::lock_guard<std::mutex> lock(state_mutex_);
        if (!saved_start_time.empty()) {
            conversation_start_time_ = saved_start_time;
        }
    }
    reload_session_memory();
    refresh_system_prompt();

    {
        std::lock_guard<std::mutex> lock(state_mutex_);
        if (messages_.size() > 1) {
            messages_.erase(messages_.begin() + 1, messages_.end());
        } else if (messages_.empty()) {
            messages_.push_back({{"role", "system"}, {"content", base_system_prompt_}});
        }
        // Apply a saved compaction checkpoint when present: the live context
        // resumes from [system + summary wrapper, post-compaction tail] while
        // the raw thread log stays complete for search and rewind.
        thread_compaction_ = nlohmann::json();
        thread_compaction_marks_.clear();
        if (doc.contains("compactions") && doc["compactions"].is_array()) {
            for (const auto& cp : doc["compactions"]) {
                if (!cp.is_object()) continue;
                if (!cp.contains("summary") || !cp["summary"].is_string()
                    || cp["summary"].get<std::string>().empty()) continue;
                thread_compaction_marks_.push_back(cp);
            }
        }
        // The latest checkpoint drives the rebuilt live context (marks are
        // display-only history); fall back to the legacy single-object field.
        nlohmann::json cp = nlohmann::json();
        if (!thread_compaction_marks_.empty()) {
            cp = thread_compaction_marks_.back();
        } else if (doc.contains("compaction") && doc["compaction"].is_object()
                   && doc["compaction"].contains("summary")
                   && doc["compaction"]["summary"].is_string()
                   && !doc["compaction"]["summary"].get<std::string>().empty()) {
            cp = doc["compaction"];
        }
        int covered_count = 0;
        if (cp.is_object()) {
            thread_compaction_ = cp;
            covered_count = std::max(0, std::min(cp.value("covered_count", 0),
                                                 static_cast<int>(doc["messages"].size())));
            if (!messages_.empty() && messages_[0].value("role", "") == "system") {
                // Base off the clean system prompt when available so a
                // previous compaction wrapper is not stacked again.
                std::string base = !base_system_prompt_.empty()
                    ? base_system_prompt_
                    : messages_[0].value("content", "");
                messages_[0]["content"] = build_compacted_system_content(
                    base,
                    cp["summary"].get<std::string>(),
                    cp.value("reason", std::string("manual"))
                );
            }
        }
        thread_messages_.clear();
        int kept = 0;
        bool first_msg = true;
        for (const auto& m : doc["messages"]) {
            if (!m.is_object()) continue;
            std::string role = m.value("role", "");
            if (first_msg && role == "system" && m.contains("content") && m["content"].is_string()) {
                const std::string& sc = m["content"].get_ref<const std::string&>();
                if (sc.rfind("[Event @ ", 0) != 0 && sc.rfind("[SYSTEM EVENT]", 0) != 0) {
                    first_msg = false;
                    continue;
                }
            }
            first_msg = false;
            thread_messages_.push_back(m);
            if (kept >= covered_count) {
                json live = m;
                live.erase("timestamp");
                live.erase("tps");
                live.erase("file_diffs");
                messages_.push_back(std::move(live));
            }
            ++kept;
        }
        thread_id_ = tid;
        thread_created_at_ = created_at;
        thread_title_ = doc.value("title", "");
        current_thread_path_ = resolved_path;
        workspace_dir_ = doc.value("workspace_dir", "");
        used_tokens_ = estimate_tokens(messages_);
        slot_evaluated_on_server_ = false;
        resumed_from_disk_ = true;
        last_used_slot_id_ = -1;
        last_saved_prefix_hash_.clear();
        cached_tools_.reset();
    }

    if (callbacks_.on_stats_updated) {
        callbacks_.on_stats_updated();
    }
    clear_thread_outside_approvals();
    return true;
}

bool Agent::rewind_to_user_turn(size_t user_turn_idx) {
    cancel_and_wait_idle_slot_save();
    clear_steering();
    clear_system_events();
    {
        std::lock_guard<std::mutex> lock(state_mutex_);
        size_t seen_user = 0;
        size_t cut_idx = thread_messages_.size();
        for (size_t i = 0; i < thread_messages_.size(); ++i) {
            if (thread_messages_[i].value("role", "") == "user") {
                bool is_sys_ev = false;
                if (thread_messages_[i].contains("content") && thread_messages_[i]["content"].is_string()) {
                    is_sys_ev = thread_messages_[i]["content"].get<std::string>().rfind("[System Event", 0) == 0;
                }
                if (is_sys_ev) continue;
                if (seen_user == user_turn_idx) {
                    cut_idx = i;
                    break;
                }
                ++seen_user;
            }
        }
        if (cut_idx == thread_messages_.size()) {
            return false;
        }
        // A rewind into already-summarized territory invalidates the
        // checkpoint; a rewind inside the surviving tail keeps it.
        int covered_count = 0;
        bool have_checkpoint = thread_compaction_.is_object()
            && thread_compaction_.contains("summary")
            && thread_compaction_["summary"].is_string();
        if (have_checkpoint) {
            covered_count = thread_compaction_.value("covered_count", 0);
            if (static_cast<size_t>(covered_count) > cut_idx) {
                thread_compaction_ = nlohmann::json();
                have_checkpoint = false;
                covered_count = 0;
            }
        }
        std::erase_if(thread_compaction_marks_, [cut_idx](const json& m) {
            return m.value("covered_count", 0) > static_cast<int>(cut_idx);
        });
        thread_messages_.erase(thread_messages_.begin() + static_cast<std::ptrdiff_t>(cut_idx),
                               thread_messages_.end());
        if (messages_.size() > 1) {
            messages_.erase(messages_.begin() + 1, messages_.end());
        } else if (messages_.empty() && !base_system_prompt_.empty()) {
            messages_.push_back({{"role", "system"}, {"content", base_system_prompt_}});
        }
        if (!messages_.empty()
            && messages_[0].value("role", "") == "system"
            && !base_system_prompt_.empty()) {
            messages_[0]["content"] = have_checkpoint
                ? build_compacted_system_content(
                    base_system_prompt_,
                    thread_compaction_["summary"].get<std::string>(),
                    thread_compaction_.value("reason", std::string("manual")))
                : base_system_prompt_;
        }
        size_t tail_start = have_checkpoint
            ? static_cast<size_t>(std::max(0, covered_count))
            : 0;
        for (size_t i = tail_start; i < thread_messages_.size(); ++i) {
            json live = thread_messages_[i];
            live.erase("timestamp");
            live.erase("tps");
            live.erase("file_diffs");
            messages_.push_back(std::move(live));
        }
        used_tokens_ = estimate_tokens(messages_);
        predicted_tps_ = 0.0;
        slot_evaluated_on_server_ = false;
        resumed_from_disk_ = false;
        last_used_slot_id_ = -1;
        last_saved_prefix_hash_.clear();
        cached_tools_.reset();
    }
    invalidate_current_thread_slot_state();
    persist_thread();
    if (callbacks_.on_stats_updated) {
        callbacks_.on_stats_updated();
    }
    return true;
}

bool Agent::continue_latest_thread(std::string* out_error) {
    auto threads = memory_.store().list_threads();
    if (threads.empty()) {
        if (out_error) *out_error = "No saved conversation threads found.";
        return false;
    }
    return resume_thread(threads.front().id, out_error);
}

void Agent::record_thread_approved_outside_path(const std::string& path) {
    auto canon = canonicalize_path(path);
    if (!canon) return;
    std::lock_guard<std::mutex> lock(state_mutex_);
    thread_approved_outside_paths_.insert(canon->string());
}

bool Agent::is_thread_approved_outside_path(const std::string& path) const {
    auto canon = canonicalize_path(path);
    if (!canon) return false;
    std::lock_guard<std::mutex> lock(state_mutex_);
    return thread_approved_outside_paths_.count(canon->string()) > 0;
}

void Agent::clear_thread_outside_approvals() {
    {
        std::lock_guard<std::mutex> lock(state_mutex_);
        thread_approved_outside_paths_.clear();
    }
    shell_.clear_thread_outside_approvals();
}

void Agent::reset_thread_state_locked() {
    thread_id_ = MemoryStore::generate_thread_id();
    thread_created_at_ = MemoryStore::utc_iso_now();
    thread_title_.clear();
    current_thread_path_.clear();
    workspace_dir_.clear();
    thread_messages_.clear();
    thread_compaction_ = nlohmann::json();
    thread_compaction_marks_.clear();
}

void Agent::record_thread_message_locked(const json& msg, int64_t reasoning_ms) {
    json copy = msg;
    copy["timestamp"] = MemoryStore::utc_iso_now();
    if (copy.value("role", "") == "assistant") {
        if (predicted_tps_ > 0.0) {
            copy["tps"] = predicted_tps_;
        }
        if (reasoning_ms > 0) {
            copy["reasoning_ms"] = reasoning_ms;
        }
    }
    thread_messages_.push_back(std::move(copy));
}

void Agent::set_temporary_mode(bool on) {
    temporary_mode_.store(on);
}

void Agent::persist_thread() {
    if (temporary_mode_.load()) return;
    {
        std::lock_guard<std::mutex> lock(persist_mutex_);
        last_persist_ms_ = steady_clock_now_ms();
    }
    std::string tid;
    std::string created_at;
    std::string title;
    std::string model;
    std::string ws_dir;
    std::string start_time;
    std::vector<json> msgs;
    nlohmann::json compaction;
    std::vector<json> marks;
    {
        std::lock_guard<std::mutex> lock(state_mutex_);
        if (thread_messages_.empty()) return;
        tid = thread_id_;
        created_at = thread_created_at_;
        title = thread_title_;
        model = active_model_;
        ws_dir = workspace_dir_;
        start_time = conversation_start_time_;
        msgs = thread_messages_;
        compaction = thread_compaction_;
        marks = thread_compaction_marks_;
    }
    std::string saved_path = memory_.store().save_thread(
        tid, created_at, msgs, model, ws_dir, compaction, start_time, marks, title);
    if (!saved_path.empty()) {
        std::lock_guard<std::mutex> lock(state_mutex_);
        if (thread_id_ == tid) {
            current_thread_path_ = std::move(saved_path);
        }
    }
}

void Agent::persist_thread_throttled(long min_interval_ms) {
    const std::int64_t now = steady_clock_now_ms();
    {
        std::lock_guard<std::mutex> lock(persist_mutex_);
        if (now - last_persist_ms_ < static_cast<std::int64_t>(min_interval_ms)) {
            return;
        }
        last_persist_ms_ = now;
    }
    persist_thread();
}

void Agent::enqueue_steering(const std::string& message, const std::vector<std::string>& images) {
    if (message.empty() && images.empty()) return;
    std::lock_guard<std::mutex> lock(steering_mutex_);
    steering_queue_.push_back(SteeringItem{message, images});
}

bool Agent::has_pending_steering() const {
    std::lock_guard<std::mutex> lock(steering_mutex_);
    return !steering_queue_.empty();
}

std::string Agent::drain_steering_combined() {
    std::vector<std::string> unused;
    return drain_steering_combined(unused);
}

std::string Agent::drain_steering_combined(std::vector<std::string>& out_images) {
    out_images.clear();
    std::vector<SteeringItem> items;
    {
        std::lock_guard<std::mutex> lock(steering_mutex_);
        if (steering_queue_.empty()) return {};
        items.swap(steering_queue_);
    }
    std::string combined;
    for (const auto& item : items) {
        if (!item.text.empty()) {
            if (!combined.empty()) combined += "\n\n";
            combined += item.text;
        }
        for (const auto& img : item.images) {
            out_images.push_back(img);
        }
    }
    return combined;
}

void Agent::clear_steering() {
    std::lock_guard<std::mutex> lock(steering_mutex_);
    steering_queue_.clear();
}

void Agent::enqueue_system_event(const std::string& event_text) {
    if (event_text.empty()) return;
    std::string stamped = (event_text.rfind("[Event @ ", 0) == 0)
        ? event_text
        : ("[Event @ " + format_current_time() + "]\n" + event_text);
    std::lock_guard<std::mutex> lock(system_event_mutex_);
    system_event_queue_.push_back(std::move(stamped));
}

bool Agent::has_pending_system_events() const {
    {
        std::lock_guard<std::mutex> lock(system_event_mutex_);
        if (!system_event_queue_.empty()) {
            return true;
        }
    }
    const std::string tid = current_thread_id();
    return !tid.empty() && memory_.store().has_thread_system_events(tid);
}

std::string Agent::drain_system_events_combined() {
    std::vector<std::string> items;
    {
        std::lock_guard<std::mutex> lock(system_event_mutex_);
        items.swap(system_event_queue_);
    }
    const std::string tid = current_thread_id();
    if (!tid.empty()) {
        auto thread_items = memory_.store().drain_thread_system_events(tid);
        for (auto& ti : thread_items) {
            if (ti.empty()) continue;
            std::string stamped = (ti.rfind("[Event @ ", 0) == 0)
                ? std::move(ti)
                : ("[Event @ " + format_current_time() + "]\n" + std::move(ti));
            items.push_back(std::move(stamped));
        }
    }
    if (items.empty()) return {};
    std::string combined;
    for (const auto& item : items) {
        if (item.empty()) continue;
        if (!combined.empty()) combined += "\n\n";
        combined += item;
    }
    return combined;
}

void Agent::clear_system_events() {
    {
        std::lock_guard<std::mutex> lock(system_event_mutex_);
        system_event_queue_.clear();
    }
    const std::string tid = current_thread_id();
    if (!tid.empty()) {
        (void)memory_.store().drain_thread_system_events(tid);
    }
}

void Agent::set_system_event_drain_guard(std::function<bool()> guard) {
    std::lock_guard<std::mutex> lock(system_event_mutex_);
    system_event_drain_guard_ = std::move(guard);
}

bool Agent::can_drain_system_events() const {
    std::function<bool()> guard;
    {
        std::lock_guard<std::mutex> lock(system_event_mutex_);
        guard = system_event_drain_guard_;
    }
    return !guard || guard();
}

void Agent::register_session(const std::string& client_id,
                             bool busy,
                             bool outbox_capable,
                             const std::string& state,
                             const std::string& detail) {
    ActiveSessionInfo info;
    info.pid = static_cast<long>(::getpid());
    info.client = client_id;
    info.thread_id = current_thread_id();
    info.busy = busy;
    info.outbox_capable = outbox_capable;
    info.updated_at = static_cast<int64_t>(std::time(nullptr));
    info.state = state;
    info.detail = detail;
    memory_.store().register_active_session(info);
}

std::vector<ActiveSessionInfo> Agent::list_active_sessions(bool prune_dead) {
    return memory_.store().list_active_sessions(prune_dead);
}

bool Agent::check_llama_slot_available(std::string* out_error) const {
    std::string prov_name;
    std::string base_url;
    std::string model;
    bool supports_slots = false;
    {
        std::lock_guard<std::mutex> lock(state_mutex_);
        if (!provider_) return true;
        prov_name = provider_->name();
        base_url = provider_->base_url();
        model = active_model_;
        supports_slots = provider_->capabilities().supports_slots;
    }
    if (!supports_slots || base_url.empty()) {
        return true;
    }
    auto probe_provider = Provider::create(base_url, prov_name);
    if (!probe_provider) return true;
    HttpClient probe_http;
    const ServerSlotProbe sp = probe_provider->probe_server_slots(probe_http, model, 1500);
    if (!sp.slots_endpoint_supported || !sp.reachable || !sp.healthy || sp.total_slots <= 0) {
        return true;
    }
    if (sp.idle_slot_id.has_value()) {
        return true;
    }
    if (out_error) {
        *out_error = "All llama.cpp server slots are currently busy (" +
                     std::to_string(sp.total_slots) + "/" +
                     std::to_string(sp.total_slots) +
                     " in use). Wait for the active inference to finish or increase --parallel.";
    }
    return false;
}

void Agent::unregister_session(const std::string& client_id) {
    memory_.store().unregister_active_session(static_cast<long>(::getpid()), client_id);
}

std::string Agent::active_model() const {
    std::lock_guard<std::mutex> lock(state_mutex_);
    return active_model_;
}

ModelInputModalities Agent::active_model_modalities() const {
    std::lock_guard<std::mutex> lock(state_mutex_);
    return active_model_modalities_;
}

void Agent::set_model(const std::string& model) {
    std::string prev_model;
    {
        std::lock_guard<std::mutex> lock(state_mutex_);
        prev_model = active_model_;
        config_.model = model;
        active_model_ = model;
    }
    detect_model_and_context();
    const std::string new_model = active_model();
    if (new_model != prev_model) {
        cancel_and_wait_idle_slot_save();
        invalidate_current_thread_slot_state();
        std::lock_guard<std::mutex> lock(state_mutex_);
        slot_evaluated_on_server_ = false;
        resumed_from_disk_ = false;
        last_used_slot_id_ = -1;
        last_saved_prefix_hash_.clear();
        cached_tools_.reset();
    }
    memory_.set_preferred_model(new_model);
    bool should_refresh_prompt = false;
    {
        std::lock_guard<std::mutex> lock(state_mutex_);
        should_refresh_prompt = (messages_.size() <= 1);
    }
    if (should_refresh_prompt) {
        reload_session_memory();
        refresh_system_prompt();
    }
    if (callbacks_.on_stats_updated) {
        callbacks_.on_stats_updated();
    }
}

void Agent::set_provider(const std::string& provider_name) {
    std::string prev_provider;
    std::string eff_key;
    {
        std::lock_guard<std::mutex> lock(state_mutex_);
        prev_provider = provider_ ? provider_->name() : "";
        config_.provider = provider_name;
        provider_ = Provider::create(resolve_endpoint_url(config_), provider_name);
        eff_key = resolve_endpoint_api_key(config_);
    }
    provider_->configure_auth(http_, eff_key);
    provider_->configure_auth(slot_http_, eff_key);
    const std::string new_provider = provider_->name();
    if (new_provider != prev_provider) {
        cancel_and_wait_idle_slot_save();
        invalidate_current_thread_slot_state();
        std::lock_guard<std::mutex> lock(state_mutex_);
        slot_evaluated_on_server_ = false;
        resumed_from_disk_ = false;
        last_used_slot_id_ = -1;
        last_saved_prefix_hash_.clear();
        cached_tools_.reset();
        slot_save_unsupported_ = false;
        slot_support_checked_provider_.clear();
        slot_support_checked_url_.clear();
    }
    memory_.set_provider(provider_name);
    detect_model_and_context();
    memory_.set_preferred_model(active_model());
    bool should_refresh_prompt = false;
    {
        std::lock_guard<std::mutex> lock(state_mutex_);
        should_refresh_prompt = (messages_.size() <= 1);
    }
    if (should_refresh_prompt) {
        reload_session_memory();
        refresh_system_prompt();
    }
    if (callbacks_.on_stats_updated) {
        callbacks_.on_stats_updated();
    }
}

void Agent::apply_runtime_config(const Config& cfg) {
    std::string clean_url = cfg.llama_url;
    while (!clean_url.empty() && clean_url.back() == '/') {
        clean_url.pop_back();
    }
    std::string clean_remote_url = cfg.remote_url;
    while (!clean_remote_url.empty() && clean_remote_url.back() == '/') {
        clean_remote_url.pop_back();
    }
    Config resolved_cfg = cfg;
    resolved_cfg.llama_url = clean_url;
    resolved_cfg.remote_url = clean_remote_url;
    const std::string eff_url = resolve_endpoint_url(resolved_cfg);
    const std::string eff_key = resolve_endpoint_api_key(resolved_cfg);

    std::string prev_provider;
    std::string prev_url;
    {
        std::lock_guard<std::mutex> lock(state_mutex_);
        prev_provider = provider_ ? provider_->name() : "";
        prev_url = provider_ ? provider_->base_url() : "";

        config_.provider = cfg.provider;
        config_.llama_url = clean_url;
        config_.api_key = cfg.api_key;
        config_.context_length = cfg.context_length;
        config_.remote_url = clean_remote_url;
        config_.remote_api_key = cfg.remote_api_key;
        config_.toolsets = cfg.toolsets;
        config_.acp_agents = cfg.acp_agents;
    }
    toolsets_.set_configs(cfg.toolsets);
    helpers_.set_agents(cfg.acp_agents);
    {
        std::lock_guard<std::mutex> lock(state_mutex_);
        config_.remote_context_length = cfg.remote_context_length;
        config_.sampler_temperature = cfg.sampler_temperature;
        config_.sampler_top_p = cfg.sampler_top_p;
        config_.sampler_top_k = cfg.sampler_top_k;
        config_.sampler_min_p = cfg.sampler_min_p;
        config_.sampler_repeat_penalty = cfg.sampler_repeat_penalty;
    }

    const bool endpoint_changed = (prev_provider != cfg.provider || prev_url != eff_url);
    if (endpoint_changed) {
        cancel_and_wait_idle_slot_save();
        invalidate_current_thread_slot_state();
        std::lock_guard<std::mutex> lock(state_mutex_);
        provider_ = Provider::create(eff_url, cfg.provider);
        slot_evaluated_on_server_ = false;
        resumed_from_disk_ = false;
        last_used_slot_id_ = -1;
        last_saved_prefix_hash_.clear();
        cached_tools_.reset();
        slot_save_unsupported_ = false;
        slot_support_checked_provider_.clear();
        slot_support_checked_url_.clear();
    }

    provider_->configure_auth(http_, eff_key);
    provider_->configure_auth(slot_http_, eff_key);

    if (endpoint_changed) {
        memory_.set_provider(cfg.provider);
        memory_.set_llama_url(eff_url);
        detect_model_and_context();
        memory_.set_preferred_model(active_model());
    }
}

std::string Agent::reasoning_effort() const {
    std::lock_guard<std::mutex> lock(state_mutex_);
    return reasoning_effort_;
}

bool Agent::set_reasoning_effort(const std::string& effort) {
    std::string normalized;
    if (!normalize_reasoning_effort(effort, normalized)) {
        return false;
    }
    bool changed = false;
    {
        std::lock_guard<std::mutex> lock(state_mutex_);
        changed = (reasoning_effort_ != normalized);
        config_.reasoning_effort = normalized;
        reasoning_effort_ = normalized;
        memory_.set_reasoning_effort(reasoning_effort_);
        if (changed) {
            slot_evaluated_on_server_ = false;
            last_saved_prefix_hash_.clear();
        }
    }
    if (changed) {
        cancel_and_wait_idle_slot_save();
        invalidate_current_thread_slot_state();
    }
    return true;
}

std::vector<ProviderModelInfo> Agent::available_model_infos(std::string* out_error) {
    std::vector<ProviderModelInfo> out;
    std::string err;
    auto infos = provider_->list_models(http_, 3000, &err);
    update_modalities_from_models(infos, err);
    if (infos.empty() && !err.empty() && out_error) {
        *out_error = err;
        return out;
    }
    for (auto& m : infos) {
        if (!m.is_embedding && !m.id.empty()) {
            out.push_back(std::move(m));
        }
    }
    return out;
}

std::vector<std::string> Agent::available_models(std::string* out_error) {
    std::vector<std::string> models;
    auto infos = available_model_infos(out_error);
    for (const auto& m : infos) {
        models.push_back(m.id);
    }
    return models;
}

bool Agent::load_model(const std::string& model_name, std::string* out_error) {
    const bool ok = provider_ && provider_->load_model(http_, model_name, out_error);
    if (ok && model_name == active_model()) {
        available_model_infos();
    }
    return ok;
}

bool Agent::unload_model(const std::string& model_name, std::string* out_error) {
    const bool ok = provider_ && provider_->unload_model(http_, model_name, out_error);
    if (ok) {
        std::lock_guard<std::mutex> lock(state_mutex_);
        if (model_name == active_model_ || active_model_.empty()) {
            active_model_modalities_ = ModelInputModalities{};
            active_model_modalities_.unavailable_reason =
                "Model '" + model_name + "' is not loaded (unloaded).";
            cached_mod_model_ = model_name;
            cached_mod_has_status_ = true;
            cached_mod_is_loaded_ = false;
            cached_mod_status_ = "unloaded";
        }
    }
    return ok;
}

ContextStats Agent::context_stats() const {
    std::lock_guard<std::mutex> lock(state_mutex_);
    return ContextStats{used_tokens_, max_tokens_, cache_tokens_, predicted_tps_};
}

MemoryStatus Agent::memory_status() const {
    std::lock_guard<std::mutex> lock(state_mutex_);
    return mem_status_;
}

void Agent::touch_activity(const std::string& client_id, std::time_t now) {
    memory_.touch_activity(client_id, now);
}

bool Agent::should_auto_dream() {
    return memory_.should_auto_dream();
}

bool Agent::is_selected_model_loaded() {
    return memory_.is_selected_model_loaded();
}

std::string Agent::trigger_dream(bool force, DreamResult* out_result) {
    if (!wait_for_idle_slot_save(2000)) {
        cancel_and_wait_idle_slot_save();
    }
    if (callbacks_.on_dream_start) {
        callbacks_.on_dream_start();
    }
    DreamCallbacks dcb;
    dcb.should_cancel = [this]() { return is_cancelled(); };
    dcb.on_status = [this](const std::string& st) {
        if (callbacks_.on_dream_status) {
            callbacks_.on_dream_status(st);
        } else if (callbacks_.on_status) {
            callbacks_.on_status(st);
        }
    };
    dcb.on_token = [this]() {
        if (callbacks_.on_dream_token) {
            callbacks_.on_dream_token();
        }
    };
    dcb.on_tool_start = [this](size_t call_idx, const std::string& desc, const std::string& cmd) {
        if (callbacks_.on_tool_start) callbacks_.on_tool_start(call_idx, desc, cmd);
    };
    dcb.on_tool_update = [this](size_t call_idx, const std::string& desc, const std::string& cmd) {
        if (callbacks_.on_tool_update) callbacks_.on_tool_update(call_idx, desc, cmd);
    };
    dcb.on_tool_output = [this](size_t call_idx, const std::string& chunk) {
        if (callbacks_.on_tool_output) callbacks_.on_tool_output(call_idx, chunk);
    };
    dcb.on_tool_end = [this](size_t call_idx, bool ok) {
        if (callbacks_.on_tool_end) callbacks_.on_tool_end(call_idx, ok);
    };
    DreamResult res = memory_.trigger_dream(force, 0, dcb);
    if (callbacks_.on_reasoning_clear) {
        callbacks_.on_reasoning_clear();
    }
    if (callbacks_.on_status) {
        callbacks_.on_status("");
    }
    if (callbacks_.on_dream_end) {
        callbacks_.on_dream_end();
    }
    if (out_result) {
        *out_result = res;
    }
    bool should_refresh_prompt = false;
    {
        MemoryStatus st = memory_.get_status();
        std::lock_guard<std::mutex> lock(state_mutex_);
        mem_status_ = std::move(st);
        should_refresh_prompt = mem_status_.reachable && (messages_.size() <= 1);
    }
    if (should_refresh_prompt) {
        reload_session_memory();
        refresh_system_prompt();
    }
    if (callbacks_.on_stats_updated) {
        callbacks_.on_stats_updated();
    }
    if (res.status == "success") {
        return res.summary + " (processed " + std::to_string(res.processed_entries) +
               " entries, pruned " + std::to_string(res.pruned_entries) + ")";
    }
    return res.message.empty() ? res.status : res.message;
}

void Agent::run_user_turn(const std::string& user_input, const std::vector<std::string>& images) {
    execute_turn(TurnRequest{TurnRequest::Kind::User, user_input, images, {}});
}

void Agent::run_system_event(const std::string& event_text) {
    execute_turn(TurnRequest{TurnRequest::Kind::SystemEvent, event_text, {}, {}});
}

void Agent::execute_turn(const TurnRequest& req) {
    ensure_toolsets_connected();
    if (!req.attached_files.empty()) {
        std::string notices;
        for (const auto& path : req.attached_files) {
            if (path.empty()) continue;
            notices += "Attached file '" + std::filesystem::path(path).filename().string()
                     + "' is available at '" + path
                     + "'. You can read or operate on it directly.\n";
        }
        if (!notices.empty()) inject_system_notice(notices);
    }
    if (req.kind == TurnRequest::Kind::SystemEvent) {
        if (req.text.empty()) return;
        const std::string ts = (req.text.rfind("[Event @ ", 0) == 0) ? std::string() : format_current_time();
        run_turn_with_message(build_system_event_message(req.text, system_events_supported_.load(), ts));
    } else {
        run_turn_with_message(build_user_message(req.text, req.images));
    }
}

void Agent::inject_system_notice(const std::string& notice_text) {
    if (notice_text.empty()) return;
    json emsg = build_system_event_message(notice_text, system_events_supported_.load());
    {
        std::lock_guard<std::mutex> lock(state_mutex_);
        record_thread_message_locked(emsg);
        messages_.push_back(std::move(emsg));
        used_tokens_ = std::max(used_tokens_, estimate_tokens(messages_));
    }
    persist_thread();
}

bool Agent::set_toolset_enabled(const std::string& name, bool enabled) {
    const bool changed = toolsets_.set_enabled(name, enabled);
    if (changed) {
        invalidate_cached_tools();
    }
    return changed;
}

void Agent::invalidate_cached_tools() {
    std::lock_guard<std::mutex> lock(state_mutex_);
    cached_tools_.reset();
}

void Agent::ensure_toolsets_connected() {
    if (toolsets_.connect_enabled_if_needed() > 0) {
        invalidate_cached_tools();
    }
}

void Agent::run_turn_with_message(json initial_message) {
    struct BusyGuard {
        std::atomic<bool>& flag;
        explicit BusyGuard(std::atomic<bool>& f) : flag(f) { flag.store(true); }
        ~BusyGuard() { flag.store(false); }
    } busy_guard(is_busy_);

    if (!wait_for_idle_slot_save(2000)) {
        cancel_and_wait_idle_slot_save();
    }

    clear_cancel();
    {
        std::lock_guard<std::mutex> lock(state_mutex_);
        predicted_tps_ = 0.0;
        record_thread_message_locked(initial_message);
        messages_.push_back(std::move(initial_message));
        used_tokens_ = std::max(used_tokens_, estimate_tokens(messages_));
    }
    persist_thread();
    if (callbacks_.on_stats_updated) {
        callbacks_.on_stats_updated();
    }

    const std::optional<int> pinned_slot_id = maybe_restore_slot_before_inference();
    const json tools = get_or_init_cached_tools();
    int continuation_nudges = 0;
    bool exited_early = false;

    for (int iter = 0; config_.max_tool_iterations <= 0 || iter < config_.max_tool_iterations; ++iter) {
        if (is_cancelled()) {
            exited_early = true;
            break;
        }

        // Trigger autocompaction when context usage crosses 80% before sending the next request
        bool should_auto_compact = false;
        {
            std::lock_guard<std::mutex> lock(state_mutex_);
            if (max_tokens_ > 0 && used_tokens_ > static_cast<int>(max_tokens_ * config_.auto_compact_threshold)) {
                if (messages_.size() > 2) {
                    should_auto_compact = true;
                }
            }
        }
        bool compacted_this_iter = false;
        if (should_auto_compact) {
            compacted_this_iter = run_compaction("auto (>80% context)", /*clear_cancel_flag=*/false);
            if (is_cancelled()) break;
        }

        std::string assistant_text;
        std::string reasoning_text;
        std::string reasoning_key;
        bool reasoning_active = false;
        int64_t reasoning_start_ms = 0;
        int64_t reasoning_ms = 0;
        struct ToolCallAcc {
            std::string id;
            std::string name;
            std::string arguments;
            bool started = false;
        };
        std::vector<ToolCallAcc> tool_calls;
        int last_prompt_tokens = 0;
        int last_completion_tokens = 0;
        std::string finish_reason;
        bool step_succeeded = false;
        int error_retries = 0;

        while (!is_cancelled()) {
            json req;
            std::string req_tid;
            std::string req_model;
            std::string req_url;
            bool supports_slots = false;
            SlotStateStore store_copy("", "");
            {
                std::lock_guard<std::mutex> lock(state_mutex_);
                sanitize_tool_call_arguments(messages_);
                req = provider_->build_chat_request(messages_, tools, active_model_, reasoning_effort_);
                if (provider_->name() == "llama") {
                    req["temperature"] = config_.sampler_temperature;
                    req["top_p"] = config_.sampler_top_p;
                    req["top_k"] = config_.sampler_top_k;
                    req["min_p"] = config_.sampler_min_p;
                    req["repeat_penalty"] = config_.sampler_repeat_penalty;
                    req["timings_per_token"] = true;
                }
                supports_slots = provider_->capabilities().supports_slots;
                if (pinned_slot_id.has_value() && supports_slots) {
                    req["id_slot"] = *pinned_slot_id;
                }
                req_tid = thread_id_;
                req_model = active_model_;
                req_url = provider_->base_url();
                store_copy = slot_store_;
            }
            if (supports_slots && !req_tid.empty() && !req_model.empty() && !req_url.empty()) {
                store_copy.claim_slot_owner(
                    req_url, req_model, req_tid, "agent", pinned_slot_id.value_or(0));
            }

            assistant_text.clear();
            reasoning_text.clear();
            reasoning_key.clear();
            tool_calls.clear();
            last_prompt_tokens = 0;
            last_completion_tokens = 0;
            finish_reason.clear();
            bool prose_started = false;
            reasoning_active = false;
            reasoning_start_ms = 0;
            reasoning_ms = 0;

            ProviderStreamCallbacks stream_cbs;
            stream_cbs.on_prefill_progress = [&](int processed, int total, int cache) {
                if (cache > 0) {
                    std::lock_guard<std::mutex> lock(state_mutex_);
                    cache_tokens_ = cache;
                }
                if (total > 0 && callbacks_.on_prompt_progress) {
                    callbacks_.on_prompt_progress(processed, total, cache);
                }
            };
            stream_cbs.on_timings = [&](int cache, double tps, int /*predicted_n*/) {
                std::lock_guard<std::mutex> lock(state_mutex_);
                if (cache > 0) cache_tokens_ = cache;
                if (tps > 0.0) predicted_tps_ = tps;
            };
            stream_cbs.on_timings_ex = [&](const InferenceTimingsSnapshot& timings) {
                if (callbacks_.on_timings_ex) {
                    callbacks_.on_timings_ex(timings);
                }
            };
            stream_cbs.on_reasoning_delta = [&](const std::string& rk, const std::string& rtok) {
                if (reasoning_key.empty()) reasoning_key = rk;
                reasoning_text += rtok;
                if (!reasoning_active) {
                    reasoning_active = true;
                    reasoning_start_ms = steady_clock_now_ms();
                }
                if (callbacks_.on_reasoning_delta) callbacks_.on_reasoning_delta(rtok);
            };
            stream_cbs.on_content_delta = [&](const std::string& tok) {
                if (reasoning_active) {
                    reasoning_ms += std::max<int64_t>(0, steady_clock_now_ms() - reasoning_start_ms);
                    reasoning_active = false;
                    if (callbacks_.on_reasoning_clear) callbacks_.on_reasoning_clear();
                }
                if (!prose_started) {
                    prose_started = true;
                    if (callbacks_.on_prose_start) callbacks_.on_prose_start();
                }
                assistant_text += tok;
                if (callbacks_.on_prose_delta) callbacks_.on_prose_delta(tok);
            };
            stream_cbs.on_tool_call_delta = [&](size_t idx, const std::string& id, const std::string& name, const std::string& args) {
                if (reasoning_active) {
                    reasoning_ms += std::max<int64_t>(0, steady_clock_now_ms() - reasoning_start_ms);
                    reasoning_active = false;
                    if (callbacks_.on_reasoning_clear) callbacks_.on_reasoning_clear();
                }
                if (idx >= tool_calls.size()) {
                    tool_calls.resize(idx + 1);
                }
                if (!id.empty()) {
                    tool_calls[idx].id = id;
                }
                if (!name.empty()) {
                    tool_calls[idx].name += name;
                }
                if (!args.empty()) {
                    tool_calls[idx].arguments += args;
                }
                std::string p_desc;
                std::string p_cmd;
                if (tool_calls[idx].name == "python_shell" || tool_calls[idx].name.empty()) {
                    p_desc = extract_partial_json_string(tool_calls[idx].arguments, "brief");
                    p_cmd = extract_partial_json_string(tool_calls[idx].arguments, "code");
                } else if (tool_calls[idx].name == "read") {
                    std::string fp = extract_partial_json_string(tool_calls[idx].arguments, "file_path");
                    std::string fname = fp.empty() ? "" : std::filesystem::path(fp).filename().string();
                    if (fname.empty()) fname = fp;
                    p_desc = fname.empty() ? "reading" : ("reading " + fname);
                    p_cmd = fp;
                } else if (tool_calls[idx].name == "edit") {
                    std::string fp = extract_partial_json_string(tool_calls[idx].arguments, "file_path");
                    std::string fname = fp.empty() ? "" : std::filesystem::path(fp).filename().string();
                    if (fname.empty()) fname = fp;
                    p_desc = fname.empty() ? "editing" : ("editing " + fname);
                    p_cmd = fp;
                } else if (tool_calls[idx].name == "write") {
                    std::string fp = extract_partial_json_string(tool_calls[idx].arguments, "file_path");
                    std::string fname = fp.empty() ? "" : std::filesystem::path(fp).filename().string();
                    if (fname.empty()) fname = fp;
                    p_desc = fname.empty() ? "writing" : ("writing " + fname);
                    p_cmd = fp;
                } else if (tool_calls[idx].name == "memory") {
                    std::string mode = extract_partial_json_string(tool_calls[idx].arguments, "mode");
                    std::string c = extract_partial_json_string(tool_calls[idx].arguments, "content");
                    if (mode == "record") {
                        p_desc = "updating memories";
                        p_cmd = c;
                    } else {
                        p_desc = "searching memories";
                        if (!c.empty()) p_cmd = "query=" + c;
                    }
                } else if (tool_calls[idx].name == "memory_read") {
                    std::string q = extract_partial_json_string(tool_calls[idx].arguments, "query");
                    p_desc = "searching memories";
                    if (!q.empty()) p_cmd = "query=" + q;
                } else if (tool_calls[idx].name == "memory_record") {
                    std::string c = extract_partial_json_string(tool_calls[idx].arguments, "content");
                    p_desc = "updating memories";
                    p_cmd = c;
                } else if (tool_calls[idx].name.rfind("toolset__", 0) == 0) {
                    const auto& tname = tool_calls[idx].name;
                    const size_t mid = tname.find("__", 9);
                    if (mid != std::string::npos && mid + 2 < tname.size()) {
                        p_desc = "Using tool " + tname.substr(mid + 2) + " from toolset " + tname.substr(9, mid - 9);
                    } else {
                        p_desc = "Using tool...";
                    }
                } else {
                    p_desc = tool_calls[idx].name;
                }
                if (!tool_calls[idx].started) {
                    tool_calls[idx].started = true;
                    if (callbacks_.on_tool_start) {
                        callbacks_.on_tool_start(idx, p_desc.empty() ? "Preparing tool call..." : p_desc, p_cmd);
                    }
                } else if (callbacks_.on_tool_update && (!p_desc.empty() || !p_cmd.empty())) {
                    callbacks_.on_tool_update(idx, p_desc.empty() ? "Preparing tool call..." : p_desc, p_cmd);
                }
            };

            auto stream_res = provider_->stream_chat_completion(
                http_,
                req,
                stream_cbs,
                [this]() { return is_cancelled(); }
            );
            last_prompt_tokens = stream_res.prompt_tokens;
            last_completion_tokens = stream_res.completion_tokens;
            finish_reason = stream_res.finish_reason;
            HttpResponse resp = std::move(stream_res.response);

            if (reasoning_active && callbacks_.on_reasoning_clear) {
                callbacks_.on_reasoning_clear();
            }
            if (prose_started && callbacks_.on_prose_end) {
                callbacks_.on_prose_end();
            }

            if (resp.ok()) {
                {
                    std::lock_guard<std::mutex> lock(state_mutex_);
                    slot_evaluated_on_server_ = true;
                    resumed_from_disk_ = false;
                    last_saved_prefix_hash_.clear();
                    if (pinned_slot_id.has_value()) {
                        last_used_slot_id_ = *pinned_slot_id;
                    }
                }
                step_succeeded = true;
                break;
            }

            for (size_t idx = 0; idx < tool_calls.size(); ++idx) {
                if (tool_calls[idx].started && callbacks_.on_tool_end) {
                    callbacks_.on_tool_end(idx, false);
                }
            }
            if (is_cancelled()) {
                if (callbacks_.on_notice) callbacks_.on_notice("Generation cancelled.");
                break;
            }
            int server_ctx = 0;
            bool is_ctx_err = provider_->is_context_exceeded_error(resp, &server_ctx);
            if (is_ctx_err) {
                bool can_summarize = false;
                {
                    std::lock_guard<std::mutex> lock(state_mutex_);
                    if (server_ctx > 0) {
                        max_tokens_ = server_ctx;
                    }
                    can_summarize = (messages_.size() > 2);
                }
                if (can_summarize &&
                    run_compaction("context limit exceeded", /*clear_cancel_flag=*/false)) {
                    continue;
                }

                if (callbacks_.on_compact_start) {
                    callbacks_.on_compact_start("error limit");
                }
                int prev_used = 0;
                int new_used = 0;
                int max_tok = 0;
                {
                    std::lock_guard<std::mutex> lock(state_mutex_);
                    prev_used = used_tokens_;
                    if (server_ctx > 0) {
                        max_tokens_ = server_ctx;
                    }
                    // Trim oldest non-system messages until under 65% of max_tokens_
                    while (messages_.size() > 2 && estimate_tokens(messages_) > static_cast<int>(max_tokens_ * 0.65)) {
                        messages_.erase(messages_.begin() + 1);
                    }
                    // If still too large (e.g. single huge tool output), truncate non-system message contents
                    if (estimate_tokens(messages_) > static_cast<int>(max_tokens_ * 0.65)) {
                        for (size_t i = 1; i < messages_.size(); ++i) {
                            if (messages_[i].contains("content") && messages_[i]["content"].is_string()) {
                                std::string c = messages_[i]["content"].get<std::string>();
                                if (c.size() > 2000) {
                                    messages_[i]["content"] = c.substr(0, 1000) + "\n... [truncated] ...\n" + c.substr(c.size() - 1000);
                                }
                            }
                        }
                    }
                    used_tokens_ = estimate_tokens(messages_);
                    new_used = used_tokens_;
                    max_tok = max_tokens_;
                    slot_evaluated_on_server_ = false;
                    resumed_from_disk_ = false;
                    last_saved_prefix_hash_.clear();
                    cached_tools_.reset();
                }
                invalidate_current_thread_slot_state();
                if (callbacks_.on_compact_end) {
                    callbacks_.on_compact_end();
                }
                if (callbacks_.on_notice) {
                    callbacks_.on_notice(
                        "Context limit compacted: " + format_context_bar(new_used, max_tok) +
                        " (was " + std::to_string(prev_used) + ")"
                    );
                }
                if (callbacks_.on_stats_updated) callbacks_.on_stats_updated();
                continue;
            }
            if (provider_->is_media_unsupported_error(resp)) {
                bool stripped_any = false;
                {
                    std::lock_guard<std::mutex> lock(state_mutex_);
                    for (size_t i = 1; i < messages_.size(); ++i) {
                        if (messages_[i].contains("content") && messages_[i]["content"].is_array()) {
                            std::string combined;
                            size_t omitted = 0;
                            for (const auto& part : messages_[i]["content"]) {
                                if (!part.is_object()) continue;
                                std::string ptype = part.value("type", "");
                                if (ptype == "text") {
                                    if (!combined.empty()) combined += '\n';
                                    combined += part.value("text", "");
                                } else if (ptype == "image_url" || ptype == "input_audio" ||
                                           ptype == "input_video" || ptype == "video_url") {
                                    ++omitted;
                                }
                            }
                            if (omitted > 0) {
                                if (!combined.empty() && combined.back() != '\n') combined += '\n';
                                combined += "[" + std::to_string(omitted) +
                                            " media attachment(s) omitted: active model does not support this modality]";
                                messages_[i]["content"] = std::move(combined);
                                stripped_any = true;
                            }
                        }
                    }
                    if (stripped_any) {
                        used_tokens_ = estimate_tokens(messages_);
                    }
                }
                if (stripped_any) {
                    if (callbacks_.on_notice) {
                        callbacks_.on_notice("Active model rejected media attachment (no mmproj/modality support); retrying without attachments.");
                    }
                    continue;
                }
            }
            if (provider_->is_mid_system_role_error(resp) && system_events_supported_.load()) {
                bool downgraded = false;
                {
                    std::lock_guard<std::mutex> lock(state_mutex_);
                    downgraded = downgrade_non_initial_system_messages(messages_);
                    if (downgraded) {
                        used_tokens_ = estimate_tokens(messages_);
                    }
                }
                if (downgraded) {
                    system_events_supported_.store(false);
                    if (callbacks_.on_notice) {
                        callbacks_.on_notice(
                            "Server rejected mid-conversation system role; falling back to [SYSTEM EVENT] user messages."
                        );
                    }
                    if (callbacks_.on_stats_updated) callbacks_.on_stats_updated();
                    continue;
                }
            }
            if (provider_->is_invalid_tool_json_error(resp)) {
                bool sanitized = false;
                {
                    std::lock_guard<std::mutex> lock(state_mutex_);
                    sanitized = sanitize_tool_call_arguments(messages_);
                }
                if (sanitized) {
                    if (callbacks_.on_notice) {
                        callbacks_.on_notice("Sanitized invalid tool call JSON in history; retrying.");
                    }
                    continue;
                }
            }

            std::string err_msg = format_server_error(resp.status, resp.error, resp.body);
            if (!is_non_retryable_http_status(resp.status) && error_retries < config_.max_request_retries) {
                ++error_retries;
                int delay_sec = std::max(
                    retry_delay_seconds(error_retries, config_.retry_base_sec),
                    resp.retry_after_seconds
                );
                if (callbacks_.on_notice) {
                    callbacks_.on_notice(
                        "LLM request failed (" + err_msg + "). Retrying in " +
                        std::to_string(delay_sec) + "s (attempt " +
                        std::to_string(error_retries) + "/" +
                        std::to_string(config_.max_request_retries) + ")..."
                    );
                }
                if (!sleep_with_cancel(delay_sec)) {
                    if (callbacks_.on_notice) callbacks_.on_notice("Generation cancelled.");
                    break;
                }
                continue;
            }
            if (callbacks_.on_error) {
                callbacks_.on_error(err_msg);
            }
            break;
        }

        if (!step_succeeded) {
            exited_early = true;
            break;
        }

        // Update token usage
        if (last_prompt_tokens > 0 || last_completion_tokens > 0) {
            std::lock_guard<std::mutex> lock(state_mutex_);
            used_tokens_ = last_prompt_tokens + last_completion_tokens;
        }

        if (tool_calls.empty()) {
            std::string steering;
            std::vector<std::string> steering_images;
            std::string sys_events;
            if (!is_cancelled()) {
                steering = drain_steering_combined(steering_images);
                if (can_drain_system_events()) {
                    sys_events = drain_system_events_combined();
                }
            }
            {
                std::lock_guard<std::mutex> lock(state_mutex_);
                json amsg = {{"role", "assistant"}, {"content", assistant_text}};
                if (!reasoning_text.empty()) {
                    amsg[reasoning_key.empty() ? "reasoning_content" : reasoning_key] = reasoning_text;
                }
                if (reasoning_active) {
                    reasoning_ms += std::max<int64_t>(0, steady_clock_now_ms() - reasoning_start_ms);
                    reasoning_active = false;
                }
                record_thread_message_locked(amsg, reasoning_ms);
                messages_.push_back(std::move(amsg));
                if (!steering.empty() || !steering_images.empty()) {
                    json smsg = build_user_message(steering, steering_images);
                    record_thread_message_locked(smsg);
                    messages_.push_back(std::move(smsg));
                }
                if (!sys_events.empty()) {
                    json emsg = build_system_event_message(sys_events, system_events_supported_.load());
                    record_thread_message_locked(emsg);
                    messages_.push_back(std::move(emsg));
                }
                if (last_prompt_tokens == 0 || !steering.empty() || !steering_images.empty() || !sys_events.empty()) {
                    used_tokens_ = std::max(used_tokens_, estimate_tokens(messages_));
                }
            }
            persist_thread_throttled(kMidTurnPersistIntervalMs);
            if (callbacks_.on_stats_updated) callbacks_.on_stats_updated();
            if (!steering.empty() || !sys_events.empty()) {
                if ((!steering.empty() || !steering_images.empty()) && callbacks_.on_steering_applied) {
                    callbacks_.on_steering_applied(steering, steering_images);
                }
                if (!sys_events.empty() && callbacks_.on_system_event_applied) {
                    callbacks_.on_system_event_applied(sys_events);
                }
                if (callbacks_.on_notice) {
                    if (!steering.empty() && !sys_events.empty()) {
                        callbacks_.on_notice("Applied queued steering and system event(s).");
                    } else if (!steering.empty()) {
                        callbacks_.on_notice("Applied queued steering message.");
                    } else {
                        callbacks_.on_notice("Applied queued system event(s).");
                    }
                }
                continue;
            }
            bool truncated = (finish_reason == "length");
            bool empty_response = assistant_text.empty();
            if (!is_cancelled() && (truncated || empty_response) && continuation_nudges < 2) {
                ++continuation_nudges;
                {
                    std::lock_guard<std::mutex> lock(state_mutex_);
                    const char* nudge_msg = truncated
                        ? "Your previous response hit the token limit before completing. Continue from where you left off."
                        : (compacted_this_iter
                            ? "Context was just compacted into a single system message. Continue the task from the compacted summary."
                            : "Your previous response returned no text or tool call. Continue the task or provide your final answer.");
                    json nudge = build_system_event_message(
                        nudge_msg,
                        system_events_supported_.load()
                    );
                    record_thread_message_locked(nudge);
                    messages_.push_back(std::move(nudge));
                    used_tokens_ = std::max(used_tokens_, estimate_tokens(messages_));
                }
                persist_thread_throttled(kMidTurnPersistIntervalMs);
                if ((!steering.empty() || !steering_images.empty()) && callbacks_.on_steering_applied) {
                    callbacks_.on_steering_applied(steering, steering_images);
                }
                if (callbacks_.on_notice) {
                    callbacks_.on_notice(
                        truncated ? "Response hit token limit; continuing..."
                                  : (compacted_this_iter
                                        ? "Empty response after compaction; nudging continuation..."
                                        : "Empty response from model; nudging continuation...")
                    );
                }
                continue;
            }
            exited_early = true;
            break;
        }
        continuation_nudges = 0;

        // Record assistant message with tool_calls (preserve valid JSON verbatim for KV cache; sanitize invalid JSON)
        json tc_json = json::array();
        for (size_t i = 0; i < tool_calls.size(); ++i) {
            if (tool_calls[i].id.empty()) {
                tool_calls[i].id = "call_" + std::to_string(iter) + "_" + std::to_string(i);
            }
            const std::string& raw_args = tool_calls[i].arguments;
            std::string safe_args = (!raw_args.empty() && json::accept(raw_args))
                ? raw_args
                : (raw_args.empty() ? std::string("{}") : json({{"_invalid_arguments", raw_args}}).dump());
            tc_json.push_back({
                {"id", tool_calls[i].id},
                {"type", "function"},
                {"function", {
                    {"name", tool_calls[i].name},
                    {"arguments", std::move(safe_args)}
                }}
            });
        }
        {
            std::lock_guard<std::mutex> lock(state_mutex_);
            json amsg = {{"role", "assistant"}, {"tool_calls", tc_json}};
            if (!assistant_text.empty()) {
                amsg["content"] = assistant_text;
            } else {
                amsg["content"] = nullptr;
            }
            if (!reasoning_text.empty()) {
                amsg[reasoning_key.empty() ? "reasoning_content" : reasoning_key] = reasoning_text;
            }
            if (reasoning_active) {
                reasoning_ms += std::max<int64_t>(0, steady_clock_now_ms() - reasoning_start_ms);
                reasoning_active = false;
            }
            record_thread_message_locked(amsg, reasoning_ms);
            messages_.push_back(std::move(amsg));
        }
        persist_thread_throttled(kMidTurnPersistIntervalMs);

        // Execute each tool call
        for (size_t idx = 0; idx < tool_calls.size(); ++idx) {
            const auto& tc = tool_calls[idx];
            if (is_cancelled()) break;

            auto is_file_tool = [](const std::string& name) {
                return name == "read" || name == "edit" || name == "write";
            };
            auto is_memory_tool = [](const std::string& name) {
                return name == "memory" || name == "memory_read" || name == "memory_record";
            };

            std::string command;
            std::string task_desc;
            std::string file_brief_suffix;
            json parsed_args = json::object();
            bool args_valid = true;
            if (tc.name == "python_shell") {
                try {
                    parsed_args = json::parse(tc.arguments);
                    command = parsed_args.value("code", "");
                    task_desc = parsed_args.value("brief", "Performed an action");
                } catch (...) {
                    command = "";
                    task_desc = "Invalid tool arguments";
                    args_valid = false;
                }
            } else if (is_file_tool(tc.name)) {
                try {
                    if (!tc.arguments.empty()) {
                        parsed_args = json::parse(tc.arguments);
                    }
                    if (!parsed_args.is_object()) {
                        args_valid = false;
                    } else {
                        std::string fp = parsed_args.value("file_path", "");
                        command = fp;
                        std::string fname = fp.empty() ? "" : std::filesystem::path(fp).filename().string();
                        if (fname.empty()) fname = fp;
                        if (tc.name == "read") {
                            std::string line_info;
                            int64_t start = 0;
                            int64_t end = 0;
                            if (auto it = parsed_args.find("start_line"); it != parsed_args.end() && it->is_number_integer()) {
                                start = it->get<int64_t>();
                            }
                            if (auto it = parsed_args.find("end_line"); it != parsed_args.end() && it->is_number_integer()) {
                                end = it->get<int64_t>();
                            }
                            if (start > 0 && end > 0) {
                                line_info = (start == end)
                                    ? (":" + std::to_string(start))
                                    : (":" + std::to_string(start) + "-" + std::to_string(end));
                            } else if (start > 0) {
                                line_info = ":" + std::to_string(start) + "+";
                            } else if (end > 0) {
                                line_info = ":1-" + std::to_string(end);
                            }
                            file_brief_suffix = fname.empty() ? "" : (" " + fname + line_info);
                            task_desc = "reading" + file_brief_suffix;
                        } else if (tc.name == "edit") {
                            file_brief_suffix = fname.empty() ? "" : (" " + fname);
                            task_desc = "editing" + file_brief_suffix;
                        } else {
                            file_brief_suffix = fname.empty() ? "" : (" " + fname);
                            task_desc = "writing" + file_brief_suffix;
                        }
                    }
                } catch (...) {
                    args_valid = false;
                    task_desc = tc.name + " (invalid arguments)";
                }
            } else if (is_memory_tool(tc.name)) {
                task_desc = "Memory: " + tc.name;
                try {
                    if (!tc.arguments.empty()) {
                        parsed_args = json::parse(tc.arguments);
                    }
                    if (!parsed_args.is_object()) {
                        args_valid = false;
                    } else if (tc.name == "memory") {
                        std::string mode = parsed_args.value("mode", "");
                        std::string content = parsed_args.value("content", "");
                        if (mode == "record") {
                            std::string cat = parsed_args.value("category", "fact");
                            std::string imp = parsed_args.value("importance", "normal");
                            task_desc = "updating memories [" + cat + "/" + imp + "]";
                            command = content;
                        } else if (mode == "read_topic") {
                            task_desc = "reading memory topic";
                            command = content;
                        } else if (mode == "search_threads") {
                            task_desc = "searching past threads";
                            if (!content.empty()) command = "query=" + content;
                        } else if (mode == "read_thread") {
                            task_desc = "reading past thread";
                            command = content;
                        } else {
                            task_desc = "searching memories";
                            if (!content.empty()) command = "query=" + content;
                        }
                    } else if (tc.name == "memory_read") {
                        std::string q = parsed_args.value("query", "");
                        task_desc = "searching memories";
                        if (!q.empty()) command = "query=" + q;
                    } else if (tc.name == "memory_record") {
                        std::string cat = parsed_args.value("category", "fact");
                        std::string imp = parsed_args.value("importance", "normal");
                        std::string content = parsed_args.value("content", "");
                        task_desc = "updating memories [" + cat + "/" + imp + "]";
                        command = content;
                    }
                } catch (...) {
                    args_valid = false;
                    task_desc = "Memory: " + tc.name + " (invalid arguments)";
                }
            } else if (toolsets_.has_tool(tc.name)) {
                std::string ts_label;
                std::string raw_label = tc.name;
                if (tc.name.rfind("toolset__", 0) == 0) {
                    const size_t mid = tc.name.find("__", 9);
                    if (mid != std::string::npos) {
                        ts_label = tc.name.substr(9, mid - 9);
                        raw_label = tc.name.substr(mid + 2);
                    }
                }
                task_desc = ts_label.empty()
                    ? ("Using tool " + raw_label)
                    : ("Using tool " + raw_label + " from toolset " + ts_label);
                try {
                    if (!tc.arguments.empty()) {
                        parsed_args = json::parse(tc.arguments);
                    }
                    if (!parsed_args.is_object()) {
                        args_valid = false;
                        task_desc += " (invalid arguments)";
                    } else {
                        command = parsed_args.dump(2);
                    }
                } catch (...) {
                    args_valid = false;
                    task_desc += " (invalid arguments)";
                }
            } else {
                task_desc = "Unknown tool: " + tc.name;
            }

            if (!tc.started) {
                if (callbacks_.on_tool_start) {
                    callbacks_.on_tool_start(idx, task_desc, command);
                }
            } else if (callbacks_.on_tool_update) {
                callbacks_.on_tool_update(idx, task_desc, command);
            }

            std::string tool_output;
            std::vector<std::string> tool_images;
            std::vector<FileDiff> tool_diffs;
            bool ok = false;
            if (tc.name == "python_shell") {
                if (!command.empty()) {
                    double timeout_sec = 120.0;
                    if (args_valid && parsed_args.contains("timeout") && parsed_args["timeout"].is_number()) {
                        timeout_sec = parsed_args["timeout"].get<double>();
                        if (timeout_sec < 0.0) timeout_sec = -1.0;
                    }
                    auto res = shell_.execute(
                        command,
                        [&](const std::string& chunk) {
                            if (callbacks_.on_tool_output) {
                                callbacks_.on_tool_output(idx, chunk);
                            }
                        },
                        [this]() { return is_cancelled(); },
                        timeout_sec,
                        task_desc
                    );
                    ok = res.ok;
                    if (!res.output.empty()) {
                        tool_output += res.output;
                    }
                    tool_images = std::move(res.images);
                    if (!res.file_diffs.empty()) {
                        tool_diffs = res.file_diffs;
                        if (callbacks_.on_tool_diffs) {
                            callbacks_.on_tool_diffs(idx, tool_diffs);
                        }
                    }
                    if (res.backgrounded) {
                        std::string bg_note = "[Job #" + std::to_string(res.bg_job_id) +
                            " backgrounded, running as PID " + std::to_string(res.bg_pid) +
                            " (timeout=" + std::to_string(static_cast<int>(timeout_sec)) + "s)";
                        if (!res.bg_log_path.empty()) {
                            bg_note += ", output piped to " + res.bg_log_path;
                        }
                        bg_note += "; foreground REPL reset. Manage it with the jobs helper: jobs.list(), jobs.get(id), jobs.kill(id), jobs.tail(id) (or os.killpg on the PID). "
                            "You are free to END YOUR TURN now instead of waiting with a blocking tool call: you will be woken with a system event carrying the result when it completes "
                            "(full output inline in the event if <=1000 lines, otherwise a log file path plus tail). "
                            "After compaction, recover running jobs with jobs.list().]";
                        if (!tool_output.empty() && tool_output.back() != '\n') tool_output += '\n';
                        tool_output += bg_note;
                        if (callbacks_.on_tool_output) {
                            callbacks_.on_tool_output(idx, bg_note + "\n");
                        }
                    }
                    if (!res.error.empty()) {
                        if (!tool_output.empty() && tool_output.back() != '\n') tool_output += '\n';
                        tool_output += "[error] " + res.error;
                        if (callbacks_.on_tool_output) {
                            callbacks_.on_tool_output(idx, "[error] " + res.error + "\n");
                        }
                    }
                    if (!tool_images.empty()) {
                        filter_and_annotate_media(
                            tool_images,
                            active_model_modalities(),
                            active_model(),
                            tool_output,
                            [&](const std::string& note) {
                                if (callbacks_.on_tool_output) callbacks_.on_tool_output(idx, note);
                            }
                        );
                    }
                } else if (!args_valid) {
                    tool_output = "Error: invalid JSON arguments for python_shell";
                    ok = false;
                }
                if (tool_output.empty()) {
                    tool_output = ok ? "(no output)" : "(failed with no output)";
                }
            } else if (is_file_tool(tc.name)) {
                if (!args_valid) {
                    tool_output = "Error: invalid JSON arguments for " + tc.name;
                    ok = false;
                } else {
                    auto f_res = execute_file_tool(
                        tc.name,
                        parsed_args,
                        workspace_dir(),
                        [this](const std::string& action, const std::string& path, const std::string& workspace) {
                            if (is_thread_approved_outside_path(path)) {
                                return OutsideWorkspaceDecision{true, OutsideWorkspaceScope::Thread};
                            }
                            if (callbacks_.on_confirm_outside_workspace) {
                                auto dec = callbacks_.on_confirm_outside_workspace(action, path, workspace);
                                if (dec.approved && dec.scope == OutsideWorkspaceScope::Thread) {
                                    record_thread_approved_outside_path(path);
                                }
                                return dec;
                            }
                            return OutsideWorkspaceDecision{};
                        }
                    );
                    ok = f_res.ok;
                    tool_output = std::move(f_res.output);
                    tool_images = std::move(f_res.media);
                    if (ok && tc.name == "write" && !f_res.file_diffs.empty() &&
                        f_res.file_diffs[0].is_new && f_res.file_diffs[0].is_outside_workspace) {
                        const std::string raw_fp = parsed_args.value("file_path", "");
                        if (!raw_fp.empty()) {
                            std::filesystem::path p(raw_fp);
                            const std::string ws = workspace_dir();
                            if (p.is_relative() && !ws.empty()) {
                                p = std::filesystem::path(ws) / p;
                            }
                            record_thread_approved_outside_path(p.string());
                        }
                    }
                    if (!f_res.file_diffs.empty()) {
                        tool_diffs = std::move(f_res.file_diffs);
                        if (callbacks_.on_tool_diffs) {
                            callbacks_.on_tool_diffs(idx, tool_diffs);
                        }
                    }
                    if (!tool_images.empty()) {
                        filter_and_annotate_media(
                            tool_images,
                            active_model_modalities(),
                            active_model(),
                            tool_output,
                            [&](const std::string& note) {
                                if (callbacks_.on_tool_output) callbacks_.on_tool_output(idx, note);
                            }
                        );
                    }
                }
                if (callbacks_.on_tool_output && !tool_output.empty()) {
                    callbacks_.on_tool_output(idx, tool_output + (tool_output.back() == '\n' ? "" : "\n"));
                }
                if (callbacks_.on_tool_update && ok) {
                    const char* done_verb = nullptr;
                    if (tc.name == "read") done_verb = "read";
                    else if (tc.name == "write") done_verb = "written";
                    else if (tc.name == "edit") done_verb = "edited";
                    if (done_verb) {
                        callbacks_.on_tool_update(idx, std::string(done_verb) + file_brief_suffix, command);
                    }
                }
            } else if (is_memory_tool(tc.name)) {
                std::string mem_cat = "fact";
                std::string mem_imp = "normal";
                if (!args_valid) {
                    tool_output = "Error: invalid JSON arguments for " + tc.name;
                    ok = false;
                } else if (tc.name == "memory") {
                    const MemoryToolOutcome mem_res = execute_memory_tool(
                        memory_, parsed_args, current_thread_id()
                    );
                    ok = mem_res.ok;
                    tool_output = mem_res.output;
                    if (!mem_res.category.empty()) mem_cat = mem_res.category;
                    if (!mem_res.importance.empty()) mem_imp = mem_res.importance;
                    if (ok && mem_res.recorded) {
                        MemoryStatus st = memory_.get_status();
                        std::lock_guard<std::mutex> lock(state_mutex_);
                        mem_status_ = std::move(st);
                    }
                } else {
                    tool_output = memory_.execute_tool(tc.name, parsed_args, &ok, current_thread_id());
                    if (ok && tc.name == "memory_record") {
                        MemoryStatus st = memory_.get_status();
                        std::lock_guard<std::mutex> lock(state_mutex_);
                        mem_status_ = std::move(st);
                    }
                }
                std::string ui_output = tool_output;
                std::string mem_mode = parsed_args.value("mode", "");
                if (ok && tc.name == "memory_record") {
                    std::string cat = parsed_args.value("category", "fact");
                    std::string imp = parsed_args.value("importance", "normal");
                    ui_output = "Recorded episodic memory [" + cat + " | " + imp + "]. Will be consolidated during the next dream cycle.";
                } else if (ok && tc.name == "memory" && mem_mode == "record") {
                    ui_output = "Recorded episodic memory [" + mem_cat + " | " + mem_imp
                              + "]. Will be consolidated during the next dream cycle.";
                }
                if (callbacks_.on_tool_output && !ui_output.empty()) {
                    callbacks_.on_tool_output(idx, ui_output + (ui_output.back() == '\n' ? "" : "\n"));
                }
                if (callbacks_.on_tool_update && ok) {
                    std::string done_desc;
                    if (tc.name == "memory_record") {
                        done_desc = "recorded memory";
                    } else if (tc.name == "memory_read") {
                        done_desc = "searched memories";
                    } else if (tc.name == "memory") {
                        if (mem_mode == "record") done_desc = "recorded memory";
                        else if (mem_mode == "read_topic") done_desc = "read memory topic";
                        else if (mem_mode == "search_threads") done_desc = "searched past threads";
                        else if (mem_mode == "read_thread") done_desc = "read past thread";
                        else done_desc = "searched memories";
                    }
                    if (!done_desc.empty()) {
                        callbacks_.on_tool_update(idx, done_desc, command);
                    }
                }
            } else if (toolsets_.has_tool(tc.name)) {
                if (!args_valid) {
                    tool_output = "Error: invalid JSON arguments for " + tc.name;
                    ok = false;
                } else {
                    McpCallResult mcp_res;
                    ok = toolsets_.call_tool(tc.name, parsed_args, OAuthCallbacks{}, mcp_res);
                    if (ok) {
                        tool_output = mcp_res.text.empty() ? "(no output)" : mcp_res.text;
                    } else {
                        tool_output = mcp_res.error.empty()
                            ? (mcp_res.text.empty() ? "Error: MCP tool call failed" : mcp_res.text)
                            : mcp_res.error;
                    }
                }
                if (callbacks_.on_tool_output && !tool_output.empty()) {
                    callbacks_.on_tool_output(idx, tool_output + (tool_output.back() == '\n' ? "" : "\n"));
                }
                if (callbacks_.on_tool_update && task_desc.rfind("Using tool ", 0) == 0) {
                    std::string done_desc = "Used tool " + task_desc.substr(11);
                    callbacks_.on_tool_update(idx, done_desc, command);
                }
            } else {
                ok = false;
                tool_output = toolsets_.format_unknown_tool_error(tc.name);
                if (callbacks_.on_tool_output) {
                    callbacks_.on_tool_output(idx, tool_output + "\n");
                }
            }

            if (callbacks_.on_tool_end) {
                callbacks_.on_tool_end(idx, ok);
            }

            // Cap individual tool output stored in context to avoid blowing out context in one shot
            if (tool_output.size() > 16000) {
                tool_output = tool_output.substr(0, 8000) +
                    "\n... [truncated " + std::to_string(tool_output.size() - 16000) + " bytes] ...\n" +
                    tool_output.substr(tool_output.size() - 8000);
            }

            {
                std::lock_guard<std::mutex> lock(state_mutex_);
                json tmsg = build_tool_message(tc.id, tool_output, tool_images);
                record_thread_message_locked(tmsg);
                if (!tool_diffs.empty() && !thread_messages_.empty()) {
                    json diffs_json = json::array();
                    for (const auto& d : tool_diffs) {
                        diffs_json.push_back({
                            {"path", d.path},
                            {"diff", d.diff},
                            {"is_new", d.is_new},
                            {"is_deleted", d.is_deleted},
                            {"is_binary", d.is_binary},
                            {"is_outside_workspace", d.is_outside_workspace},
                            {"added_lines", d.added_lines},
                            {"removed_lines", d.removed_lines}
                        });
                    }
                    thread_messages_.back()["file_diffs"] = std::move(diffs_json);
                }
                messages_.push_back(std::move(tmsg));
                used_tokens_ = std::max(
                    used_tokens_ + static_cast<int>(tool_output.size() / 3) +
                        static_cast<int>(tool_images.size() * 1024) + 16,
                    estimate_tokens(messages_)
                );
            }
            persist_thread_throttled(kMidTurnPersistIntervalMs);
        }

        if (!is_cancelled()) {
            std::vector<std::string> steering_images;
            std::string steering = drain_steering_combined(steering_images);
            std::string sys_events;
            if (can_drain_system_events()) {
                sys_events = drain_system_events_combined();
            }
            if (!steering.empty() || !steering_images.empty() || !sys_events.empty()) {
                {
                    std::lock_guard<std::mutex> lock(state_mutex_);
                    if (!steering.empty() || !steering_images.empty()) {
                        json smsg = build_user_message(steering, steering_images);
                        record_thread_message_locked(smsg);
                        messages_.push_back(std::move(smsg));
                    }
                    if (!sys_events.empty()) {
                        json emsg = build_system_event_message(sys_events, system_events_supported_.load());
                        record_thread_message_locked(emsg);
                        messages_.push_back(std::move(emsg));
                    }
                    used_tokens_ = std::max(used_tokens_, estimate_tokens(messages_));
                }
                persist_thread_throttled(kMidTurnPersistIntervalMs);
                if ((!steering.empty() || !steering_images.empty()) && callbacks_.on_steering_applied) {
                    callbacks_.on_steering_applied(steering, steering_images);
                }
                if (!sys_events.empty() && callbacks_.on_system_event_applied) {
                    callbacks_.on_system_event_applied(sys_events);
                }
                if (callbacks_.on_notice) {
                    if (!steering.empty() && !sys_events.empty()) {
                        callbacks_.on_notice("Injected queued steering and system event(s) with tool results.");
                    } else if (!steering.empty()) {
                        callbacks_.on_notice("Injected queued steering message with tool results.");
                    } else {
                        callbacks_.on_notice("Injected queued system event(s) with tool results.");
                    }
                }
            }
        }

        if (callbacks_.on_stats_updated) {
            callbacks_.on_stats_updated();
        }
    }
    if (!exited_early && !is_cancelled() && config_.max_tool_iterations > 0 && callbacks_.on_notice) {
        callbacks_.on_notice(
            "Reached maximum tool iterations (" + std::to_string(config_.max_tool_iterations) + ")."
        );
    }
    if (is_cancelled()) {
        clear_steering();
        clear_system_events();
    }
    // Turn boundary: unconditional persist so the final state (including
    // cancellations) always lands on disk even if mid-turn saves were
    // throttled.
    persist_thread();
}

bool Agent::compact_if_needed(bool force, const std::string& reason, bool clear_cancel_flag) {
    if (!force && is_busy_.load()) {
        return false;
    }
    {
        std::lock_guard<std::mutex> lock(state_mutex_);
        if (messages_.size() <= 2) {
            return false;
        }
        double ratio = max_tokens_ > 0 ? static_cast<double>(used_tokens_) / static_cast<double>(max_tokens_) : 0.0;
        if (!force && ratio <= config_.compact_threshold) {
            return false;
        }
    }
    return run_compaction(reason, clear_cancel_flag);
}

bool Agent::run_compaction(const std::string& reason, bool clear_cancel_flag) {
    cancel_and_wait_idle_slot_save();
    std::vector<json> snapshot;
    int prev_used = 0;
    int max_tok = 0;
    std::string model;

    {
        std::lock_guard<std::mutex> lock(state_mutex_);
        if (messages_.size() <= 2) {
            return false;
        }
        prev_used = used_tokens_;
        max_tok = max_tokens_;
        snapshot = messages_;
        model = active_model_;
    }

    if (provider_ && provider_->capabilities().supports_model_management && !is_selected_model_loaded()) {
        if (callbacks_.on_notice &&
            (reason.find("manual") != std::string::npos || reason.find("compact") != std::string::npos)) {
            callbacks_.on_notice("Cannot compact: selected model is not loaded.");
        }
        return false;
    }

    // Build summarize request WITHOUT changing the prefix history (preserves llama-server KV cache!).
    // Do NOT pre-trim based on estimate_tokens() heuristics (which overestimate images and break KV prefix);
    // only trim oldest non-system messages if the server actually rejects with context-exceeded.
    std::vector<json> sum_prefix = snapshot;
    sanitize_tool_call_arguments(sum_prefix);

    if (clear_cancel_flag) {
        clear_cancel();
    }
    if (callbacks_.on_compact_start) {
        callbacks_.on_compact_start(reason);
    }

    HttpResponse resp;
    std::string summary;
    std::vector<json> compact_tool_turns;
    int compact_tool_iter = 0;
    int error_retries = 0;
    const json tools = get_or_init_cached_tools();
    int slot_id = -1;
    {
        std::lock_guard<std::mutex> lock(state_mutex_);
        slot_id = last_used_slot_id_;
    }
    while (!is_cancelled()) {
        summary.clear();
        std::string reasoning_text;
        std::string reasoning_key;
        struct CompactToolCallAcc {
            std::string id;
            std::string name;
            std::string arguments;
        };
        std::vector<CompactToolCallAcc> tool_calls;

        const bool use_sys_role = system_events_supported_.load();
        if (!use_sys_role) {
            downgrade_non_initial_system_messages(sum_prefix);
        }
        auto summarize_msgs = build_summarize_messages(sum_prefix, use_sys_role);
        for (const auto& m : compact_tool_turns) {
            summarize_msgs.push_back(m);
        }
        json req = provider_->build_compaction_request(summarize_msgs, tools, model, reasoning_effort_);
        if (provider_->name() == "llama") {
            req["temperature"] = config_.sampler_temperature;
            req["top_p"] = config_.sampler_top_p;
            req["top_k"] = config_.sampler_top_k;
            req["min_p"] = config_.sampler_min_p;
            req["repeat_penalty"] = config_.sampler_repeat_penalty;
            req["timings_per_token"] = true;
        }
        if (provider_->capabilities().supports_slots && !model.empty() && !provider_->base_url().empty()) {
            if (slot_id >= 0) {
                req["id_slot"] = slot_id;
            }
            SlotStateStore store_copy("", "");
            std::string tid_copy;
            {
                std::lock_guard<std::mutex> lock(state_mutex_);
                store_copy = slot_store_;
                tid_copy = thread_id_;
            }
            if (!tid_copy.empty()) {
                store_copy.claim_slot_owner(
                    provider_->base_url(), model, tid_copy, "compact", slot_id >= 0 ? slot_id : 0);
            }
        }

        ProviderStreamCallbacks stream_cbs;
        stream_cbs.on_reasoning_delta = [&](const std::string& rk, const std::string& rtok) {
            if (reasoning_key.empty()) reasoning_key = rk;
            reasoning_text += rtok;
        };
        stream_cbs.on_content_delta = [&](const std::string& tok) {
            summary += tok;
            if (callbacks_.on_compact_token) {
                callbacks_.on_compact_token();
            }
        };
        stream_cbs.on_tool_call_delta = [&](size_t idx, const std::string& id, const std::string& name, const std::string& args) {
            if (idx >= tool_calls.size()) {
                tool_calls.resize(idx + 1);
            }
            if (!id.empty()) {
                tool_calls[idx].id = id;
            }
            if (!name.empty()) {
                tool_calls[idx].name += name;
            }
            if (!args.empty()) {
                tool_calls[idx].arguments += args;
            }
        };
        auto stream_res = provider_->stream_chat_completion(
            http_,
            req,
            stream_cbs,
            [this]() { return is_cancelled(); }
        );
        resp = std::move(stream_res.response);
        if (resp.ok()) {
            if (!tool_calls.empty()) {
                json tc_json = json::array();
                for (size_t i = 0; i < tool_calls.size(); ++i) {
                    if (tool_calls[i].id.empty()) {
                        tool_calls[i].id = "call_compact_" + std::to_string(compact_tool_iter) + "_" + std::to_string(i);
                    }
                    const std::string& raw_args = tool_calls[i].arguments;
                    std::string safe_args = (!raw_args.empty() && json::accept(raw_args))
                        ? raw_args
                        : (raw_args.empty() ? std::string("{}") : json({{"_invalid_arguments", raw_args}}).dump());
                    tc_json.push_back({
                        {"id", tool_calls[i].id},
                        {"type", "function"},
                        {"function", {
                            {"name", tool_calls[i].name},
                            {"arguments", std::move(safe_args)}
                        }}
                    });
                }
                ++compact_tool_iter;
                json amsg = {{"role", "assistant"}, {"tool_calls", std::move(tc_json)}};
                if (!summary.empty()) {
                    amsg["content"] = summary;
                } else {
                    amsg["content"] = nullptr;
                }
                if (!reasoning_text.empty()) {
                    amsg[reasoning_key.empty() ? "reasoning_content" : reasoning_key] = std::move(reasoning_text);
                }
                compact_tool_turns.push_back(std::move(amsg));
                for (const auto& tc : tool_calls) {
                    compact_tool_turns.push_back({
                        {"role", "tool"},
                        {"tool_call_id", tc.id},
                        {"content", "Error: you cannot call a tool, you are in compaction mode"}
                    });
                }
                continue;
            }
            break;
        }
        if (is_cancelled() || resp.error == "Cancelled") {
            if (callbacks_.on_compact_end) callbacks_.on_compact_end();
            if (callbacks_.on_notice) {
                callbacks_.on_notice("Compaction cancelled.");
            }
            return false;
        }
        if (provider_->is_context_exceeded_error(resp) && (sum_prefix.size() > 2 || !compact_tool_turns.empty())) {
            // Pop from the tail instead of index 1 to preserve the KV-cached prefix.
            if (!compact_tool_turns.empty()) {
                while (!compact_tool_turns.empty() &&
                       compact_tool_turns.back().is_object() &&
                       compact_tool_turns.back().value("role", "") == "tool") {
                    compact_tool_turns.pop_back();
                }
                if (!compact_tool_turns.empty() &&
                    compact_tool_turns.back().is_object() &&
                    compact_tool_turns.back().value("role", "") == "assistant" &&
                    compact_tool_turns.back().contains("tool_calls")) {
                    compact_tool_turns.pop_back();
                }
            } else if (sum_prefix.back().is_object() && sum_prefix.back().value("role", "") == "tool") {
                while (sum_prefix.size() > 2 &&
                       sum_prefix.back().is_object() &&
                       sum_prefix.back().value("role", "") == "tool") {
                    sum_prefix.pop_back();
                }
                if (sum_prefix.size() > 2 &&
                    sum_prefix.back().is_object() &&
                    sum_prefix.back().value("role", "") == "assistant" &&
                    sum_prefix.back().contains("tool_calls")) {
                    sum_prefix.pop_back();
                }
            } else {
                sum_prefix.pop_back();
            }
            continue;
        }
        if (provider_->is_invalid_tool_json_error(resp) &&
            sanitize_tool_call_arguments(sum_prefix)) {
            continue;
        }
        if (provider_->is_mid_system_role_error(resp) && system_events_supported_.exchange(false)) {
            downgrade_non_initial_system_messages(sum_prefix);
            {
                std::lock_guard<std::mutex> lock(state_mutex_);
                downgrade_non_initial_system_messages(messages_);
            }
            if (callbacks_.on_notice) {
                callbacks_.on_notice(
                    "Server rejected mid-conversation system role during compaction; falling back to [SYSTEM EVENT] user messages."
                );
            }
            continue;
        }
        std::string err_msg = format_server_error(resp.status, resp.error, resp.body);
        if (!is_non_retryable_http_status(resp.status) && error_retries < config_.max_request_retries) {
            ++error_retries;
            int delay_sec = retry_delay_seconds(error_retries, config_.retry_base_sec);
            if (callbacks_.on_notice) {
                callbacks_.on_notice(
                    "Compaction request failed (" + err_msg + "). Retrying in " +
                    std::to_string(delay_sec) + "s (attempt " +
                    std::to_string(error_retries) + "/" +
                    std::to_string(config_.max_request_retries) + ")..."
                );
            }
            if (!sleep_with_cancel(delay_sec)) {
                if (callbacks_.on_compact_end) callbacks_.on_compact_end();
                if (callbacks_.on_notice) {
                    callbacks_.on_notice("Compaction cancelled.");
                }
                return false;
            }
            continue;
        }
        if (callbacks_.on_compact_end) callbacks_.on_compact_end();
        if (callbacks_.on_error) {
            callbacks_.on_error("Compaction failed: " + err_msg);
        }
        return false;
    }

    if (is_cancelled()) {
        if (callbacks_.on_compact_end) callbacks_.on_compact_end();
        if (callbacks_.on_notice) {
            callbacks_.on_notice("Compaction cancelled.");
        }
        return false;
    }

    if (summary.empty()) {
        if (callbacks_.on_compact_end) callbacks_.on_compact_end();
        if (callbacks_.on_error) {
            callbacks_.on_error("Compaction failed: server returned empty summary.");
        }
        return false;
    }

    std::string start_time;
    std::string user_profile_path;
    {
        std::lock_guard<std::mutex> lock(state_mutex_);
        start_time = conversation_start_time_;
        user_profile_path = config_.user_profile_path;
    }
    MemoryStatus latest_mem_status = memory_.get_status();
    std::string latest_mem_md;
    std::vector<std::string> latest_topics;
    std::vector<JournalEntry> latest_unconsolidated;
    if (latest_mem_status.reachable) {
        latest_mem_md = memory_.read_memory();
        latest_topics = memory_.list_topics();
        latest_unconsolidated = memory_.get_active_journal();
    }
    UserProfile owner_profile;
    (void)load_user_profile(owner_profile, user_profile_path);
    const std::string refreshed_base = build_session_system_prompt(
        system_environment_info(),
        latest_mem_status.reachable,
        latest_mem_md,
        owner_profile,
        latest_unconsolidated,
        start_time
    );

    // Record summary to llama-memory-server
    const bool recorded_compaction = memory_.record_journal(summary, "session_compaction", "normal");

    int new_used = 0;
    bool checkpointed = false;
    std::string cp_summary, cp_reason, cp_at;
    int cp_covered = 0;
    {
        std::lock_guard<std::mutex> lock(state_mutex_);
        // Only compact if no new messages were added while summarizing
        if (messages_.size() == snapshot.size()) {
            mem_status_ = std::move(latest_mem_status);
            if (recorded_compaction) {
                mem_status_.unconsolidated_count += 1;
            }
            memory_markdown_ = std::move(latest_mem_md);
            memory_topics_ = std::move(latest_topics);
            unconsolidated_memories_ = std::move(latest_unconsolidated);
            base_system_prompt_ = refreshed_base;
            apply_compaction_summary(
                messages_,
                base_system_prompt_,
                summary,
                reason
            );
            used_tokens_ = estimate_tokens(messages_);
            new_used = used_tokens_;

            // Checkpoint the compaction into the thread log so a resumed
            // session rebuilds its live context from the summary instead of
            // re-prefilling (and re-compacting) the full raw history.
            if (!thread_messages_.empty()) {
                nlohmann::json cp;
                cp["summary"] = summary;
                cp["reason"] = reason.empty() ? std::string("manual") : reason;
                cp["covered_count"] = static_cast<int>(thread_messages_.size());
                cp["compacted_at"] = MemoryStore::utc_iso_now();
                thread_compaction_marks_.push_back(cp);
                cp_summary = cp.value("summary", std::string());
                cp_reason = cp.value("reason", std::string());
                cp_covered = cp.value("covered_count", 0);
                cp_at = cp.value("compacted_at", std::string());
                thread_compaction_ = std::move(cp);
                checkpointed = true;
            }
            slot_evaluated_on_server_ = false;
            resumed_from_disk_ = false;
            last_used_slot_id_ = -1;
            last_saved_prefix_hash_.clear();
            cached_tools_.reset();
        } else {
            if (callbacks_.on_compact_end) callbacks_.on_compact_end();
            return false;
        }
    }
    invalidate_current_thread_slot_state();
    if (checkpointed) {
        persist_thread();
    }

    if (callbacks_.on_compact_end) {
        callbacks_.on_compact_end();
    }
    const bool marker_emitted = callbacks_.on_compacted && checkpointed;
    if (marker_emitted) {
        callbacks_.on_compacted(cp_summary, cp_reason, cp_covered, cp_at);
    } else if (callbacks_.on_notice) {
        // Legacy notice: only when no compaction marker was emitted
        // (temporary sessions), so the same event is never shown twice.
        int old_pct = max_tok > 0 ? (prev_used * 100 / max_tok) : 0;
        callbacks_.on_notice(
            "Context compacted (" + reason + "): " + format_context_bar(new_used, max_tok) +
            " (was " + std::to_string(old_pct) + "% / " + std::to_string(prev_used) + ")"
        );
    }
    if (callbacks_.on_stats_updated) {
        callbacks_.on_stats_updated();
    }
    return true;
}

bool Agent::is_slot_save_unsupported_locked(const std::string& prov, const std::string& url) const {
    return slot_save_unsupported_ &&
           slot_support_checked_provider_ == prov &&
           slot_support_checked_url_ == url;
}

void Agent::mark_slot_save_unsupported(const std::string& prov, const std::string& url) {
    std::lock_guard<std::mutex> lock(state_mutex_);
    if (provider_ && provider_->name() == prov && provider_->base_url() == url) {
        slot_save_unsupported_ = true;
        slot_support_checked_provider_ = prov;
        slot_support_checked_url_ = url;
    }
}

nlohmann::json Agent::get_or_init_cached_tools() {
    {
        std::lock_guard<std::mutex> lock(state_mutex_);
        if (cached_tools_.has_value()) {
            return *cached_tools_;
        }
    }
    json tools = build_tool_schema(active_model_modalities());
    for (const auto& t : toolsets_.build_tool_schemas()) {
        tools.push_back(t);
    }
    {
        std::lock_guard<std::mutex> lock(state_mutex_);
        if (!cached_tools_.has_value()) {
            cached_tools_ = tools;
        }
        return *cached_tools_;
    }
}

void Agent::invalidate_current_thread_slot_state() {
    std::string tid;
    SlotStateStore store_copy("", "");
    {
        std::lock_guard<std::mutex> lock(state_mutex_);
        tid = thread_id_;
        store_copy = slot_store_;
    }
    if (!tid.empty()) {
        store_copy.invalidate_thread(tid);
    }
}

void Agent::update_slot_save_config(bool enabled, std::string slot_save_path, int min_tokens) {
    bool path_changed = false;
    {
        std::lock_guard<std::mutex> lock(state_mutex_);
        path_changed = (config_.slot_save_path != slot_save_path);
        config_.slot_save_enabled = enabled;
        config_.slot_save_path = std::move(slot_save_path);
        config_.slot_save_min_tokens = std::max(0, min_tokens);
        slot_store_.set_slot_save_path_override(config_.slot_save_path);
        if (path_changed || !enabled) {
            last_saved_prefix_hash_.clear();
        }
    }
    if (!enabled || path_changed) {
        cancel_and_wait_idle_slot_save();
    }
}

bool Agent::has_saved_slot_for_current_thread() const {
    std::string tid;
    std::string model;
    std::string prov_name;
    std::string base_url;
    std::string effort;
    std::vector<json> msgs;
    SlotStateStore store_copy("", "");
    {
        std::lock_guard<std::mutex> lock(state_mutex_);
        if (!config_.slot_save_enabled || !provider_ || !provider_->capabilities().supports_slots) {
            return false;
        }
        tid = thread_id_;
        model = active_model_;
        prov_name = provider_->name();
        base_url = provider_->base_url();
        effort = reasoning_effort_;
        msgs = messages_;
        store_copy = slot_store_;
    }
    auto meta = store_copy.load_metadata(tid);
    if (!meta.has_value()) return false;
    return store_copy.is_metadata_valid_for(*meta, tid, model, prov_name, base_url, effort, msgs);
}

void Agent::cancel_and_wait_idle_slot_save() {
    slot_save_cancel_.store(true);
    {
        std::lock_guard<std::mutex> lock(slot_mu_);
        slot_save_pending_ = false;
        pending_slot_snapshot_.reset();
    }
    slot_cv_.notify_all();
    std::unique_lock<std::mutex> lock(slot_mu_);
    slot_cv_.wait(lock, [this]() { return !slot_save_in_flight_ && !slot_save_pending_; });
}

bool Agent::wait_for_idle_slot_save(int timeout_ms) {
    std::unique_lock<std::mutex> lock(slot_mu_);
    return slot_cv_.wait_for(
        lock,
        std::chrono::milliseconds(std::max(0, timeout_ms)),
        [this]() { return !slot_save_in_flight_ && !slot_save_pending_; }
    );
}

void Agent::schedule_idle_slot_save() {
    SlotSaveSnapshot snap;
    {
        std::lock_guard<std::mutex> lock(state_mutex_);
        if (!config_.slot_save_enabled || !provider_ || !provider_->capabilities().supports_slots) {
            return;
        }
        if (!slot_evaluated_on_server_ || thread_id_.empty() || active_model_.empty()) {
            return;
        }
        const std::string prov_name = provider_->name();
        const std::string base_url = provider_->base_url();
        if (base_url.empty() || is_slot_save_unsupported_locked(prov_name, base_url)) {
            return;
        }
        if (used_tokens_ < config_.slot_save_min_tokens || messages_.empty()) {
            return;
        }
        const std::string hash = SlotStateStore::compute_prefix_hash(messages_, messages_.size());
        if (hash == last_saved_prefix_hash_) {
            return;
        }
        snap.thread_id = thread_id_;
        snap.model = active_model_;
        snap.provider_name = prov_name;
        snap.base_url = base_url;
        snap.reasoning_effort = reasoning_effort_;
        snap.messages = messages_;
        snap.used_tokens = used_tokens_;
        snap.preferred_slot_id = last_used_slot_id_;
        snap.prefix_hash = hash;
    }

    slot_save_cancel_.store(false);
    {
        std::lock_guard<std::mutex> lock(slot_mu_);
        if (slot_worker_stopping_) return;
        if (!slot_save_thread_.joinable()) {
            slot_save_thread_ = std::thread(&Agent::slot_save_worker_loop, this);
        }
        pending_slot_snapshot_ = std::move(snap);
        slot_save_pending_ = true;
    }
    slot_cv_.notify_one();
}

void Agent::slot_save_worker_loop() {
    while (true) {
        SlotSaveSnapshot snap;
        {
            std::unique_lock<std::mutex> lock(slot_mu_);
            slot_cv_.wait(lock, [this]() { return slot_worker_stopping_ || slot_save_pending_; });
            if (slot_worker_stopping_ && !slot_save_pending_) {
                return;
            }
            if (!pending_slot_snapshot_.has_value()) {
                slot_save_pending_ = false;
                slot_cv_.notify_all();
                continue;
            }
            snap = std::move(*pending_slot_snapshot_);
            pending_slot_snapshot_.reset();
            slot_save_pending_ = false;
            slot_save_in_flight_ = true;
        }

        (void)execute_idle_slot_save(snap);

        {
            std::lock_guard<std::mutex> lock(slot_mu_);
            slot_save_in_flight_ = false;
        }
        slot_cv_.notify_all();
    }
}

bool Agent::execute_idle_slot_save(const SlotSaveSnapshot& snap) {
    if (slot_save_cancel_.load()) return false;

    std::unique_ptr<Provider> slot_provider;
    SlotStateStore store_copy("", "");
    {
        std::lock_guard<std::mutex> lock(state_mutex_);
        if (!config_.slot_save_enabled || !provider_ || !provider_->capabilities().supports_slots) {
            return false;
        }
        if (thread_id_ != snap.thread_id || active_model_ != snap.model ||
            provider_->name() != snap.provider_name || provider_->base_url() != snap.base_url ||
            is_slot_save_unsupported_locked(snap.provider_name, snap.base_url)) {
            return false;
        }
        slot_provider = Provider::create(snap.base_url, snap.provider_name);
        store_copy = slot_store_;
    }

    auto owner = store_copy.current_slot_owner(snap.base_url, snap.model);
    if (owner.has_value() && owner->owner_id != snap.thread_id) {
        return false;
    }

    const ServerSlotProbe sp = slot_provider->probe_server_slots(slot_http_, snap.model, 1500);
    if (slot_save_cancel_.load()) return false;
    if (!sp.slots_endpoint_supported) {
        mark_slot_save_unsupported(snap.provider_name, snap.base_url);
        return false;
    }
    if (!sp.reachable || !sp.healthy) {
        return false;
    }

    std::optional<ServerSlotDetail> chosen;
    if (snap.preferred_slot_id >= 0) {
        for (const auto& s : sp.slot_details) {
            if (s.id == snap.preferred_slot_id && !s.is_processing) {
                chosen = s;
                break;
            }
        }
    }
    if (!chosen.has_value() && sp.idle_slot_id.has_value()) {
        for (const auto& s : sp.slot_details) {
            if (s.id == *sp.idle_slot_id && !s.is_processing) {
                chosen = s;
                break;
            }
        }
        if (!chosen.has_value()) {
            ServerSlotDetail fallback;
            fallback.id = *sp.idle_slot_id;
            chosen = fallback;
        }
    }
    if (!chosen.has_value() || chosen->id < 0) {
        return false;
    }
    if (chosen->has_prompt_tokens && chosen->n_prompt_tokens == 0) {
        return false;
    }

    owner = store_copy.current_slot_owner(snap.base_url, snap.model);
    if (owner.has_value() && owner->owner_id != snap.thread_id) {
        return false;
    }
    if (slot_save_cancel_.load()) return false;

    const std::string filename = SlotStateStore::slot_filename_for_thread(snap.thread_id);
    if (filename.empty()) return false;

    const SlotActionResult res = slot_provider->save_slot_ex(
        slot_http_,
        snap.model,
        chosen->id,
        filename,
        15000,
        [this]() { return slot_save_cancel_.load(); }
    );
    if (res.not_supported) {
        mark_slot_save_unsupported(snap.provider_name, snap.base_url);
        return false;
    }
    if (!res.ok || slot_save_cancel_.load()) {
        return false;
    }

    owner = store_copy.current_slot_owner(snap.base_url, snap.model);
    if (owner.has_value() && owner->owner_id != snap.thread_id) {
        return false;
    }

    ThreadSlotMetadata meta;
    meta.thread_id = snap.thread_id;
    meta.filename = filename;
    meta.model = snap.model;
    meta.provider = snap.provider_name;
    meta.base_url = snap.base_url;
    meta.reasoning_effort = snap.reasoning_effort;
    meta.message_count = snap.messages.size();
    meta.prefix_hash = snap.prefix_hash;
    meta.estimated_tokens = snap.used_tokens;
    meta.n_saved_tokens = res.n_tokens > 0
        ? res.n_tokens
        : (chosen->has_prompt_tokens ? chosen->n_prompt_tokens : 0);
    meta.slot_id = chosen->id;
    meta.id_task = chosen->id_task;
    meta.server_reports_slot_tokens = chosen->has_prompt_tokens;
    if (!store_copy.slot_save_path_override().empty()) {
        std::error_code ec;
        meta.local_file_verified = std::filesystem::exists(
            std::filesystem::path(store_copy.slot_save_path_override()) / filename, ec);
    }
    meta.saved_at = static_cast<int64_t>(std::time(nullptr));

    {
        std::lock_guard<std::mutex> lock(state_mutex_);
        if (slot_save_cancel_.load() || thread_id_ != snap.thread_id ||
            messages_.size() < snap.messages.size() ||
            SlotStateStore::compute_prefix_hash(messages_, snap.messages.size()) != snap.prefix_hash) {
            return false;
        }
        if (!store_copy.save_metadata(meta)) {
            return false;
        }
        last_saved_prefix_hash_ = snap.prefix_hash;
        last_used_slot_id_ = chosen->id;
    }
    return true;
}

std::optional<int> Agent::maybe_restore_slot_before_inference() {
    std::string tid;
    std::string model;
    std::string prov_name;
    std::string base_url;
    std::string effort;
    std::vector<json> msgs;
    bool resumed = false;
    SlotStateStore store_copy("", "");
    {
        std::lock_guard<std::mutex> lock(state_mutex_);
        if (!config_.slot_save_enabled || !provider_ || !provider_->capabilities().supports_slots) {
            return std::nullopt;
        }
        prov_name = provider_->name();
        base_url = provider_->base_url();
        if (base_url.empty() || active_model_.empty() || thread_id_.empty() ||
            is_slot_save_unsupported_locked(prov_name, base_url)) {
            return std::nullopt;
        }
        tid = thread_id_;
        model = active_model_;
        effort = reasoning_effort_;
        msgs = messages_;
        resumed = resumed_from_disk_;
        store_copy = slot_store_;
    }

    const auto meta = store_copy.load_metadata(tid);
    if (!meta.has_value()) {
        return std::nullopt;
    }
    if (!store_copy.is_metadata_valid_for(*meta, tid, model, prov_name, base_url, effort, msgs)) {
        store_copy.invalidate_thread(tid);
        return std::nullopt;
    }

    const auto owner = store_copy.current_slot_owner(base_url, model);
    const bool owner_mismatch = !owner.has_value() || owner->owner_id != tid;

    const ServerSlotProbe sp = provider_->probe_server_slots(http_, model, 1500);
    if (!sp.slots_endpoint_supported) {
        mark_slot_save_unsupported(prov_name, base_url);
        return std::nullopt;
    }
    if (!sp.reachable || !sp.healthy) {
        return std::nullopt;
    }

    std::optional<ServerSlotDetail> chosen;
    for (const auto& s : sp.slot_details) {
        if (s.id == meta->slot_id && !s.is_processing) {
            chosen = s;
            break;
        }
    }
    if (!chosen.has_value() && sp.idle_slot_id.has_value()) {
        for (const auto& s : sp.slot_details) {
            if (s.id == *sp.idle_slot_id && !s.is_processing) {
                chosen = s;
                break;
            }
        }
        if (!chosen.has_value()) {
            ServerSlotDetail fallback;
            fallback.id = *sp.idle_slot_id;
            chosen = fallback;
        }
    }
    if (!chosen.has_value() || chosen->id < 0) {
        return std::nullopt;
    }

    bool slot_matches = !owner_mismatch;
    if (meta->server_reports_slot_tokens) {
        if (!chosen->has_prompt_tokens || chosen->n_prompt_tokens < meta->n_saved_tokens) {
            slot_matches = false;
        }
        if (meta->id_task >= 0 && chosen->id_task >= 0 && chosen->id_task != meta->id_task) {
            slot_matches = false;
        }
    } else if (resumed) {
        slot_matches = false;
    }

    if (slot_matches) {
        std::lock_guard<std::mutex> lock(state_mutex_);
        last_used_slot_id_ = chosen->id;
        resumed_from_disk_ = false;
        return chosen->id;
    }

    const SlotActionResult res = provider_->restore_slot_ex(
        http_,
        model,
        chosen->id,
        meta->filename,
        15000,
        [this]() { return is_cancelled(); }
    );
    if (res.not_supported) {
        mark_slot_save_unsupported(prov_name, base_url);
        return std::nullopt;
    }
    if (!res.ok) {
        store_copy.invalidate_thread(tid);
        return std::nullopt;
    }

    store_copy.claim_slot_owner(base_url, model, tid, "agent", chosen->id);
    {
        std::lock_guard<std::mutex> lock(state_mutex_);
        last_used_slot_id_ = chosen->id;
        resumed_from_disk_ = false;
    }
    return chosen->id;
}

} // namespace ciel
