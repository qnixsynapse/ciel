#include "tui.hpp"
#include "markdown.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <csignal>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <poll.h>
#include <sstream>
#include <sys/ioctl.h>
#include <sys/wait.h>
#include <termios.h>
#include <unistd.h>

namespace ciel {

namespace {

struct SlashPopupItem {
    std::string label;
    std::string fill;
    std::string desc;
    bool add_space = false;
};

std::vector<SlashPopupItem> build_slash_popup_items(const std::string& input_buf) {
    if (input_buf.empty() || input_buf[0] != '/') return {};
    static const std::vector<SlashPopupItem> kTop = {
        {"/help",     "/help",     "Show available commands", false},
        {"/toolsets", "/toolsets", "Open interactive MCP toolsets menu", false},
        {"/jobs",     "/jobs",     "Open background jobs view", false},
        {"/models",   "/models",   "List or select a model", true},
        {"/efforts",  "/efforts",  "Set reasoning effort", true},
        {"/expand",   "/expand",   "Toggle tool output expansion", false},
        {"/compact",  "/compact",  "Compact conversation context", false},
        {"/dream",    "/dream",    "Run memory consolidation dream", false},
        {"/image",    "/image",    "Attach an image file", true},
        {"/audio",    "/audio",    "Attach an audio file", true},
        {"/video",    "/video",    "Attach a video file", true},
        {"/new",      "/new",      "Start a new chat thread", false},
        {"/clear",    "/clear",    "Clear the current screen", false},
        {"/quit",     "/quit",     "Exit Ciel", false},
        {"/exit",     "/exit",     "Exit Ciel", false},
    };
    const size_t sp = input_buf.find(' ');
    std::vector<SlashPopupItem> out;
    if (sp == std::string::npos) {
        for (const auto& it : kTop) {
            if (it.label.rfind(input_buf, 0) == 0) out.push_back(it);
        }
        return out;
    }
    const std::string cmd = input_buf.substr(0, sp);
    const std::string rest = input_buf.substr(sp + 1);
    if (rest.find(' ') != std::string::npos) return {};
    std::vector<SlashPopupItem> subs;
    if (cmd == "/toolsets") {
        subs = {
            {"list",    "/toolsets list",    "List configured toolsets", false},
            {"add",     "/toolsets add",     "Add: /toolsets add <name> <url>", true},
            {"remove",  "/toolsets remove",  "Remove a toolset", true},
            {"enable",  "/toolsets enable",  "Enable a toolset", true},
            {"disable", "/toolsets disable", "Disable a toolset", true},
            {"auth",    "/toolsets auth",    "Authorize OAuth 2.1", true},
        };
    } else if (cmd == "/jobs") {
        subs = {
            {"kill", "/jobs kill", "Kill a running job by ID", true},
        };
    } else if (cmd == "/efforts") {
        subs = {
            {"default", "/efforts default", "Server default", false},
            {"none",    "/efforts none",    "Disable reasoning", false},
            {"minimal", "/efforts minimal", "Minimal reasoning", false},
            {"low",     "/efforts low",     "Low reasoning", false},
            {"medium",  "/efforts medium",  "Medium reasoning", false},
            {"high",    "/efforts high",    "High reasoning", false},
            {"xhigh",   "/efforts xhigh",   "Extra-high reasoning", false},
            {"max",     "/efforts max",     "Maximum reasoning", false},
        };
    }
    for (const auto& it : subs) {
        if (it.label.rfind(rest, 0) == 0) out.push_back(it);
    }
    return out;
}

} // namespace



namespace {

struct termios g_orig_termios;
bool g_has_orig_termios = false;
std::atomic<bool> g_winch_received{false};

void handle_sigwinch(int) {
    g_winch_received.store(true);
}

// Counts UTF-8 codepoints (approximate display columns for BMP/ASCII/box-drawing).
int utf8_cols(const std::string& s) {
    int count = 0;
    for (unsigned char c : s) {
        if ((c & 0xC0) != 0x80) {
            ++count;
        }
    }
    return count;
}

// Advances byte offset by 1 UTF-8 codepoint backward.
size_t utf8_prev(const std::string& s, size_t pos) {
    if (pos == 0) return 0;
    --pos;
    while (pos > 0 && (static_cast<unsigned char>(s[pos]) & 0xC0) == 0x80) {
        --pos;
    }
    return pos;
}

// Advances byte offset by 1 UTF-8 codepoint forward.
size_t utf8_next(const std::string& s, size_t pos) {
    if (pos >= s.size()) return s.size();
    ++pos;
    while (pos < s.size() && (static_cast<unsigned char>(s[pos]) & 0xC0) == 0x80) {
        ++pos;
    }
    return pos;
}


std::vector<std::string> wrap_text(const std::string& text, int max_cols) {
    std::vector<std::string> out;
    if (max_cols < 4) max_cols = 4;

    std::istringstream iss(text);
    std::string raw_line;
    bool any_line = false;
    while (std::getline(iss, raw_line, '\n')) {
        any_line = true;
        if (!raw_line.empty() && raw_line.back() == '\r') {
            raw_line.pop_back();
        }
        if (raw_line.empty()) {
            out.emplace_back("");
            continue;
        }
        size_t i = 0;
        while (i < raw_line.size()) {
            size_t start = i;
            int cols = 0;
            size_t last_space = std::string::npos;
            bool seen_non_space = false;
            while (i < raw_line.size()) {
                size_t next = utf8_next(raw_line, i);
                if (cols + 1 > max_cols) {
                    if (last_space != std::string::npos && last_space > start) {
                        i = last_space + 1;
                    }
                    break;
                }
                if (raw_line[i] == ' ') {
                    if (seen_non_space) {
                        last_space = i;
                    }
                } else {
                    seen_non_space = true;
                }
                ++cols;
                i = next;
            }
            if (i == start) {
                i = utf8_next(raw_line, start);
            }
            std::string seg = raw_line.substr(start, i - start);
            while (!seg.empty() && seg.back() == ' ' && i < raw_line.size()) {
                seg.pop_back();
            }
            out.push_back(std::move(seg));
        }
    }
    if (!any_line) {
        out.emplace_back("");
    }
    return out;
}

std::string pad_spaces(int n) {
    return n > 0 ? std::string(static_cast<size_t>(n), ' ') : "";
}

void write_all(int fd, const std::string& data) {
    size_t off = 0;
    while (off < data.size()) {
        ssize_t n = write(fd, data.data() + off, data.size() - off);
        if (n <= 0) break;
        off += static_cast<size_t>(n);
    }
}

constexpr size_t kMaxImageBytes = 10 * 1024 * 1024;
constexpr size_t kMaxMediaBytes = 25 * 1024 * 1024;
constexpr size_t kMaxImagesPerPrompt = 8;

std::string to_lower_ascii(std::string s) {
    for (char& c : s) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    return s;
}

std::string trim_ascii(const std::string& s) {
    size_t start = 0;
    while (start < s.size() && (s[start] == ' ' || s[start] == '\t' || s[start] == '\r' || s[start] == '\n')) {
        ++start;
    }
    size_t end = s.size();
    while (end > start && (s[end - 1] == ' ' || s[end - 1] == '\t' || s[end - 1] == '\r' || s[end - 1] == '\n')) {
        --end;
    }
    return s.substr(start, end - start);
}

bool run_clipboard_cmd(const std::vector<std::string>& args, std::string& out, size_t max_bytes) {
    out.clear();
    if (args.empty()) return false;

    int fds[2]{-1, -1};
    if (pipe(fds) != 0) return false;

    pid_t pid = fork();
    if (pid < 0) {
        close(fds[0]);
        close(fds[1]);
        return false;
    }
    if (pid == 0) {
        dup2(fds[1], STDOUT_FILENO);
        int devnull = open("/dev/null", O_WRONLY);
        if (devnull >= 0) {
            dup2(devnull, STDERR_FILENO);
            close(devnull);
        }
        close(fds[0]);
        close(fds[1]);

        std::vector<char*> c_args;
        c_args.reserve(args.size() + 1);
        for (const auto& a : args) {
            c_args.push_back(const_cast<char*>(a.c_str()));
        }
        c_args.push_back(nullptr);
        execvp(c_args[0], c_args.data());
        _exit(127);
    }

    close(fds[1]);
    char buf[8192];
    bool too_large = false;
    while (true) {
        ssize_t n = read(fds[0], buf, sizeof(buf));
        if (n > 0) {
            if (out.size() + static_cast<size_t>(n) > max_bytes) {
                too_large = true;
                break;
            }
            out.append(buf, static_cast<size_t>(n));
        } else if (n == 0) {
            break;
        } else if (errno != EINTR) {
            break;
        }
    }
    close(fds[0]);

    int status = 0;
    while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
    return !too_large && WIFEXITED(status) && WEXITSTATUS(status) == 0;
}

std::string pick_image_mime_from_targets(const std::string& targets_text) {
    const char* preferred[] = {"image/png", "image/jpeg", "image/webp", "image/gif"};
    for (const char* mime : preferred) {
        std::istringstream iss(targets_text);
        std::string line;
        while (std::getline(iss, line)) {
            if (trim_ascii(line) == mime) {
                return mime;
            }
        }
    }
    return {};
}

ClipboardData read_system_clipboard() {
    std::string targets;
    std::string data;

    if (std::getenv("WAYLAND_DISPLAY") != nullptr &&
        run_clipboard_cmd({"wl-paste", "--list-types"}, targets, 64 * 1024)) {
        std::string img_mime = pick_image_mime_from_targets(targets);
        if (!img_mime.empty() &&
            run_clipboard_cmd({"wl-paste", "--no-newline", "--type", img_mime}, data, kMaxImageBytes) &&
            !data.empty()) {
            return ClipboardData{ClipboardData::Kind::Image, std::move(data), img_mime};
        }
        if (run_clipboard_cmd({"wl-paste", "--no-newline"}, data, 1024 * 1024) && !data.empty()) {
            return ClipboardData{ClipboardData::Kind::Text, std::move(data), "text/plain"};
        }
    }

    if (std::getenv("DISPLAY") != nullptr &&
        run_clipboard_cmd({"xclip", "-selection", "clipboard", "-t", "TARGETS", "-o"}, targets, 64 * 1024)) {
        std::string img_mime = pick_image_mime_from_targets(targets);
        if (!img_mime.empty() &&
            run_clipboard_cmd({"xclip", "-selection", "clipboard", "-t", img_mime, "-o"}, data, kMaxImageBytes) &&
            !data.empty()) {
            return ClipboardData{ClipboardData::Kind::Image, std::move(data), img_mime};
        }
        if ((run_clipboard_cmd({"xclip", "-selection", "clipboard", "-t", "UTF8_STRING", "-o"}, data, 1024 * 1024) ||
             run_clipboard_cmd({"xclip", "-selection", "clipboard", "-o"}, data, 1024 * 1024)) &&
            !data.empty()) {
            return ClipboardData{ClipboardData::Kind::Text, std::move(data), "text/plain"};
        }
    }

    return {};
}

} // namespace

Tui::Tui() : last_activity_(std::chrono::steady_clock::now()) {
    if (pipe(wakeup_pipe_) != 0) {
        wakeup_pipe_[0] = -1;
        wakeup_pipe_[1] = -1;
    } else {
        for (int fd : wakeup_pipe_) {
            int flags = fcntl(fd, F_GETFL, 0);
            if (flags >= 0) {
                fcntl(fd, F_SETFL, flags | O_NONBLOCK);
            }
        }
    }
}

Tui::~Tui() {
    leave_raw_mode();
    if (wakeup_pipe_[0] >= 0) close(wakeup_pipe_[0]);
    if (wakeup_pipe_[1] >= 0) close(wakeup_pipe_[1]);
}

bool Tui::enter_raw_mode() {
    if (!isatty(STDIN_FILENO) || !isatty(STDOUT_FILENO)) {
        return false;
    }
    if (tcgetattr(STDIN_FILENO, &g_orig_termios) == -1) {
        return false;
    }
    g_has_orig_termios = true;

    struct termios raw = g_orig_termios;
    raw.c_iflag &= ~(BRKINT | ICRNL | INPCK | ISTRIP | IXON);
    raw.c_oflag &= ~(OPOST);
    raw.c_cflag |= (CS8);
    raw.c_lflag &= ~(ECHO | ICANON | IEXTEN | ISIG);
    raw.c_cc[VMIN] = 0;
    raw.c_cc[VTIME] = 0;

    if (tcsetattr(STDIN_FILENO, TCSAFLUSH, &raw) == -1) {
        return false;
    }
    raw_active_ = true;

    struct sigaction sa{};
    sa.sa_handler = handle_sigwinch;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGWINCH, &sa, nullptr);

    update_terminal_size();
    // Alternate screen + enable SGR mouse wheel + bracketed paste + show cursor
    write_all(STDOUT_FILENO, "\x1b[?1049h\x1b[?1000h\x1b[?1006h\x1b[?2004h\x1b[2J");
    return true;
}

void Tui::leave_raw_mode() {
    if (!raw_active_) return;
    raw_active_ = false;
    write_all(STDOUT_FILENO, "\x1b[?2004l\x1b[?1006l\x1b[?1000l\x1b[?25h\x1b[?1049l");
    if (g_has_orig_termios) {
        tcsetattr(STDIN_FILENO, TCSAFLUSH, &g_orig_termios);
    }
}

void Tui::update_terminal_size() {
    struct winsize ws{};
    if (ioctl(STDOUT_FILENO, TIOCGWINSZ, &ws) == 0 && ws.ws_col > 0 && ws.ws_row > 0) {
        cols_ = ws.ws_col;
        rows_ = ws.ws_row;
    }
}

void LiveTpsTracker::reset() noexcept {
    has_last_ = false;
    ema_ = 0.0;
    last_ = {};
}

void LiveTpsTracker::record_chunk() noexcept {
    const auto now = std::chrono::steady_clock::now();
    if (has_last_) {
        const double dt = std::chrono::duration<double>(now - last_).count();
        const double inst_tps = std::min(160.0, 1.0 / std::max(0.008, dt));
        ema_ = ema_ > 0.1 ? (ema_ * 0.72 + inst_tps * 0.28) : inst_tps;
    } else {
        has_last_ = true;
        ema_ = 24.0; // seed a typical decode rate until the first interval lands
    }
    last_ = now;
}

void LiveTpsTracker::decay(double dt_sec) noexcept {
    if (has_last_) {
        ema_ *= std::exp(-3.5 * dt_sec);
    }
}

std::vector<std::string> Tui::layout_transient_reasoning(const std::string& text, int width) {
    if (text.empty()) return {};
    std::string norm;
    norm.reserve(text.size());
    for (size_t i = 0; i < text.size(); ++i) {
        char c = text[i];
        if (c == '\r') {
            if (i + 1 < text.size() && text[i + 1] == '\n') {
                ++i;
            }
            norm.push_back('\n');
        } else if (c == '\t') {
            norm.append("    ");
        } else {
            norm.push_back(c);
        }
    }
    auto wrapped = wrap_text(norm, std::max(10, width - 4));
    if (wrapped.size() > 1) {
        return {wrapped.back()};
    }
    return wrapped;
}

std::string Tui::compose_metrics_line(bool busy, const std::string& transient_status, double live_tps, uint64_t reasoning_chunks) {
    // Explicit statuses (prefill progress, compaction) take precedence over speed.
    if (!transient_status.empty()) return transient_status;
    if (!busy || live_tps <= 0.1) return "";
    std::ostringstream oss;
    oss << std::fixed << std::setprecision(1) << live_tps << " t/s";
    if (reasoning_chunks > 0) oss << " · reason " << reasoning_chunks;
    return oss.str();
}

std::string Tui::resolve_header_status(const TuiHeaderState& header, bool has_transient_reasoning) {
    if (has_transient_reasoning || header.status_text == "Reasoning") {
        return "Reasoning";
    }
    if (!header.status_text.empty()) {
        if (header.status_text == "Idle" && header.busy) {
            return "Working";
        }
        return header.status_text;
    }
    return header.busy ? "Working" : "Idle";
}

BgJobsBadge Tui::format_bg_jobs_badge(const BgJobBadgeCounts& counts) {
    if (counts.running > 0) {
        std::string run_str = std::to_string(counts.running) +
            (counts.running == 1 ? " bg job" : " bg jobs");
        if (counts.warnings > 0) {
            return {BgBadgeTone::Warning, "⚠ " + run_str + " · /jobs"};
        }
        return {BgBadgeTone::Running, run_str + " · /jobs"};
    }
    if (counts.failed > 0 && counts.done > 0) {
        return {BgBadgeTone::Failed,
                "✖ " + std::to_string(counts.failed) + " failed, " +
                std::to_string(counts.done) + " done · /jobs"};
    }
    if (counts.failed > 0) {
        return {BgBadgeTone::Failed, "✖ " + std::to_string(counts.failed) + " failed · /jobs"};
    }
    if (counts.done > 0) {
        return {BgBadgeTone::Done, "✔ " + std::to_string(counts.done) + " done · /jobs"};
    }
    if (counts.warnings > 0) {
        return {BgBadgeTone::Warning,
                "⚠ " + std::to_string(counts.warnings) +
                (counts.warnings == 1 ? " notice" : " notices") + " · /jobs"};
    }
    return {BgBadgeTone::None, ""};
}

