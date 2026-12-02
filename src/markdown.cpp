#include "markdown.hpp"

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <sstream>
#include <unordered_map>

namespace tenso {

namespace {

// ANSI color palette (256-color / SGR, compatible with modern terminals)
constexpr const char* kReset = "\x1b[0m";
constexpr const char* kBold = "\x1b[1m";
constexpr const char* kItalic = "\x1b[3m";
constexpr const char* kUnderline = "\x1b[4m";
constexpr const char* kStrike = "\x1b[9m";
constexpr const char* kDim = "\x1b[90m";
constexpr const char* kH1 = "\x1b[1;4;96m";
constexpr const char* kH2 = "\x1b[1;96m";
constexpr const char* kH3 = "\x1b[1;93m";
constexpr const char* kH4 = "\x1b[1;97m";
constexpr const char* kCodeInline = "\x1b[38;5;222m";
constexpr const char* kCodeBlockText = "\x1b[38;5;252m";
constexpr const char* kCodeBorder = "\x1b[38;5;240m";
constexpr const char* kMathColor = "\x1b[38;5;117m";
constexpr const char* kLinkText = "\x1b[4;36m";
constexpr const char* kBullet = "\x1b[36m";
constexpr const char* kTableBorder = "\x1b[38;5;242m";
constexpr const char* kTableHeader = "\x1b[1;97m";

bool is_csi_start(const std::string& s, size_t i) {
    return i + 1 < s.size() && s[i] == '\x1b' && s[i + 1] == '[';
}

size_t skip_csi(const std::string& s, size_t i) {
    if (!is_csi_start(s, i)) return i;
    size_t j = i + 2;
    while (j < s.size() && static_cast<unsigned char>(s[j]) >= 0x30 && static_cast<unsigned char>(s[j]) <= 0x3F) {
        ++j;
    }
    while (j < s.size() && static_cast<unsigned char>(s[j]) >= 0x20 && static_cast<unsigned char>(s[j]) <= 0x2F) {
        ++j;
    }
    if (j < s.size() && static_cast<unsigned char>(s[j]) >= 0x40 && static_cast<unsigned char>(s[j]) <= 0x7E) {
        ++j;
    }
    return j;
}

// Decodes one UTF-8 codepoint starting at pos, returning codepoint and advancing pos.
uint32_t decode_utf8(const std::string& s, size_t& pos) {
    if (pos >= s.size()) return 0;
    unsigned char b0 = static_cast<unsigned char>(s[pos]);
    if (b0 < 0x80) {
        ++pos;
        return b0;
    }
    uint32_t cp = 0;
    size_t extra = 0;
    if ((b0 & 0xE0) == 0xC0) {
        cp = b0 & 0x1F;
        extra = 1;
    } else if ((b0 & 0xF0) == 0xE0) {
        cp = b0 & 0x0F;
        extra = 2;
    } else if ((b0 & 0xF8) == 0xF0) {
        cp = b0 & 0x07;
        extra = 3;
    } else {
        ++pos;
        return 0xFFFD;
    }
    ++pos;
    for (size_t k = 0; k < extra && pos < s.size(); ++k) {
        unsigned char bx = static_cast<unsigned char>(s[pos]);
        if ((bx & 0xC0) != 0x80) break;
        cp = (cp << 6) | (bx & 0x3F);
        ++pos;
    }
    return cp;
}

bool is_combining_mark(uint32_t cp) {
    return (cp >= 0x0300 && cp <= 0x036F) ||
           (cp >= 0x1AB0 && cp <= 0x1AFF) ||
           (cp >= 0x20D0 && cp <= 0x20FF);
}

int codepoint_cols(uint32_t cp) {
    if (cp == 0 || is_combining_mark(cp)) return 0;
    return 1;
}

std::string pad_spaces(int n) {
    return n > 0 ? std::string(static_cast<size_t>(n), ' ') : "";
}

std::string repeat_str(const std::string& unit, int count) {
    std::string out;
    if (count <= 0) return out;
    out.reserve(unit.size() * static_cast<size_t>(count));
    for (int i = 0; i < count; ++i) out += unit;
    return out;
}

std::string trim_ws(const std::string& s) {
    size_t a = 0;
    while (a < s.size() && (s[a] == ' ' || s[a] == '\t' || s[a] == '\r')) ++a;
    size_t b = s.size();
    while (b > a && (s[b - 1] == ' ' || s[b - 1] == '\t' || s[b - 1] == '\r')) --b;
    return s.substr(a, b - a);
}

std::vector<std::string> split_lines(const std::string& text) {
    std::vector<std::string> lines;
    size_t start = 0;
    while (start <= text.size()) {
        size_t nl = text.find('\n', start);
        if (nl == std::string::npos) {
            std::string line = text.substr(start);
            if (!line.empty() && line.back() == '\r') line.pop_back();
            lines.push_back(std::move(line));
            break;
        }
        std::string line = text.substr(start, nl - start);
        if (!line.empty() && line.back() == '\r') line.pop_back();
        lines.push_back(std::move(line));
        start = nl + 1;
        if (start == text.size()) {
            lines.emplace_back("");
            break;
        }
    }
    return lines;
}

// ============================================================================
// LaTeX-to-Unicode & 2D MathBox Renderer
// ============================================================================

const std::unordered_map<std::string, std::string>& latex_symbols() {
    static const std::unordered_map<std::string, std::string> tbl = {
        // Greek lowercase
        {"alpha", "α"}, {"beta", "β"}, {"gamma", "γ"}, {"delta", "δ"},
        {"epsilon", "ϵ"}, {"varepsilon", "ε"}, {"zeta", "ζ"}, {"eta", "η"},
        {"theta", "θ"}, {"vartheta", "ϑ"}, {"iota", "ι"}, {"kappa", "κ"},
        {"lambda", "λ"}, {"mu", "μ"}, {"nu", "ν"}, {"xi", "ξ"},
        {"pi", "π"}, {"varpi", "ϖ"}, {"rho", "ρ"}, {"varrho", "ϱ"},
        {"sigma", "σ"}, {"varsigma", "ς"}, {"tau", "τ"}, {"upsilon", "υ"},
        {"phi", "ϕ"}, {"varphi", "φ"}, {"chi", "χ"}, {"psi", "ψ"}, {"omega", "ω"},
        // Greek uppercase
        {"Gamma", "Γ"}, {"Delta", "Δ"}, {"Theta", "Θ"}, {"Lambda", "Λ"},
        {"Xi", "Ξ"}, {"Pi", "Π"}, {"Sigma", "Σ"}, {"Upsilon", "Υ"},
        {"Phi", "Φ"}, {"Psi", "Ψ"}, {"Omega", "Ω"},
        // Operators & binary
        {"times", "×"}, {"cdot", "·"}, {"div", "÷"}, {"pm", "±"}, {"mp", "∓"},
        {"ast", "∗"}, {"star", "⋆"}, {"circ", "∘"}, {"bullet", "•"},
        {"oplus", "⊕"}, {"ominus", "⊖"}, {"otimes", "⊗"}, {"oslash", "⊘"}, {"odot", "⊙"},
        {"cap", "∩"}, {"cup", "∪"}, {"uplus", "⊎"}, {"sqcap", "⊓"}, {"sqcup", "⊔"},
        {"vee", "∨"}, {"lor", "∨"}, {"wedge", "∧"}, {"land", "∧"},
        {"setminus", "∖"}, {"wr", "≀"}, {"dagger", "†"}, {"ddagger", "‡"},
        // Relations
        {"leq", "≤"}, {"le", "≤"}, {"geq", "≥"}, {"ge", "≥"},
        {"neq", "≠"}, {"ne", "≠"}, {"approx", "≈"}, {"equiv", "≡"},
        {"sim", "∼"}, {"simeq", "≃"}, {"cong", "≅"}, {"asymp", "≍"},
        {"propto", "∝"}, {"ll", "≪"}, {"gg", "≫"}, {"prec", "≺"}, {"succ", "≻"},
        {"preceq", "⪯"}, {"succeq", "⪰"}, {"subset", "⊂"}, {"supset", "⊃"},
        {"subseteq", "⊆"}, {"supseteq", "⊇"}, {"nsubseteq", "⊈"}, {"nsupseteq", "⊉"},
        {"in", "∈"}, {"notin", "∉"}, {"ni", "∋"}, {"owns", "∋"},
        {"models", "⊨"}, {"vdash", "⊢"}, {"dashv", "⊣"},
        {"perp", "⊥"}, {"parallel", "∥"}, {"mid", "∣"}, {"nmid", "∤"},
        // Arrows
        {"to", "→"}, {"rightarrow", "→"}, {"leftarrow", "←"}, {"gets", "←"},
        {"leftrightarrow", "↔"}, {"Rightarrow", "⇒"}, {"Leftarrow", "⇐"},
        {"Leftrightarrow", "⇔"}, {"iff", "⇔"}, {"implies", "⟹"}, {"impliedby", "⟸"},
        {"mapsto", "↦"}, {"longmapsto", "⟼"}, {"longrightarrow", "⟶"},
        {"longleftarrow", "⟵"}, {"uparrow", "↑"}, {"downarrow", "↓"},
        {"updownarrow", "↕"}, {"nearrow", "↗"}, {"searrow", "↘"},
        {"swarrow", "↙"}, {"nwarrow", "↖"},
        // Logic & Quantifiers
        {"forall", "∀"}, {"exists", "∃"}, {"nexists", "∄"},
        {"neg", "¬"}, {"lnot", "¬"}, {"top", "⊤"}, {"bot", "⊥"},
        {"therefore", "∴"}, {"because", "∵"},
        // Big operators
        {"sum", "∑"}, {"prod", "∏"}, {"coprod", "∐"},
        {"int", "∫"}, {"iint", "∬"}, {"iiint", "∭"}, {"oint", "∮"},
        {"bigcup", "⋃"}, {"bigcap", "⋂"}, {"bigoplus", "⨁"}, {"bigotimes", "⨂"},
        {"bigvee", "⋁"}, {"bigwedge", "⋀"},
        // Misc math
        {"infty", "∞"}, {"partial", "∂"}, {"nabla", "∇"},
        {"emptyset", "∅"}, {"varnothing", "∅"}, {"hbar", "ℏ"}, {"ell", "ℓ"},
        {"Re", "ℜ"}, {"Im", "ℑ"}, {"aleph", "ℵ"}, {"wp", "℘"},
        {"angle", "∠"}, {"triangle", "△"}, {"square", "□"}, {"blacksquare", "■"},
        {"diamond", "◇"}, {"checkmark", "✓"}, {"degree", "°"}, {"prime", "′"},
        {"dots", "…"}, {"ldots", "…"}, {"cdots", "⋯"}, {"vdots", "⋮"}, {"ddots", "⋱"},
        // Delimiters
        {"langle", "⟨"}, {"rangle", "⟩"}, {"lfloor", "⌊"}, {"rfloor", "⌋"},
        {"lceil", "⌈"}, {"rceil", "⌉"}, {"lbrace", "{"}, {"rbrace", "}"},
        // Spacing
        {"quad", "  "}, {"qquad", "    "}, {"enspace", " "}, {"thinspace", " "}
    };
    return tbl;
}

const std::unordered_map<std::string, std::string>& mathbb_map() {
    static const std::unordered_map<std::string, std::string> tbl = {
        {"A", "𝔸"}, {"B", "𝔹"}, {"C", "ℂ"}, {"D", "𝔻"}, {"E", "𝔼"}, {"F", "𝔽"},
        {"G", "𝔾"}, {"H", "ℍ"}, {"I", "𝕀"}, {"J", "𝕁"}, {"K", "𝕂"}, {"L", "𝕃"},
        {"M", "𝕄"}, {"N", "ℕ"}, {"O", "𝕆"}, {"P", "ℙ"}, {"Q", "ℚ"}, {"R", "ℝ"},
        {"S", "𝕊"}, {"T", "𝕋"}, {"U", "𝕌"}, {"V", "𝕍"}, {"W", "𝕎"}, {"X", "𝕏"},
        {"Y", "𝕐"}, {"Z", "ℤ"}
    };
    return tbl;
}

bool is_plain_func(const std::string& cmd) {
    static const char* funcs[] = {
        "sin", "cos", "tan", "cot", "sec", "csc",
        "arcsin", "arccos", "arctan", "sinh", "cosh", "tanh",
        "log", "ln", "lg", "exp", "lim", "limsup", "liminf",
        "sup", "inf", "max", "min", "arg", "det", "dim", "ker",
        "gcd", "deg", "hom", "Pr", "mod", "bmod", "pmod"
    };
    for (const char* f : funcs) {
        if (cmd == f) return true;
    }
    return false;
}

bool to_superscript_char(const std::string& ch, std::string& out) {
    static const std::unordered_map<std::string, std::string> tbl = {
        {"0", "⁰"}, {"1", "¹"}, {"2", "²"}, {"3", "³"}, {"4", "⁴"},
        {"5", "⁵"}, {"6", "⁶"}, {"7", "⁷"}, {"8", "⁸"}, {"9", "⁹"},
        {"+", "⁺"}, {"-", "⁻"}, {"=", "⁼"}, {"(", "⁽"}, {")", "⁾"},
        {"a", "ᵃ"}, {"b", "ᵇ"}, {"c", "ᶜ"}, {"d", "ᵈ"}, {"e", "ᵉ"},
        {"f", "ᶠ"}, {"g", "ᵍ"}, {"h", "ʰ"}, {"i", "ⁱ"}, {"j", "ʲ"},
        {"k", "ᵏ"}, {"l", "ˡ"}, {"m", "ᵐ"}, {"n", "ⁿ"}, {"o", "ᵒ"},
        {"p", "ᵖ"}, {"r", "ʳ"}, {"s", "ˢ"}, {"t", "ᵗ"}, {"u", "ᵘ"},
        {"v", "ᵛ"}, {"w", "ʷ"}, {"x", "ˣ"}, {"y", "ʸ"}, {"z", "ᶻ"},
        {"A", "ᴬ"}, {"B", "ᴮ"}, {"D", "ᴰ"}, {"E", "ᴱ"}, {"G", "ᴳ"},
        {"H", "ᴴ"}, {"I", "ᴵ"}, {"J", "ᴶ"}, {"K", "ᴷ"}, {"L", "ᴸ"},
        {"M", "ᴹ"}, {"N", "ᴺ"}, {"O", "ᴼ"}, {"P", "ᴾ"}, {"R", "ᴿ"},
        {"T", "ᵀ"}, {"U", "ᵁ"}, {"V", "ⱽ"}, {"W", "ᵂ"},
        {"⊤", "ᵀ"}, {"′", "′"}
    };
    auto it = tbl.find(ch);
    if (it == tbl.end()) return false;
    out = it->second;
    return true;
}

bool to_subscript_char(const std::string& ch, std::string& out) {
    static const std::unordered_map<std::string, std::string> tbl = {
        {"0", "₀"}, {"1", "₁"}, {"2", "₂"}, {"3", "₃"}, {"4", "₄"},
        {"5", "₅"}, {"6", "₆"}, {"7", "₇"}, {"8", "₈"}, {"9", "₉"},
        {"+", "₊"}, {"-", "₋"}, {"=", "₌"}, {"(", "₍"}, {")", "₎"},
        {"a", "ₐ"}, {"e", "ₑ"}, {"h", "ₕ"}, {"i", "ᵢ"}, {"j", "ⱼ"},
        {"k", "ₖ"}, {"l", "ₗ"}, {"m", "ₘ"}, {"n", "ₙ"}, {"o", "ₒ"},
        {"p", "ₚ"}, {"r", "ᵣ"}, {"s", "ₛ"}, {"t", "ₜ"}, {"u", "ᵤ"},
        {"v", "ᵥ"}, {"x", "ₓ"}
    };
    auto it = tbl.find(ch);
    if (it == tbl.end()) return false;
    out = it->second;
    return true;
}

bool try_convert_script(const std::string& s, bool super, std::string& out) {
    out.clear();
    if (s.empty()) return false;
    size_t i = 0;
    while (i < s.size()) {
        size_t next = i;
        decode_utf8(s, next);
        std::string ch = s.substr(i, next - i);
        if (ch == " ") {
            // Skip spaces inside compact scripts or keep? Keeping space breaks flow, skip thin space
            i = next;
            continue;
        }
        std::string mapped;
        bool ok = super ? to_superscript_char(ch, mapped) : to_subscript_char(ch, mapped);
        if (!ok) return false;
        out += mapped;
        i = next;
    }
    return !out.empty();
}

struct MathBox {
    std::vector<std::string> rows;
    int width = 0;
    int baseline = 0;

