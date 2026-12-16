#include "tts.hpp"

#include <algorithm>
#include <cctype>
#include <sstream>

namespace ciel {

namespace {

std::string_view trim_sv(std::string_view s) {
    while (!s.empty() && (s.front() == ' ' || s.front() == '\t' || s.front() == '\r')) {
        s.remove_prefix(1);
    }
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\r')) {
        s.remove_suffix(1);
    }
    return s;
}

bool is_fence_open(std::string_view line, char& out_char, size_t& out_len) {
    std::string_view t = line;
    size_t lead = 0;
    while (lead < t.size() && lead < 3 && t[lead] == ' ') ++lead;
    t.remove_prefix(lead);
    if (t.size() < 3) return false;
    char ch = t[0];
    if (ch != '`' && ch != '~') return false;
    size_t count = 0;
    while (count < t.size() && t[count] == ch) ++count;
    if (count < 3) return false;
    // Backtick info strings cannot contain backticks
    if (ch == '`' && t.substr(count).find('`') != std::string_view::npos) {
        return false;
    }
    out_char = ch;
    out_len = count;
    return true;
}

bool is_fence_close(std::string_view line, char fence_char, size_t min_len) {
    std::string_view t = trim_sv(line);
    if (t.size() < min_len) return false;
    for (char c : t) {
        if (c != fence_char) return false;
    }
    return true;
}

bool is_horizontal_rule(std::string_view line) {
    std::string_view t = trim_sv(line);
    if (t.size() < 3) return false;
    char rule_char = '\0';
    size_t count = 0;
    for (char c : t) {
        if (c == ' ' || c == '\t') continue;
        if (c == '-' || c == '*' || c == '_') {
            if (rule_char == '\0') rule_char = c;
            if (c != rule_char) return false;
            ++count;
        } else {
            return false;
        }
    }
    return count >= 3;
}

bool is_table_separator(std::string_view line) {
    std::string_view t = trim_sv(line);
    if (t.find('|') == std::string_view::npos && t.find('-') == std::string_view::npos) {
        return false;
    }
    bool has_dash = false;
    for (char c : t) {
        if (c == '-' ) {
            has_dash = true;
        } else if (c != '|' && c != ':' && c != ' ' && c != '\t') {
            return false;
        }
    }
    return has_dash;
}

bool looks_like_table_row(std::string_view line) {
    std::string_view t = trim_sv(line);
    if (t.empty()) return false;
    if (t.front() == '|' || t.back() == '|') return true;
    return t.find('|') != std::string_view::npos;
}

bool is_simple_inline_code(std::string_view code) {
    if (code.empty() || code.size() > 32) return false;
    for (char c : code) {
        if (c == '{' || c == '}' || c == ';' || c == '/' || c == '\\' ||
            c == '<' || c == '>' || c == '=' || c == '(' || c == ')' ||
            c == '[' || c == ']' || c == ':' || c == '$' || c == '&' ||
            c == '|' || c == '*') {
            return false;
        }
    }
    return true;
}

std::string_view strip_blockquote_and_heading_or_list(std::string_view line) {
    std::string_view t = trim_sv(line);
    // Strip leading blockquotes '>'
    while (!t.empty() && t.front() == '>') {
        t.remove_prefix(1);
        t = trim_sv(t);
    }
    // Strip ATX headings '# ...'
    if (!t.empty() && t.front() == '#') {
        size_t hashes = 0;
        while (hashes < t.size() && t[hashes] == '#') ++hashes;
        if (hashes <= 6 && (hashes == t.size() || t[hashes] == ' ' || t[hashes] == '\t')) {
            t.remove_prefix(hashes);
            t = trim_sv(t);
            // Also strip optional closing hashes
            while (!t.empty() && t.back() == '#') t.remove_suffix(1);
            return trim_sv(t);
        }
    }
    // Strip unordered list bullets: -, *, +
    if (t.size() >= 2 && (t[0] == '-' || t[0] == '*' || t[0] == '+') && (t[1] == ' ' || t[1] == '\t')) {
        t.remove_prefix(2);
        t = trim_sv(t);
        // Strip task list checkbox [ ] or [x]
        if (t.size() >= 3 && t[0] == '[' && (t[1] == ' ' || t[1] == 'x' || t[1] == 'X') && t[2] == ']') {
            t.remove_prefix(3);
            t = trim_sv(t);
        }
        return t;
    }
    // Strip ordered list prefix: 1. or 1)
    size_t i = 0;
    while (i < t.size() && std::isdigit(static_cast<unsigned char>(t[i]))) ++i;
    if (i > 0 && i + 1 < t.size() && (t[i] == '.' || t[i] == ')') && (t[i + 1] == ' ' || t[i + 1] == '\t')) {
        t.remove_prefix(i + 2);
        return trim_sv(t);
    }
    return t;
}

std::string clean_inline_markdown(std::string_view s) {
    std::string out;
    out.reserve(s.size());

    for (size_t i = 0; i < s.size();) {
        // Inline code: `...` or ``...``
        if (s[i] == '`') {
            size_t ticks = 0;
            while (i + ticks < s.size() && s[i + ticks] == '`') ++ticks;
            size_t close = s.find(std::string(ticks, '`'), i + ticks);
            if (close != std::string_view::npos) {
                std::string_view inner = trim_sv(s.substr(i + ticks, close - (i + ticks)));
                if (is_simple_inline_code(inner)) {
                    out.append(inner);
                }
                i = close + ticks;
                continue;
            }
            i += ticks;
            continue;
        }

        // Images: ![alt](url) -> remove completely
        if (s[i] == '!' && i + 1 < s.size() && s[i + 1] == '[') {
            size_t close_br = s.find(']', i + 2);
            if (close_br != std::string_view::npos && close_br + 1 < s.size() && s[close_br + 1] == '(') {
                size_t close_par = s.find(')', close_br + 2);
                if (close_par != std::string_view::npos) {
                    i = close_par + 1;
                    continue;
                }
            }
        }

        // Links: [label](url) -> label
        if (s[i] == '[') {
            size_t close_br = s.find(']', i + 1);
            if (close_br != std::string_view::npos && close_br + 1 < s.size() && s[close_br + 1] == '(') {
                size_t close_par = s.find(')', close_br + 2);
                if (close_par != std::string_view::npos) {
                    std::string_view label = s.substr(i + 1, close_br - (i + 1));
                    out.append(clean_inline_markdown(label));
                    i = close_par + 1;
                    continue;
                }
            }
        }

        // Inline LaTeX: \( ... \)
        if (s[i] == '\\' && i + 1 < s.size() && s[i + 1] == '(') {
            size_t close = s.find("\\)", i + 2);
            if (close != std::string_view::npos) {
                i = close + 2;
                continue;
            }
        }

        // Inline LaTeX: $...$ (non-space after opening $, non-space before closing $)
        if (s[i] == '$' && (i == 0 || s[i - 1] != '\\')) {
            if (i + 1 < s.size() && s[i + 1] != ' ' && s[i + 1] != '$') {
                size_t close = s.find('$', i + 1);
                if (close != std::string_view::npos && close > i + 1 && s[close - 1] != ' ' && s[close - 1] != '\\') {
                    i = close + 1;
                    continue;
                }
            }
        }

        // Bare URLs: http://, https://, file://
        if (s.substr(i, 8) == "https://" || s.substr(i, 7) == "http://" || s.substr(i, 7) == "file://") {
            while (i < s.size() && !std::isspace(static_cast<unsigned char>(s[i])) &&
                   s[i] != ')' && s[i] != ']' && s[i] != '>') {
                ++i;
            }
            continue;
        }

        // HTML tags: <...>
        if (s[i] == '<') {
            size_t close = s.find('>', i + 1);
            if (close != std::string_view::npos && close - i < 128) {
                i = close + 1;
                continue;
            }
        }

        // Markdown emphasis markers: **, __, ~~, *
        if (s.substr(i, 2) == "**" || s.substr(i, 2) == "__" || s.substr(i, 2) == "~~") {
            i += 2;
            continue;
        }
        if (s[i] == '*') {
            ++i;
            continue;
        }
        // Underscore emphasis only at word boundaries (preserve snake_case)
        if (s[i] == '_') {
            bool prev_alnum = (i > 0 && std::isalnum(static_cast<unsigned char>(s[i - 1])));
            bool next_alnum = (i + 1 < s.size() && std::isalnum(static_cast<unsigned char>(s[i + 1])));
            if (!(prev_alnum && next_alnum)) {
                ++i;
                continue;
            }
        }

        out.push_back(s[i]);
        ++i;
    }

    // Collapse multiple spaces into one and trim
    std::string collapsed;
    collapsed.reserve(out.size());
    bool prev_space = true;
    for (char c : out) {
        if (std::isspace(static_cast<unsigned char>(c))) {
            if (!prev_space) {
                collapsed.push_back(' ');
                prev_space = true;
            }
        } else {
            collapsed.push_back(c);
            prev_space = false;
        }
    }
    if (!collapsed.empty() && collapsed.back() == ' ') {
        collapsed.pop_back();
    }
    return collapsed;
}

} // namespace