std::string Tui::format_jobs_overlay_row(const BgJobSnapshot& jb, bool selected) {
    std::string timing;
    if (jb.status == "running") {
        timing = std::to_string(static_cast<int>(jb.elapsed_seconds)) + "s";
    } else {
        timing = std::to_string(static_cast<int>(jb.elapsed_seconds)) + "s total, " +
                 std::to_string(static_cast<int>(jb.bg_seconds)) + "s bg";
    }
    std::string line_meta = std::to_string(jb.total_lines) + "L";
    if (!jb.log_path.empty()) {
        line_meta += " →file";
    }
    std::string task = jb.task_description.empty() ? "Background Python job" : jb.task_description;
    return std::string(selected ? " ▸ #" : "   #") + std::to_string(jb.id) +
        " [" + jb.status + " " + timing + " · " + line_meta + "] " + task;
}

std::string Tui::truncate_command(const std::string& cmd, int max_chars) {
    if (max_chars < 8) max_chars = 8;
    std::string flat;
    flat.reserve(cmd.size());
    bool prev_space = false;
    for (char c : cmd) {
        if (c == '\n' || c == '\r' || c == '\t') {
            if (!prev_space && !flat.empty()) {
                flat.push_back(' ');
                prev_space = true;
            }
        } else {
            flat.push_back(c);
            prev_space = (c == ' ');
        }
    }
    while (!flat.empty() && flat.back() == ' ') flat.pop_back();
    if (utf8_cols(flat) <= max_chars) {
        return flat;
    }
    size_t byte_pos = 0;
    int count = 0;
    while (byte_pos < flat.size() && count < max_chars - 3) {
        byte_pos = utf8_next(flat, byte_pos);
        ++count;
    }
    return flat.substr(0, byte_pos) + "...";
}

std::vector<VisualLine> Tui::layout_block(const DisplayBlock& b, int width) {
    std::vector<VisualLine> lines;
    int body_width = std::max(10, width - 3);

    switch (b.kind) {
        case BlockKind::UserMessage: {
            auto wrapped = wrap_text(b.text, body_width);
            for (size_t i = 0; i < wrapped.size(); ++i) {
                lines.push_back(VisualLine{
                    i == 0 ? "❯ " : "  ",
                    wrapped[i],
                    i == 0,
                    false
                });
            }
            break;
        }
        case BlockKind::AgentProse: {
            auto rendered = render_markdown(b.text, body_width);
            for (size_t i = 0; i < rendered.size(); ++i) {
                lines.push_back(VisualLine{
                    i == 0 ? "● " : "  ",
                    rendered[i],
                    i == 0,
                    false
                });
            }
            break;
        }
        case BlockKind::ToolAction: {
            auto normalize_multiline = [](const std::string& raw) {
                std::string out;
                out.reserve(raw.size());
                for (size_t i = 0; i < raw.size(); ++i) {
                    char c = raw[i];
                    if (c == '\r') {
                        if (i + 1 < raw.size() && raw[i + 1] == '\n') {
                            ++i;
                        }
                        out.push_back('\n');
                    } else if (c == '\t') {
                        out.append("    ");
                    } else {
                        out.push_back(c);
                    }
                }
                while (!out.empty() && out.back() == '\n') {
                    out.pop_back();
                }
                return out;
            };

            auto append_single_diff = [&](const FileDiff& fd) {
                int hdr_width = std::max(10, width - 6);
                auto hdr_wrapped = wrap_text(fd.path, hdr_width);
                for (size_t i = 0; i < hdr_wrapped.size(); ++i) {
                    VisualLine vl;
                    vl.prefix = (i == 0) ? "    └ " : "      ";
                    vl.text = std::move(hdr_wrapped[i]);
                    vl.diff_style = VisualLine::DiffStyle::Header;
                    lines.push_back(std::move(vl));
                }
                if (fd.is_binary) {
                    VisualLine vl;
                    vl.prefix = "      └ ";
                    vl.text = "(binary file changed)";
                    vl.is_last_tool_line = true;
                    vl.diff_style = VisualLine::DiffStyle::Context;
                    lines.push_back(std::move(vl));
                    return;
                }
                std::string norm_diff = normalize_multiline(fd.diff);
                if (norm_diff.empty()) {
                    return;
                }
                std::vector<std::pair<std::string, VisualLine::DiffStyle>> raw_diff_lines;
                size_t start = 0;
                while (start <= norm_diff.size()) {
                    size_t nl = norm_diff.find('\n', start);
                    std::string dline = (nl == std::string::npos)
                        ? norm_diff.substr(start)
                        : norm_diff.substr(start, nl - start);
                    VisualLine::DiffStyle st = VisualLine::DiffStyle::Context;
                    if (dline.rfind("@@", 0) == 0) {
                        st = VisualLine::DiffStyle::Hunk;
                    } else if (!dline.empty() && dline[0] == '+') {
                        st = VisualLine::DiffStyle::Add;
                    } else if (!dline.empty() && dline[0] == '-') {
                        st = VisualLine::DiffStyle::Del;
                    }
                    int d_width = std::max(10, width - 8);
                    auto wrapped = wrap_text(dline, d_width);
                    for (auto& wl : wrapped) {
                        raw_diff_lines.emplace_back(std::move(wl), st);
                    }
                    if (nl == std::string::npos) break;
                    start = nl + 1;
                }
                for (size_t i = 0; i < raw_diff_lines.size(); ++i) {
                    bool is_last = (i + 1 == raw_diff_lines.size());
                    VisualLine vl;
                    vl.prefix = is_last ? "      └ " : "      │ ";
                    vl.text = std::move(raw_diff_lines[i].first);
                    vl.is_last_tool_line = is_last;
                    vl.diff_style = raw_diff_lines[i].second;
                    lines.push_back(std::move(vl));
                }
            };

            std::string desc = b.task_description.empty() ? "Tool call" : b.task_description;
            int tool_body_width = std::max(10, width - 5);
            if (!b.expanded) {
                auto wrapped = wrap_text(desc, tool_body_width);
                for (size_t i = 0; i < wrapped.size(); ++i) {
                    lines.push_back(VisualLine{
                        i == 0 ? "  ● " : "    ",
                        wrapped[i],
                        i == 0,
                        false
                    });
                }
                if (b.file_diffs.size() == 1) {
                    append_single_diff(b.file_diffs[0]);
                } else if (b.file_diffs.size() > 1) {
                    int fname_width = std::max(10, width - 6);
                    for (size_t fi = 0; fi < b.file_diffs.size(); ++fi) {
                        auto fwrapped = wrap_text(b.file_diffs[fi].path, fname_width);
                        for (size_t i = 0; i < fwrapped.size(); ++i) {
                            VisualLine vl;
                            vl.prefix = (i == 0) ? "    └ " : "      ";
                            vl.text = std::move(fwrapped[i]);
                            vl.is_last_tool_line = (fi + 1 == b.file_diffs.size()) && (i + 1 == fwrapped.size());
                            vl.diff_style = VisualLine::DiffStyle::Header;
                            lines.push_back(std::move(vl));
                        }
                    }
                } else if (!b.output.empty()) {
                    std::string norm_out = normalize_multiline(b.output);
                    // The harness backgrounded-job note is meta chatter: keep it
                    // out of the collapsed brief (visible when expanded).
                    bool bg_meta_note = norm_out.rfind("[Job #", 0) == 0;
                    if (!norm_out.empty() && norm_out.find('\n') == std::string::npos && !bg_meta_note) {
                        int out_width = std::max(10, width - 6);
                        auto out_wrapped = wrap_text(norm_out, out_width);
                        for (size_t i = 0; i < out_wrapped.size(); ++i) {
                            lines.push_back(VisualLine{
                                i == 0 ? "    └ " : "      ",
                                out_wrapped[i],
                                false,
                                i + 1 == out_wrapped.size()
                            });
                        }
                    }
                }
                break;
            }

            auto desc_wrapped = wrap_text(desc, tool_body_width);
            for (size_t i = 0; i < desc_wrapped.size(); ++i) {
                lines.push_back(VisualLine{
                    i == 0 ? "  ● " : "    ",
                    desc_wrapped[i],
                    i == 0,
                    false
                });
            }

            std::string norm_cmd = normalize_multiline(b.command);
            bool has_cmd = !norm_cmd.empty();
            if (has_cmd) {
                int cmd_width = std::max(10, width - 6);
                auto cmd_lines = wrap_text(norm_cmd, cmd_width);
                for (size_t i = 0; i < cmd_lines.size(); ++i) {
                    VisualLine vl;
                    vl.prefix = (i == 0) ? "    └ " : "      ";
                    vl.text = std::move(cmd_lines[i]);
                    vl.is_header = false;
                    vl.is_last_tool_line = false;
                    vl.is_command_line = true;
                    lines.push_back(std::move(vl));
                }
            }

            const char* out_last_prefix = has_cmd ? "      └ " : "    └ ";
            const char* out_mid_prefix = has_cmd ? "      │ " : "    │ ";
            int out_indent = has_cmd ? 8 : 6;
            if (!b.output.empty()) {
                int out_width = std::max(10, width - out_indent);
                std::string norm_out = normalize_multiline(b.output);
                auto wrapped = wrap_text(norm_out, out_width);
                for (size_t i = 0; i < wrapped.size(); ++i) {
                    bool is_last = (i + 1 == wrapped.size()) && !b.tool_running && b.file_diffs.empty();
                    lines.push_back(VisualLine{
                        is_last ? out_last_prefix : out_mid_prefix,
                        wrapped[i],
                        false,
                        is_last
                    });
                }
            } else if (b.tool_running) {
                lines.push_back(VisualLine{out_last_prefix, "running...", false, true});
            }
            for (const auto& fd : b.file_diffs) {
                append_single_diff(fd);
            }
            break;
        }
        case BlockKind::CompactionMarker: {
            auto first_line = [](const std::string& raw) {
                std::string out;
                for (size_t i = 0; i < raw.size(); ++i) {
                    char c = raw[i];
                    if (c == '\n' || c == '\r') break;
                    if (c == '\t') out.append("    ");
                    else out.push_back(c);
                }
                return out;
            };
            // Codepoint-granular clip with ellipsis (width approximated as
            // one column per codepoint, same as the tool wave animation).
            auto clip = [](const std::string& s, int max_cols) {
                if (max_cols < 4) max_cols = 4;
                if (utf8_cols(s) <= max_cols) return s;
                std::string out;
                size_t pos = 0;
                int col = 0;
                while (pos < s.size()) {
                    size_t nxt = utf8_next(s, pos);
                    if (col + 1 > max_cols - 1) break;
                    out.append(s, pos, nxt - pos);
                    ++col;
                    pos = nxt;
                }
                out.append("\xe2\x80\xa6");
                return out;
            };
            std::string head = " Compacted " + std::to_string(b.covered_count)
                             + (b.covered_count == 1 ? " message" : " messages");
            if (!b.compaction_reason.empty()) head += " \xc2\xb7 " + b.compaction_reason;
            std::string head_clip = clip(head, std::max(8, width - 10));
            std::string div_text = "\xe2\x95\xbc\xe2\x95\xbc\xe2\x95\xbc " + head_clip + " ";
            int fill = width - 1 - utf8_cols(div_text);
            for (int i = 0; i < fill; ++i) div_text += "\xe2\x95\xbc";
            VisualLine divider;
            divider.prefix = "\xe2\x94\x9c";
            divider.text = std::move(div_text);
            divider.is_compaction_divider = true;
            lines.push_back(std::move(divider));

            std::string meta = b.compacted_at.empty() ? std::string("compacted") : b.compacted_at;
            if (!b.expanded) {
                std::string snip = first_line(b.compaction_summary);
                if (!snip.empty()) {
                    int snip_max = std::max(8, width - 6 - utf8_cols(meta) - 3);
                    meta += " \xc2\xb7 " + clip(snip, snip_max);
                }
            }
            VisualLine meta_vl;
            meta_vl.prefix = "    \xe2\x94\x94 ";
            meta_vl.text = clip(meta, std::max(8, width - 6));
            meta_vl.is_compaction_meta = true;
            lines.push_back(std::move(meta_vl));

            if (b.expanded && !b.compaction_summary.empty()) {
                auto wrapped = wrap_text(b.compaction_summary, std::max(10, width - 6));
                for (const auto& wl : wrapped) {
                    VisualLine vl;
                    vl.prefix = "      ";
                    vl.text = wl;
                    vl.is_compaction_meta = true;
                    lines.push_back(std::move(vl));
                }
            }
            break;
        }
        case BlockKind::Notice: {
            // Meta/dream events stay out of the collapsed transcript entirely.
            if (b.meta_collapsible && !b.expanded) break;
            if (b.is_system_event) {
                int sys_width = std::max(10, width - 10);
                auto wrapped = wrap_text(b.text, sys_width);
                for (size_t i = 0; i < wrapped.size(); ++i) {
                    lines.push_back(VisualLine{i == 0 ? "\xe2\x97\x86 event \xc2\xb7 " : "          ", wrapped[i], i == 0, false});
                }
                break;
            }
            auto wrapped = wrap_text(b.text, body_width);
            const char* mark = b.meta_collapsible ? "☾ " : "\xc2\xb7 ";
            for (size_t i = 0; i < wrapped.size(); ++i) {
                lines.push_back(VisualLine{i == 0 ? mark : "  ", wrapped[i], i == 0, false});
            }
            break;
        }
        case BlockKind::Warning: {
            auto wrapped = wrap_text(b.text, body_width);
            for (size_t i = 0; i < wrapped.size(); ++i) {
                lines.push_back(VisualLine{i == 0 ? "\xe2\x96\xb2 " : "  ", wrapped[i], i == 0, false});
            }
            break;
        }
        case BlockKind::Error: {
            int err_width = std::max(10, width - 9);
            auto wrapped = wrap_text(b.text, err_width);
            for (size_t i = 0; i < wrapped.size(); ++i) {
                lines.push_back(VisualLine{i == 0 ? "\xe2\x9c\x96 [err] " : "        ", wrapped[i], i == 0, false});
            }
            break;
        }
    }
    return lines;
}

void Tui::add_user_message(const std::string& text) {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        DisplayBlock b;
        b.kind = BlockKind::UserMessage;
        b.text = text;
        blocks_.push_back(std::move(b));
        scroll_from_bottom_ = 0;
        last_activity_ = std::chrono::steady_clock::now();
    }
    notify_redraw();
}

size_t Tui::start_agent_prose() {
    size_t idx = 0;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        DisplayBlock b;
        b.kind = BlockKind::AgentProse;
        idx = blocks_.size();
        blocks_.push_back(std::move(b));
        last_activity_ = std::chrono::steady_clock::now();
    }
    notify_redraw();
    return idx;
}

void Tui::append_agent_prose(size_t block_idx, const std::string& delta) {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (block_idx < blocks_.size()) {
            blocks_[block_idx].text += delta;
            blocks_[block_idx].cached_width = -1;
            last_activity_ = std::chrono::steady_clock::now();
        }
    }
    notify_redraw();
}

size_t Tui::start_tool_action(const std::string& task_description, const std::string& command) {
    size_t idx = 0;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        DisplayBlock b;
        b.kind = BlockKind::ToolAction;
        b.task_description = task_description;
        b.command = command;
        b.tool_running = true;
        b.expanded = tools_expanded_default_;
        idx = blocks_.size();
        blocks_.push_back(std::move(b));
        last_activity_ = std::chrono::steady_clock::now();
    }
    notify_redraw();
    return idx;
}

void Tui::update_tool_action(size_t block_idx, const std::string& task_description, const std::string& command) {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (block_idx < blocks_.size()) {
            blocks_[block_idx].task_description = task_description;
            blocks_[block_idx].command = command;
            blocks_[block_idx].cached_width = -1;
            last_activity_ = std::chrono::steady_clock::now();
        }
    }
    notify_redraw();
}

void Tui::append_tool_output(size_t block_idx, const std::string& chunk) {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (block_idx < blocks_.size()) {
            blocks_[block_idx].output += chunk;
            blocks_[block_idx].cached_width = -1;
            last_activity_ = std::chrono::steady_clock::now();
        }
    }
    notify_redraw();
}

void Tui::set_tool_diffs(size_t block_idx, const std::vector<FileDiff>& diffs) {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (block_idx < blocks_.size()) {
            blocks_[block_idx].file_diffs = diffs;
            blocks_[block_idx].cached_width = -1;
            last_activity_ = std::chrono::steady_clock::now();
        }
    }
    notify_redraw();
}

void Tui::finish_tool_action(size_t block_idx, bool ok) {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (block_idx < blocks_.size()) {
            blocks_[block_idx].tool_running = false;
            blocks_[block_idx].tool_ok = ok;
            blocks_[block_idx].cached_width = -1;
            last_activity_ = std::chrono::steady_clock::now();
        }
    }
    notify_redraw();
}