    static MathBox from_str(const std::string& s) {
        MathBox b;
        b.rows.push_back(s);
        b.width = visible_cols(s);
        b.baseline = 0;
        return b;
    }
};

MathBox hcat(const std::vector<MathBox>& parts) {
    if (parts.empty()) return MathBox::from_str("");
    if (parts.size() == 1) return parts[0];

    int max_above = 0;
    int max_below = 0;
    for (const auto& p : parts) {
        if (p.rows.empty()) continue;
        max_above = std::max(max_above, p.baseline);
        int below = static_cast<int>(p.rows.size()) - 1 - p.baseline;
        max_below = std::max(max_below, below);
    }
    int total_h = max_above + 1 + max_below;
    MathBox out;
    out.rows.assign(static_cast<size_t>(total_h), "");
    out.baseline = max_above;

    for (const auto& p : parts) {
        if (p.rows.empty()) continue;
        int top_pad = max_above - p.baseline;
        for (int r = 0; r < total_h; ++r) {
            int pr = r - top_pad;
            if (pr >= 0 && pr < static_cast<int>(p.rows.size())) {
                out.rows[static_cast<size_t>(r)] += p.rows[static_cast<size_t>(pr)];
            } else {
                out.rows[static_cast<size_t>(r)] += pad_spaces(p.width);
            }
        }
        out.width += p.width;
    }
    return out;
}

MathBox center_pad_box(const MathBox& b, int target_w) {
    if (b.width >= target_w) return b;
    int total_pad = target_w - b.width;
    int left_pad = total_pad / 2;
    int right_pad = total_pad - left_pad;
    MathBox out = b;
    for (auto& r : out.rows) {
        r = pad_spaces(left_pad) + r + pad_spaces(right_pad);
    }
    out.width = target_w;
    return out;
}

MathBox vstack_centered(const MathBox& top, const std::string& mid_row, const MathBox& bot) {
    int w = std::max({top.width, visible_cols(mid_row), bot.width});
    MathBox t = center_pad_box(top, w);
    MathBox b = center_pad_box(bot, w);
    MathBox out;
    for (const auto& r : t.rows) out.rows.push_back(r);
    int mid_w = visible_cols(mid_row);
    int mp_l = (w - mid_w) / 2;
    int mp_r = w - mid_w - mp_l;
    out.baseline = static_cast<int>(out.rows.size());
    out.rows.push_back(pad_spaces(mp_l) + mid_row + pad_spaces(mp_r));
    for (const auto& r : b.rows) out.rows.push_back(r);
    out.width = w;
    return out;
}

MathBox wrap_custom_delimiters(const MathBox& inner, const std::string& left_d, const std::string& right_d) {
    if (inner.rows.size() <= 1) {
        return hcat({MathBox::from_str(left_d), inner, MathBox::from_str(right_d)});
    }
    int h = static_cast<int>(inner.rows.size());
    auto delim_col = [&](const std::string& d, int i) -> std::string {
        if (d.empty()) return "";
        bool top = (i == 0);
        bool bot = (i == h - 1);
        bool mid = (i == h / 2);
        if (d == "(") return top ? "⎛" : (bot ? "⎝" : "⎜");
        if (d == ")") return top ? "⎞" : (bot ? "⎠" : "⎟");
        if (d == "[") return top ? "⎡" : (bot ? "⎣" : "⎢");
        if (d == "]") return top ? "⎤" : (bot ? "⎦" : "⎥");
        if (d == "{") return top ? "⎧" : (bot ? "⎩" : (mid ? "⎨" : "│"));
        if (d == "}") return top ? "⎫" : (bot ? "⎭" : (mid ? "⎬" : "│"));
        if (d == "|") return "│";
        if (d == "‖") return "‖";
        return mid ? d : pad_spaces(visible_cols(d));
    };

    MathBox out;
    out.baseline = inner.baseline;
    out.width = visible_cols(left_d) + inner.width + visible_cols(right_d);
    for (int i = 0; i < h; ++i) {
        out.rows.push_back(delim_col(left_d, i) + inner.rows[static_cast<size_t>(i)] + delim_col(right_d, i));
    }
    return out;
}

MathBox wrap_delimiters(const MathBox& inner, const std::string& kind) {
    if (inner.rows.size() <= 1) {
        std::string l = "(", r = ")";
        if (kind == "bmatrix") { l = "["; r = "]"; }
        else if (kind == "Bmatrix") { l = "{"; r = "}"; }
        else if (kind == "vmatrix") { l = "|"; r = "|"; }
        else if (kind == "Vmatrix") { l = "‖"; r = "‖"; }
        else if (kind == "cases") { l = "{ "; r = ""; }
        else if (kind == "matrix") { l = ""; r = ""; }
        return hcat({MathBox::from_str(l), inner, MathBox::from_str(r)});
    }

    int h = static_cast<int>(inner.rows.size());
    MathBox out;
    out.baseline = inner.baseline;
    out.width = inner.width + (kind == "matrix" ? 0 : (kind == "cases" ? 2 : 2));
    for (int i = 0; i < h; ++i) {
        std::string l, r;
        bool top = (i == 0);
        bool bot = (i == h - 1);
        bool mid = (i == h / 2);
        if (kind == "pmatrix") {
            l = top ? "⎛" : (bot ? "⎝" : "⎜");
            r = top ? "⎞" : (bot ? "⎠" : "⎟");
        } else if (kind == "bmatrix") {
            l = top ? "⎡" : (bot ? "⎣" : "⎢");
            r = top ? "⎤" : (bot ? "⎦" : "⎥");
        } else if (kind == "Bmatrix") {
            l = top ? "⎧" : (bot ? "⎩" : (mid ? "⎨" : "│"));
            r = top ? "⎫" : (bot ? "⎭" : (mid ? "⎬" : "│"));
        } else if (kind == "vmatrix") {
            l = "│"; r = "│";
        } else if (kind == "Vmatrix") {
            l = "‖"; r = "‖";
        } else if (kind == "cases") {
            l = top ? "⎧ " : (bot ? "⎩ " : (mid ? "⎨ " : "│ "));
            r = "";
        } else {
            l = ""; r = "";
        }
        out.rows.push_back(l + inner.rows[static_cast<size_t>(i)] + r);
    }
    return out;
}

class LatexParser {
public:
    LatexParser(const std::string& src, bool display_mode)
        : src_(src), display_mode_(display_mode) {}