std::string extract_tts_prose(std::string_view markdown) {
    std::vector<std::string_view> lines;
    size_t start = 0;
    while (start <= markdown.size()) {
        size_t nl = markdown.find('\n', start);
        if (nl == std::string_view::npos) {
            lines.push_back(markdown.substr(start));
            break;
        }
        lines.push_back(markdown.substr(start, nl - start));
        start = nl + 1;
    }

    std::vector<std::string> out_lines;
    bool in_fence = false;
    char fence_char = '`';
    size_t fence_len = 0;
    bool in_html_comment = false;
    bool in_display_math = false;
    std::string math_close_delim;
    bool in_table = false;

    for (size_t idx = 0; idx < lines.size(); ++idx) {
        std::string_view raw_line = lines[idx];
        std::string_view trimmed = trim_sv(raw_line);

        if (in_fence) {
            if (is_fence_close(raw_line, fence_char, fence_len)) {
                in_fence = false;
            }
            continue;
        }

        if (in_html_comment) {
            if (trimmed.find("-->") != std::string_view::npos) {
                in_html_comment = false;
            }
            continue;
        }

        if (in_display_math) {
            if (trimmed.find(math_close_delim) != std::string_view::npos) {
                in_display_math = false;
            }
            continue;
        }

        if (is_fence_open(raw_line, fence_char, fence_len)) {
            in_fence = true;
            in_table = false;
            continue;
        }

        if (trimmed.rfind("<!--", 0) == 0) {
            if (trimmed.find("-->", 4) == std::string_view::npos) {
                in_html_comment = true;
            }
            continue;
        }

        if (trimmed.rfind("$$", 0) == 0) {
            if (trimmed.size() == 2 || trimmed.find("$$", 2) == std::string_view::npos) {
                in_display_math = true;
                math_close_delim = "$$";
            }
            in_table = false;
            continue;
        }

        if (trimmed.rfind("\\[", 0) == 0) {
            if (trimmed.find("\\]", 2) == std::string_view::npos) {
                in_display_math = true;
                math_close_delim = "\\]";
            }
            in_table = false;
            continue;
        }

        if (in_table) {
            if (looks_like_table_row(raw_line) || is_table_separator(raw_line)) {
                continue;
            }
            in_table = false;
        }

        if (looks_like_table_row(raw_line) && idx + 1 < lines.size() && is_table_separator(lines[idx + 1])) {
            in_table = true;
            continue;
        }

        if (is_horizontal_rule(raw_line)) {
            continue;
        }

        if (trimmed.empty()) {
            if (!out_lines.empty() && !out_lines.back().empty()) {
                out_lines.emplace_back();
            }
            continue;
        }

        std::string_view stripped = strip_blockquote_and_heading_or_list(raw_line);
        std::string cleaned = clean_inline_markdown(stripped);
        if (!cleaned.empty()) {
            out_lines.push_back(std::move(cleaned));
        }
    }

    while (!out_lines.empty() && out_lines.back().empty()) {
        out_lines.pop_back();
    }

    std::string result;
    for (size_t i = 0; i < out_lines.size(); ++i) {
        if (out_lines[i].empty()) {
            if (!result.empty() && result.back() != '\n') {
                result.append("\n\n");
            }
        } else {
            if (!result.empty() && result.back() != '\n') {
                result.push_back(' ');
            }
            result.append(out_lines[i]);
        }
    }
    return result;
}