bool Tui::is_system_event_notice_text(const std::string& text) {
    std::string lower;
    lower.reserve(text.size());
    for (unsigned char c : text) {
        lower.push_back(static_cast<char>(std::tolower(c)));
    }
    return lower.find("system event") != std::string::npos ||
           lower.find("watchdog notice") != std::string::npos;
}

std::string Tui::format_queued_steering_banner(const std::vector<std::string>& previews, int max_width) {
    if (previews.empty() || max_width <= 0) return "";
    // Collapse whitespace into a single readable preview line (mirrors ChatView::queueSteeringMessage).
    std::string latest;
    const std::string& raw = previews.back();
    latest.reserve(raw.size());
    bool in_ws = false;
    for (unsigned char c : raw) {
        if (c == '\r' || c == '\n' || c == '\t' || c == ' ') {
            if (!latest.empty()) in_ws = true;
        } else {
            if (in_ws) {
                latest.push_back(' ');
                in_ws = false;
            }
            latest.push_back(static_cast<char>(c));
        }
    }
    if (latest.empty()) {
        latest = "Message queued";
    }
    std::string prefix = "Queued steering (" + std::to_string(previews.size()) + "): ";
    int avail = max_width - utf8_cols(prefix);
    if (avail <= 0) {
        return truncate_command(prefix, max_width);
    }
    if (utf8_cols(latest) > avail) {
        latest = truncate_command(latest, avail);
    }
    return prefix + latest;
}

void Tui::add_notice(const std::string& text) {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        DisplayBlock b;
        b.kind = BlockKind::Notice;
        b.text = text;
        b.is_system_event = is_system_event_notice_text(text);
        blocks_.push_back(std::move(b));
    }
    notify_redraw();
}

void Tui::add_system_event_notice(const std::string& text) {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        DisplayBlock b;
        b.kind = BlockKind::Notice;
        b.text = text;
        b.is_system_event = true;
        blocks_.push_back(std::move(b));
        last_activity_ = std::chrono::steady_clock::now();
    }
    notify_redraw();
}

void Tui::enqueue_steering_preview(const std::string& display) {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        queued_steering_previews_.push_back(display);
        last_activity_ = std::chrono::steady_clock::now();
    }
    notify_redraw();
}

std::vector<std::string> Tui::take_queued_steering_previews() {
    std::vector<std::string> out;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (queued_steering_previews_.empty()) return out;
        out.swap(queued_steering_previews_);
    }
    notify_redraw();
    return out;
}

void Tui::clear_queued_steering() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (queued_steering_previews_.empty()) return;
        queued_steering_previews_.clear();
    }
    notify_redraw();
}

void Tui::add_meta_notice(const std::string& text) {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        DisplayBlock b;
        b.kind = BlockKind::Notice;
        b.text = text;
        b.meta_collapsible = true;
        b.expanded = tools_expanded_default_;
        blocks_.push_back(std::move(b));
        last_activity_ = std::chrono::steady_clock::now();
    }
    notify_redraw();
}

size_t Tui::add_compaction_marker(const std::string& summary, const std::string& reason,
                                  int covered_count, const std::string& compacted_at) {
    size_t idx = 0;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        DisplayBlock b;
        b.kind = BlockKind::CompactionMarker;
        b.compaction_summary = summary;
        b.compaction_reason = reason;
        b.covered_count = covered_count;
        b.compacted_at = compacted_at;
        b.expanded = tools_expanded_default_;
        idx = blocks_.size();
        blocks_.push_back(std::move(b));
        last_activity_ = std::chrono::steady_clock::now();
    }
    notify_redraw();
    return idx;
}

void Tui::add_warning(const std::string& text) {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        DisplayBlock b;
        b.kind = BlockKind::Warning;
        b.text = text;
        blocks_.push_back(std::move(b));
    }
    notify_redraw();
}

void Tui::add_error(const std::string& text) {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        DisplayBlock b;
        b.kind = BlockKind::Error;
        b.text = text;
        blocks_.push_back(std::move(b));
    }
    notify_redraw();
}

void Tui::clear_blocks() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        blocks_.clear();
        transient_reasoning_.clear();
        queued_steering_previews_.clear();
        scroll_from_bottom_ = 0;
    }
    notify_redraw();
}

void Tui::toggle_expand_tools() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        tools_expanded_default_ = !tools_expanded_default_;
        for (auto& b : blocks_) {
            if (b.kind == BlockKind::ToolAction || b.kind == BlockKind::CompactionMarker
                || (b.kind == BlockKind::Notice && b.meta_collapsible)) {
                b.expanded = tools_expanded_default_;
                b.cached_width = -1;
            }
        }
    }
    notify_redraw();
}

void Tui::append_transient_reasoning(const std::string& delta) {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        transient_reasoning_ += delta;
        if (transient_reasoning_.size() > 2048) {
            size_t cut = transient_reasoning_.size() - 2048;
            while (cut < transient_reasoning_.size() &&
                   (static_cast<unsigned char>(transient_reasoning_[cut]) & 0xC0) == 0x80) {
                ++cut;
            }
            transient_reasoning_ = transient_reasoning_.substr(cut);
        }
        last_activity_ = std::chrono::steady_clock::now();
    }
    notify_redraw();
}

void Tui::clear_transient_reasoning() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (transient_reasoning_.empty()) return;
        transient_reasoning_.clear();
    }
    notify_redraw();
}

void Tui::record_stream_chunk() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        live_tps_.record_chunk();
    }
}

void Tui::record_reasoning_chunk() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        ++reasoning_chunks_;
    }
}

void Tui::set_transient_status(const std::string& text) {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (transient_status_ == text) return;
        transient_status_ = text;
    }
    notify_redraw();
}

void Tui::clear_transient_status() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (transient_status_.empty()) return;
        transient_status_.clear();
    }
    notify_redraw();
}

void Tui::set_input_disabled(bool disabled, const std::string& reason) {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        std::string next_reason = disabled ? reason : std::string();
        if (input_disabled_ == disabled && input_disabled_reason_ == next_reason) return;
        input_disabled_ = disabled;
        input_disabled_reason_ = std::move(next_reason);
    }
    notify_redraw();
}

bool Tui::is_input_disabled() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return input_disabled_;
}

void Tui::set_header(const TuiHeaderState& header) {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (header.busy && !header_.busy) {
            live_tps_.reset(); // fresh turn: drop the previous turn's speed estimate
            reasoning_chunks_ = 0;
        }
        header_ = header;
    }
    notify_redraw();
}

void Tui::request_quit() {
    quit_.store(true);
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (confirm_open_) {
            confirm_open_ = false;
            confirm_result_ = OutsideWorkspaceDecision{};
            confirm_done_ = true;
            confirm_cv_.notify_all();
        }
    }
    notify_redraw();
}

void Tui::notify_redraw() {
    dirty_.store(true);
    if (wakeup_pipe_[1] >= 0) {
        char c = 1;
        ssize_t r = write(wakeup_pipe_[1], &c, 1);
        (void)r;
    }
}

void Tui::ring_bell() {
    bell_pending_.store(true);
    notify_redraw();
}