    MathBox parse_box() {
        return parse_sequence(false, "");
    }

    std::string parse_inline_str() {
        MathBox b = parse_sequence(false, "");
        if (b.rows.empty()) return "";
        if (b.rows.size() == 1) return b.rows[0];
        std::string out;
        for (size_t i = 0; i < b.rows.size(); ++i) {
            if (i > 0) out += " ";
            out += trim_ws(b.rows[i]);
        }
        return out;
    }

private:
    const std::string& src_;
    size_t pos_ = 0;
    bool display_mode_ = false;

    void skip_ws() {
        while (pos_ < src_.size() && (src_[pos_] == ' ' || src_[pos_] == '\t' || src_[pos_] == '\n' || src_[pos_] == '\r')) {
            ++pos_;
        }
    }

    std::string read_command_name() {
        // Assumes pos_ is right after '\'
        if (pos_ >= src_.size()) return "";
        if (!std::isalpha(static_cast<unsigned char>(src_[pos_]))) {
            std::string sym(1, src_[pos_]);
            ++pos_;
            return sym;
        }
        size_t start = pos_;
        while (pos_ < src_.size() && std::isalpha(static_cast<unsigned char>(src_[pos_]))) {
            ++pos_;
        }
        return src_.substr(start, pos_ - start);
    }

    std::string read_braced_raw() {
        skip_ws();
        if (pos_ >= src_.size()) return "";
        if (src_[pos_] != '{') {
            if (src_[pos_] == '\\') {
                size_t start = pos_;
                ++pos_;
                read_command_name();
                return src_.substr(start, pos_ - start);
            }
            size_t start = pos_;
            decode_utf8(src_, pos_);
            return src_.substr(start, pos_ - start);
        }
        ++pos_; // '{'
        int depth = 1;
        size_t start = pos_;
        while (pos_ < src_.size() && depth > 0) {
            if (src_[pos_] == '\\' && pos_ + 1 < src_.size()) {
                pos_ += 2;
                continue;
            }
            if (src_[pos_] == '{') ++depth;
            else if (src_[pos_] == '}') --depth;
            if (depth > 0) ++pos_;
        }
        std::string inner = src_.substr(start, pos_ - start);
        if (pos_ < src_.size() && src_[pos_] == '}') ++pos_;
        return inner;
    }

    MathBox parse_group_or_atom() {
        skip_ws();
        if (pos_ >= src_.size()) return MathBox::from_str("");
        if (src_[pos_] == '{') {
            ++pos_;
            return parse_sequence(true, "");
        }
        return parse_single_atom();
    }

    MathBox parse_single_atom() {
        skip_ws();
        if (pos_ >= src_.size()) return MathBox::from_str("");
        char c = src_[pos_];

        if (c == '\\') {
            ++pos_;
            std::string cmd = read_command_name();
            return eval_command(cmd);
        }

        // Single UTF-8 char
        size_t start = pos_;
        decode_utf8(src_, pos_);
        std::string ch = src_.substr(start, pos_ - start);
        return MathBox::from_str(ch);
    }

    std::string read_delimiter_token() {
        skip_ws();
        if (pos_ >= src_.size()) return "";
        if (src_[pos_] == '.') {
            ++pos_;
            return "";
        }
        if (src_[pos_] == '\\') {
            ++pos_;
            std::string dcmd = read_command_name();
            if (dcmd == "|") return "‖";
            if (dcmd == "{" || dcmd == "}") return dcmd;
            auto it = latex_symbols().find(dcmd);
            return (it != latex_symbols().end()) ? it->second : dcmd;
        }
        size_t start = pos_;
        decode_utf8(src_, pos_);
        return src_.substr(start, pos_ - start);
    }

