#pragma once

#include <string>
#include <vector>

namespace tenso {

// Counts visible display columns in a UTF-8 string, ignoring ANSI CSI (\x1b[...m) sequences.
int visible_cols(const std::string& s);

// Strips ANSI CSI (\x1b[...m) sequences from a string.
std::string strip_ansi(const std::string& s);

// Wraps a single or multi-line string containing ANSI SGR sequences to max_cols visible columns,
// preserving active SGR styling across wrapped line breaks.
std::vector<std::string> wrap_ansi_text(const std::string& text, int max_cols);

// Converts a LaTeX math expression into a compact single-line Unicode math string (no ANSI escapes).
std::string render_latex_inline_plain(const std::string& latex);

// Converts a LaTeX math expression into a styled single-line Unicode math string.
std::string render_latex_inline(const std::string& latex);

// Renders a display LaTeX expression (from $$...$$ or \[...\]) into 2D terminal lines
// fitted within max_width visible columns.
std::vector<std::string> render_latex_display(const std::string& latex, int max_width);

// Renders Markdown (including GFM tables, code blocks, lists, blockquotes, headings,
// and LaTeX with $, $$, \[, \], \(, \) delimiters) into ANSI-styled terminal lines
// wrapped/fitted to max_width visible columns.
std::vector<std::string> render_markdown(const std::string& md, int max_width);

} // namespace tenso