void Tui::render_visible() {
    if (!raw_active_) return;

    // Fetch jobs snapshot before acquiring mutex_ so jobs_fetch_cb_ never nests inside mutex_.
    std::vector<BgJobSnapshot> jobs_snapshot;
    {
        std::function<std::vector<BgJobSnapshot>()> fetch_cb;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (jobs_view_open_) {
                fetch_cb = jobs_fetch_cb_;
            }
        }
        if (fetch_cb) {
            jobs_snapshot = fetch_cb();
        }
    }

    std::lock_guard<std::mutex> lock(mutex_);
    if (rows_ < 5 || cols_ < 20) return;

    // Fade the speed estimate when chunks stopped arriving (e.g. tool runs):
    // decay against real render cadence, not chunk cadence.
    const auto now_tp = std::chrono::steady_clock::now();
    if (last_render_tp_.time_since_epoch().count() != 0)
    {
        live_tps_.decay(std::chrono::duration<double>(now_tp - last_render_tp_).count());
    }
    last_render_tp_ = now_tp;

    // Layout:
    // Row 1: Header bar
    // Rows 2 .. rows_-2: Virtualized viewport (minus transient reasoning and parked steering banner)
    // Optional row above separator: Parked queued steering banner
    // Row rows_-1: Separator / status hint
    // Row rows_: Input field
    std::vector<std::string> reasoning_lines = layout_transient_reasoning(transient_reasoning_, cols_);
    const int reasoning_rows = static_cast<int>(reasoning_lines.size());
    const int steering_rows = (queued_steering_previews_.empty() || rows_ < 6) ? 0 : 1;
    // Metrics slot content for the header: progress status while present, else live speed.
    const std::string metrics_line = compose_metrics_line(header_.busy, transient_status_, live_tps_.tps(), reasoning_chunks_);
    const int viewport_rows = std::max(1, rows_ - 3 - reasoning_rows - steering_rows);

    // Ensure cached layout per block for current width before computing offsets
    // so spacer checks never read stale cached_lines from a not-yet-relayouted next block.
    for (auto& b : blocks_) {
        if (b.cached_width != cols_) {
            b.cached_lines = layout_block(b, cols_);
            b.cached_width = cols_;
        }
    }
    int total_lines = 0;
    std::vector<int> block_starts;
    block_starts.reserve(blocks_.size());
    for (size_t i = 0; i < blocks_.size(); ++i) {
        block_starts.push_back(total_lines);
        total_lines += static_cast<int>(blocks_[i].cached_lines.size());
        if (i + 1 < blocks_.size()
            && !blocks_[i].cached_lines.empty() && !blocks_[i + 1].cached_lines.empty()) {
            total_lines += 1; // 1 blank spacer line between visible blocks
        }
    }

    int max_scroll = std::max(0, total_lines - viewport_rows);
    if (scroll_from_bottom_ > max_scroll) scroll_from_bottom_ = max_scroll;
    if (scroll_from_bottom_ < 0) scroll_from_bottom_ = 0;

    int end_line = total_lines - scroll_from_bottom_;
    int start_line = std::max(0, end_line - viewport_rows);

    std::ostringstream frame;
    frame << "\x1b[?2026h\x1b[?25l"; // begin synchronized update, hide cursor

    // 1. Header bar (Row 1)
    // The top bar shows the live agent state: Idle / Working / Reading / Reasoning / Responding / Tool / Compacting / Dreaming / Event,
    // with the activity metrics in parens beside the status word.
    int pct = header_.max_tokens > 0
        ? static_cast<int>(static_cast<double>(header_.used_tokens) * 100.0 / header_.max_tokens)
        : 0;
    std::string model_str = header_.model.empty() ? "auto" : header_.model;
    std::string hdr_status = resolve_header_status(header_, !transient_reasoning_.empty());
    std::string status_color = "\x1b[97m";
    if (hdr_status == "Reasoning") {
        status_color = "\x1b[36m";
    } else if (hdr_status == "Reading") {
        status_color = "\x1b[38;5;75m";
    } else if (hdr_status == "Dreaming") {
        status_color = "\x1b[38;5;201m";
    } else if (hdr_status == "Responding") {
        status_color = "\x1b[92m";
    } else if (hdr_status == "Tool") {
        status_color = "\x1b[38;5;117m";
    } else if (hdr_status == "Compacting") {
        status_color = "\x1b[33m";
    } else if (hdr_status == "Event") {
        status_color = "\x1b[38;5;141m";
    } else if (hdr_status != "Idle") {
        status_color = "\x1b[38;5;214m";
    }
    std::string prefix = model_str +
        " · ctx " + std::to_string(pct) + "% (" +
        std::to_string(header_.used_tokens) + "/" + std::to_string(header_.max_tokens) + ")";
    // Metrics slot rides in parens beside the status word. Truncation priority:
    // status word > metrics slot > prefix (the prefix shrinks first).
    std::string metrics_slot = metrics_line.empty() ? "" : " (" + metrics_line + ")";
    int fixed_cols = utf8_cols(" · " + hdr_status);
    bool status_visible = true;
    if (fixed_cols >= cols_) {
        // Extremely narrow terminal: not enough room for the status word itself.
        prefix.clear();
        metrics_slot.clear();
        status_visible = false;
    } else {
        int max_prefix = cols_ - fixed_cols - utf8_cols(metrics_slot);
        if (max_prefix < 0) {
            // Status + metrics alone do not fit: the metrics slot yields.
            metrics_slot.clear();
            max_prefix = cols_ - fixed_cols;
        }
        if (max_prefix >= 8) {
            if (utf8_cols(prefix) > max_prefix) {
                prefix = truncate_command(prefix, max_prefix);
            }
        } else {
            // Too little room left for a readable prefix: drop it.
            prefix.clear();
        }
    }
    std::string hdr_plain = prefix.empty()
        ? hdr_status + metrics_slot
        : prefix + " · " + hdr_status + metrics_slot;
    if (!status_visible && utf8_cols(hdr_plain) > cols_) {
        hdr_plain = truncate_command(hdr_plain, cols_);
    }
    frame << "\x1b[1;1H\x1b[48;5;236m\x1b[97m";
    if (status_visible) {
        if (!prefix.empty()) frame << prefix << " · ";
        frame << status_color << hdr_status << "\x1b[90m" << metrics_slot << "\x1b[48;5;236m\x1b[97m";
    } else {
        frame << hdr_plain;
    }
    frame << pad_spaces(cols_ - utf8_cols(hdr_plain)) << "\x1b[0m";

    // 2. Visible-only viewport rendering (Rows 2 .. 1 + viewport_rows)
    // Jump directly to first block intersecting [start_line, end_line)
    size_t bi = 0;
    if (!blocks_.empty() && start_line > 0) {
        auto it = std::upper_bound(block_starts.begin(), block_starts.end(), start_line);
        if (it != block_starts.begin()) {
            bi = static_cast<size_t>((it - block_starts.begin()) - 1);
        }
    }

    int screen_row = 2;
    int cur_line = start_line;

    while (screen_row < 2 + viewport_rows && cur_line < end_line && bi < blocks_.size()) {
        const auto& b = blocks_[bi];
        int b_start = block_starts[bi];
        int b_len = static_cast<int>(b.cached_lines.size());
        int b_end = b_start + b_len;

        if (cur_line >= b_start && cur_line < b_end) {
            int local_idx = cur_line - b_start;
            const auto& vl = b.cached_lines[static_cast<size_t>(local_idx)];
            frame << "\x1b[" << screen_row << ";1H\x1b[2K";

            int content_cols = utf8_cols(vl.prefix) + utf8_cols(vl.text);
            switch (b.kind) {
                case BlockKind::UserMessage: {
                    // Grey solid background across the entire row with `>` unicode mark
                    frame << "\x1b[48;5;238m\x1b[97m"
                          << (vl.is_header ? "\x1b[1m" : "")
                          << vl.prefix << "\x1b[22m" << vl.text
                          << pad_spaces(cols_ - content_cols)
                          << "\x1b[0m";
                    break;
                }
                case BlockKind::AgentProse: {
                    if (vl.is_header) {
                        frame << "\x1b[97m" << vl.prefix << "\x1b[0m" << vl.text << "\x1b[0m";
                    } else {
                        frame << vl.prefix << vl.text << "\x1b[0m";
                    }
                    break;
                }
                case BlockKind::ToolAction: {
                    if (vl.is_header) {
                        if (b.tool_running) {
                            const char* dot = (anim_frame_ % 6 < 3) ? "\x1b[96m  ● \x1b[0m" : "\x1b[36m  ● \x1b[0m";
                            frame << dot;
                            int nchars = std::max(1, utf8_cols(vl.text));
                            int wave = anim_frame_ % (nchars + 8);
                            size_t pos = 0;
                            int col = 0;
                            while (pos < vl.text.size()) {
                                size_t next = utf8_next(vl.text, pos);
                                int d = std::abs(col - wave);
                                if (d == 0) {
                                    frame << "\x1b[38;2;255;255;255m";
                                } else if (d == 1) {
                                    frame << "\x1b[38;2;165;243;252m";
                                } else if (d == 2) {
                                    frame << "\x1b[38;2;103;232;249m";
                                } else {
                                    frame << "\x1b[38;2;148;163;184m";
                                }
                                frame.write(vl.text.data() + pos, static_cast<std::streamsize>(next - pos));
                                pos = next;
                                ++col;
                            }
                            frame << "\x1b[0m";
                        } else {
                            const char* dot_color = b.tool_ok ? "\x1b[92m" : "\x1b[91m";
                            const char* strike = b.tool_ok ? "" : "\x1b[9m";
                            frame << dot_color << vl.prefix << "\x1b[38;5;246m" << strike << vl.text << "\x1b[0m";
                        }
                    } else if (vl.diff_style != VisualLine::DiffStyle::None) {
                        const char* color = "\x1b[0m";
                        switch (vl.diff_style) {
                            case VisualLine::DiffStyle::Header:  color = "\x1b[1;36m"; break;
                            case VisualLine::DiffStyle::Hunk:    color = "\x1b[36m"; break;
                            case VisualLine::DiffStyle::Add:     color = "\x1b[32m"; break;
                            case VisualLine::DiffStyle::Del:     color = "\x1b[31m"; break;
                            case VisualLine::DiffStyle::Context: color = "\x1b[90m"; break;
                            case VisualLine::DiffStyle::None:    break;
                        }
                        frame << "\x1b[90m" << vl.prefix << color << vl.text << "\x1b[0m";
                    } else if (vl.is_command_line) {
                        frame << "\x1b[90m" << vl.prefix << "\x1b[38;5;222m" << vl.text << "\x1b[0m";
                    } else {
                        // Wrapped brief continuation lines keep the tool-brief gray
                        // instead of falling back to the default prose color.
                        frame << "\x1b[90m" << vl.prefix << "\x1b[38;5;246m" << vl.text << "\x1b[0m";
                    }
                    break;
                }
                case BlockKind::CompactionMarker: {
                    if (vl.is_compaction_divider) {
                        frame << "\x1b[95m" << vl.prefix << vl.text << "\x1b[0m";
                    } else {
                        frame << "\x1b[90m" << vl.prefix << "\x1b[38;5;246m" << vl.text << "\x1b[0m";
                    }
                    break;
                }
                case BlockKind::Notice: {
                    if (b.meta_collapsible) {
                        frame << "\x1b[38;5;141m" << vl.prefix << vl.text << "\x1b[0m";
                    } else if (b.is_system_event) {
                        frame << "\x1b[48;5;235m";
                        if (vl.is_header) {
                            frame << "\x1b[38;5;141m\xe2\x97\x86 \x1b[1;38;5;177mevent\x1b[22;38;5;242m \xc2\xb7 \x1b[38;5;251m"
                                  << vl.text;
                        } else {
                            frame << vl.prefix << "\x1b[38;5;251m" << vl.text;
                        }
                        frame << pad_spaces(cols_ - content_cols) << "\x1b[0m";
                    } else {
                        frame << "\x1b[90m" << vl.prefix << vl.text << "\x1b[0m";
                    }
                    break;
                }
                case BlockKind::Warning: {
                    frame << "\x1b[33m" << vl.prefix << vl.text << "\x1b[0m";
                    break;
                }
                case BlockKind::Error: {
                    frame << "\x1b[91m" << vl.prefix << vl.text << "\x1b[0m";
                    break;
                }
            }
            ++screen_row;
            ++cur_line;
        } else if (cur_line == b_end && bi + 1 < blocks_.size()) {
            // Spacer line between visible blocks only (hidden blocks take none)
            if (b_len > 0 && !blocks_[bi + 1].cached_lines.empty()) {
                frame << "\x1b[" << screen_row << ";1H\x1b[2K";
                ++screen_row;
                ++cur_line;
            }
            ++bi;
        } else {
            ++bi;
        }
    }

    // Clear any remaining empty viewport rows
    while (screen_row < 2 + viewport_rows) {
        frame << "\x1b[" << screen_row << ";1H\x1b[2K";
        ++screen_row;
    }

    // 2b. Transient reasoning rows (only while model is thinking)
    for (size_t ri = 0; ri < reasoning_lines.size(); ++ri) {
        frame << "\x1b[" << screen_row << ";1H\x1b[2K\x1b[90m\x1b[3m"
              << (ri == 0 ? "◌ " : "  ") << reasoning_lines[ri] << "\x1b[0m";
        ++screen_row;
    }

    // 2c. Parked queued steering banner (directly above separator/input, mirrors Studio)
    if (steering_rows > 0) {
        const std::string hint = " [Ctrl+C cancels] ";
        const int hint_cols = utf8_cols(hint);
        const int icon_cols = 2; // "▸ "
        const bool show_hint = cols_ >= 44;
        const int text_budget = std::max(8, cols_ - icon_cols - (show_hint ? hint_cols : 0) - 1);
        const std::string banner = format_queued_steering_banner(queued_steering_previews_, text_budget);
        const int used = icon_cols + utf8_cols(banner) + (show_hint ? hint_cols : 0);
        const int pad = std::max(0, cols_ - used);
        frame << "\x1b[" << (rows_ - 2) << ";1H\x1b[2K\x1b[48;5;236m"
              << "\x1b[38;5;117m\xe2\x96\xb8 \x1b[38;5;252m" << banner
              << pad_spaces(pad);
        if (show_hint) {
            frame << "\x1b[38;5;244m" << hint;
        }
        frame << "\x1b[0m";
    }

    // 3. Separator row (rows_ - 1)
    int sep_row = rows_ - 1;
    std::string jobs_badge = bg_jobs_badge_.text.empty() ? "" : (" [" + bg_jobs_badge_.text + "]");
    std::string sep_hint = scroll_from_bottom_ > 0
        ? (" [scrolled +" + std::to_string(scroll_from_bottom_) + " lines · PgDn to bottom] ")
        : (" [Enter: send · Ctrl+V: image · Ctrl+O: " +
           std::string(tools_expanded_default_ ? "collapse" : "expand") +
           " · Ctrl+C: cancel/quit · /help] ");
    int used_cols = utf8_cols(jobs_badge) + utf8_cols(sep_hint);
    int dash_count = std::max(0, cols_ - used_cols);
    frame << "\x1b[" << sep_row << ";1H";
    if (!jobs_badge.empty()) {
        const char* badge_color = "\x1b[36m";
        switch (bg_jobs_badge_.tone) {
            case BgBadgeTone::Running: badge_color = "\x1b[36m"; break;
            case BgBadgeTone::Done:    badge_color = "\x1b[32m"; break;
            case BgBadgeTone::Failed:  badge_color = "\x1b[91m"; break;
            case BgBadgeTone::Warning: badge_color = "\x1b[33m"; break;
            case BgBadgeTone::None:    badge_color = "\x1b[90m"; break;
        }
        frame << badge_color << jobs_badge << "\x1b[90m";
    } else {
        frame << "\x1b[90m";
    }
    frame << sep_hint;
    for (int i = 0; i < dash_count; ++i) frame << "─";
    frame << "\x1b[0m";

    // 4. Input field (rows_)
    int in_row = rows_;
    std::string prompt = "❯ ";
    int avail = std::max(4, cols_ - 3);
    int cursor_col_offset = utf8_cols(input_buf_.substr(0, input_cursor_));
    int total_in_cols = utf8_cols(input_buf_);

    // Horizontal scroll of input field if longer than terminal width
    int hscroll = 0;
    if (cursor_col_offset >= avail) {
        hscroll = cursor_col_offset - avail + 1;
    }
    size_t vis_start = 0;
    int skipped = 0;
    while (vis_start < input_buf_.size() && skipped < hscroll) {
        vis_start = utf8_next(input_buf_, vis_start);
        ++skipped;
    }
    size_t vis_end = vis_start;
    int taken = 0;
    while (vis_end < input_buf_.size() && taken < avail) {
        vis_end = utf8_next(input_buf_, vis_end);
        ++taken;
    }
    (void)total_in_cols;

    std::string vis_input = input_buf_.substr(vis_start, vis_end - vis_start);
    if (input_disabled_) {
        std::string msg = input_disabled_reason_.empty()
            ? std::string("Input disabled...")
            : input_disabled_reason_;
        msg = truncate_command(msg, avail);
        frame << "\x1b[" << in_row << ";1H\x1b[2K\x1b[90m" << prompt << msg << "\x1b[0m";
    } else {
        frame << "\x1b[" << in_row << ";1H\x1b[2K\x1b[96m" << prompt << "\x1b[0m" << vis_input;
    }

    if (picker_open_ && rows_ >= 8 && cols_ >= 24) {
        int box_w = std::min(cols_ - 4, 78);
        int box_h = std::min(rows_ - 4, std::max(7, static_cast<int>(picker_rows_.size()) + 4));
        int body_h = std::max(1, box_h - 3);
        int top_row = std::max(2, (rows_ - box_h) / 2 + 1);
        int left_col = std::max(1, (cols_ - box_w) / 2 + 1);
        int inner_w = std::max(10, box_w - 2);

        // Keep selected row visible in scroll window
        int sel_row = 0;
        for (int r = 0; r < static_cast<int>(picker_rows_.size()); ++r) {
            if (picker_rows_[static_cast<size_t>(r)].item_index == picker_selected_idx_) {
                sel_row = r;
                break;
            }
        }
        if (sel_row < picker_scroll_) {
            picker_scroll_ = sel_row;
            if (picker_scroll_ > 0 && picker_rows_[static_cast<size_t>(picker_scroll_ - 1)].is_group_header) {
                --picker_scroll_;
            }
        } else if (sel_row >= picker_scroll_ + body_h) {
            picker_scroll_ = sel_row - body_h + 1;
        }
        int max_scroll = std::max(0, static_cast<int>(picker_rows_.size()) - body_h);
        picker_scroll_ = std::clamp(picker_scroll_, 0, max_scroll);

        auto pad_or_clip = [](const std::string& s, int w) {
            std::string t = truncate_command(s, w);
            int len = utf8_cols(t);
            if (len < w) t.append(static_cast<size_t>(w - len), ' ');
            return t;
        };

        std::string title = " Models (" + std::to_string(picker_items_.size()) + ") ";
        if (max_scroll > 0) {
            title += "[" + std::to_string(picker_scroll_ + 1) + "-" +
                     std::to_string(std::min(static_cast<int>(picker_rows_.size()), picker_scroll_ + body_h)) +
                     "/" + std::to_string(picker_rows_.size()) + "] ";
        }
        std::string top_title = truncate_command(title, inner_w);
        int top_dashes = std::max(0, inner_w - utf8_cols(top_title));
        frame << "\x1b[" << top_row << ";" << left_col << "H\x1b[36m┌─"
              << "\x1b[1m" << top_title << "\x1b[0;36m";
        for (int i = 0; i < top_dashes - 1; ++i) frame << "─";
        if (top_dashes >= 1) frame << "┐";
        else frame << "┐";
        frame << "\x1b[0m";

        for (int i = 0; i < body_h; ++i) {
            int r_idx = picker_scroll_ + i;
            int scr_r = top_row + 1 + i;
            frame << "\x1b[" << scr_r << ";" << left_col << "H\x1b[36m│\x1b[0m";
            if (r_idx < static_cast<int>(picker_rows_.size())) {
                const auto& pr = picker_rows_[static_cast<size_t>(r_idx)];
                if (pr.is_group_header) {
                    std::string hdr = " [" + pr.text + "]";
                    frame << "\x1b[1;33m" << pad_or_clip(hdr, inner_w) << "\x1b[0m";
                } else {
                    const auto& item = picker_items_[static_cast<size_t>(pr.item_index)];
                    bool selected = (pr.item_index == picker_selected_idx_);
                    std::string line = std::string(selected ? " ❯ " : "   ") +
                                       (item.is_active ? "● " : "  ") +
                                       item.label;
                    if (!item.detail.empty()) {
                        line += "  (" + item.detail + ")";
                    }
                    if (selected) {
                        frame << "\x1b[7;36m" << pad_or_clip(line, inner_w) << "\x1b[0m";
                    } else if (item.is_active) {
                        frame << "\x1b[32m" << pad_or_clip(line, inner_w) << "\x1b[0m";
                    } else {
                        frame << pad_or_clip(line, inner_w);
                    }
                }
            } else {
                frame << std::string(static_cast<size_t>(inner_w), ' ');
            }
            frame << "\x1b[36m│\x1b[0m";
        }

        int bot_row = top_row + 1 + body_h;
        std::string hint = " ↑/↓:move · PgUp/Dn:scroll · Enter:select · Esc:close ";
        std::string clipped_hint = truncate_command(hint, inner_w);
        int bot_dashes = std::max(0, inner_w - utf8_cols(clipped_hint));
        frame << "\x1b[" << bot_row << ";" << left_col << "H\x1b[36m└\x1b[90m"
              << clipped_hint << "\x1b[36m";
        for (int i = 0; i < bot_dashes; ++i) frame << "─";
        frame << "┘\x1b[0m";

        frame << "\x1b[?25l\x1b[?2026l";
    } else if (jobs_view_open_ && rows_ >= 10 && cols_ >= 30 && jobs_fetch_cb_) {
        const auto& jobs = jobs_snapshot;
        int box_w = std::min(cols_ - 4, 100);
        int box_h = std::min(rows_ - 4, std::max(10, rows_ - 6));
        int top_row = std::max(2, (rows_ - box_h) / 2 + 1);
        int left_col = std::max(1, (cols_ - box_w) / 2 + 1);
        int inner_w = std::max(12, box_w - 2);

        auto pad_or_clip = [](const std::string& s, int w) {
            std::string t = truncate_command(s, w);
            int len = utf8_cols(t);
            if (len < w) t.append(static_cast<size_t>(w - len), ' ');
            return t;
        };

        int running_cnt = 0;
        bool confirm_target_running = false;
        for (const auto& j : jobs) {
            if (j.status == "running") {
                ++running_cnt;
                if (j.id == jobs_confirm_kill_id_) {
                    confirm_target_running = true;
                }
            }
        }
        if (!confirm_target_running) {
            jobs_confirm_kill_id_ = 0;
        }
        std::string title = " Background Jobs (" + std::to_string(running_cnt) + " running / " +
                            std::to_string(jobs.size()) + " total) ";
        std::string clipped_title = truncate_command(title, inner_w);
        int top_dashes = std::max(0, inner_w - utf8_cols(clipped_title));
        frame << "\x1b[" << top_row << ";" << left_col << "H\x1b[36m┌" << clipped_title;
        for (int i = 0; i < top_dashes; ++i) frame << "─";
        frame << "┐\x1b[0m";

        int content_h = std::max(3, box_h - 2);
        int list_h = jobs.empty() ? 1 : std::min(static_cast<int>(jobs.size()), std::max(2, content_h / 3));
        int sep_h = 1;
        int out_h = std::max(1, content_h - list_h - sep_h);

        int sel_idx = 0;
        if (!jobs.empty()) {
            bool found = false;
            for (int i = 0; i < static_cast<int>(jobs.size()); ++i) {
                if (jobs[static_cast<size_t>(i)].id == jobs_selected_id_) {
                    sel_idx = i;
                    found = true;
                    break;
                }
            }
            if (!found) {
                sel_idx = static_cast<int>(jobs.size()) - 1;
                jobs_selected_id_ = jobs[static_cast<size_t>(sel_idx)].id;
            }
        }

        int list_scroll = 0;
        if (sel_idx >= list_h) {
            list_scroll = sel_idx - list_h + 1;
        }

        int cur_row = top_row + 1;
        for (int r = 0; r < list_h; ++r) {
            frame << "\x1b[" << cur_row++ << ";" << left_col << "H\x1b[36m│\x1b[0m";
            if (jobs.empty()) {
                frame << "\x1b[90m" << pad_or_clip("  (no background jobs)", inner_w) << "\x1b[0m";
            } else {
                int idx = list_scroll + r;
                if (idx < static_cast<int>(jobs.size())) {
                    const auto& jb = jobs[static_cast<size_t>(idx)];
                    bool sel = (idx == sel_idx);
                    std::string line = format_jobs_overlay_row(jb, sel);
                    if (sel) {
                        frame << "\x1b[7;36m" << pad_or_clip(line, inner_w) << "\x1b[0m";
                    } else if (jb.status == "running") {
                        frame << "\x1b[36m" << pad_or_clip(line, inner_w) << "\x1b[0m";
                    } else if (jb.status == "done") {
                        frame << "\x1b[32m" << pad_or_clip(line, inner_w) << "\x1b[0m";
                    } else {
                        frame << "\x1b[91m" << pad_or_clip(line, inner_w) << "\x1b[0m";
                    }
                } else {
                    frame << std::string(static_cast<size_t>(inner_w), ' ');
                }
            }
            frame << "\x1b[36m│\x1b[0m";
        }

        // Divider between job list and live output
        {
            std::string div_label = " Live Output";
            if (!jobs.empty()) {
                const auto& jb = jobs[static_cast<size_t>(sel_idx)];
                div_label += " (#" + std::to_string(jb.id) + ")";
                if (!jb.log_path.empty()) {
                    div_label += " · log: " + jb.log_path;
                }
                div_label += " ";
            } else {
                div_label += " ";
            }
            std::string clipped_div = truncate_command(div_label, inner_w);
            int div_dashes = std::max(0, inner_w - utf8_cols(clipped_div));
            frame << "\x1b[" << cur_row++ << ";" << left_col << "H\x1b[36m├\x1b[90m"
                  << clipped_div << "\x1b[36m";
            for (int i = 0; i < div_dashes; ++i) frame << "─";
            frame << "┤\x1b[0m";
        }

        // Output lines
        std::vector<std::string> out_lines;
        if (!jobs.empty()) {
            out_lines = jobs[static_cast<size_t>(sel_idx)].lines;
        }
        int total_out = static_cast<int>(out_lines.size());
        int max_scroll = std::max(0, total_out - out_h);
        jobs_output_scroll_ = std::clamp(jobs_output_scroll_, 0, max_scroll);
        int start_out = std::max(0, total_out - out_h - jobs_output_scroll_);
        for (int r = 0; r < out_h; ++r) {
            frame << "\x1b[" << cur_row++ << ";" << left_col << "H\x1b[36m│\x1b[0m";
            int oi = start_out + r;
            if (oi < total_out) {
                frame << pad_or_clip(" " + out_lines[static_cast<size_t>(oi)], inner_w);
            } else if (r == 0 && total_out == 0) {
                frame << "\x1b[90m" << pad_or_clip(" (no output yet)", inner_w) << "\x1b[0m";
            } else {
                frame << std::string(static_cast<size_t>(inner_w), ' ');
            }
            frame << "\x1b[36m│\x1b[0m";
        }

        int bot_row = top_row + 1 + content_h;
        if (jobs_confirm_kill_id_ > 0) {
            std::string confirm_hint = " Kill running job #" + std::to_string(jobs_confirm_kill_id_) + "? (y/N) ";
            std::string clipped_hint = truncate_command(confirm_hint, inner_w);
            int bot_dashes = std::max(0, inner_w - utf8_cols(clipped_hint));
            frame << "\x1b[" << bot_row << ";" << left_col << "H\x1b[36m└\x1b[1;33m"
                  << clipped_hint << "\x1b[0;36m";
            for (int i = 0; i < bot_dashes; ++i) frame << "─";
            frame << "┘\x1b[0m";
        } else {
            std::string hint = " ↑/↓:job · PgUp/Dn:scroll · k:kill · Esc/q:close ";
            std::string clipped_hint = truncate_command(hint, inner_w);
            int bot_dashes = std::max(0, inner_w - utf8_cols(clipped_hint));
            frame << "\x1b[" << bot_row << ";" << left_col << "H\x1b[36m└\x1b[90m"
                  << clipped_hint << "\x1b[36m";
            for (int i = 0; i < bot_dashes; ++i) frame << "─";
            frame << "┘\x1b[0m";
        }

        frame << "\x1b[?25l\x1b[?2026l";
    } else if (confirm_open_ && rows_ >= 9 && cols_ >= 34) {
        int box_w = std::min(cols_ - 4, 82);
        int box_h = 9;
        int top_row = std::max(2, (rows_ - box_h) / 2 + 1);
        int left_col = std::max(1, (cols_ - box_w) / 2 + 1);
        int inner_w = std::max(20, box_w - 2);

        auto pad_or_clip = [](const std::string& s, int w) {
            std::string t = truncate_command(s, w);
            int len = utf8_cols(t);
            if (len < w) t.append(static_cast<size_t>(w - len), ' ');
            return t;
        };

        std::string title = " Confirm Action Outside Workspace ";
        std::string top_title = truncate_command(title, inner_w);
        int top_dashes = std::max(0, inner_w - utf8_cols(top_title));
        frame << "\x1b[" << top_row << ";" << left_col << "H\x1b[33m┌─"
              << "\x1b[1m" << top_title << "\x1b[0;33m";
        for (int i = 0; i < top_dashes - 1; ++i) frame << "─";
        frame << "┐\x1b[0m";

        std::vector<std::string> body_lines = {
            " Action   : " + confirm_action_,
            " Target   : " + confirm_path_,
            " Workspace: " + confirm_workspace_,
            "",
            " Allow this modification/deletion outside the current workspace?",
            ""
        };
        for (int i = 0; i < static_cast<int>(body_lines.size()); ++i) {
            int scr_r = top_row + 1 + i;
            frame << "\x1b[" << scr_r << ";" << left_col << "H\x1b[33m│\x1b[0m";
            if (i == 1) {
                frame << "\x1b[1;31m" << pad_or_clip(body_lines[static_cast<size_t>(i)], inner_w) << "\x1b[0m";
            } else {
                frame << pad_or_clip(body_lines[static_cast<size_t>(i)], inner_w);
            }
            frame << "\x1b[33m│\x1b[0m";
        }

        // Button row
        int btn_row = top_row + 1 + static_cast<int>(body_lines.size());
        frame << "\x1b[" << btn_row << ";" << left_col << "H\x1b[33m│\x1b[0m";
        const bool wide_btns = (inner_w >= 58);
        const std::string allow_lbl = wide_btns ? " [ Allow (y) ] " : "[y]Allow";
        const std::string thread_lbl = wide_btns ? " [ Allow in thread (t) ] " : "[t]Thread";
        const std::string deny_lbl = wide_btns ? " [ Deny (n) ] " : "[n]Deny";
        const std::string gap = wide_btns ? "  " : " ";
        std::string allow_btn = (confirm_selected_idx_ == 0 ? "\x1b[7;32m" : "\x1b[32m") + allow_lbl + "\x1b[0m";
        std::string thread_btn = (confirm_selected_idx_ == 1 ? "\x1b[7;36m" : "\x1b[36m") + thread_lbl + "\x1b[0m";
        std::string deny_btn = (confirm_selected_idx_ == 2 ? "\x1b[7;31m" : "\x1b[31m") + deny_lbl + "\x1b[0m";
        int btn_vis_w = utf8_cols(allow_lbl) + utf8_cols(thread_lbl) + utf8_cols(deny_lbl) + 2 * utf8_cols(gap);
        int left_pad = std::max(1, (inner_w - btn_vis_w) / 2);
        int right_pad = std::max(0, inner_w - left_pad - btn_vis_w);
        frame << std::string(static_cast<size_t>(left_pad), ' ')
              << allow_btn << gap << thread_btn << gap << deny_btn
              << std::string(static_cast<size_t>(right_pad), ' ')
              << "\x1b[33m│\x1b[0m";

        int bot_row = btn_row + 1;
        std::string hint = " ←/→:select · y:allow · t:thread · n/Esc:deny · Enter:confirm ";
        std::string clipped_hint = truncate_command(hint, inner_w);
        int bot_dashes = std::max(0, inner_w - utf8_cols(clipped_hint));
        frame << "\x1b[" << bot_row << ";" << left_col << "H\x1b[33m└\x1b[90m"
              << clipped_hint << "\x1b[33m";
        for (int i = 0; i < bot_dashes; ++i) frame << "─";
        frame << "┘\x1b[0m";

        frame << "\x1b[?25l\x1b[?2026l";
    } else if (toolsets_view_open_ && rows_ >= 10 && cols_ >= 36) {
        std::vector<TuiToolsetItem> ts_items;
        if (toolsets_cb_.fetch) ts_items = toolsets_cb_.fetch();
        if (!ts_items.empty()) {
            toolsets_selected_idx_ = std::clamp(toolsets_selected_idx_, 0, static_cast<int>(ts_items.size()) - 1);
        } else {
            toolsets_selected_idx_ = 0;
        }
        int box_w = std::min(cols_ - 4, 86);
        int inner_w = std::max(20, box_w - 2);
        auto pad_or_clip = [](const std::string& s, int w) {
            std::string t = truncate_command(s, w);
            int len = utf8_cols(t);
            if (len < w) t.append(static_cast<size_t>(w - len), ' ');
            return t;
        };
        int body_h = (toolsets_add_step_ > 0) ? 5 : std::max(4, std::min(rows_ - 7, static_cast<int>(ts_items.size()) + 1));
        int box_h = body_h + 2;
        int top_row = std::max(2, (rows_ - box_h) / 2 + 1);
        int left_col = std::max(1, (cols_ - box_w) / 2 + 1);

        std::string title = (toolsets_add_step_ > 0) ? " Add Remote MCP Toolset " : " Remote MCP Toolsets ";
        int top_dashes = std::max(0, inner_w - utf8_cols(title) - 1);
        frame << "\x1b[" << top_row << ";" << left_col << "H\x1b[36m┌─\x1b[1m"
              << title << "\x1b[0;36m";
        for (int i = 0; i < top_dashes; ++i) frame << "─";
        frame << "┐\x1b[0m";

        if (toolsets_add_step_ > 0) {
            std::string prompt_lbl;
            if (toolsets_add_step_ == 1) prompt_lbl = " Name (e.g. exa): ";
            else if (toolsets_add_step_ == 2) prompt_lbl = " MCP URL (https://.../mcp): ";
            else if (toolsets_add_step_ == 3) prompt_lbl = " Auth [oauth | bearer | none] (default oauth): ";
            else prompt_lbl = " Bearer token: ";
            std::vector<std::string> lines = {
                "",
                prompt_lbl,
                " > " + toolsets_add_input_ + "_",
                "",
                "",
            };
            for (int r = 0; r < body_h; ++r) {
                int scr_r = top_row + 1 + r;
                frame << "\x1b[" << scr_r << ";" << left_col << "H\x1b[36m│\x1b[0m";
                frame << (r == 2 ? "\x1b[96m" : "") << pad_or_clip(lines[static_cast<size_t>(r)], inner_w) << "\x1b[0m\x1b[36m│\x1b[0m";
            }
        } else {
            for (int r = 0; r < body_h; ++r) {
                int scr_r = top_row + 1 + r;
                frame << "\x1b[" << scr_r << ";" << left_col << "H\x1b[36m│\x1b[0m";
                if (ts_items.empty()) {
                    std::string msg = (r == 0) ? " No toolsets configured. Press 'a' to add one." : "";
                    frame << "\x1b[90m" << pad_or_clip(msg, inner_w) << "\x1b[0m";
                } else if (r < static_cast<int>(ts_items.size())) {
                    const auto& it = ts_items[static_cast<size_t>(r)];
                    const bool sel = (r == toolsets_selected_idx_);
                    std::string status = it.connected
                        ? ("connected · " + std::to_string(it.tool_count) + " tools")
                        : "disconnected";
                    std::string line = std::string(it.enabled ? " [x] " : " [ ] ") + it.name +
                                       "  (" + status + ", " + it.auth_mode + ")  " + it.url;
                    if (sel) frame << "\x1b[7;36m";
                    else if (!it.enabled) frame << "\x1b[90m";
                    frame << pad_or_clip(line, inner_w) << "\x1b[0m";
                } else {
                    frame << std::string(static_cast<size_t>(inner_w), ' ');
                }
                frame << "\x1b[36m│\x1b[0m";
            }
        }

        int bot_row = top_row + 1 + body_h;
        std::string hint = (toolsets_add_step_ > 0)
            ? " Enter:continue · Esc:back "
            : " ↑/↓:move · Space:toggle · a:add · o:oauth · r:refresh · d:remove · Esc:close ";
        std::string clipped_hint = truncate_command(hint, inner_w);
        int bot_dashes = std::max(0, inner_w - utf8_cols(clipped_hint));
        frame << "\x1b[" << bot_row << ";" << left_col << "H\x1b[36m└\x1b[90m"
              << clipped_hint << "\x1b[36m";
        for (int i = 0; i < bot_dashes; ++i) frame << "─";
        frame << "┘\x1b[0m";
        frame << "\x1b[?25l\x1b[?2026l";
    } else if (input_disabled_) {
        frame << "\x1b[?25l\x1b[?2026l";
    } else {
        // Inline slash command popup menu right above the separator line
        if (!slash_dismissed_ && !input_buf_.empty() && input_buf_[0] == '/' && rows_ >= 6 && cols_ >= 30) {
            if (input_buf_ != slash_last_buf_) {
                slash_last_buf_ = input_buf_;
                slash_sel_ = 0;
            }
            auto pop_items = build_slash_popup_items(input_buf_);
            if (!pop_items.empty()) {
                slash_sel_ = std::clamp(slash_sel_, 0, static_cast<int>(pop_items.size()) - 1);
                int max_vis = std::min({static_cast<int>(pop_items.size()), 8, rows_ - 4});
                int start = 0;
                if (slash_sel_ >= max_vis) start = slash_sel_ - max_vis + 1;
                int box_w = std::min(cols_ - 2, 68);
                int inner_w = std::max(16, box_w - 2);
                int top_row = std::max(1, rows_ - 2 - max_vis);
                for (int r = 0; r < max_vis; ++r) {
                    int idx = start + r;
                    const auto& it = pop_items[static_cast<size_t>(idx)];
                    std::string row_txt = " " + it.label;
                    int pad_mid = std::max(1, 16 - utf8_cols(it.label));
                    row_txt.append(static_cast<size_t>(pad_mid), ' ');
                    row_txt += it.desc;
                    std::string clipped = truncate_command(row_txt, inner_w);
                    int len = utf8_cols(clipped);
                    if (len < inner_w) clipped.append(static_cast<size_t>(inner_w - len), ' ');
                    int scr_r = top_row + r;
                    frame << "\x1b[" << scr_r << ";1H\x1b[2K";
                    if (idx == slash_sel_) {
                        frame << "\x1b[7;36m" << clipped << "\x1b[0m";
                    } else {
                        frame << "\x1b[48;5;236m\x1b[37m" << clipped << "\x1b[0m";
                    }
                }
            }
        }
        int cursor_x = 1 + 2 + (cursor_col_offset - hscroll);
        cursor_x = std::clamp(cursor_x, 3, cols_);
        frame << "\x1b[" << in_row << ";" << cursor_x << "H\x1b[?25h\x1b[?2026l";
    }

    write_all(STDOUT_FILENO, frame.str());
}