    MathBox eval_command(const std::string& cmd) {
        if (cmd.empty()) return MathBox::from_str("");

        // Escaped punctuation / spacing
        if (cmd == "{" || cmd == "}" || cmd == "%" || cmd == "$" || cmd == "&" || cmd == "#" || cmd == "_") {
            return MathBox::from_str(cmd);
        }
        if (cmd == "|") return MathBox::from_str("‖");
        if (cmd == "," || cmd == ":" || cmd == ";" || cmd == " ") return MathBox::from_str(" ");
        if (cmd == "!") return MathBox::from_str("");
        if (cmd == "\\") return MathBox::from_str(" ");

        // Paired \left<delim> ... \right<delim>
        if (cmd == "left") {
            std::string left_d = read_delimiter_token();
            std::string right_d;
            MathBox inner = parse_sequence(false, "right", &right_d);
            return wrap_custom_delimiters(inner, left_d, right_d);
        }
        if (cmd == "right") {
            return MathBox::from_str(read_delimiter_token());
        }

        // Fractions
        if (cmd == "frac" || cmd == "dfrac" || cmd == "tfrac") {
            std::string num_raw = read_braced_raw();
            std::string den_raw = read_braced_raw();
            if (display_mode_) {
                LatexParser pn(num_raw, true);
                LatexParser pd(den_raw, true);
                MathBox nb = pn.parse_box();
                MathBox db = pd.parse_box();
                int bar_w = std::max(nb.width, db.width);
                std::string bar = repeat_str("─", std::max(1, bar_w));
                return vstack_centered(nb, bar, db);
            } else {
                LatexParser pn(num_raw, false);
                LatexParser pd(den_raw, false);
                std::string ns = trim_ws(pn.parse_inline_str());
                std::string ds = trim_ws(pd.parse_inline_str());
                // Common unicode fractions
                if (ns == "1" && ds == "2") return MathBox::from_str("½");
                if (ns == "1" && ds == "3") return MathBox::from_str("⅓");
                if (ns == "2" && ds == "3") return MathBox::from_str("⅔");
                if (ns == "1" && ds == "4") return MathBox::from_str("¼");
                if (ns == "3" && ds == "4") return MathBox::from_str("¾");
                auto needs_parens = [](const std::string& s) {
                    return s.find(' ') != std::string::npos || s.find('+') != std::string::npos ||
                           s.find('-') != std::string::npos;
                };
                if (needs_parens(ns)) ns = "(" + ns + ")";
                if (needs_parens(ds)) ds = "(" + ds + ")";
                return MathBox::from_str(ns + "/" + ds);
            }
        }

        // Binomial
        if (cmd == "binom" || cmd == "dbinom") {
            std::string n_raw = read_braced_raw();
            std::string k_raw = read_braced_raw();
            if (display_mode_) {
                MathBox nb = LatexParser(n_raw, true).parse_box();
                MathBox kb = LatexParser(k_raw, true).parse_box();
                int w = std::max(nb.width, kb.width);
                MathBox inner = vstack_centered(nb, pad_spaces(w), kb);
                return wrap_delimiters(inner, "pmatrix");
            } else {
                std::string ns = trim_ws(LatexParser(n_raw, false).parse_inline_str());
                std::string ks = trim_ws(LatexParser(k_raw, false).parse_inline_str());
                return MathBox::from_str("C(" + ns + ", " + ks + ")");
            }
        }

        // Square root
        if (cmd == "sqrt") {
            skip_ws();
            std::string root_idx;
            if (pos_ < src_.size() && src_[pos_] == '[') {
                ++pos_;
                size_t start = pos_;
                while (pos_ < src_.size() && src_[pos_] != ']') ++pos_;
                root_idx = src_.substr(start, pos_ - start);
                if (pos_ < src_.size() && src_[pos_] == ']') ++pos_;
            }
            std::string arg_raw = read_braced_raw();
            auto is_simple_term = [](const std::string& s) {
                return s.find(' ') == std::string::npos &&
                       s.find('+') == std::string::npos &&
                       s.find('-') == std::string::npos &&
                       s.find('=') == std::string::npos &&
                       s.find('/') == std::string::npos;
            };
            std::string rad_prefix = "√";
            if (!root_idx.empty()) {
                std::string sup;
                if (try_convert_script(root_idx, true, sup)) rad_prefix = sup + "√";
                else rad_prefix = root_idx + "√";
            }
            if (display_mode_) {
                MathBox inner = LatexParser(arg_raw, true).parse_box();
                if (inner.rows.size() == 1) {
                    if (is_simple_term(inner.rows[0])) {
                        return MathBox::from_str(rad_prefix + inner.rows[0]);
                    }
                    MathBox out;
                    std::string top = " ┌" + repeat_str("─", std::max(1, inner.width));
                    std::string bot = rad_prefix + inner.rows[0];
                    int pad_l = visible_cols(rad_prefix) - 1;
                    if (pad_l > 0) top = pad_spaces(pad_l) + top;
                    out.rows = {top, bot};
                    out.width = visible_cols(bot);
                    out.baseline = 1;
                    return out;
                }
                MathBox out;
                out.rows.push_back(" ┌" + repeat_str("─", std::max(1, inner.width)));
                for (size_t i = 0; i < inner.rows.size(); ++i) {
                    std::string pre = (i + 1 == inner.rows.size()) ? "√│" : " │";
                    out.rows.push_back(pre + inner.rows[i]);
                }
                out.width = inner.width + 2;
                out.baseline = inner.baseline + 1;
                return out;
            } else {
                std::string inner = trim_ws(LatexParser(arg_raw, false).parse_inline_str());
                if (visible_cols(inner) == 1 || is_simple_term(inner)) {
                    return MathBox::from_str(rad_prefix + inner);
                }
                return MathBox::from_str(rad_prefix + "(" + inner + ")");
            }
        }

        // Text / font wrappers
        if (cmd == "text" || cmd == "mathrm" || cmd == "mathbf" || cmd == "textbf" ||
            cmd == "mathit" || cmd == "textit" || cmd == "mathsf" || cmd == "mathtt" ||
            cmd == "operatorname") {
            std::string raw = read_braced_raw();
            if (cmd == "text" || cmd == "textbf" || cmd == "textit") {
                return MathBox::from_str(raw);
            }
            return LatexParser(raw, false).parse_box();
        }

        if (cmd == "mathbb") {
            std::string raw = read_braced_raw();
            std::string out;
            for (char ch : raw) {
                std::string key(1, ch);
                auto it = mathbb_map().find(key);
                out += (it != mathbb_map().end()) ? it->second : key;
            }
            return MathBox::from_str(out);
        }

        if (cmd == "mathcal" || cmd == "mathfrak" || cmd == "boldsymbol" || cmd == "bm") {
            std::string raw = read_braced_raw();
            return LatexParser(raw, false).parse_box();
        }

        // Accents
        if (cmd == "hat" || cmd == "bar" || cmd == "vec" || cmd == "tilde" || cmd == "dot" || cmd == "ddot") {
            std::string raw = read_braced_raw();
            std::string inner = trim_ws(LatexParser(raw, false).parse_inline_str());
            std::string comb = "\xCC\x82"; // combining circumflex U+0302
            if (cmd == "bar") comb = "\xCC\x84";       // U+0304
            else if (cmd == "vec") comb = "\xE2\x83\x97"; // U+20D7
            else if (cmd == "tilde") comb = "\xCC\x83";   // U+0303
            else if (cmd == "dot") comb = "\xCC\x87";     // U+0307
            else if (cmd == "ddot") comb = "\xCC\x88";    // U+0308
            if (!inner.empty()) {
                return MathBox::from_str(inner + comb);
            }
            return MathBox::from_str(inner);
        }

        if (cmd == "overline" || cmd == "underline") {
            std::string raw = read_braced_raw();
            return LatexParser(raw, display_mode_).parse_box();
        }

        // Environments: \begin{...} ... \end{...}
        if (cmd == "begin") {
            std::string env = read_braced_raw();
            std::string end_tag = "\\end{" + env + "}";
            size_t end_pos = src_.find(end_tag, pos_);
            std::string body;
            if (end_pos == std::string::npos) {
                body = src_.substr(pos_);
                pos_ = src_.size();
            } else {
                body = src_.substr(pos_, end_pos - pos_);
                pos_ = end_pos + end_tag.size();
            }
            return eval_environment(env, body);
        }

        // Symbols lookup
        auto it = latex_symbols().find(cmd);
        if (it != latex_symbols().end()) {
            return MathBox::from_str(it->second);
        }

        // Standard math functions (sin, cos, lim, ...)
        if (is_plain_func(cmd)) {
            return MathBox::from_str(cmd);
        }

        // Unknown command: render cleanly without backslash if purely alpha
        return MathBox::from_str(cmd);
    }