bool contains_japanese(std::string_view text) {
    for (size_t i = 0; i + 2 < text.size(); ++i) {
        const unsigned char b0 = static_cast<unsigned char>(text[i]);
        const unsigned char b1 = static_cast<unsigned char>(text[i + 1]);
        const unsigned char b2 = static_cast<unsigned char>(text[i + 2]);
        // UTF-8 3-byte sequences:
        // U+3040..U+30FF (Hiragana/Katakana): E3 81 80 .. E3 83 BF
        // U+3400..U+4DBF (CJK Ext A): E3 90 80 .. E4 B6 BF
        // U+4E00..U+9FFF (CJK Unified): E4 B8 80 .. E9 BF BF
        if (b0 >= 0xE3 && b0 <= 0xE9 && (b1 & 0xC0) == 0x80 && (b2 & 0xC0) == 0x80) {
            uint32_t cp = ((b0 & 0x0Fu) << 12) | ((b1 & 0x3Fu) << 6) | (b2 & 0x3Fu);
            if ((cp >= 0x3040 && cp <= 0x30FF) ||
                (cp >= 0x3400 && cp <= 0x4DBF) ||
                (cp >= 0x4E00 && cp <= 0x9FFF)) {
                return true;
            }
        }
    }
    return false;
}

std::string select_tts_model_id(const std::vector<ProviderModelInfo>& models) {
    std::string fallback;
    for (const auto& m : models) {
        if (!m.supports_tts) continue;
        if (m.is_loaded) return m.id;
        if (fallback.empty()) fallback = m.id;
    }
    return fallback;
}

std::string select_stt_model_id(
    const std::vector<ProviderModelInfo>& models,
    std::string_view preferred_model
) {
    if (!preferred_model.empty()) {
        for (const auto& m : models) {
            if (m.supports_stt && m.is_loaded && m.id == preferred_model) {
                return m.id;
            }
        }
    }
    // Prefer a loaded STT-capable model (e.g., if LFM3-Audio or Gemma-4 is already loaded)
    for (const auto& m : models) {
        if (m.supports_stt && m.is_loaded) {
            return m.id;
        }
    }
    // Otherwise prefer a dedicated audio/TTS+STT model (also avoids loading a huge LLM just for STT)
    std::string fallback;
    for (const auto& m : models) {
        if (!m.supports_stt) continue;
        if (m.supports_tts) return m.id;
        if (fallback.empty()) fallback = m.id;
    }
    return fallback;
}

} // namespace ciel