std::string Tui::current_input_display() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return input_buf_;
}

void Tui::insert_text_locked(const std::string& text) {
    if (text.empty()) return;
    for (auto& span : paste_spans_) {
        if (span.pos >= input_cursor_) {
            span.pos += text.size();
        }
    }
    input_buf_.insert(input_cursor_, text);
    input_cursor_ += text.size();
    last_activity_ = std::chrono::steady_clock::now();
}

void Tui::set_clipboard_reader(ClipboardReader reader) {
    std::lock_guard<std::mutex> lock(mutex_);
    clipboard_reader_ = std::move(reader);
}

std::vector<ModelPickerRow> Tui::build_model_picker_rows(const std::vector<ModelPickerItem>& items) {
    std::vector<ModelPickerRow> rows;
    std::vector<std::string> providers;
    for (const auto& item : items) {
        std::string prov = item.provider.empty() ? "default" : item.provider;
        if (std::find(providers.begin(), providers.end(), prov) == providers.end()) {
            providers.push_back(prov);
        }
    }
    for (const auto& prov : providers) {
        rows.push_back(ModelPickerRow{true, prov, -1});
        for (int i = 0; i < static_cast<int>(items.size()); ++i) {
            std::string item_prov = items[static_cast<size_t>(i)].provider.empty()
                ? "default"
                : items[static_cast<size_t>(i)].provider;
            if (item_prov == prov) {
                rows.push_back(ModelPickerRow{false, items[static_cast<size_t>(i)].label, i});
            }
        }
    }
    return rows;
}

void Tui::open_model_picker(
    std::vector<ModelPickerItem> items,
    std::function<void(const ModelPickerItem&)> on_select
) {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        picker_items_ = std::move(items);
        picker_rows_ = build_model_picker_rows(picker_items_);
        picker_on_select_ = std::move(on_select);
        picker_selected_idx_ = 0;
        for (int i = 0; i < static_cast<int>(picker_items_.size()); ++i) {
            if (picker_items_[static_cast<size_t>(i)].is_active) {
                picker_selected_idx_ = i;
                break;
            }
        }
        picker_scroll_ = 0;
        picker_open_ = !picker_items_.empty();
    }
    notify_redraw();
}

void Tui::close_model_picker() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        picker_open_ = false;
        picker_items_.clear();
        picker_rows_.clear();
        picker_on_select_ = nullptr;
        picker_selected_idx_ = 0;
        picker_scroll_ = 0;
    }
    notify_redraw();
}

bool Tui::is_model_picker_open() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return picker_open_;
}

void Tui::set_bg_jobs_hint(const std::string& hint) {
    set_bg_jobs_badge({hint.empty() ? BgBadgeTone::None : BgBadgeTone::Running, hint});
}

void Tui::set_bg_jobs_badge(const BgJobsBadge& badge) {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        bg_jobs_badge_ = badge;
    }
    notify_redraw();
}

void Tui::open_jobs_view(
    std::function<std::vector<BgJobSnapshot>()> fetch_jobs,
    std::function<bool(int)> kill_job
) {
    std::vector<BgJobSnapshot> initial_jobs;
    if (fetch_jobs) {
        initial_jobs = fetch_jobs();
    }
    {
        std::lock_guard<std::mutex> lock(mutex_);
        picker_open_ = false;
        jobs_fetch_cb_ = std::move(fetch_jobs);
        jobs_kill_cb_ = std::move(kill_job);
        jobs_confirm_kill_id_ = 0;
        jobs_output_scroll_ = 0;
        if (!initial_jobs.empty()) {
            bool found = false;
            for (const auto& jb : initial_jobs) {
                if (jb.id == jobs_selected_id_) {
                    found = true;
                    break;
                }
            }
            if (!found) {
                jobs_selected_id_ = initial_jobs.back().id;
            }
        }
        jobs_view_open_ = true;
    }
    notify_redraw();
}

void Tui::close_jobs_view() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        jobs_view_open_ = false;
        jobs_confirm_kill_id_ = 0;
        jobs_fetch_cb_ = nullptr;
        jobs_kill_cb_ = nullptr;
    }
    notify_redraw();
}