    MathBox eval_environment(const std::string& env, const std::string& body) {
        // Split by '\\' into rows, and '&' into columns
        std::vector<std::vector<MathBox>> grid;
        size_t i = 0;
        std::vector<std::string> raw_rows;
        while (i <= body.size()) {
            size_t sep = body.find("\\\\", i);
            if (sep == std::string::npos) {
                std::string r = trim_ws(body.substr(i));
                if (!r.empty()) raw_rows.push_back(r);
                break;
            }
            raw_rows.push_back(trim_ws(body.substr(i, sep - i)));
            i = sep + 2;
        }
        if (raw_rows.empty()) return MathBox::from_str("");

        size_t max_cols = 0;
        for (const auto& rr : raw_rows) {
            std::vector<MathBox> row_cells;
            size_t j = 0;
            while (j <= rr.size()) {
                size_t amp = rr.find('&', j);
                std::string cell_raw = (amp == std::string::npos) ? rr.substr(j) : rr.substr(j, amp - j);
                row_cells.push_back(LatexParser(trim_ws(cell_raw), display_mode_).parse_box());
                if (amp == std::string::npos) break;
                j = amp + 1;
            }
            max_cols = std::max(max_cols, row_cells.size());
            grid.push_back(std::move(row_cells));
        }

        std::vector<int> col_widths(max_cols, 0);
        for (const auto& r : grid) {
            for (size_t c = 0; c < r.size(); ++c) {
                col_widths[c] = std::max(col_widths[c], r[c].width);
            }
        }

        MathBox inner;
        for (size_t r = 0; r < grid.size(); ++r) {
            std::vector<MathBox> padded_row;
            for (size_t c = 0; c < max_cols; ++c) {
                if (c > 0) padded_row.push_back(MathBox::from_str("  "));
                if (c < grid[r].size()) {
                    padded_row.push_back(center_pad_box(grid[r][c], col_widths[c]));
                } else {
                    padded_row.push_back(MathBox::from_str(pad_spaces(col_widths[c])));
                }
            }
            MathBox line_box = hcat(padded_row);
            for (const auto& row_str : line_box.rows) {
                inner.rows.push_back(row_str);
            }
            inner.width = std::max(inner.width, line_box.width);
        }
        inner.baseline = static_cast<int>(inner.rows.size()) / 2;

        if (env == "pmatrix" || env == "bmatrix" || env == "Bmatrix" ||
            env == "vmatrix" || env == "Vmatrix" || env == "matrix" || env == "cases") {
            return wrap_delimiters(inner, env);
        }
        return inner;
    }

    MathBox parse_sequence(bool stop_on_brace, const std::string& stop_cmd, std::string* captured_delim = nullptr) {
        std::vector<MathBox> items;
        while (pos_ < src_.size()) {
            skip_ws();
            if (pos_ >= src_.size()) break;
            char c = src_[pos_];
            if (stop_on_brace && c == '}') {
                ++pos_;
                break;
            }
            if (!stop_cmd.empty() && c == '\\') {
                size_t saved = pos_;
                ++pos_;
                std::string cmd = read_command_name();
                if (cmd == stop_cmd) {
                    std::string d = read_delimiter_token();
                    if (captured_delim) *captured_delim = d;
                    break;
                }
                pos_ = saved;
            }
            if (c == '^' || c == '_') {
                // Dangling script with empty base
                MathBox base = items.empty() ? MathBox::from_str("") : items.back();
                if (!items.empty()) items.pop_back();
                items.push_back(apply_scripts(base));
                continue;
            }

            MathBox atom = parse_group_or_atom();
            // Check for ^ or _ attached to this atom
            skip_ws();
            if (pos_ < src_.size() && (src_[pos_] == '^' || src_[pos_] == '_')) {
                atom = apply_scripts(atom);
            }
            // Add subtle spacing around binary operators in inline/display
            if (!items.empty() && atom.rows.size() == 1 &&
                (atom.rows[0] == "=" || atom.rows[0] == "+" || atom.rows[0] == "−" ||
                 atom.rows[0] == "≤" || atom.rows[0] == "≥" || atom.rows[0] == "≠" ||
                 atom.rows[0] == "≈" || atom.rows[0] == "→" || atom.rows[0] == "⇒" ||
                 atom.rows[0] == "⇔" || atom.rows[0] == "∈")) {
                items.push_back(MathBox::from_str(" "));
                items.push_back(atom);
                items.push_back(MathBox::from_str(" "));
            } else if (!items.empty() && atom.rows.size() == 1 && atom.rows[0] == ",") {
                items.push_back(atom);
                items.push_back(MathBox::from_str(" "));
            } else {
                items.push_back(atom);
            }
        }
        return hcat(items);
    }

    MathBox apply_scripts(MathBox base) {
        std::string sup_raw, sub_raw;
        bool has_sup = false, has_sub = false;
        while (pos_ < src_.size()) {
            skip_ws();
            if (pos_ >= src_.size()) break;
            if (src_[pos_] == '^') {
                ++pos_;
                sup_raw = read_braced_raw();
                has_sup = true;
            } else if (src_[pos_] == '_') {
                ++pos_;
                sub_raw = read_braced_raw();
                has_sub = true;
            } else {
                break;
            }
        }

        std::string sup_inline = has_sup ? trim_ws(LatexParser(sup_raw, false).parse_inline_str()) : "";
        std::string sub_inline = has_sub ? trim_ws(LatexParser(sub_raw, false).parse_inline_str()) : "";

        // Check if base is a big operator in display mode (stack limits above/below)
        bool is_big_op = (base.rows.size() == 1 &&
                          (base.rows[0] == "∑" || base.rows[0] == "∏" || base.rows[0] == "lim" ||
                           base.rows[0] == "⋃" || base.rows[0] == "⋂"));
        if (display_mode_ && is_big_op && (has_sup || has_sub)) {
            MathBox top = has_sup ? MathBox::from_str(sup_inline) : MathBox::from_str("");
            MathBox bot = has_sub ? MathBox::from_str(sub_inline) : MathBox::from_str("");
            if (has_sup && has_sub) {
                return vstack_centered(top, base.rows[0], bot);
            } else if (has_sup) {
                int w = std::max(top.width, base.width);
                MathBox out = center_pad_box(top, w);
                out.baseline = static_cast<int>(out.rows.size());
                out.rows.push_back(center_pad_box(base, w).rows[0]);
                out.width = w;
                return out;
            } else {
                int w = std::max(base.width, bot.width);
                MathBox out;
                out.rows.push_back(center_pad_box(base, w).rows[0]);
                out.baseline = 0;
                out.rows.push_back(center_pad_box(bot, w).rows[0]);
                out.width = w;
                return out;
            }
        }

        // Try compact Unicode super/subscripts
        std::string uni_sub, uni_sup;
        bool sub_ok = !has_sub || try_convert_script(sub_inline, false, uni_sub);
        bool sup_ok = !has_sup || try_convert_script(sup_inline, true, uni_sup);

        if (base.rows.size() == 1 && sub_ok && sup_ok) {
            return MathBox::from_str(base.rows[0] + uni_sub + uni_sup);
        }

        std::string suffix;
        if (has_sub) {
            if (sub_ok) suffix += uni_sub;
            else suffix += "_" + (visible_cols(sub_inline) > 1 ? "(" + sub_inline + ")" : sub_inline);
        }
        if (has_sup) {
            if (sup_ok) suffix += uni_sup;
            else suffix += "^" + (visible_cols(sup_inline) > 1 ? "(" + sup_inline + ")" : sup_inline);
        }
        return hcat({base, MathBox::from_str(suffix)});
    }
};

// ============================================================================
// Markdown Inline Parser
// ============================================================================

bool is_word_char(unsigned char c) {
    return std::isalnum(c) || c >= 0x80;
}

std::string render_inline_md(const std::string& text) {
    std::string out;
    size_t i = 0;
    const size_t n = text.size();

    while (i < n) {
        // 1. Escaped characters
        if (text[i] == '\\' && i + 1 < n) {
            char next = text[i + 1];
            // Check for LaTeX inline delimiters \( ... \) or \[ ... \]
            if (next == '(') {
                size_t close = text.find("\\)", i + 2);
                if (close != std::string::npos) {
                    std::string expr = text.substr(i + 2, close - (i + 2));
                    out += render_latex_inline(expr);
                    i = close + 2;
                    continue;
                }
            }
            if (next == '[') {
                size_t close = text.find("\\]", i + 2);
                if (close != std::string::npos) {
                    std::string expr = text.substr(i + 2, close - (i + 2));
                    out += render_latex_inline(expr);
                    i = close + 2;
                    continue;
                }
            }
            if (next == '\\' || next == '*' || next == '_' || next == '`' ||
                next == '$' || next == '[' || next == ']' || next == '(' ||
                next == ')' || next == '~' || next == '|' || next == '#') {
                out.push_back(next);
                i += 2;
                continue;
            }
        }

        // 2. Inline code `...` or ``...``
        if (text[i] == '`') {
            size_t ticks = 0;
            while (i + ticks < n && text[i + ticks] == '`') ++ticks;
            std::string fence(ticks, '`');
            size_t close = text.find(fence, i + ticks);
            if (close != std::string::npos) {
                std::string code = text.substr(i + ticks, close - (i + ticks));
                if (code.size() >= 2 && code.front() == ' ' && code.back() == ' ') {
                    code = code.substr(1, code.size() - 2);
                }
                out += kCodeInline;
                out += code;
                out += kReset;
                i = close + ticks;
                continue;
            }
        }

        // 3. Inline LaTeX: $$...$$ or $...$
        if (text[i] == '$') {
            if (i + 1 < n && text[i + 1] == '$') {
                size_t close = text.find("$$", i + 2);
                if (close != std::string::npos && close > i + 2) {
                    std::string expr = text.substr(i + 2, close - (i + 2));
                    out += render_latex_inline(expr);
                    i = close + 2;
                    continue;
                }
            } else if (i + 1 < n && text[i + 1] != ' ' && text[i + 1] != '\t') {
                size_t j = i + 1;
                size_t close = std::string::npos;
                while (j < n) {
                    if (text[j] == '\\' && j + 1 < n) {
                        j += 2;
                        continue;
                    }
                    if (text[j] == '$') {
                        if (j > i + 1 && text[j - 1] != ' ' && text[j - 1] != '\t') {
                            bool followed_by_digit = (j + 1 < n && std::isdigit(static_cast<unsigned char>(text[j + 1])));
                            if (!followed_by_digit) {
                                close = j;
                            }
                        }
                        break;
                    }
                    ++j;
                }
                if (close != std::string::npos) {
                    std::string expr = text.substr(i + 1, close - (i + 1));
                    out += render_latex_inline(expr);
                    i = close + 1;
                    continue;
                }
            }
        }

        // 4. Links [label](url)
        if (text[i] == '[') {
            size_t close_br = text.find(']', i + 1);
            if (close_br != std::string::npos && close_br + 1 < n && text[close_br + 1] == '(') {
                size_t close_par = text.find(')', close_br + 2);
                if (close_par != std::string::npos) {
                    std::string label = text.substr(i + 1, close_br - (i + 1));
                    std::string url = text.substr(close_br + 2, close_par - (close_br + 2));
                    out += kLinkText;
                    out += render_inline_md(label);
                    out += kReset;
                    if (!url.empty() && url != label) {
                        out += " ";
                        out += kDim;
                        out += "(" + url + ")";
                        out += kReset;
                    }
                    i = close_par + 1;
                    continue;
                }
            }
        }

        // 5. Bold+Italic ***...*** or ___...___
        if (i + 2 < n && ((text[i] == '*' && text[i + 1] == '*' && text[i + 2] == '*') ||
                          (text[i] == '_' && text[i + 1] == '_' && text[i + 2] == '_'))) {
            std::string delim(3, text[i]);
            size_t close = text.find(delim, i + 3);
            if (close != std::string::npos && close > i + 3) {
                out += kBold;
                out += kItalic;
                out += render_inline_md(text.substr(i + 3, close - (i + 3)));
                out += kReset;
                i = close + 3;
                continue;
            }
        }

        // 6. Bold **...** or __...__
        if (i + 1 < n && ((text[i] == '*' && text[i + 1] == '*') ||
                          (text[i] == '_' && text[i + 1] == '_'))) {
            std::string delim(2, text[i]);
            size_t close = text.find(delim, i + 2);
            if (close != std::string::npos && close > i + 2) {
                out += kBold;
                out += render_inline_md(text.substr(i + 2, close - (i + 2)));
                out += kReset;
                i = close + 2;
                continue;
            }
        }

        // 7. Strikethrough ~~...~~
        if (i + 1 < n && text[i] == '~' && text[i + 1] == '~') {
            size_t close = text.find("~~", i + 2);
            if (close != std::string::npos && close > i + 2) {
                out += kStrike;
                out += render_inline_md(text.substr(i + 2, close - (i + 2)));
                out += kReset;
                i = close + 2;
                continue;
            }
        }

        // 8. Italic *...* or _..._
        if (text[i] == '*' || text[i] == '_') {
            char delim = text[i];
            bool can_open = (delim == '*') || (i == 0 || !is_word_char(static_cast<unsigned char>(text[i - 1])));
            if (can_open && i + 1 < n && text[i + 1] != ' ') {
                size_t j = i + 1;
                size_t close = std::string::npos;
                while (j < n) {
                    if (text[j] == '\\' && j + 1 < n) {
                        j += 2;
                        continue;
                    }
                    if (text[j] == delim && text[j - 1] != ' ') {
                        bool can_close = (delim == '*') ||
                                         (j + 1 >= n || !is_word_char(static_cast<unsigned char>(text[j + 1])));
                        if (can_close) {
                            close = j;
                            break;
                        }
                    }
                    ++j;
                }
                if (close != std::string::npos) {
                    out += kItalic;
                    out += render_inline_md(text.substr(i + 1, close - (i + 1)));
                    out += kReset;
                    i = close + 1;
                    continue;
                }
            }
        }

        out.push_back(text[i]);
        ++i;
    }
    return out;
}

// ============================================================================
// Markdown Table Parser & Renderer
// ============================================================================

enum class ColAlign { Left, Center, Right };

std::vector<std::string> split_table_row(const std::string& raw) {
    std::string s = trim_ws(raw);
    if (!s.empty() && s.front() == '|') s.erase(s.begin());
    if (!s.empty() && s.back() == '|') s.pop_back();

    std::vector<std::string> cells;
    std::string cur;
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '\\' && i + 1 < s.size() && s[i + 1] == '|') {
            cur.push_back('|');
            ++i;
            continue;
        }
        if (s[i] == '|') {
            cells.push_back(trim_ws(cur));
            cur.clear();
        } else {
            cur.push_back(s[i]);
        }
    }
    cells.push_back(trim_ws(cur));
    return cells;
}

bool parse_table_separator(const std::string& line, std::vector<ColAlign>& aligns) {
    if (line.find('|') == std::string::npos && line.find('-') == std::string::npos) return false;
    auto parts = split_table_row(line);
    if (parts.empty()) return false;
    aligns.clear();
    for (const auto& p : parts) {
        if (p.empty()) return false;
        bool left_colon = (p.front() == ':');
        bool right_colon = (p.back() == ':');
        size_t start = left_colon ? 1 : 0;
        size_t end = right_colon ? p.size() - 1 : p.size();
        if (end <= start) return false;
        int dashes = 0;
        for (size_t k = start; k < end; ++k) {
            if (p[k] != '-') return false;
            ++dashes;
        }
        if (dashes < 1) return false;
        if (left_colon && right_colon) aligns.push_back(ColAlign::Center);
        else if (right_colon) aligns.push_back(ColAlign::Right);
        else aligns.push_back(ColAlign::Left);
    }
    return true;
}

std::string align_cell_line(const std::string& styled, int target_w, ColAlign align) {
    int w = visible_cols(styled);
    if (w >= target_w) return styled;
    int diff = target_w - w;
    if (align == ColAlign::Right) {
        return pad_spaces(diff) + styled;
    } else if (align == ColAlign::Center) {
        int l = diff / 2;
        int r = diff - l;
        return pad_spaces(l) + styled + pad_spaces(r);
    }
    return styled + pad_spaces(diff);
}