void Tui::open_toolsets_view(TuiToolsetCallbacks callbacks) {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        picker_open_ = false;
        jobs_view_open_ = false;
        toolsets_cb_ = std::move(callbacks);
        toolsets_selected_idx_ = 0;
        toolsets_add_step_ = 0;
        toolsets_add_name_.clear();
        toolsets_add_url_.clear();
        toolsets_add_auth_ = "oauth";
        toolsets_add_input_.clear();
        toolsets_view_open_ = true;
    }
    notify_redraw();
}

void Tui::close_toolsets_view() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        toolsets_view_open_ = false;
        toolsets_add_step_ = 0;
        toolsets_cb_ = {};
    }
    notify_redraw();
}

void Tui::refresh_jobs_view() {
    notify_redraw();
}

bool Tui::is_jobs_view_open() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return jobs_view_open_;
}

bool Tui::is_jobs_kill_confirm_open() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return jobs_view_open_ && jobs_confirm_kill_id_ > 0;
}

OutsideWorkspaceDecision Tui::confirm_outside_workspace(
    const std::string& action,
    const std::string& path,
    const std::string& workspace
) {
    if (quit_.load()) return {};
    {
        std::lock_guard<std::mutex> lock(mutex_);
        confirm_open_ = true;
        confirm_action_ = action;
        confirm_path_ = path;
        confirm_workspace_ = workspace;
        confirm_selected_idx_ = 2; // Default to Deny
        confirm_done_ = false;
        confirm_result_ = OutsideWorkspaceDecision{};
    }
    notify_redraw();
    std::unique_lock<std::mutex> lock(mutex_);
    confirm_cv_.wait(lock, [this]() { return confirm_done_ || quit_.load(); });
    OutsideWorkspaceDecision res = confirm_done_ ? confirm_result_ : OutsideWorkspaceDecision{};
    confirm_open_ = false;
    return res;
}

bool Tui::is_confirm_open() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return confirm_open_;
}

bool Tui::handle_picker_key_locked(
    const std::string& seq,
    std::function<void(const ModelPickerItem&)>& out_cb,
    ModelPickerItem& out_item,
    bool& out_selected
) {
    out_selected = false;
    if (!picker_open_) return false;
    const int n = static_cast<int>(picker_items_.size());
    if (n <= 0) {
        picker_open_ = false;
        return true;
    }

    auto find_row_for_item = [&](int item_idx) -> int {
        for (int r = 0; r < static_cast<int>(picker_rows_.size()); ++r) {
            if (picker_rows_[static_cast<size_t>(r)].item_index == item_idx) {
                return r;
            }
        }
        return 0;
    };

    auto move_to_row = [&](int target_row, int dir) {
        int r = std::clamp(target_row, 0, static_cast<int>(picker_rows_.size()) - 1);
        while (r >= 0 && r < static_cast<int>(picker_rows_.size()) && picker_rows_[static_cast<size_t>(r)].is_group_header) {
            r += (dir >= 0 ? 1 : -1);
        }
        if (r >= 0 && r < static_cast<int>(picker_rows_.size()) && picker_rows_[static_cast<size_t>(r)].item_index >= 0) {
            picker_selected_idx_ = picker_rows_[static_cast<size_t>(r)].item_index;
        }
    };

    if (seq == "\x1b" || seq == "q" || seq == "Q" || (seq.size() == 1 && seq[0] == 3)) {
        picker_open_ = false;
        picker_items_.clear();
        picker_rows_.clear();
        picker_on_select_ = nullptr;
        return true;
    }
    if (seq.size() == 1 && (seq[0] == '\r' || seq[0] == '\n')) {
        out_item = picker_items_[static_cast<size_t>(std::clamp(picker_selected_idx_, 0, n - 1))];
        out_cb = picker_on_select_;
        out_selected = true;
        picker_open_ = false;
        picker_items_.clear();
        picker_rows_.clear();
        picker_on_select_ = nullptr;
        return true;
    }
    if (seq == "\x1b[A" || seq == "k" || seq == "K") {
        int cur_row = find_row_for_item(picker_selected_idx_);
        int prev_row = cur_row - 1;
        while (prev_row >= 0 && picker_rows_[static_cast<size_t>(prev_row)].is_group_header) {
            --prev_row;
        }
        if (prev_row >= 0) {
            picker_selected_idx_ = picker_rows_[static_cast<size_t>(prev_row)].item_index;
        } else {
            // Wrap to last selectable item
            for (int r = static_cast<int>(picker_rows_.size()) - 1; r >= 0; --r) {
                if (!picker_rows_[static_cast<size_t>(r)].is_group_header) {
                    picker_selected_idx_ = picker_rows_[static_cast<size_t>(r)].item_index;
                    break;
                }
            }
        }
        return true;
    }
    if (seq == "\x1b[B" || seq == "j" || seq == "J") {
        int cur_row = find_row_for_item(picker_selected_idx_);
        int next_row = cur_row + 1;
        while (next_row < static_cast<int>(picker_rows_.size()) && picker_rows_[static_cast<size_t>(next_row)].is_group_header) {
            ++next_row;
        }
        if (next_row < static_cast<int>(picker_rows_.size())) {
            picker_selected_idx_ = picker_rows_[static_cast<size_t>(next_row)].item_index;
        } else {
            // Wrap to first selectable item
            for (int r = 0; r < static_cast<int>(picker_rows_.size()); ++r) {
                if (!picker_rows_[static_cast<size_t>(r)].is_group_header) {
                    picker_selected_idx_ = picker_rows_[static_cast<size_t>(r)].item_index;
                    break;
                }
            }
        }
        return true;
    }
    if (seq == "\x1b[5~" || seq.rfind("\x1b[<64;", 0) == 0) {
        int step = (seq == "\x1b[5~") ? std::max(1, rows_ - 8) : 3;
        int cur_row = find_row_for_item(picker_selected_idx_);
        move_to_row(cur_row - step, -1);
        return true;
    }
    if (seq == "\x1b[6~" || seq.rfind("\x1b[<65;", 0) == 0) {
        int step = (seq == "\x1b[6~") ? std::max(1, rows_ - 8) : 3;
        int cur_row = find_row_for_item(picker_selected_idx_);
        move_to_row(cur_row + step, +1);
        return true;
    }
    if (seq == "\x1b[H" || seq == "\x1b[1~") {
        move_to_row(0, +1);
        return true;
    }
    if (seq == "\x1b[F" || seq == "\x1b[4~") {
        move_to_row(static_cast<int>(picker_rows_.size()) - 1, -1);
        return true;
    }
    return true;
}

std::string Tui::base64_encode(const std::string& raw) {
    static constexpr char kTable[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    out.reserve(((raw.size() + 2) / 3) * 4);
    size_t i = 0;
    while (i + 2 < raw.size()) {
        uint32_t v = (static_cast<uint8_t>(raw[i]) << 16) |
                     (static_cast<uint8_t>(raw[i + 1]) << 8) |
                     static_cast<uint8_t>(raw[i + 2]);
        out.push_back(kTable[(v >> 18) & 0x3F]);
        out.push_back(kTable[(v >> 12) & 0x3F]);
        out.push_back(kTable[(v >> 6) & 0x3F]);
        out.push_back(kTable[v & 0x3F]);
        i += 3;
    }
    if (i < raw.size()) {
        uint32_t v = static_cast<uint8_t>(raw[i]) << 16;
        bool has_second = (i + 1 < raw.size());
        if (has_second) {
            v |= static_cast<uint8_t>(raw[i + 1]) << 8;
        }
        out.push_back(kTable[(v >> 18) & 0x3F]);
        out.push_back(kTable[(v >> 12) & 0x3F]);
        out.push_back(has_second ? kTable[(v >> 6) & 0x3F] : '=');
        out.push_back('=');
    }
    return out;
}

std::optional<AttachmentModality> Tui::classify_media_extension(const std::string& path) {
    std::string ext = to_lower_ascii(std::filesystem::path(path).extension().string());
    if (ext == ".png" || ext == ".jpg" || ext == ".jpeg" || ext == ".webp" || ext == ".gif") {
        return AttachmentModality::Image;
    }
    if (ext == ".wav" || ext == ".mp3" || ext == ".flac" || ext == ".ogg" ||
        ext == ".m4a" || ext == ".aac" || ext == ".opus") {
        return AttachmentModality::Audio;
    }
    if (ext == ".mp4" || ext == ".webm" || ext == ".mkv" || ext == ".mov" ||
        ext == ".avi" || ext == ".m4v") {
        return AttachmentModality::Video;
    }
    return std::nullopt;
}

std::string Tui::infer_image_mime(const std::string& raw, const std::string& path_hint) {
    if (raw.size() >= 8 && raw.compare(0, 8, "\x89PNG\r\n\x1a\n") == 0) {
        return "image/png";
    }
    if (raw.size() >= 3 &&
        static_cast<unsigned char>(raw[0]) == 0xFF &&
        static_cast<unsigned char>(raw[1]) == 0xD8 &&
        static_cast<unsigned char>(raw[2]) == 0xFF) {
        return "image/jpeg";
    }
    if (raw.size() >= 6 &&
        (raw.compare(0, 6, "GIF87a") == 0 || raw.compare(0, 6, "GIF89a") == 0)) {
        return "image/gif";
    }
    if (raw.size() >= 12 && raw.compare(0, 4, "RIFF") == 0 && raw.compare(8, 4, "WEBP") == 0) {
        return "image/webp";
    }
    std::string ext = to_lower_ascii(std::filesystem::path(path_hint).extension().string());
    if (ext == ".jpg" || ext == ".jpeg") return "image/jpeg";
    if (ext == ".webp") return "image/webp";
    if (ext == ".gif") return "image/gif";
    if (ext == ".png") return "image/png";
    return {};
}

std::string Tui::infer_media_mime(const std::string& raw, const std::string& path_hint, AttachmentModality* out_modality) {
    std::string img = infer_image_mime(raw, path_hint);
    if (!img.empty()) {
        if (out_modality) *out_modality = AttachmentModality::Image;
        return img;
    }
    std::string ext = to_lower_ascii(std::filesystem::path(path_hint).extension().string());
    if (ext == ".wav")  { if (out_modality) *out_modality = AttachmentModality::Audio; return "audio/wav"; }
    if (ext == ".mp3")  { if (out_modality) *out_modality = AttachmentModality::Audio; return "audio/mpeg"; }
    if (ext == ".flac") { if (out_modality) *out_modality = AttachmentModality::Audio; return "audio/flac"; }
    if (ext == ".ogg")  { if (out_modality) *out_modality = AttachmentModality::Audio; return "audio/ogg"; }
    if (ext == ".m4a")  { if (out_modality) *out_modality = AttachmentModality::Audio; return "audio/mp4"; }
    if (ext == ".aac")  { if (out_modality) *out_modality = AttachmentModality::Audio; return "audio/aac"; }
    if (ext == ".opus") { if (out_modality) *out_modality = AttachmentModality::Audio; return "audio/opus"; }
    if (ext == ".mp4")  { if (out_modality) *out_modality = AttachmentModality::Video; return "video/mp4"; }
    if (ext == ".webm") { if (out_modality) *out_modality = AttachmentModality::Video; return "video/webm"; }
    if (ext == ".mkv")  { if (out_modality) *out_modality = AttachmentModality::Video; return "video/x-matroska"; }
    if (ext == ".mov")  { if (out_modality) *out_modality = AttachmentModality::Video; return "video/quicktime"; }
    if (ext == ".avi")  { if (out_modality) *out_modality = AttachmentModality::Video; return "video/x-msvideo"; }
    if (ext == ".m4v")  { if (out_modality) *out_modality = AttachmentModality::Video; return "video/x-m4v"; }
    return {};
}

std::string Tui::extract_media_path_from_paste(const std::string& raw, AttachmentModality* out_modality) {
    std::string s = trim_ascii(raw);
    if (s.empty() || s.find('\n') != std::string::npos) {
        return {};
    }
    bool was_quoted = false;
    if (s.size() >= 2 && ((s.front() == '\'' && s.back() == '\'') ||
                          (s.front() == '"' && s.back() == '"'))) {
        s = s.substr(1, s.size() - 2);
        was_quoted = true;
    }
    if (s.rfind("file://", 0) == 0) {
        s = s.substr(7);
        // Decode %20 (and similar basic percent-escapes) in file:// URIs
        std::string decoded;
        decoded.reserve(s.size());
        for (size_t i = 0; i < s.size(); ++i) {
            if (s[i] == '%' && i + 2 < s.size() &&
                std::isxdigit(static_cast<unsigned char>(s[i + 1])) &&
                std::isxdigit(static_cast<unsigned char>(s[i + 2]))) {
                int val = std::stoi(s.substr(i + 1, 2), nullptr, 16);
                decoded.push_back(static_cast<char>(val));
                i += 2;
            } else {
                decoded.push_back(s[i]);
            }
        }
        s = std::move(decoded);
    } else if (!was_quoted) {
        std::string unescaped;
        unescaped.reserve(s.size());
        for (size_t i = 0; i < s.size(); ++i) {
            if (s[i] == '\\' && i + 1 < s.size() &&
                (s[i + 1] == ' ' || s[i + 1] == '\'' || s[i + 1] == '"' || s[i + 1] == '\\')) {
                unescaped.push_back(s[i + 1]);
                ++i;
            } else {
                unescaped.push_back(s[i]);
            }
        }
        s = std::move(unescaped);
    }
    auto mod = classify_media_extension(s);
    if (s.empty() || !mod.has_value()) {
        return {};
    }
    std::error_code ec;
    if (!std::filesystem::is_regular_file(s, ec)) {
        return {};
    }
    if (out_modality) *out_modality = *mod;
    return s;
}

std::string Tui::extract_image_path_from_paste(const std::string& raw) {
    AttachmentModality mod = AttachmentModality::Image;
    std::string p = extract_media_path_from_paste(raw, &mod);
    return (!p.empty() && mod == AttachmentModality::Image) ? p : std::string();
}

void Tui::set_input_modalities(const ModelInputModalities& modalities, const std::string& model_name) {
    std::lock_guard<std::mutex> lock(mutex_);
    enforce_modalities_ = true;
    input_modalities_ = modalities;
    modality_model_name_ = model_name;
}

ModelInputModalities Tui::input_modalities() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return input_modalities_;
}

bool Tui::check_modality_allowed(AttachmentModality modality, std::string* out_reason) const {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!enforce_modalities_) {
        return true;
    }
    if (input_modalities_.supports(modality)) {
        return true;
    }
    if (out_reason) {
        *out_reason = input_modalities_.rejection_reason(modality, modality_model_name_);
    }
    return false;
}

bool Tui::insert_media_locked(const std::string& data_uri, AttachmentModality modality, const std::string& label_hint) {
    size_t img_count = 0;
    for (const auto& span : paste_spans_) {
        if (span.is_image) ++img_count;
    }
    if (img_count >= kMaxImagesPerPrompt) {
        return false;
    }

    std::string label = std::string("[") + Provider::modality_label(modality) +
                        " #" + std::to_string(next_image_id_++);
    if (!label_hint.empty() && label_hint != "clipboard") {
        std::string short_name = label_hint;
        if (short_name.size() > 24) {
            short_name = short_name.substr(0, 21) + "...";
        }
        label += ": " + short_name;
    }
    label += "]";

    for (auto& span : paste_spans_) {
        if (span.pos >= input_cursor_) {
            span.pos += label.size();
        }
    }
    PasteSpan added{input_cursor_, label.size(), data_uri, true};
    input_buf_.insert(input_cursor_, label);
    input_cursor_ += label.size();
    paste_spans_.push_back(std::move(added));
    std::sort(paste_spans_.begin(), paste_spans_.end(), [](const PasteSpan& a, const PasteSpan& b) {
        return a.pos < b.pos;
    });
    last_activity_ = std::chrono::steady_clock::now();
    dirty_.store(true);
    return true;
}

bool Tui::insert_image_locked(const std::string& data_uri, const std::string& label_hint) {
    return insert_media_locked(data_uri, AttachmentModality::Image, label_hint);
}

bool Tui::attach_media_bytes(const std::string& raw_bytes, const std::string& mime, AttachmentModality modality, const std::string& label_hint) {
    std::string reason;
    if (!check_modality_allowed(modality, &reason)) {
        add_notice(std::string("Cannot attach ") + Provider::modality_label(modality) + ": " + reason);
        return false;
    }
    const char* kind_name = Provider::modality_label(modality);
    if (raw_bytes.empty()) {
        add_notice(std::string("Attachment (") + kind_name + ") is empty; not attached.");
        return false;
    }
    const size_t max_bytes = (modality == AttachmentModality::Image) ? kMaxImageBytes : kMaxMediaBytes;
    if (raw_bytes.size() > max_bytes) {
        add_notice(std::string("Attachment (") + kind_name + ") exceeds " +
                   std::to_string(max_bytes / (1024 * 1024)) + " MB limit; not attached.");
        return false;
    }
    AttachmentModality inferred_mod = modality;
    std::string resolved_mime = mime.empty() ? infer_media_mime(raw_bytes, label_hint, &inferred_mod) : mime;
    if (resolved_mime.empty()) {
        add_notice(modality == AttachmentModality::Image
            ? "Unsupported image format (supported: PNG, JPEG, WebP, GIF)."
            : (std::string("Unsupported ") + kind_name + " format."));
        return false;
    }
    std::string data_uri = "data:" + resolved_mime + ";base64," + base64_encode(raw_bytes);
    bool ok = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        ok = insert_media_locked(data_uri, modality, label_hint);
    }
    if (!ok) {
        add_notice("Maximum of 8 media attachments per message reached.");
        return false;
    }
    notify_redraw();
    return true;
}

bool Tui::attach_image_bytes(const std::string& raw_bytes, const std::string& mime, const std::string& label_hint) {
    return attach_media_bytes(raw_bytes, mime, AttachmentModality::Image, label_hint);
}

bool Tui::attach_media_file(const std::string& path, std::optional<AttachmentModality> expected_modality) {
    std::string resolved = path;
    if (resolved.empty()) return false;

    std::optional<AttachmentModality> ext_mod = classify_media_extension(resolved);
    AttachmentModality modality = expected_modality.value_or(ext_mod.value_or(AttachmentModality::Image));
    if (expected_modality.has_value() && ext_mod.has_value() && *ext_mod != *expected_modality) {
        add_notice(std::string("Expected a ") + Provider::modality_label(*expected_modality) +
                   " file, got " + Provider::modality_label(*ext_mod) + ": " + resolved);
        return false;
    }

    std::string reason;
    if (!check_modality_allowed(modality, &reason)) {
        add_notice(std::string("Cannot attach ") + Provider::modality_label(modality) + ": " + reason);
        return false;
    }

    std::error_code ec;
    if (!std::filesystem::is_regular_file(resolved, ec)) {
        add_notice(std::string("Media file not found: ") + resolved);
        return false;
    }
    const size_t max_bytes = (modality == AttachmentModality::Image) ? kMaxImageBytes : kMaxMediaBytes;
    auto file_size = std::filesystem::file_size(resolved, ec);
    if (!ec && file_size > max_bytes) {
        add_notice(std::string("File exceeds ") + std::to_string(max_bytes / (1024 * 1024)) +
                   " MB limit: " + resolved);
        return false;
    }
    std::ifstream ifs(resolved, std::ios::binary);
    if (!ifs) {
        add_notice("Cannot read media file: " + resolved);
        return false;
    }
    std::ostringstream ss;
    ss << ifs.rdbuf();
    std::string raw = ss.str();

    AttachmentModality detected_mod = modality;
    std::string mime = infer_media_mime(raw, resolved, &detected_mod);
    if (mime.empty() || (expected_modality.has_value() && detected_mod != *expected_modality)) {
        add_notice(std::string("Unsupported ") + Provider::modality_label(modality) + " format: " + resolved);
        return false;
    }
    std::string fname = std::filesystem::path(resolved).filename().string();
    return attach_media_bytes(raw, mime, detected_mod, fname);
}

bool Tui::attach_image_file(const std::string& path) {
    return attach_media_file(path, AttachmentModality::Image);
}

void Tui::insert_paste_locked(const std::string& content) {
    std::string label = "[pasted: " + std::to_string(content.size()) + " bytes]";
    for (auto& span : paste_spans_) {
        if (span.pos >= input_cursor_) {
            span.pos += label.size();
        }
    }
    PasteSpan added{input_cursor_, label.size(), content, false};
    input_buf_.insert(input_cursor_, label);
    input_cursor_ += label.size();
    paste_spans_.push_back(std::move(added));
    std::sort(paste_spans_.begin(), paste_spans_.end(), [](const PasteSpan& a, const PasteSpan& b) {
        return a.pos < b.pos;
    });
    last_activity_ = std::chrono::steady_clock::now();
}

UserInput Tui::build_submit_locked() const {
    UserInput res;
    if (paste_spans_.empty()) {
        res.text = input_buf_;
        res.display = input_buf_;
        return res;
    }
    res.text.reserve(input_buf_.size());
    res.display.reserve(input_buf_.size());
    size_t cur = 0;
    for (const auto& span : paste_spans_) {
        if (span.pos >= cur && span.pos + span.len <= input_buf_.size()) {
            res.text.append(input_buf_, cur, span.pos - cur);
            res.display.append(input_buf_, cur, span.pos - cur);
            if (span.is_image) {
                res.images.push_back(span.content);
                res.display.append(input_buf_, span.pos, span.len);
                // Avoid leaving double spaces around a removed image token
                if (!res.text.empty() && res.text.back() == ' ' &&
                    span.pos + span.len < input_buf_.size() && input_buf_[span.pos + span.len] == ' ') {
                    res.text.pop_back();
                }
            } else {
                res.text.append(span.content);
                res.display.append(span.content);
            }
            cur = span.pos + span.len;
        }
    }
    if (cur < input_buf_.size()) {
        res.text.append(input_buf_, cur, input_buf_.size() - cur);
        res.display.append(input_buf_, cur, input_buf_.size() - cur);
    }
    if (!res.images.empty()) {
        res.text = trim_ascii(res.text);
    }
    return res;
}

void Tui::commit_pasted_text(const std::string& raw_paste) {
    std::string normalized;
    normalized.reserve(raw_paste.size());
    for (size_t i = 0; i < raw_paste.size(); ++i) {
        if (raw_paste[i] == '\r') {
            if (i + 1 < raw_paste.size() && raw_paste[i + 1] == '\n') {
                ++i;
            }
            normalized.push_back('\n');
        } else {
            normalized.push_back(raw_paste[i]);
        }
    }
    if (normalized.empty()) return;

    // Route paste into the active Add Toolset prompt; disable input-bar pasting whenever any modal menu is open.
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (toolsets_view_open_ && toolsets_add_step_ > 0) {
            std::string single_line;
            single_line.reserve(normalized.size());
            for (char c : normalized) {
                if (c != '\n' && c != '\r') single_line.push_back(c);
            }
            toolsets_add_input_ += single_line;
            return;
        }
        if (toolsets_view_open_ || jobs_view_open_ || picker_open_ || confirm_open_ || input_disabled_) {
            return;
        }
    }

    // Check if the pasted text is one or more media file paths (e.g. terminal drag-and-drop)
    std::vector<std::pair<std::string, AttachmentModality>> media_paths;
    std::istringstream iss(normalized);
    std::string line;
    bool all_lines_are_media = true;
    while (std::getline(iss, line)) {
        if (trim_ascii(line).empty()) continue;
        AttachmentModality mod = AttachmentModality::Image;
        std::string resolved = extract_media_path_from_paste(line, &mod);
        if (resolved.empty()) {
            all_lines_are_media = false;
            break;
        }
        media_paths.emplace_back(std::move(resolved), mod);
    }
    if (all_lines_are_media && !media_paths.empty()) {
        for (const auto& [p, mod] : media_paths) {
            attach_media_file(p, mod);
        }
        return;
    }

    std::lock_guard<std::mutex> lock(mutex_);
    if (normalized.find('\n') != std::string::npos || normalized.size() >= 120) {
        insert_paste_locked(normalized);
    } else {
        insert_text_locked(normalized);
    }
}

void Tui::handle_clipboard_paste() {
    ClipboardReader reader;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        reader = clipboard_reader_;
    }
    ClipboardData cb = reader ? reader() : read_system_clipboard();
    if (cb.kind == ClipboardData::Kind::Image) {
        attach_image_bytes(cb.bytes, cb.mime, "clipboard");
    } else if (cb.kind == ClipboardData::Kind::Text) {
        commit_pasted_text(cb.bytes);
    } else {
        add_notice("No image or text in clipboard (wl-paste/xclip). Use /image <path> or drag-and-drop a file.");
    }
}