std::vector<std::string> render_table(const std::vector<std::string>& raw_lines, int max_width) {
    std::vector<std::string> header = split_table_row(raw_lines[0]);
    std::vector<ColAlign> aligns;
    parse_table_separator(raw_lines[1], aligns);

    size_t ncols = std::max(header.size(), aligns.size());
    header.resize(ncols);
    aligns.resize(ncols, ColAlign::Left);

    std::vector<std::vector<std::string>> rows;
    rows.push_back(header);
    for (size_t r = 2; r < raw_lines.size(); ++r) {
        auto cells = split_table_row(raw_lines[r]);
        cells.resize(ncols);
        rows.push_back(std::move(cells));
    }

    // Render inline markdown/LaTeX inside each cell
    std::vector<std::vector<std::string>> styled_rows(rows.size(), std::vector<std::string>(ncols));
    std::vector<int> col_w(ncols, 3);
    for (size_t r = 0; r < rows.size(); ++r) {
        for (size_t c = 0; c < ncols; ++c) {
            styled_rows[r][c] = render_inline_md(rows[r][c]);
            col_w[c] = std::max(col_w[c], visible_cols(styled_rows[r][c]));
        }
    }

    // Fit columns to max_width: total = 1 + ncols * 3 + sum(col_w)
    int overhead = 1 + static_cast<int>(ncols) * 3;
    int avail = std::max(static_cast<int>(ncols) * 3, max_width - overhead);
    int sum_w = 0;
    for (int w : col_w) sum_w += w;
    while (sum_w > avail) {
        size_t widest = 0;
        for (size_t c = 1; c < ncols; ++c) {
            if (col_w[c] > col_w[widest]) widest = c;
        }
        if (col_w[widest] <= 3) break;
        --col_w[widest];
        --sum_w;
    }

    auto make_rule = [&](const char* l, const char* mid, const char* r) {
        std::string line = std::string(kTableBorder) + l;
        for (size_t c = 0; c < ncols; ++c) {
            line += repeat_str("─", col_w[c] + 2);
            line += (c + 1 < ncols) ? mid : r;
        }
        line += kReset;
        return line;
    };

    std::vector<std::string> out;
    out.push_back(make_rule("┌", "┬", "┐"));

    for (size_t r = 0; r < styled_rows.size(); ++r) {
        std::vector<std::vector<std::string>> wrapped_cells(ncols);
        size_t max_h = 1;
        for (size_t c = 0; c < ncols; ++c) {
            wrapped_cells[c] = wrap_ansi_text(styled_rows[r][c], col_w[c]);
            if (wrapped_cells[c].empty()) wrapped_cells[c].emplace_back("");
            max_h = std::max(max_h, wrapped_cells[c].size());
        }
        for (size_t h = 0; h < max_h; ++h) {
            std::string line = std::string(kTableBorder) + "│" + kReset;
            for (size_t c = 0; c < ncols; ++c) {
                std::string cell_line = (h < wrapped_cells[c].size()) ? wrapped_cells[c][h] : "";
                std::string aligned = align_cell_line(cell_line, col_w[c], aligns[c]);
                if (r == 0) {
                    line += " " + std::string(kTableHeader) + aligned + kReset + " ";
                } else {
                    line += " " + aligned + " ";
                }
                line += std::string(kTableBorder) + "│" + kReset;
            }
            out.push_back(std::move(line));
        }
        if (r == 0) {
            out.push_back(make_rule("├", "┼", "┤"));
        }
    }
    out.push_back(make_rule("└", "┴", "┘"));
    return out;
}

// ============================================================================
// Block-level Helpers
// ============================================================================

bool is_horizontal_rule(const std::string& line) {
    std::string s = trim_ws(line);
    if (s.size() < 3) return false;
    char ch = s[0];
    if (ch != '-' && ch != '*' && ch != '_') return false;
    int count = 0;
    for (char c : s) {
        if (c == ch) ++count;
        else if (c != ' ' && c != '\t') return false;
    }
    return count >= 3;
}

bool parse_heading(const std::string& line, int& level, std::string& title) {
    size_t i = 0;
    while (i < line.size() && line[i] == ' ' && i < 3) ++i;
    int hashes = 0;
    while (i < line.size() && line[i] == '#') {
        ++hashes;
        ++i;
    }
    if (hashes < 1 || hashes > 6) return false;
    if (i < line.size() && line[i] != ' ' && line[i] != '\t') return false;
    while (i < line.size() && (line[i] == ' ' || line[i] == '\t')) ++i;
    level = hashes;
    title = trim_ws(line.substr(i));
    return true;
}

bool parse_list_item(const std::string& line, int& indent_spaces, std::string& marker, std::string& body) {
    size_t i = 0;
    while (i < line.size() && line[i] == ' ') ++i;
    indent_spaces = static_cast<int>(i);
    if (i >= line.size()) return false;

    // Unordered: -, *, +
    if ((line[i] == '-' || line[i] == '*' || line[i] == '+') &&
        i + 1 < line.size() && (line[i + 1] == ' ' || line[i + 1] == '\t')) {
        size_t b = i + 2;
        while (b < line.size() && (line[b] == ' ' || line[b] == '\t')) ++b;
        std::string rest = line.substr(b);
        if (rest.rfind("[ ] ", 0) == 0) {
            marker = "☐ ";
            body = rest.substr(4);
        } else if (rest.rfind("[x] ", 0) == 0 || rest.rfind("[X] ", 0) == 0) {
            marker = "☑ ";
            body = rest.substr(4);
        } else {
            marker = (indent_spaces >= 2) ? "◦ " : "• ";
            body = rest;
        }
        return true;
    }

    // Ordered: 1. ...
    size_t d = i;
    while (d < line.size() && std::isdigit(static_cast<unsigned char>(line[d]))) ++d;
    if (d > i && d - i <= 4 && d + 1 < line.size() && line[d] == '.' &&
        (line[d + 1] == ' ' || line[d + 1] == '\t')) {
        size_t b = d + 2;
        while (b < line.size() && (line[b] == ' ' || line[b] == '\t')) ++b;
        marker = line.substr(i, d - i) + ". ";
        body = line.substr(b);
        return true;
    }
    return false;
}

bool is_fence_start(const std::string& line, char& fence_char, size_t& fence_len, std::string& lang) {
    std::string s = trim_ws(line);
    if (s.size() < 3) return false;
    if (s[0] != '`' && s[0] != '~') return false;
    fence_char = s[0];
    size_t n = 0;
    while (n < s.size() && s[n] == fence_char) ++n;
    if (n < 3) return false;
    fence_len = n;
    lang = trim_ws(s.substr(n));
    return true;
}

bool is_fence_end(const std::string& line, char fence_char, size_t fence_len) {
    std::string s = trim_ws(line);
    if (s.size() < fence_len) return false;
    for (char c : s) {
        if (c != fence_char) return false;
    }
    return true;
}

} // namespace

// ============================================================================
// Public API
// ============================================================================

int visible_cols(const std::string& s) {
    int cols = 0;
    size_t i = 0;
    while (i < s.size()) {
        if (is_csi_start(s, i)) {
            i = skip_csi(s, i);
            continue;
        }
        uint32_t cp = decode_utf8(s, i);
        cols += codepoint_cols(cp);
    }
    return cols;
}

std::string strip_ansi(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    size_t i = 0;
    while (i < s.size()) {
        if (is_csi_start(s, i)) {
            i = skip_csi(s, i);
            continue;
        }
        out.push_back(s[i]);
        ++i;
    }
    return out;
}

std::vector<std::string> wrap_ansi_text(const std::string& text, int max_cols) {
    std::vector<std::string> out;
    if (max_cols < 4) max_cols = 4;

    auto lines = split_lines(text);
    std::string active_sgr;

    for (const auto& raw_line : lines) {
        if (raw_line.empty()) {
            out.emplace_back("");
            continue;
        }
        size_t i = 0;
        while (i < raw_line.size()) {
            size_t start = i;
            int cols = 0;
            size_t last_space = std::string::npos;
            std::string sgr_at_last_space = active_sgr;
            std::string line_start_sgr = active_sgr;
            std::string cur_sgr = active_sgr;

            while (i < raw_line.size()) {
                if (is_csi_start(raw_line, i)) {
                    size_t next = skip_csi(raw_line, i);
                    std::string seq = raw_line.substr(i, next - i);
                    if (seq == "\x1b[0m" || seq == "\x1b[m") {
                        cur_sgr.clear();
                    } else if (!seq.empty() && seq.back() == 'm') {
                        cur_sgr += seq;
                    }
                    i = next;
                    continue;
                }
                size_t prev_i = i;
                uint32_t cp = decode_utf8(raw_line, i);
                int cw = codepoint_cols(cp);
                if (cols + cw > max_cols) {
                    if (last_space != std::string::npos && last_space > start) {
                        i = last_space + 1;
                        cur_sgr = sgr_at_last_space;
                    } else {
                        i = prev_i;
                    }
                    break;
                }
                if (cp == ' ') {
                    last_space = prev_i;
                    sgr_at_last_space = cur_sgr;
                }
                cols += cw;
            }
            if (i == start) {
                if (is_csi_start(raw_line, start)) {
                    i = skip_csi(raw_line, start);
                } else {
                    decode_utf8(raw_line, i);
                }
            }
            std::string seg = raw_line.substr(start, i - start);
            while (!seg.empty() && seg.back() == ' ' && i < raw_line.size()) {
                seg.pop_back();
            }
            if (!line_start_sgr.empty()) {
                seg = line_start_sgr + seg;
            }
            if (!cur_sgr.empty()) {
                seg += kReset;
            }
            active_sgr = cur_sgr;
            out.push_back(std::move(seg));
        }
    }
    if (out.empty()) out.emplace_back("");
    return out;
}

std::string render_latex_inline_plain(const std::string& latex) {
    LatexParser parser(latex, false);
    return trim_ws(parser.parse_inline_str());
}