bool Tui::handle_input_byte_seq(
    const std::string& seq,
    const std::function<void(const UserInput&)>& on_submit,
    const std::function<void()>& on_cancel
) {
    if (seq.empty()) return false;

    {
        bool handled_confirm = false;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (confirm_open_) {
                handled_confirm = true;
                auto finish_confirm = [&](bool approved, OutsideWorkspaceScope scope) {
                    confirm_result_ = OutsideWorkspaceDecision{approved, scope};
                    confirm_done_ = true;
                    confirm_open_ = false;
                    confirm_cv_.notify_all();
                };
                if (seq == "y" || seq == "Y") {
                    finish_confirm(true, OutsideWorkspaceScope::Call);
                } else if (seq == "t" || seq == "T") {
                    finish_confirm(true, OutsideWorkspaceScope::Thread);
                } else if (seq == "n" || seq == "N" || seq == "\x1b" || (seq.size() == 1 && seq[0] == 3)) {
                    finish_confirm(false, OutsideWorkspaceScope::Call);
                } else if (seq == "\x1b[D") {
                    confirm_selected_idx_ = (confirm_selected_idx_ + 2) % 3;
                } else if (seq == "\x1b[C" || seq == "\t") {
                    confirm_selected_idx_ = (confirm_selected_idx_ + 1) % 3;
                } else if (seq == "\r" || seq == "\n") {
                    if (confirm_selected_idx_ == 0) {
                        finish_confirm(true, OutsideWorkspaceScope::Call);
                    } else if (confirm_selected_idx_ == 1) {
                        finish_confirm(true, OutsideWorkspaceScope::Thread);
                    } else {
                        finish_confirm(false, OutsideWorkspaceScope::Call);
                    }
                }
            }
        }
        if (handled_confirm) {
            return true;
        }
    }

    {
        std::function<void(const ModelPickerItem&)> on_select_cb;
        ModelPickerItem selected_item;
        bool did_select = false;
        bool handled_picker = false;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (picker_open_) {
                handled_picker = handle_picker_key_locked(seq, on_select_cb, selected_item, did_select);
            }
        }
        if (did_select && on_select_cb) {
            on_select_cb(selected_item);
        }
        if (handled_picker) {
            return true;
        }
    }

    {
        bool handled_jobs = false;
        int kill_id = 0;
        std::function<bool(int)> kill_cb;
        std::function<std::vector<BgJobSnapshot>()> fetch_cb;
        bool need_jobs_fetch = false;
        // Toolsets modal key handling
        {
            bool handled_ts = false;
            std::function<void(const std::string&, bool)> cb_toggle;
            std::function<void(const std::string&, const std::string&, const std::string&, const std::string&)> cb_add;
            std::function<void(const std::string&)> cb_remove;
            std::function<void(const std::string&)> cb_auth;
            std::function<void(const std::string&)> cb_refresh;
            std::string act_name, act_url, act_auth, act_tok;
            bool act_enabled = false;
            {
                std::lock_guard<std::mutex> lock(mutex_);
                if (toolsets_view_open_) {
                    handled_ts = true;
                    if (toolsets_add_step_ > 0) {
                        if (seq == "\x1b" || (seq.size() == 1 && seq[0] == 3)) {
                            toolsets_add_step_ = 0;
                            toolsets_add_input_.clear();
                        } else if (seq == "\r" || seq == "\n") {
                            if (toolsets_add_step_ == 1) {
                                if (!toolsets_add_input_.empty()) {
                                    toolsets_add_name_ = toolsets_add_input_;
                                    toolsets_add_input_.clear();
                                    toolsets_add_step_ = 2;
                                }
                            } else if (toolsets_add_step_ == 2) {
                                if (!toolsets_add_input_.empty()) {
                                    toolsets_add_url_ = toolsets_add_input_;
                                    toolsets_add_input_.clear();
                                    toolsets_add_step_ = 3;
                                }
                            } else if (toolsets_add_step_ == 3) {
                                std::string mode = toolsets_add_input_.empty() ? "oauth" : toolsets_add_input_;
                                toolsets_add_auth_ = (mode == "bearer" || mode == "none") ? mode : "oauth";
                                toolsets_add_input_.clear();
                                if (toolsets_add_auth_ == "bearer") {
                                    toolsets_add_step_ = 4;
                                } else {
                                    cb_add = toolsets_cb_.add;
                                    act_name = toolsets_add_name_;
                                    act_url = toolsets_add_url_;
                                    act_auth = toolsets_add_auth_;
                                    toolsets_add_step_ = 0;
                                }
                            } else if (toolsets_add_step_ == 4) {
                                cb_add = toolsets_cb_.add;
                                act_name = toolsets_add_name_;
                                act_url = toolsets_add_url_;
                                act_auth = toolsets_add_auth_;
                                act_tok = toolsets_add_input_;
                                toolsets_add_input_.clear();
                                toolsets_add_step_ = 0;
                            }
                        } else if (seq.size() == 1 && (seq[0] == 127 || seq[0] == 8)) {
                            if (!toolsets_add_input_.empty()) {
                                toolsets_add_input_.erase(utf8_prev(toolsets_add_input_, toolsets_add_input_.size()));
                            }
                        } else if (!seq.empty() && static_cast<unsigned char>(seq[0]) >= 32) {
                            toolsets_add_input_ += seq;
                        }
                    } else {
                        std::vector<TuiToolsetItem> items;
                        if (toolsets_cb_.fetch) items = toolsets_cb_.fetch();
                        if (seq == "\x1b" || seq == "q" || seq == "Q" || (seq.size() == 1 && seq[0] == 3)) {
                            toolsets_view_open_ = false;
                            toolsets_cb_ = {};
                        } else if (seq == "\x1b[A" || seq == "k") {
                            if (!items.empty()) {
                                toolsets_selected_idx_ = (toolsets_selected_idx_ <= 0)
                                    ? static_cast<int>(items.size()) - 1 : toolsets_selected_idx_ - 1;
                            }
                        } else if (seq == "\x1b[B" || seq == "j") {
                            if (!items.empty()) {
                                toolsets_selected_idx_ = (toolsets_selected_idx_ + 1) % static_cast<int>(items.size());
                            }
                        } else if (seq == "a" || seq == "A") {
                            toolsets_add_step_ = 1;
                            toolsets_add_input_.clear();
                        } else if ((seq == " " || seq == "e" || seq == "E" || seq == "\r" || seq == "\n") && !items.empty()) {
                            int idx = std::clamp(toolsets_selected_idx_, 0, static_cast<int>(items.size()) - 1);
                            act_name = items[static_cast<size_t>(idx)].name;
                            act_enabled = !items[static_cast<size_t>(idx)].enabled;
                            cb_toggle = toolsets_cb_.set_enabled;
                        } else if ((seq == "o" || seq == "O") && !items.empty()) {
                            int idx = std::clamp(toolsets_selected_idx_, 0, static_cast<int>(items.size()) - 1);
                            act_name = items[static_cast<size_t>(idx)].name;
                            cb_auth = toolsets_cb_.auth;
                        } else if ((seq == "r" || seq == "R") && !items.empty()) {
                            int idx = std::clamp(toolsets_selected_idx_, 0, static_cast<int>(items.size()) - 1);
                            act_name = items[static_cast<size_t>(idx)].name;
                            cb_refresh = toolsets_cb_.refresh;
                        } else if ((seq == "d" || seq == "D") && !items.empty()) {
                            int idx = std::clamp(toolsets_selected_idx_, 0, static_cast<int>(items.size()) - 1);
                            act_name = items[static_cast<size_t>(idx)].name;
                            cb_remove = toolsets_cb_.remove;
                        }
                    }
                }
            }
            if (cb_add) cb_add(act_name, act_url, act_auth, act_tok);
            if (cb_toggle) cb_toggle(act_name, act_enabled);
            if (cb_auth) cb_auth(act_name);
            if (cb_refresh) cb_refresh(act_name);
            if (cb_remove) cb_remove(act_name);
            if (handled_ts) return true;
        }
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (jobs_view_open_) {
                handled_jobs = true;
                if (jobs_confirm_kill_id_ > 0) {
                    if (seq == "y" || seq == "Y") {
                        kill_id = jobs_confirm_kill_id_;
                        kill_cb = jobs_kill_cb_;
                    }
                    jobs_confirm_kill_id_ = 0;
                } else if (seq == "\x1b" || seq == "q" || seq == "Q" || (seq.size() == 1 && seq[0] == 3)) {
                    jobs_view_open_ = false;
                    jobs_confirm_kill_id_ = 0;
                    jobs_fetch_cb_ = nullptr;
                    jobs_kill_cb_ = nullptr;
                } else if (seq == "\x1b[A" || seq == "\x1b[B" || seq == "k" || seq == "K") {
                    fetch_cb = jobs_fetch_cb_;
                    need_jobs_fetch = true;
                } else if (seq == "\x1b[5~") { // PgUp
                    jobs_output_scroll_ += 10;
                } else if (seq == "\x1b[6~") { // PgDn
                    jobs_output_scroll_ = std::max(0, jobs_output_scroll_ - 10);
                }
            }
        }
        if (need_jobs_fetch && fetch_cb) {
            auto jobs = fetch_cb();
            std::lock_guard<std::mutex> lock(mutex_);
            if (jobs_view_open_ && !jobs.empty()) {
                int idx = static_cast<int>(jobs.size()) - 1;
                for (int i = 0; i < static_cast<int>(jobs.size()); ++i) {
                    if (jobs[static_cast<size_t>(i)].id == jobs_selected_id_) {
                        idx = i;
                        break;
                    }
                }
                if (seq == "\x1b[A") {
                    idx = std::max(0, idx - 1);
                    jobs_selected_id_ = jobs[static_cast<size_t>(idx)].id;
                    jobs_output_scroll_ = 0;
                } else if (seq == "\x1b[B") {
                    idx = std::min(static_cast<int>(jobs.size()) - 1, idx + 1);
                    jobs_selected_id_ = jobs[static_cast<size_t>(idx)].id;
                    jobs_output_scroll_ = 0;
                } else if (seq == "k" || seq == "K") {
                    const auto& target = jobs[static_cast<size_t>(idx)];
                    jobs_selected_id_ = target.id;
                    if (target.status == "running") {
                        jobs_confirm_kill_id_ = target.id;
                    }
                }
            }
        }
        if (kill_id > 0 && kill_cb) {
            kill_cb(kill_id);
        }
        if (handled_jobs) {
            return true;
        }
    }

    // Ctrl+C (0x03)
    if (seq.size() == 1 && seq[0] == 3) {
        bool was_busy = false;
        bool has_input = false;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            was_busy = header_.busy;
            has_input = !input_buf_.empty();
        }
        if (was_busy) {
            if (on_cancel) on_cancel();
        } else if (has_input) {
            std::lock_guard<std::mutex> lock(mutex_);
            input_buf_.clear();
            input_cursor_ = 0;
            paste_spans_.clear();
            next_image_id_ = 1;
        } else {
            quit_.store(true);
        }
        return true;
    }

    // Ctrl+V (0x16): paste image (or text) from clipboard
    if (seq.size() == 1 && seq[0] == 22) {
        handle_clipboard_paste();
        return true;
    }

    // Ctrl+O (0x0f): toggle expand/collapse tool outputs
    if (seq.size() == 1 && seq[0] == 15) {
        toggle_expand_tools();
        return true;
    }

    // Ignore all other input while disabled (e.g., during context compaction).
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (input_disabled_) {
            return true;
        }
    }

    // Tab (0x09): auto-complete highlighted item from slash command popup
    if (seq.size() == 1 && seq[0] == '\t') {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (!input_buf_.empty() && input_buf_[0] == '/' && input_cursor_ == input_buf_.size()) {
                auto pop_items = build_slash_popup_items(input_buf_);
                if (!pop_items.empty()) {
                    const int idx = std::clamp(slash_sel_, 0, static_cast<int>(pop_items.size()) - 1);
                    const auto& chosen = pop_items[static_cast<size_t>(idx)];
                    input_buf_ = chosen.fill + (chosen.add_space ? " " : "");
                    input_cursor_ = input_buf_.size();
                    slash_last_buf_ = input_buf_;
                    slash_sel_ = 0;
                    slash_dismissed_ = false;
                }
            }
        }
        return true;
    }

    // Ctrl+D (0x04) on empty input quits
    if (seq.size() == 1 && seq[0] == 4) {
        std::lock_guard<std::mutex> lock(mutex_);
        if (input_buf_.empty()) {
            quit_.store(true);
            return true;
        }
    }

    // Enter (\r or \n)
    if (seq.size() == 1 && (seq[0] == '\r' || seq[0] == '\n')) {
        UserInput submitted;
        bool filled_only = false;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (!slash_dismissed_ && !input_buf_.empty() && input_buf_[0] == '/') {
                auto pop_items = build_slash_popup_items(input_buf_);
                if (!pop_items.empty()) {
                    const int idx = std::clamp(slash_sel_, 0, static_cast<int>(pop_items.size()) - 1);
                    const auto& chosen = pop_items[static_cast<size_t>(idx)];
                    if (input_buf_ != chosen.fill) {
                        if (chosen.add_space) {
                            input_buf_ = chosen.fill + " ";
                            input_cursor_ = input_buf_.size();
                            slash_last_buf_ = input_buf_;
                            slash_sel_ = 0;
                            filled_only = true;
                        } else {
                            input_buf_ = chosen.fill;
                            input_cursor_ = input_buf_.size();
                        }
                    }
                }
            }
            if (!filled_only) {
                submitted = build_submit_locked();
                if (!input_buf_.empty()) {
                    history_.push_back(HistoryEntry{input_buf_, paste_spans_});
                }
                input_buf_.clear();
                input_cursor_ = 0;
                paste_spans_.clear();
                next_image_id_ = 1;
                slash_last_buf_.clear();
                slash_sel_ = 0;
                slash_dismissed_ = false;
                history_idx_ = -1;
                last_activity_ = std::chrono::steady_clock::now();
            }
        }
        if (filled_only) return true;
        if ((!submitted.text.empty() || !submitted.images.empty()) && on_submit) {
            on_submit(submitted);
        }
        return true;
    }

    // Backspace (0x7f or 0x08)
    if (seq.size() == 1 && (seq[0] == 127 || seq[0] == 8)) {
        std::lock_guard<std::mutex> lock(mutex_);
        if (input_cursor_ > 0) {
            bool erased_span = false;
            for (size_t idx = 0; idx < paste_spans_.size(); ++idx) {
                const auto& span = paste_spans_[idx];
                if (input_cursor_ > span.pos && input_cursor_ <= span.pos + span.len) {
                    size_t sp_pos = span.pos;
                    size_t sp_len = span.len;
                    input_buf_.erase(sp_pos, sp_len);
                    paste_spans_.erase(paste_spans_.begin() + static_cast<ptrdiff_t>(idx));
                    for (size_t j = idx; j < paste_spans_.size(); ++j) {
                        paste_spans_[j].pos -= sp_len;
                    }
                    input_cursor_ = sp_pos;
                    erased_span = true;
                    break;
                }
            }
            if (!erased_span) {
                size_t prev = utf8_prev(input_buf_, input_cursor_);
                size_t del_len = input_cursor_ - prev;
                input_buf_.erase(prev, del_len);
                for (auto& span : paste_spans_) {
                    if (span.pos >= input_cursor_) {
                        span.pos -= del_len;
                    }
                }
                input_cursor_ = prev;
            }
        }
        last_activity_ = std::chrono::steady_clock::now();
        return true;
    }

    // Escape sequences
    if (seq[0] == '\x1b') {
        std::lock_guard<std::mutex> lock(mutex_);
        if (seq == "\x1b[D") { // Left
            bool moved = false;
            for (const auto& span : paste_spans_) {
                if (input_cursor_ > span.pos && input_cursor_ <= span.pos + span.len) {
                    input_cursor_ = span.pos;
                    moved = true;
                    break;
                }
            }
            if (!moved) {
                input_cursor_ = utf8_prev(input_buf_, input_cursor_);
            }
        } else if (seq == "\x1b[C") { // Right
            bool moved = false;
            for (const auto& span : paste_spans_) {
                if (input_cursor_ >= span.pos && input_cursor_ < span.pos + span.len) {
                    input_cursor_ = span.pos + span.len;
                    moved = true;
                    break;
                }
            }
            if (!moved) {
                input_cursor_ = utf8_next(input_buf_, input_cursor_);
            }
        } else if (seq == "\x1b[H" || seq == "\x1b[1~") { // Home
            input_cursor_ = 0;
        } else if (seq == "\x1b[F" || seq == "\x1b[4~") { // End
            input_cursor_ = input_buf_.size();
        } else if (seq == "\x1b[3~") { // Delete
            if (input_cursor_ < input_buf_.size()) {
                bool erased_span = false;
                for (size_t idx = 0; idx < paste_spans_.size(); ++idx) {
                    const auto& span = paste_spans_[idx];
                    if (input_cursor_ >= span.pos && input_cursor_ < span.pos + span.len) {
                        size_t sp_pos = span.pos;
                        size_t sp_len = span.len;
                        input_buf_.erase(sp_pos, sp_len);
                        paste_spans_.erase(paste_spans_.begin() + static_cast<ptrdiff_t>(idx));
                        for (size_t j = idx; j < paste_spans_.size(); ++j) {
                            paste_spans_[j].pos -= sp_len;
                        }
                        input_cursor_ = sp_pos;
                        erased_span = true;
                        break;
                    }
                }
                if (!erased_span) {
                    size_t next = utf8_next(input_buf_, input_cursor_);
                    size_t del_len = next - input_cursor_;
                    input_buf_.erase(input_cursor_, del_len);
                    for (auto& span : paste_spans_) {
                        if (span.pos >= next) {
                            span.pos -= del_len;
                        }
                    }
                }
            }
        } else if (seq == "\x1b[A") { // Up (slash popup or history)
            auto pop_items = (!slash_dismissed_ && !input_buf_.empty() && input_buf_[0] == '/')
                ? build_slash_popup_items(input_buf_)
                : std::vector<SlashPopupItem>{};
            if (!pop_items.empty()) {
                slash_sel_ = (slash_sel_ <= 0) ? (static_cast<int>(pop_items.size()) - 1) : (slash_sel_ - 1);
            } else if (!history_.empty()) {
                if (history_idx_ < 0) history_idx_ = static_cast<int>(history_.size()) - 1;
                else if (history_idx_ > 0) --history_idx_;
                const auto& h = history_[static_cast<size_t>(history_idx_)];
                input_buf_ = h.display;
                paste_spans_ = h.spans;
                input_cursor_ = input_buf_.size();
            }
        } else if (seq == "\x1b[B") { // Down (slash popup or history)
            auto pop_items = (!slash_dismissed_ && !input_buf_.empty() && input_buf_[0] == '/')
                ? build_slash_popup_items(input_buf_)
                : std::vector<SlashPopupItem>{};
            if (!pop_items.empty()) {
                slash_sel_ = (slash_sel_ + 1) % static_cast<int>(pop_items.size());
            } else if (history_idx_ >= 0) {
                if (history_idx_ + 1 < static_cast<int>(history_.size())) {
                    ++history_idx_;
                    const auto& h = history_[static_cast<size_t>(history_idx_)];
                    input_buf_ = h.display;
                    paste_spans_ = h.spans;
                } else {
                    history_idx_ = -1;
                    input_buf_.clear();
                    paste_spans_.clear();
                }
                input_cursor_ = input_buf_.size();
            }
        } else if (seq == "\x1b[5~") { // PageUp
            scroll_from_bottom_ += std::max(1, (rows_ - 4) / 2);
        } else if (seq == "\x1b[6~") { // PageDown
            scroll_from_bottom_ = std::max(0, scroll_from_bottom_ - std::max(1, (rows_ - 4) / 2));
        } else if (seq.rfind("\x1b[<64;", 0) == 0) { // Mouse wheel up
            scroll_from_bottom_ += 3;
        } else if (seq.rfind("\x1b[<65;", 0) == 0) { // Mouse wheel down
            scroll_from_bottom_ = std::max(0, scroll_from_bottom_ - 3);
        }
        last_activity_ = std::chrono::steady_clock::now();
        return true;
    }

    // Printable UTF-8 characters
    if (static_cast<unsigned char>(seq[0]) >= 32) {
        std::lock_guard<std::mutex> lock(mutex_);
        insert_text_locked(seq);
        return true;
    }
    return false;
}

void Tui::feed_input_bytes(
    const std::string& bytes,
    const std::function<void(const UserInput&)>& on_submit,
    const std::function<void()>& on_cancel
) {
    if (bytes.empty()) return;
    stdin_pending_.append(bytes);

    while (!stdin_pending_.empty()) {
        if (in_bracketed_paste_) {
            size_t end_pos = stdin_pending_.find("\x1b[201~");
            if (end_pos != std::string::npos) {
                paste_buf_.append(stdin_pending_, 0, end_pos);
                stdin_pending_.erase(0, end_pos + 6);
                in_bracketed_paste_ = false;
                commit_pasted_text(paste_buf_);
                paste_buf_.clear();
                continue;
            }

            // Preserve a partial "\x1b[201~" prefix at the tail if present
            size_t tail_start = stdin_pending_.size() > 5 ? stdin_pending_.size() - 5 : 0;
            size_t esc_pos = stdin_pending_.rfind('\x1b');
            if (esc_pos != std::string::npos && esc_pos >= tail_start) {
                std::string tail = stdin_pending_.substr(esc_pos);
                if (std::string("\x1b[201~").rfind(tail, 0) == 0) {
                    paste_buf_.append(stdin_pending_, 0, esc_pos);
                    stdin_pending_.erase(0, esc_pos);
                    break;
                }
            }

            paste_buf_.append(stdin_pending_);
            stdin_pending_.clear();
            break;
        }

        if (stdin_pending_[0] == '\x1b') {
            if (stdin_pending_.rfind("\x1b[200~", 0) == 0) {
                stdin_pending_.erase(0, 6);
                in_bracketed_paste_ = true;
                paste_buf_.clear();
                continue;
            }
            if (stdin_pending_.size() < 6 &&
                std::string("\x1b[200~").rfind(stdin_pending_, 0) == 0) {
                // Wait for remaining bytes of "\x1b[200~"
                break;
            }

            size_t end = 1;
            if (end < stdin_pending_.size() && stdin_pending_[end] == '[') {
                ++end;
                while (end < stdin_pending_.size() &&
                       static_cast<unsigned char>(stdin_pending_[end]) >= 0x20 &&
                       static_cast<unsigned char>(stdin_pending_[end]) <= 0x3F) {
                    ++end;
                }
                if (end >= stdin_pending_.size()) {
                    // Incomplete CSI sequence; wait for more bytes
                    break;
                }
                ++end;
            }
            std::string seq = stdin_pending_.substr(0, end);
            stdin_pending_.erase(0, end);
            handle_input_byte_seq(seq, on_submit, on_cancel);
        } else if ((static_cast<unsigned char>(stdin_pending_[0]) & 0x80) == 0) {
            std::string seq(1, stdin_pending_[0]);
            stdin_pending_.erase(0, 1);
            handle_input_byte_seq(seq, on_submit, on_cancel);
        } else {
            unsigned char c = static_cast<unsigned char>(stdin_pending_[0]);
            size_t len = 1;
            if ((c & 0xE0) == 0xC0) len = 2;
            else if ((c & 0xF0) == 0xE0) len = 3;
            else if ((c & 0xF8) == 0xF0) len = 4;
            if (stdin_pending_.size() < len) {
                break;
            }
            std::string seq = stdin_pending_.substr(0, len);
            stdin_pending_.erase(0, len);
            handle_input_byte_seq(seq, on_submit, on_cancel);
        }
    }
    dirty_.store(true);
}

void Tui::run(
    const std::function<void(const UserInput&)>& on_submit,
    const std::function<void()>& on_cancel,
    const std::function<void(int idle_seconds)>& on_idle_tick
) {
    render_visible();
    auto last_idle_check = std::chrono::steady_clock::now();

    while (!quit_.load()) {
        if (g_winch_received.exchange(false)) {
            update_terminal_size();
            dirty_.store(true);
        }
        if (dirty_.exchange(false)) {
            render_visible();
        }
        if (bell_pending_.exchange(false) && raw_active_) {
            write_all(STDOUT_FILENO, "\a");
        }

        struct pollfd fds[2];
        int nfds = 1;
        fds[0].fd = STDIN_FILENO;
        fds[0].events = POLLIN;
        if (wakeup_pipe_[0] >= 0) {
            fds[1].fd = wakeup_pipe_[0];
            fds[1].events = POLLIN;
            nfds = 2;
        }

        bool any_running = false;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (jobs_view_open_) {
                any_running = true;
            }
            for (const auto& b : blocks_) {
                if (b.kind == BlockKind::ToolAction && b.tool_running) {
                    any_running = true;
                    break;
                }
            }
        }

        int pr = poll(fds, static_cast<nfds_t>(nfds), any_running ? 75 : 150);
        if (any_running) {
            std::lock_guard<std::mutex> lock(mutex_);
            ++anim_frame_;
            dirty_.store(true);
        }
        if (pr > 0) {
            if (nfds == 2 && (fds[1].revents & POLLIN)) {
                char drain[64];
                while (read(wakeup_pipe_[0], drain, sizeof(drain)) > 0) {}
            }
            if (fds[0].revents & POLLIN) {
                char buf[4096];
                ssize_t n = read(STDIN_FILENO, buf, sizeof(buf));
                if (n > 0) {
                    feed_input_bytes(std::string(buf, static_cast<size_t>(n)), on_submit, on_cancel);
                }
            }
        }

        auto now = std::chrono::steady_clock::now();
        if (std::chrono::duration_cast<std::chrono::seconds>(now - last_idle_check).count() >= 1) {
            last_idle_check = now;
            int idle_sec = 0;
            bool busy = false;
            {
                std::lock_guard<std::mutex> lock(mutex_);
                busy = header_.busy;
                idle_sec = static_cast<int>(
                    std::chrono::duration_cast<std::chrono::seconds>(now - last_activity_).count()
                );
            }
            if (!busy && on_idle_tick) {
                on_idle_tick(idle_sec);
            }
        }
    }
}

} // namespace ciel