std::string render_latex_inline(const std::string& latex) {
    std::string plain = render_latex_inline_plain(latex);
    if (plain.empty()) return "";
    return std::string(kMathColor) + plain + kReset;
}

std::vector<std::string> render_latex_display(const std::string& latex, int max_width) {
    if (max_width < 8) max_width = 8;
    LatexParser parser(latex, true);
    MathBox box = parser.parse_box();
    if (box.rows.empty()) return {};

    // If 2D box fits within max_width - 2, indent and emit
    if (box.width <= max_width - 2) {
        std::vector<std::string> out;
        int indent = std::min(4, std::max(2, (max_width - box.width) / 4));
        for (const auto& r : box.rows) {
            std::string trimmed = r;
            while (!trimmed.empty() && trimmed.back() == ' ') trimmed.pop_back();
            out.push_back(pad_spaces(indent) + std::string(kMathColor) + trimmed + kReset);
        }
        return out;
    }

    // Fallback: compact inline wrapped to max_width - 2
    std::string compact = render_latex_inline(latex);
    auto wrapped = wrap_ansi_text(compact, std::max(6, max_width - 2));
    for (auto& w : wrapped) {
        w = "  " + w;
    }
    return wrapped;
}

std::vector<std::string> render_markdown(const std::string& md, int max_width) {
    if (max_width < 8) max_width = 8;
    auto lines = split_lines(md);
    std::vector<std::string> out;

    auto emit_blank_if_needed = [&]() {
        if (!out.empty() && !out.back().empty()) {
            out.emplace_back("");
        }
    };

    size_t i = 0;
    while (i < lines.size()) {
        const std::string& line = lines[i];
        std::string trimmed = trim_ws(line);

        // 1. Blank line
        if (trimmed.empty()) {
            emit_blank_if_needed();
            ++i;
            continue;
        }

        // 2. Fenced code block
        char fchar = 0;
        size_t flen = 0;
        std::string lang;
        if (is_fence_start(line, fchar, flen, lang)) {
            ++i;
            std::vector<std::string> code_lines;
            while (i < lines.size() && !is_fence_end(lines[i], fchar, flen)) {
                code_lines.push_back(lines[i]);
                ++i;
            }
            if (i < lines.size()) ++i; // skip closing fence

            int inner_w = std::max(6, max_width - 2);
            std::string top = std::string(kCodeBorder) + "┌─";
            if (!lang.empty()) {
                top += " " + lang + " ";
            }
            int rem = std::max(2, max_width - visible_cols(top));
            top += repeat_str("─", rem) + kReset;
            out.push_back(std::move(top));

            for (const auto& cl : code_lines) {
                auto wrapped = wrap_ansi_text(cl, inner_w);
                for (const auto& wl : wrapped) {
                    out.push_back(std::string(kCodeBorder) + "│ " + kReset +
                                  std::string(kCodeBlockText) + wl + kReset);
                }
            }
            out.push_back(std::string(kCodeBorder) + "└" + repeat_str("─", std::max(4, max_width - 1)) + kReset);
            continue;
        }

        // 3. Display math block: $$...$$ or \[...\]
        if (trimmed.rfind("$$", 0) == 0 || trimmed.rfind("\\[", 0) == 0) {
            bool is_bracket = (trimmed.rfind("\\[", 0) == 0);
            std::string open_d = is_bracket ? "\\[" : "$$";
            std::string close_d = is_bracket ? "\\]" : "$$";
            std::string after_open = trimmed.substr(open_d.size());
            size_t same_close = after_open.find(close_d);
            if (same_close != std::string::npos) {
                std::string after_close = trim_ws(after_open.substr(same_close + close_d.size()));
                if (after_close.empty()) {
                    std::string expr = after_open.substr(0, same_close);
                    auto math_lines = render_latex_display(expr, max_width);
                    out.insert(out.end(), math_lines.begin(), math_lines.end());
                    ++i;
                    continue;
                }
            } else {
                // Multi-line display math
                std::string expr = after_open;
                ++i;
                while (i < lines.size()) {
                    size_t cpos = lines[i].find(close_d);
                    if (cpos != std::string::npos) {
                        expr += "\n" + lines[i].substr(0, cpos);
                        ++i;
                        break;
                    }
                    expr += "\n" + lines[i];
                    ++i;
                }
                auto math_lines = render_latex_display(expr, max_width);
                out.insert(out.end(), math_lines.begin(), math_lines.end());
                continue;
            }
        }

        // 4. Horizontal rule
        if (is_horizontal_rule(line)) {
            out.push_back(std::string(kDim) + repeat_str("─", std::min(max_width, 60)) + kReset);
            ++i;
            continue;
        }

        // 5. Heading
        int hlevel = 0;
        std::string htitle;
        if (parse_heading(line, hlevel, htitle)) {
            const char* hcolor = kH4;
            if (hlevel == 1) hcolor = kH1;
            else if (hlevel == 2) hcolor = kH2;
            else if (hlevel == 3) hcolor = kH3;
            std::string styled = std::string(hcolor) + render_inline_md(htitle) + kReset;
            auto wrapped = wrap_ansi_text(styled, max_width);
            out.insert(out.end(), wrapped.begin(), wrapped.end());
            ++i;
            continue;
        }

        // 6. GFM Table
        std::vector<ColAlign> aligns;
        if (i + 1 < lines.size() && line.find('|') != std::string::npos &&
            parse_table_separator(lines[i + 1], aligns)) {
            std::vector<std::string> tbl_lines;
            tbl_lines.push_back(lines[i]);
            tbl_lines.push_back(lines[i + 1]);
            i += 2;
            while (i < lines.size()) {
                std::string t = trim_ws(lines[i]);
                if (t.empty() || t.find('|') == std::string::npos) break;
                tbl_lines.push_back(lines[i]);
                ++i;
            }
            auto rendered_tbl = render_table(tbl_lines, max_width);
            out.insert(out.end(), rendered_tbl.begin(), rendered_tbl.end());
            continue;
        }

        // 7. Blockquote
        if (trimmed[0] == '>') {
            std::string bq_md;
            while (i < lines.size()) {
                std::string t = trim_ws(lines[i]);
                if (t.empty() || t[0] != '>') break;
                std::string inner = t.substr(1);
                if (!inner.empty() && inner[0] == ' ') inner.erase(inner.begin());
                if (!bq_md.empty()) bq_md += "\n";
                bq_md += inner;
                ++i;
            }
            auto bq_lines = render_markdown(bq_md, std::max(6, max_width - 2));
            for (const auto& bl : bq_lines) {
                out.push_back(std::string(kDim) + "│ " + kReset + bl);
            }
            continue;
        }

        // 8. List item
        int indent_sp = 0;
        std::string marker, item_body;
        if (parse_list_item(line, indent_sp, marker, item_body)) {
            int visual_indent = std::min(8, (indent_sp / 2) * 2);
            std::string indent_str = pad_spaces(visual_indent);
            int marker_cols = visible_cols(marker);
            int body_w = std::max(6, max_width - visual_indent - marker_cols);
            std::string styled_body = render_inline_md(item_body);
            auto wrapped = wrap_ansi_text(styled_body, body_w);
            for (size_t k = 0; k < wrapped.size(); ++k) {
                if (k == 0) {
                    out.push_back(indent_str + std::string(kBullet) + marker + kReset + wrapped[k]);
                } else {
                    out.push_back(indent_str + pad_spaces(marker_cols) + wrapped[k]);
                }
            }
            ++i;
            continue;
        }

        // 9. Paragraph
        std::string para;
        while (i < lines.size()) {
            std::string t = trim_ws(lines[i]);
            if (t.empty()) break;
            char fc = 0; size_t fl = 0; std::string lg;
            int hl = 0; std::string ht;
            int ind = 0; std::string mk, bd;
            std::vector<ColAlign> al;
            if (is_fence_start(lines[i], fc, fl, lg) ||
                t.rfind("$$", 0) == 0 || t.rfind("\\[", 0) == 0 ||
                is_horizontal_rule(lines[i]) ||
                parse_heading(lines[i], hl, ht) ||
                t[0] == '>' ||
                parse_list_item(lines[i], ind, mk, bd) ||
                (i + 1 < lines.size() && lines[i].find('|') != std::string::npos &&
                 parse_table_separator(lines[i + 1], al))) {
                break;
            }
            if (!para.empty()) para += " ";
            para += t;
            ++i;
        }
        if (!para.empty()) {
            std::string styled = render_inline_md(para);
            auto wrapped = wrap_ansi_text(styled, max_width);
            out.insert(out.end(), wrapped.begin(), wrapped.end());
        }
    }

    while (!out.empty() && out.back().empty()) {
        out.pop_back();
    }
    if (out.empty()) out.emplace_back("");
    return out;
}

} // namespace tenso
