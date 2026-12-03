#include "agent.hpp"
#include "http_client.hpp"
#include "markdown.hpp"
#include "memory.hpp"
#include "python_shell.hpp"
#include "tui.hpp"

#include <arpa/inet.h>
#include <atomic>
#include <cassert>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <netinet/in.h>
#include <poll.h>
#include <string>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>
#include <vector>

namespace fs = std::filesystem;

void test_tool_schema() {
    auto schema = tenso::Agent::build_tool_schema();
    assert(schema.is_array());
    assert(schema.size() == 5);
    assert(schema[0]["type"] == "function");
    assert(schema[0]["function"]["name"] == "python_shell");
    auto props = schema[0]["function"]["parameters"]["properties"];
    assert(props.contains("code"));
    assert(props.contains("task_description"));
    auto req = schema[0]["function"]["parameters"]["required"];
    assert(req.size() == 2);
    std::string desc = schema[0]["function"]["description"];
    assert(desc.find("REPL") != std::string::npos);
    assert(desc.find("CodeAct") != std::string::npos);
    assert(desc.size() < 160);

    assert(schema[1]["function"]["name"] == "memory_read");
    assert(schema[2]["function"]["name"] == "memory_record");
    assert(schema[3]["function"]["name"] == "memory_update_topic");
    assert(schema[4]["function"]["name"] == "memory_dream");
}

void test_summarize_preserves_prefix() {
    std::vector<nlohmann::json> prefix = {
        {{"role", "system"}, {"content", "sys"}},
        {{"role", "user"}, {"content", "hello"}},
        {{"role", "assistant"}, {"content", "hi there"}}
    };
    auto out = tenso::Agent::build_summarize_messages(prefix);
    assert(out.size() == prefix.size() + 1);
    for (size_t i = 0; i < prefix.size(); ++i) {
        assert(out[i] == prefix[i]);
    }
    assert(out.back()["role"] == "system");

    auto fallback_out = tenso::Agent::build_summarize_messages(prefix, /*use_system_role=*/false);
    assert(fallback_out.size() == prefix.size() + 1);
    assert(fallback_out.back()["role"] == "user");
    assert(fallback_out.back()["content"].get<std::string>().rfind("[SYSTEM EVENT]\n", 0) == 0);
}

void test_system_events_fallback_and_compaction_tail() {
    auto sys_ev = tenso::Agent::build_system_event_message("timer fired", true, "2026-12-03 20:18:00");
    assert(sys_ev["role"] == "system");
    assert(sys_ev["content"] == "[Event @ 2026-12-03 20:18:00]\ntimer fired");

    auto fb_ev = tenso::Agent::build_system_event_message("timer fired", false, "2026-12-03 20:18:00");
    assert(fb_ev["role"] == "user");
    assert(fb_ev["content"] == "[SYSTEM EVENT]\n[Event @ 2026-12-03 20:18:00]\ntimer fired");

    std::vector<nlohmann::json> msgs = {
        {{"role", "system"}, {"content", "base sys"}},
        {{"role", "user"}, {"content", "hi"}},
        {{"role", "assistant"}, {"content", "hello"}},
        {{"role", "system"}, {"content", "idle check-in"}}
    };
    assert(tenso::Agent::compaction_tail_start(msgs) == 3);

    // Downgrade preserves msgs[0] and converts only index > 0 system messages
    assert(tenso::Agent::downgrade_non_initial_system_messages(msgs));
    assert(msgs[0]["role"] == "system");
    assert(msgs[0]["content"] == "base sys");
    assert(msgs[3]["role"] == "user");
    assert(msgs[3]["content"] == "[SYSTEM EVENT]\nidle check-in");
    // Idempotent when called again
    assert(!tenso::Agent::downgrade_non_initial_system_messages(msgs));

    tenso::Agent agent(tenso::Config{}, tenso::AgentCallbacks{});
    assert(!agent.has_pending_system_events());
    agent.enqueue_system_event("event A");
    agent.enqueue_system_event("event B");
    assert(agent.has_pending_system_events());
    std::string combined = agent.drain_system_events_combined();
    assert(combined.find("[Event @ ") == 0);
    assert(combined.find("]\nevent A\n\n[Event @ ") != std::string::npos);
    assert(combined.rfind("]\nevent B") != std::string::npos);
    assert(!agent.has_pending_system_events());
    agent.enqueue_system_event("event C");
    agent.clear_system_events();
    assert(!agent.has_pending_system_events());
}

void test_tui_markers_and_truncation() {
    tenso::DisplayBlock u;
    u.kind = tenso::BlockKind::UserMessage;
    u.text = "hello world";
    auto ul = tenso::Tui::layout_block(u, 80);
    assert(!ul.empty());
    assert(ul[0].prefix == "> ");

    tenso::DisplayBlock a;
    a.kind = tenso::BlockKind::AgentProse;
    a.text = "thinking about it";
    auto al = tenso::Tui::layout_block(a, 80);
    assert(!al.empty());
    assert(al[0].prefix == "● ");

    tenso::DisplayBlock t;
    t.kind = tenso::BlockKind::ToolAction;
    t.task_description = "Install numpy";
    t.command = "import subprocess, sys; subprocess.run([sys.executable, '-m', 'pip', 'install', 'numpy'])";
    t.output = "line1\nline2\n";
    t.tool_running = false;

    // Collapsed by default: shows only indented `  ● <task_description>`
    auto tl_collapsed = tenso::Tui::layout_block(t, 60);
    assert(tl_collapsed.size() == 1);
    assert(tl_collapsed[0].prefix == "  ● ");
    assert(tl_collapsed[0].text == "Install numpy");

    // Expanded: shows `  ● <task_description>`, wrapped full command (`    └ ` / `      `), and `      │` / `      └` output
    t.expanded = true;
    auto tl_expanded = tenso::Tui::layout_block(t, 60);
    assert(tl_expanded.size() == 6);
    assert(tl_expanded[0].prefix == "  ● ");
    assert(tl_expanded[1].prefix == "    └ ");
    assert(tl_expanded[1].is_command_line);
    assert(tl_expanded[2].prefix == "      ");
    assert(tl_expanded[2].is_command_line);
    assert(tl_expanded[3].prefix == "      ");
    assert(tl_expanded[3].is_command_line);
    assert(tl_expanded[4].prefix == "      │ ");
    assert(!tl_expanded[4].is_command_line);
    assert(tl_expanded[5].prefix == "      └ ");
    for (const auto& vl : tl_expanded) {
        (void)vl;
        assert(tenso::visible_cols(vl.prefix) + tenso::visible_cols(vl.text) <= 60);
    }
}

void test_python_shell_isolated_venv_and_state() {
    fs::path tmp = fs::temp_directory_path() / "tensoharness_test_venv";
    std::error_code ec;
    fs::remove_all(tmp, ec);

    tenso::PythonShell shell(tmp.string());
    std::string init_err = shell.initialize();
    assert(init_err.empty());
    assert(fs::exists(tmp / "bin" / "python"));

    std::string streamed;
    auto r1 = shell.execute("x = 21 * 2\nprint('val=', x)", [&](const std::string& c) {
        streamed += c;
    });
    assert(r1.ok);
    assert(streamed.find("val= 42") != std::string::npos);

    // State persists across calls, and VIRTUAL_ENV points to our isolated venv
    auto r2 = shell.execute("import os\nprint(x, os.environ.get('VIRTUAL_ENV'))", nullptr);
    assert(r2.ok);
    assert(r2.output.find("42") != std::string::npos);
    assert(r2.output.find(tmp.string()) != std::string::npos);

    shell.shutdown();
    fs::remove_all(tmp, ec);
}

void test_partial_json_extraction() {
    std::string p1 = R"({"task_description": "Inspect work)";
    assert(tenso::Agent::extract_partial_json_string(p1, "task_description") == "Inspect work");
    assert(tenso::Agent::extract_partial_json_string(p1, "command").empty());

    std::string p2 = R"({"task_description": "Run \"ls\"", "command": "import os\nprint(os.get)";
    assert(tenso::Agent::extract_partial_json_string(p2, "task_description") == "Run \"ls\"");
    assert(tenso::Agent::extract_partial_json_string(p2, "command") == "import os\nprint(os.get");
}

void test_tui_bracketed_paste() {
    tenso::Tui tui;
    std::vector<tenso::UserInput> submitted;
    auto on_submit = [&](const tenso::UserInput& s) { submitted.push_back(s); };
    auto on_cancel = [&]() {};

    // Split "\x1b[200~" and "\x1b[201~" across chunks with \r\n newlines
    tui.feed_input_bytes("Run: \x1b[20", on_submit, on_cancel);
    tui.feed_input_bytes("0~line1\r\nline2\rline3\x1b[20", on_submit, on_cancel);
    tui.feed_input_bytes("1~ now", on_submit, on_cancel);

    // "line1\nline2\nline3" is 17 bytes
    assert(tui.current_input_display() == "Run: [pasted: 17 bytes] now");
    assert(submitted.empty());

    tui.feed_input_bytes("\r", on_submit, on_cancel);
    assert(submitted.size() == 1);
    assert(submitted[0].text == "Run: line1\nline2\nline3 now");
    assert(submitted[0].images.empty());
    assert(tui.current_input_display().empty());

    // Up-arrow restores display placeholder and re-submitting expands it again
    tui.feed_input_bytes("\x1b[A", on_submit, on_cancel);
    assert(tui.current_input_display() == "Run: [pasted: 17 bytes] now");
    tui.feed_input_bytes("\r", on_submit, on_cancel);
    assert(submitted.size() == 2);
    assert(submitted[1].text == "Run: line1\nline2\nline3 now");

    // Backspace deletes a paste token atomically
    tui.feed_input_bytes("A ", on_submit, on_cancel);
    tui.feed_input_bytes("\x1b[200~x\ny\x1b[201~", on_submit, on_cancel);
    tui.feed_input_bytes(" \x1b[200~p\nq\x1b[201~", on_submit, on_cancel);
    assert(tui.current_input_display() == "A [pasted: 3 bytes] [pasted: 3 bytes]");
    tui.feed_input_bytes("\x7f", on_submit, on_cancel);
    assert(tui.current_input_display() == "A [pasted: 3 bytes] ");
    tui.feed_input_bytes("\r", on_submit, on_cancel);
    assert(submitted.size() == 3);
    assert(submitted[2].text == "A x\ny ");
}

void test_python_shell_images_and_multimodal_tool_msg() {
    fs::path tmp = fs::temp_directory_path() / "tensoharness_test_venv_img";
    std::error_code ec;
    fs::remove_all(tmp, ec);

    tenso::PythonShell shell(tmp.string());
    std::string init_err = shell.initialize();
    assert(init_err.empty());

    // 1. display_image(raw_png_bytes) + _repr_png_() on last expression
    auto r1 = shell.execute(
        "png_header = b'\\x89PNG\\r\\n\\x1a\\nFAKEPNGDATA'\n"
        "display_image(png_header)\n"
        "class ImgObj:\n"
        "    def _repr_png_(self):\n"
        "        return b'\\x89PNG\\r\\n\\x1a\\nREPRPNG'\n"
        "ImgObj()\n",
        nullptr
    );
    assert(r1.ok);
    assert(r1.images.size() == 2);
    assert(r1.images[0].rfind("data:image/png;base64,", 0) == 0);
    assert(r1.images[1].rfind("data:image/png;base64,", 0) == 0);

    // 2. Agent::build_tool_message produces OpenAI/llama-server multimodal content array
    auto m_text = tenso::Agent::build_tool_message("call_1", "plain ok");
    assert(m_text["role"] == "tool");
    assert(m_text["content"].is_string());
    assert(m_text["content"] == "plain ok");

    auto m_img = tenso::Agent::build_tool_message("call_2", "plot done", r1.images);
    assert(m_img["role"] == "tool");
    assert(m_img["tool_call_id"] == "call_2");
    assert(m_img["content"].is_array());
    assert(m_img["content"].size() == 3);
    assert(m_img["content"][0]["type"] == "text");
    assert(m_img["content"][0]["text"] == "plot done");
    assert(m_img["content"][1]["type"] == "image_url");
    assert(m_img["content"][1]["image_url"]["url"] == r1.images[0]);
    assert(m_img["content"][2]["type"] == "image_url");
    assert(m_img["content"][2]["image_url"]["url"] == r1.images[1]);

    // 3. estimate_tokens does not inflate huge base64 strings as raw text tokens
    std::string big_b64(60000, 'A');
    auto m_big = tenso::Agent::build_tool_message("call_3", "ok", {"data:image/png;base64," + big_b64});
    int est = tenso::Agent::estimate_tokens({m_big});
    assert(est > 1000 && est < 2000);
    (void)est;

    shell.shutdown();
    fs::remove_all(tmp, ec);
}

void test_http_post_json_cancel() {
    tenso::HttpClient http;
    auto resp = http.post_json(
        "http://127.0.0.1:1/v1/chat/completions",
        "{}",
        5000,
        []() { return true; }
    );
    assert(!resp.ok());
    assert(resp.error == "Cancelled");
}

void test_agent_steering_queue() {
    tenso::Config cfg;
    tenso::AgentCallbacks cbs;
    tenso::Agent agent(cfg, cbs);

    assert(!agent.has_pending_steering());
    assert(agent.drain_steering_combined().empty());

    agent.enqueue_steering("");
    assert(!agent.has_pending_steering());

    agent.enqueue_steering("Focus on unit tests");
    agent.enqueue_steering("Skip benchmark");
    assert(agent.has_pending_steering());

    std::string combined = agent.drain_steering_combined();
    assert(combined == "Focus on unit tests\n\nSkip benchmark");
    assert(!agent.has_pending_steering());
    assert(agent.drain_steering_combined().empty());

    agent.enqueue_steering("Will be cleared");
    assert(agent.has_pending_steering());
    agent.clear_steering();
    assert(!agent.has_pending_steering());

    std::vector<std::string> img_out;
    agent.enqueue_steering("Check this", {"data:image/png;base64,AAAA"});
    assert(agent.has_pending_steering());
    std::string steered_text = agent.drain_steering_combined(img_out);
    assert(steered_text == "Check this");
    assert(img_out.size() == 1);
    assert(img_out[0] == "data:image/png;base64,AAAA");
}

void test_tui_image_input_and_multimodal_user_msg() {
    fs::path tmp_dir = fs::temp_directory_path() / "tensoharness_test_tui_img";
    std::error_code ec;
    fs::remove_all(tmp_dir, ec);
    fs::create_directories(tmp_dir, ec);

    fs::path img_path = tmp_dir / "my plot.png";
    const std::string fake_png = std::string("\x89PNG\r\n\x1a\n", 8) + "PNGDATA";
    {
        std::ofstream ofs(img_path, std::ios::binary);
        ofs.write(fake_png.data(), static_cast<std::streamsize>(fake_png.size()));
    }

    assert(tenso::Tui::infer_image_mime(fake_png) == "image/png");
    assert(tenso::Tui::base64_encode("Man") == "TWFu");

    // Quoted path & file:// URI extraction
    assert(tenso::Tui::extract_image_path_from_paste("'" + img_path.string() + "'") == img_path.string());
    std::string uri_path = "file://" + tmp_dir.string() + "/my%20plot.png";
    assert(tenso::Tui::extract_image_path_from_paste(uri_path) == img_path.string());
    assert(tenso::Tui::extract_image_path_from_paste("/nonexistent/missing.png").empty());

    tenso::Tui tui;
    std::vector<tenso::UserInput> submitted;
    auto on_submit = [&](const tenso::UserInput& s) { submitted.push_back(s); };
    auto on_cancel = [&]() {};

    // 1. Drag-and-drop bracketed paste of quoted image path + text
    tui.feed_input_bytes("Describe \x1b[200~'" + img_path.string() + "'\x1b[201~ please", on_submit, on_cancel);
    assert(tui.current_input_display() == "Describe [image #1: my plot.png] please");

    tui.feed_input_bytes("\r", on_submit, on_cancel);
    assert(submitted.size() == 1);
    assert(submitted[0].text == "Describe please");
    assert(submitted[0].display == "Describe [image #1: my plot.png] please");
    assert(submitted[0].images.size() == 1);
    assert(submitted[0].images[0] == "data:image/png;base64," + tenso::Tui::base64_encode(fake_png));
    assert(tui.current_input_display().empty());

    // 2. Up-arrow restores image token from history and Backspace deletes it atomically
    tui.feed_input_bytes("\x1b[A", on_submit, on_cancel);
    assert(tui.current_input_display() == "Describe [image #1: my plot.png] please");
    // Move left past " please" (7 chars) to right after the image token, then Backspace
    for (int i = 0; i < 7; ++i) {
        tui.feed_input_bytes("\x1b[D", on_submit, on_cancel);
    }
    tui.feed_input_bytes("\x7f", on_submit, on_cancel);
    assert(tui.current_input_display() == "Describe  please");
    tui.feed_input_bytes("\x03", on_submit, on_cancel); // Ctrl+C clears input
    assert(tui.current_input_display().empty());

    // 3. Ctrl+V (0x16) clipboard image paste
    const std::string fake_jpeg = std::string("\xff\xd8\xff\xe0", 4) + "JPG";
    tui.set_clipboard_reader([&]() {
        return tenso::ClipboardData{tenso::ClipboardData::Kind::Image, fake_jpeg, "image/jpeg"};
    });
    tui.feed_input_bytes("\x16", on_submit, on_cancel);
    assert(tui.current_input_display() == "[image #1]");
    tui.feed_input_bytes("\r", on_submit, on_cancel);
    assert(submitted.size() == 2);
    assert(submitted[1].text.empty());
    assert(submitted[1].display == "[image #1]");
    assert(submitted[1].images.size() == 1);
    assert(submitted[1].images[0] == "data:image/jpeg;base64," + tenso::Tui::base64_encode(fake_jpeg));

    // 4. Agent::build_user_message multimodal formatting & token estimation
    auto m_plain = tenso::Agent::build_user_message("hello");
    assert(m_plain["role"] == "user");
    assert(m_plain["content"] == "hello");

    auto m_both = tenso::Agent::build_user_message("look", submitted[0].images);
    assert(m_both["role"] == "user");
    assert(m_both["content"].is_array());
    assert(m_both["content"].size() == 2);
    assert(m_both["content"][0]["type"] == "text");
    assert(m_both["content"][0]["text"] == "look");
    assert(m_both["content"][1]["type"] == "image_url");
    assert(m_both["content"][1]["image_url"]["url"] == submitted[0].images[0]);

    auto m_img_only = tenso::Agent::build_user_message("", submitted[1].images);
    assert(m_img_only["content"].is_array());
    assert(m_img_only["content"].size() == 1);
    assert(m_img_only["content"][0]["type"] == "image_url");

    int est = tenso::Agent::estimate_tokens({m_img_only});
    assert(est > 1000 && est < 2000);
    (void)est;

    fs::remove_all(tmp_dir, ec);
}

void test_markdown_inline_and_blocks() {
    // Inline formatting + underscore in identifier preservation
    auto lines = tenso::render_markdown(
        "# Title\n\nHello **bold** *italic* `code` ~~old~~ [doc](https://example.com) and my_var_name.",
        80);
    assert(lines.size() >= 3);
    assert(tenso::strip_ansi(lines[0]) == "Title");
    std::string body = tenso::strip_ansi(lines[2]);
    assert(body.find("bold") != std::string::npos);
    assert(body.find("italic") != std::string::npos);
    assert(body.find("code") != std::string::npos);
    assert(body.find("my_var_name") != std::string::npos);
    assert(body.find("doc (https://example.com)") != std::string::npos);

    // Code block should NOT interpret markdown or LaTeX inside
    auto code = tenso::render_markdown("```python\nx = $a + b$\n**not_bold**\n```", 60);
    assert(code.size() == 4);
    assert(tenso::strip_ansi(code[0]).find("python") != std::string::npos);
    assert(tenso::strip_ansi(code[1]).find("$a + b$") != std::string::npos);
    assert(tenso::strip_ansi(code[2]).find("**not_bold**") != std::string::npos);

    // Lists (unordered, ordered, task) and hanging indent
    auto list = tenso::render_markdown(
        "- First item that is quite long and should wrap cleanly\n"
        "  - Nested item\n"
        "1. Ordered item\n"
        "- [x] Done task\n"
        "- [ ] Open task",
        30);
    assert(list.size() >= 6);
    assert(tenso::strip_ansi(list[0]).rfind("• First", 0) == 0);
    assert(tenso::strip_ansi(list[1]).rfind("  ", 0) == 0);
    for (const auto& l : list) {
        (void)l;
        assert(tenso::visible_cols(l) <= 30);
    }
}

void test_markdown_tables() {
    std::string md =
        "| Name | Expr | Score |\n"
        "| :--- | :---: | ---: |\n"
        "| **Alpha** | $x^2 + y^2$ | 100 |\n"
        "| Beta | $\\alpha \\to \\beta$ | 42 |";
    auto tbl = tenso::render_markdown(md, 60);
    // Top border, header, header sep, 2 rows, bottom border = 6 lines
    assert(tbl.size() == 6);
    assert(tenso::strip_ansi(tbl[0]).rfind("┌", 0) == 0);
    assert(tenso::strip_ansi(tbl[2]).rfind("├", 0) == 0);
    assert(tenso::strip_ansi(tbl[5]).rfind("└", 0) == 0);
    assert(tenso::strip_ansi(tbl[3]).find("x² + y²") != std::string::npos);
    assert(tenso::strip_ansi(tbl[4]).find("α → β") != std::string::npos);
    for (const auto& l : tbl) {
        (void)l;
        assert(tenso::visible_cols(l) <= 60);
    }

    // Narrow table should wrap cells rather than overflow max_width
    auto narrow = tenso::render_markdown(
        "| Column A | Column B |\n"
        "| --- | --- |\n"
        "| very long text inside first cell | another long value here |",
        32);
    assert(narrow.size() > 6);
    for (const auto& l : narrow) {
        (void)l;
        assert(tenso::visible_cols(l) <= 32);
    }
}

void test_latex_dollar_and_bracket_delimiters() {
    // Inline Unicode LaTeX
    assert(tenso::render_latex_inline_plain("x^2 + y_i = \\alpha") == "x² + yᵢ = α");
    assert(tenso::render_latex_inline_plain("\\forall x \\in \\mathbb{R}, x \\geq 0") == "∀x ∈ ℝ, x ≥ 0");
    assert(tenso::render_latex_inline_plain("\\frac{1}{2} + \\sqrt{x}") == "½ + √x");

    // Currency should NOT be parsed as LaTeX
    auto currency = tenso::render_markdown("It costs $50 and $60 total.", 80);
    assert(tenso::strip_ansi(currency[0]) == "It costs $50 and $60 total.");

    // Inline $...$ and \(...\) and \[...\]
    auto inl = tenso::render_markdown(
        "Given $a^2 + b^2 = c^2$ and \\(\\theta \\approx \\pi\\) and \\[E = mc^2\\].", 100);
    std::string plain_inl = tenso::strip_ansi(inl[0]);
    assert(plain_inl.find("a² + b² = c²") != std::string::npos);
    assert(plain_inl.find("θ ≈ π") != std::string::npos);
    assert(plain_inl.find("E = mc²") != std::string::npos);

    // Block $$...$$ 2D fraction
    auto disp_dollar = tenso::render_markdown("$$\n\\frac{a + b}{c + d}\n$$", 60);
    assert(disp_dollar.size() == 3);
    assert(tenso::strip_ansi(disp_dollar[0]).find("a + b") != std::string::npos);
    assert(tenso::strip_ansi(disp_dollar[1]).find("─") != std::string::npos);
    assert(tenso::strip_ansi(disp_dollar[2]).find("c + d") != std::string::npos);

    // Block \[...\] 2D square root and matrix
    auto disp_bracket = tenso::render_markdown(
        "\\[\n\\begin{pmatrix} a & b \\\\ c & d \\end{pmatrix} + \\sqrt{x + 1}\n\\]", 60);
    assert(disp_bracket.size() >= 2);
    std::string joined;
    for (const auto& l : disp_bracket) joined += tenso::strip_ansi(l) + "\n";
    assert(joined.find("⎛") != std::string::npos);
    assert(joined.find("√") != std::string::npos);

    // Paired \left( \frac{QK^\top}{\sqrt{d_k}} \right) with tall parens and compact √dₖ
    auto attn = tenso::render_markdown(
        "\\[\n\\text{Attention}(Q, K, V) = \\text{softmax}\\left(\\frac{QK^\\top}{\\sqrt{d_k}}\\right)V\n\\]", 80);
    assert(attn.size() == 3);
    std::string attn_plain;
    for (const auto& l : attn) attn_plain += tenso::strip_ansi(l) + "\n";
    assert(attn_plain.find("⎛") != std::string::npos);
    assert(attn_plain.find("⎜") != std::string::npos);
    assert(attn_plain.find("⎝") != std::string::npos);
    assert(attn_plain.find("QKᵀ") != std::string::npos);
    assert(attn_plain.find("√dₖ") != std::string::npos);
    assert(tenso::render_latex_inline_plain("\\sqrt{d_k}") == "√dₖ");

    // Tui::layout_block integration for AgentProse
    tenso::DisplayBlock prose;
    prose.kind = tenso::BlockKind::AgentProse;
    prose.text = "Result:\n\n| k | val |\n|---|---|\n| 1 | $\\alpha^2$ |\n\n\\[\\sum_{i=1}^{n} i\\]";
    auto vlines = tenso::Tui::layout_block(prose, 50);
    assert(!vlines.empty());
    assert(vlines[0].prefix == "● ");
    for (const auto& vl : vlines) {
        (void)vl;
        assert(tenso::visible_cols(vl.prefix) + tenso::visible_cols(vl.text) <= 50);
    }

    tenso::DisplayBlock mem_tool;
    mem_tool.kind = tenso::BlockKind::ToolAction;
    mem_tool.task_description = "Memory: read memory.md";
    mem_tool.output = "Core memory contents";
    mem_tool.expanded = true;
    auto mem_lines = tenso::Tui::layout_block(mem_tool, 60);
    assert(mem_lines.size() == 2);
    assert(mem_lines[0].prefix == "  ● ");
    assert(mem_lines[1].prefix == "    └ ");
    (void)mem_lines;
}

void test_retry_delay_power_of_3() {
    assert(tenso::Agent::retry_delay_seconds(1, 3) == 3);
    assert(tenso::Agent::retry_delay_seconds(2, 3) == 9);
    assert(tenso::Agent::retry_delay_seconds(3, 3) == 27);
    assert(tenso::Agent::retry_delay_seconds(4, 3) == 81);
    assert(tenso::Agent::retry_delay_seconds(10, 3) == 59049);
    tenso::Config cfg;
    assert(cfg.max_request_retries >= 10);
    assert(cfg.retry_base_sec == 3);
    assert(cfg.auto_compact_threshold == 0.80);
    assert(cfg.idle_compact_sec == 120);
    tenso::Tui tui;
    tui.ring_bell();
}

void test_sanitize_tool_call_arguments() {
    std::vector<nlohmann::json> msgs = {
        {{"role", "system"}, {"content", "sys"}},
        {
            {"role", "assistant"},
            {"content", nullptr},
            {"tool_calls", nlohmann::json::array({
                {
                    {"id", "c1"},
                    {"type", "function"},
                    {"function", {{"name", "python_shell"}, {"arguments", "{\"command\":\"print(1)\",\"task_description\":\"ok\"}"}}}
                },
                {
                    {"id", "c2"},
                    {"type", "function"},
                    {"function", {{"name", "python_shell"}, {"arguments", "{\"command\":\"p = \\\"unterminated"}}}
                }
            })}
        }
    };
    bool changed = tenso::Agent::sanitize_tool_call_arguments(msgs);
    (void)changed;
    assert(changed);
    assert(msgs[1]["tool_calls"][0]["function"]["arguments"] == "{\"command\":\"print(1)\",\"task_description\":\"ok\"}");
    std::string fixed = msgs[1]["tool_calls"][1]["function"]["arguments"];
    assert(nlohmann::json::accept(fixed));
    assert(!tenso::Agent::sanitize_tool_call_arguments(msgs));
}

void test_compaction_keeps_last_tool_and_assistant_call() {
    std::vector<nlohmann::json> msgs = {
        {{"role", "system"}, {"content", "base sys"}},
        {{"role", "user"}, {"content", "old task"}},
        {
            {"role", "assistant"},
            {"content", nullptr},
            {"tool_calls", nlohmann::json::array({
                {{"id", "c1"}, {"type", "function"}, {"function", {{"name", "python_shell"}, {"arguments", "{}"}}}}
            })}
        },
        {{"role", "tool"}, {"tool_call_id", "c1"}, {"content", "old result"}},
        {
            {"role", "assistant"},
            {"content", nullptr},
            {"tool_calls", nlohmann::json::array({
                {{"id", "c2"}, {"type", "function"}, {"function", {{"name", "python_shell"}, {"arguments", "{}"}}}}
            })}
        },
        {{"role", "tool"}, {"tool_call_id", "c2"}, {"content", "latest result"}}
    };

    assert(tenso::Agent::compaction_tail_start(msgs) == 4);
    tenso::Agent::apply_compaction_summary(msgs, "base sys", "important facts", "auto (>80% context)", true);
    assert(msgs.size() == 3);
    assert(msgs[0]["role"] == "system");
    std::string sys = msgs[0]["content"];
    assert(sys.find("base sys") != std::string::npos);
    assert(sys.find("important facts") != std::string::npos);
    assert(msgs[1]["role"] == "assistant");
    assert(msgs[1]["tool_calls"][0]["id"] == "c2");
    assert(msgs[2]["role"] == "tool");
    assert(msgs[2]["tool_call_id"] == "c2");
    assert(msgs[2]["content"] == "latest result");

    // No older messages left before the kept tail -> compaction_tail_start == 1
    assert(tenso::Agent::compaction_tail_start(msgs) == 1);

    // Idle compaction when ending on assistant prose clears non-system history
    std::vector<nlohmann::json> idle_msgs = {
        {{"role", "system"}, {"content", "base sys"}},
        {{"role", "user"}, {"content", "hi"}},
        {{"role", "assistant"}, {"content", "hello"}}
    };
    assert(tenso::Agent::compaction_tail_start(idle_msgs) == 3);
    tenso::Agent::apply_compaction_summary(idle_msgs, "base sys", "summary", "idle", true);
    assert(idle_msgs.size() == 1);
    assert(idle_msgs[0]["role"] == "system");
}

void test_reasoning_effort_and_compaction_request() {
    std::string norm;
    assert(tenso::Agent::normalize_reasoning_effort("", norm) && norm.empty());
    assert(tenso::Agent::normalize_reasoning_effort("default", norm) && norm.empty());
    assert(tenso::Agent::normalize_reasoning_effort("auto", norm) && norm.empty());
    assert(tenso::Agent::normalize_reasoning_effort("  HIGH ", norm) && norm == "high");
    assert(tenso::Agent::normalize_reasoning_effort("minimal", norm) && norm == "minimal");
    assert(tenso::Agent::normalize_reasoning_effort("low", norm) && norm == "low");
    assert(tenso::Agent::normalize_reasoning_effort("medium", norm) && norm == "medium");
    assert(tenso::Agent::normalize_reasoning_effort("xhigh", norm) && norm == "xhigh");
    assert(tenso::Agent::normalize_reasoning_effort("max", norm) && norm == "max");
    assert(tenso::Agent::normalize_reasoning_effort("none", norm) && norm == "none");
    assert(!tenso::Agent::normalize_reasoning_effort("bogus", norm));

    std::vector<nlohmann::json> msgs = {
        {{"role", "system"}, {"content", "sys"}},
        {{"role", "user"}, {"content", "hi"}}
    };
    auto tools = tenso::Agent::build_tool_schema();

    auto req_default = tenso::Agent::build_chat_request(msgs, tools, "my-model", "");
    assert(!req_default.contains("reasoning_effort"));
    assert(req_default["model"] == "my-model");
    assert(req_default["stream"] == true);
    assert(req_default["return_progress"] == true);

    auto req_high = tenso::Agent::build_chat_request(msgs, tools, "my-model", "high");
    assert(req_high["reasoning_effort"] == "high");

    auto req_compact = tenso::Agent::build_compaction_request(msgs, "my-model");
    assert(req_compact["reasoning_effort"] == "low");
    assert(req_compact["tool_choice"] == "none");
    assert(req_compact["stream"] == true);
    assert(req_compact["return_progress"] == true);

    tenso::Config cfg;
    cfg.reasoning_effort = "Medium";
    tenso::Agent agent(cfg, tenso::AgentCallbacks{});
    assert(agent.reasoning_effort() == "medium");
    assert(!agent.set_reasoning_effort("invalid_level"));
    assert(agent.reasoning_effort() == "medium");
    assert(agent.set_reasoning_effort("xhigh"));
    assert(agent.reasoning_effort() == "xhigh");
    assert(agent.set_reasoning_effort("default"));
    assert(agent.reasoning_effort().empty());
}

void test_settings_persistence() {
    namespace fs = std::filesystem;
    fs::path tmp_dir = fs::temp_directory_path() / (
        "tensoharness_test_cfg_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count())
    );
    fs::remove_all(tmp_dir);
    std::string cfg_path = (tmp_dir / "settings.json").string();

    tenso::Config missing_cfg;
    assert(!tenso::load_settings(missing_cfg, cfg_path));

    tenso::Config cfg_save;
    cfg_save.settings_path = cfg_path;
    cfg_save.reasoning_effort = "high";
    cfg_save.auto_dream_enabled = false;
    cfg_save.dream_times = {"04:30", "16:45"};
    assert(tenso::save_settings(cfg_save));

    tenso::Config cfg_loaded;
    cfg_loaded.settings_path = cfg_path;
    assert(tenso::load_settings(cfg_loaded));
    assert(cfg_loaded.reasoning_effort == "high");
    assert(cfg_loaded.auto_dream_enabled == false);
    assert(cfg_loaded.dream_times.size() == 2);
    assert(cfg_loaded.dream_times[0] == "04:30");
    assert(cfg_loaded.dream_times[1] == "16:45");

    cfg_save.reasoning_effort.clear();
    assert(tenso::save_settings(cfg_save));
    tenso::Config cfg_reset;
    assert(tenso::load_settings(cfg_reset, cfg_path));
    assert(cfg_reset.reasoning_effort.empty());

    fs::remove_all(tmp_dir);
}

void test_inhouse_memory_store() {
    namespace fs = std::filesystem;
    fs::path tmp_dir = fs::temp_directory_path() / (
        "tensoharness_test_mem_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count())
    );
    fs::remove_all(tmp_dir);

    {
        tenso::MemoryStore store(tmp_dir.string());
        assert(store.is_initialized());
        assert(fs::exists(tmp_dir / "memory.md"));
        assert(fs::exists(tmp_dir / "journal" / "active.jsonl"));
        assert(fs::is_directory(tmp_dir / "topics"));
        assert(fs::is_directory(tmp_dir / "dreams"));

        std::string mem = store.read_memory();
        assert(mem.find("# Core Agent Memory") != std::string::npos);

        // Topic write + index update + append
        std::string slug = store.write_topic("Server Config!", "Runs on port 8912.", "replace");
        assert(slug == "server_config");
        assert(fs::exists(tmp_dir / "topics" / "server_config.md"));
        store.write_topic("server_config", "Uses Vulkan backend.", "append");

        std::string topic_text;
        assert(store.read_topic("server_config", topic_text));
        assert(topic_text.find("Runs on port 8912.") != std::string::npos);
        assert(topic_text.find("Uses Vulkan backend.") != std::string::npos);

        mem = store.read_memory();
        assert(mem.find("topics/server_config.md") != std::string::npos);

        auto topics = store.list_topics();
        assert(topics.size() == 1);
        assert(topics[0].name == "server_config");

        // Search across topics/*.md (memory.md is excluded because it is already in the system prompt)
        auto matches = store.search("Vulkan port");
        assert(!matches.empty());
        assert(matches[0].file == "topics/server_config.md");
        assert(store.search("Core Agent Memory").empty());

        // Journal record + archive
        auto e1 = store.record_journal("User prefers dark mode", "preference", "high");
        auto e2 = store.record_journal("Ran temporary ls", "fact", "normal");
        auto active = store.get_active_journal();
        assert(active.size() == 2);

        std::string archive_path = store.archive_active_journal({e1});
        assert(!archive_path.empty() && fs::exists(archive_path));
        auto remaining = store.get_active_journal();
        assert(remaining.size() == 1);
        assert(remaining[0].id == e2.id);

        // Dream log .md
        std::string dream_path = store.save_dream("Learned dark mode preference.", 1, 0, {"server_config"}, "test-model", "ok");
        assert(fs::exists(dream_path));
        assert(fs::path(dream_path).extension() == ".md");
        assert(!store.latest_dream_timestamp().empty());
    }

    fs::remove_all(tmp_dir);
}

void test_dream_scheduler_and_catchup() {
    int h = -1, m = -1;
    assert(tenso::DreamScheduler::parse_hhmm("03:00", h, m) && h == 3 && m == 0);
    assert(tenso::DreamScheduler::parse_hhmm("23:59", h, m) && h == 23 && m == 59);
    assert(!tenso::DreamScheduler::parse_hhmm("24:00", h, m));
    assert(!tenso::DreamScheduler::parse_hhmm("12:60", h, m));
    assert(!tenso::DreamScheduler::parse_hhmm("bad", h, m));

    auto make_local_time = [](int year, int mon, int day, int hour, int min, int sec) -> std::time_t {
        std::tm tm_val{};
        tm_val.tm_year = year - 1900;
        tm_val.tm_mon = mon - 1;
        tm_val.tm_mday = day;
        tm_val.tm_hour = hour;
        tm_val.tm_min = min;
        tm_val.tm_sec = sec;
        tm_val.tm_isdst = -1;
        return std::mktime(&tm_val);
    };

    std::vector<std::string> times = {"03:00", "15:00"};
    std::time_t slot_0300 = make_local_time(2026, 12, 2, 3, 0, 0);
    std::time_t slot_1500 = make_local_time(2026, 12, 2, 15, 0, 0);
    std::time_t at_0300 = make_local_time(2026, 12, 2, 3, 0, 5);
    std::time_t later_1337 = make_local_time(2026, 12, 2, 13, 37, 0);
    std::time_t later_1600 = make_local_time(2026, 12, 2, 16, 0, 0);

    std::time_t due_slot = 0;
    // Exact time 03:00 -> due
    assert(tenso::DreamScheduler::is_dream_due(times, at_0300, 0, due_slot));
    assert(due_slot == slot_0300);

    // Later at 13:37 if NOT triggered at 03:00 -> catch-up triggers once
    assert(tenso::DreamScheduler::is_dream_due(times, later_1337, 0, due_slot));
    assert(due_slot == slot_0300);

    // Once 03:00 slot is recorded, 13:37 does NOT trigger again
    assert(!tenso::DreamScheduler::is_dream_due(times, later_1337, slot_0300, due_slot));

    // At 16:00, if neither ran, it triggers once for the latest passed slot (15:00)
    assert(tenso::DreamScheduler::is_dream_due(times, later_1600, 0, due_slot));
    assert(due_slot == slot_1500);
    assert(!tenso::DreamScheduler::is_dream_due(times, later_1600, slot_1500, due_slot));

    // JSON block extraction
    auto j1 = tenso::MemoryManager::extract_json_block("```json\n{\"updated_memory_md\": \"hi\"}\n```");
    assert(j1.is_object() && j1["updated_memory_md"] == "hi");

    // MemoryManager should_auto_dream + skip marks slot done
    (void)h;
    (void)m;
    (void)slot_0300;
    (void)slot_1500;
    (void)at_0300;
    (void)later_1600;
    (void)due_slot;
    namespace fs = std::filesystem;
    fs::path tmp_dir = fs::temp_directory_path() / (
        "tensoharness_test_mgr_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count())
    );
    fs::remove_all(tmp_dir);
    {
        tenso::MemoryManager mgr(tmp_dir.string(), "http://127.0.0.1:1", {"03:00"}, true);
        assert(mgr.should_auto_dream(later_1337));
        auto res = mgr.trigger_dream(false, later_1337);
        assert(res.status == "skipped");
        assert(!mgr.should_auto_dream(later_1337));

        bool ok = false;
        std::string rec = mgr.execute_tool(
            "memory_record",
            {{"content", "Project uses C++20 and CMake"}, {"category", "project"}, {"importance", "high"}},
            &ok
        );
        assert(ok && rec.find("Recorded episodic memory") != std::string::npos);

        std::string upd = mgr.execute_tool(
            "memory_update_topic",
            {{"topic", "build_system"}, {"content", "Build with cmake --build build"}, {"mode", "replace"}},
            &ok
        );
        assert(ok && upd.find("topics/build_system.md") != std::string::npos);

        std::string rd_query = mgr.execute_tool("memory_read", {{"query", "cmake"}}, &ok);
        assert(ok && rd_query.find("topics/build_system.md") != std::string::npos);

        std::string rd_empty = mgr.execute_tool("memory_read", nlohmann::json::object(), &ok);
        assert(!ok && rd_empty.find("query") != std::string::npos);
    }
    fs::remove_all(tmp_dir);
}

void test_streaming_dream_consolidation_and_cancel() {
    int srv_fd = ::socket(AF_INET, SOCK_STREAM, 0);
    assert(srv_fd >= 0);
    int opt = 1;
    setsockopt(srv_fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0;
    assert(::bind(srv_fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0);
    assert(::listen(srv_fd, 8) == 0);

    socklen_t len = sizeof(addr);
    int gsn_rc = ::getsockname(srv_fd, reinterpret_cast<sockaddr*>(&addr), &len);
    assert(gsn_rc == 0);
    (void)gsn_rc;
    int port = ntohs(addr.sin_port);

    std::atomic<bool> stop_server{false};
    std::atomic<bool> saw_stream_flag{false};
    std::atomic<bool> saw_return_progress{false};
    std::atomic<bool> cancel_mode{false};

    std::thread srv_thread([&]() {
        while (!stop_server.load()) {
            fd_set rfds;
            FD_ZERO(&rfds);
            FD_SET(srv_fd, &rfds);
            timeval tv{0, 50000};
            int r = ::select(srv_fd + 1, &rfds, nullptr, nullptr, &tv);
            if (r <= 0) continue;
            int cli = ::accept(srv_fd, nullptr, nullptr);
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

            if (req.find("GET /v1/models ") == 0) {
                std::string body = R"({"data":[{"id":"test-dream-model","status":{"value":"loaded"}}]})";
                std::string resp = "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nContent-Length: " +
                                   std::to_string(body.size()) + "\r\nConnection: close\r\n\r\n" + body;
                ::send(cli, resp.data(), resp.size(), 0);
            } else if (req.find("POST /v1/chat/completions ") == 0) {
                size_t hdr_end = req.find("\r\n\r\n");
                if (hdr_end != std::string::npos) {
                    try {
                        auto j = nlohmann::json::parse(req.substr(hdr_end + 4));
                        if (j.value("stream", false)) saw_stream_flag.store(true);
                        if (j.value("return_progress", false)) saw_return_progress.store(true);
                    } catch (...) {}
                }
                std::string hdr = "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\nCache-Control: no-cache\r\nConnection: close\r\n\r\n";
                ::send(cli, hdr.data(), hdr.size(), 0);

                auto send_sse = [&](const nlohmann::json& chunk) {
                    std::string line = "data: " + chunk.dump() + "\n\n";
                    ::send(cli, line.data(), line.size(), 0);
                };

                send_sse({{"prompt_progress", {{"total", 100}, {"processed", 50}, {"cache", 20}}}});
                send_sse({{"prompt_progress", {{"total", 100}, {"processed", 100}, {"cache", 20}}}});
                send_sse({{"choices", nlohmann::json::array({{{"index", 0}, {"delta", {{"reasoning_content", "Analyzing entries..."}}}}})}});
                if (!cancel_mode.load()) {
                    nlohmann::json out = {
                        {"updated_memory_md", "# Core Agent Memory\n\n- Prefers duckduckgo-search (`ddgs`).\n"},
                        {"topic_updates", {{"search_tools", "# Search Tools\n\nUse ddgs.\n"}}},
                        {"pruned_count", 1},
                        {"dream_summary", "Consolidated ddgs preference and pruned noise."}
                    };
                    std::string out_str = out.dump();
                    size_t mid = out_str.size() / 2;
                    send_sse({
                        {"choices", nlohmann::json::array({{{"index", 0}, {"delta", {{"content", out_str.substr(0, mid)}}}}})},
                        {"timings", {{"predicted_per_second", 42.5}}}
                    });
                    send_sse({
                        {"choices", nlohmann::json::array({{{"index", 0}, {"delta", {{"content", out_str.substr(mid)}}}}})},
                        {"timings", {{"predicted_per_second", 45.0}}}
                    });
                    std::string done = "data: [DONE]\n\n";
                    ::send(cli, done.data(), done.size(), 0);
                }
            }
            ::close(cli);
        }
    });

    namespace fs = std::filesystem;
    fs::path tmp_dir = fs::temp_directory_path() / (
        "tensoharness_test_stream_dream_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count())
    );
    fs::remove_all(tmp_dir);
    {
        tenso::MemoryManager mgr(tmp_dir.string(), "http://127.0.0.1:" + std::to_string(port), {"03:00"}, true);
        mgr.record_journal("User prefers ddgs over legacy duckduckgo_search", "preference", "high");

        bool saw_progress = false;
        bool saw_reasoning = false;
        bool saw_reasoning_clear = false;
        bool saw_content = false;
        std::vector<std::string> statuses;

        tenso::DreamCallbacks dcb;
        dcb.on_prompt_progress = [&](int processed, int total, int cache) {
            if (total == 100 && processed > 0 && cache == 20) saw_progress = true;
        };
        dcb.on_reasoning_delta = [&](const std::string& d) {
            if (d.find("Analyzing") != std::string::npos) saw_reasoning = true;
        };
        dcb.on_reasoning_clear = [&]() { saw_reasoning_clear = true; };
        dcb.on_content_delta = [&](const std::string& d) {
            if (!d.empty()) saw_content = true;
        };
        dcb.on_status = [&](const std::string& st) {
            statuses.push_back(st);
        };

        auto res = mgr.trigger_dream(true, 0, dcb);
        assert(saw_stream_flag.load());
        assert(saw_return_progress.load());
        assert(saw_progress);
        assert(saw_reasoning);
        assert(saw_reasoning_clear);
        assert(saw_content);
        assert(!statuses.empty());
        assert(res.status == "success");
        assert(res.processed_entries == 1);
        assert(res.pruned_entries == 1);
        assert(mgr.read_memory().find("ddgs") != std::string::npos);

        // Now test cancellation mid-stream
        mgr.record_journal("Another item", "fact", "normal");
        cancel_mode.store(true);
        std::atomic<bool> should_cancel_flag{false};
        tenso::DreamCallbacks ccb;
        ccb.on_reasoning_delta = [&](const std::string&) {
            should_cancel_flag.store(true);
        };
        ccb.should_cancel = [&]() { return should_cancel_flag.load(); };
        auto cres = mgr.trigger_dream(true, 0, ccb);
        assert(cres.status == "cancelled");
        assert(mgr.store().get_active_journal().size() == 1);
    }

    stop_server.store(true);
    srv_thread.join();
    ::close(srv_fd);
    fs::remove_all(tmp_dir);
}

void test_tui_expanded_python_code_formatting() {
    tenso::DisplayBlock py;
    py.kind = tenso::BlockKind::ToolAction;
    py.task_description = "Compute squares";
    py.command = "def sq(x):\n\treturn x * x\n\nfor i in range(3):\n    print(sq(i))\n";
    py.output = "0\n1\n4\n";
    py.expanded = true;
    py.tool_running = false;

    auto lines = tenso::Tui::layout_block(py, 60);
    // 1 desc + 5 code lines (trailing \n stripped, blank line preserved, \t -> 4 spaces) + 3 output lines
    assert(lines.size() == 9);
    assert(lines[0].prefix == "  ● " && lines[0].text == "Compute squares");
    assert(lines[1].prefix == "    └ " && lines[1].text == "def sq(x):" && lines[1].is_command_line);
    assert(lines[2].prefix == "      " && lines[2].text == "    return x * x" && lines[2].is_command_line);
    assert(lines[3].prefix == "      " && lines[3].text.empty() && lines[3].is_command_line);
    assert(lines[4].prefix == "      " && lines[4].text == "for i in range(3):" && lines[4].is_command_line);
    assert(lines[5].prefix == "      " && lines[5].text == "    print(sq(i))" && lines[5].is_command_line);
    assert(lines[6].prefix == "      │ " && lines[6].text == "0" && !lines[6].is_command_line);
    assert(lines[7].prefix == "      │ " && lines[7].text == "1");
    assert(lines[8].prefix == "      └ " && lines[8].text == "4");
    for (const auto& vl : lines) {
        (void)vl;
        assert(tenso::visible_cols(vl.prefix) + tenso::visible_cols(vl.text) <= 60);
    }

    // Error block wrapping stays within terminal width
    tenso::DisplayBlock err;
    err.kind = tenso::BlockKind::Error;
    err.text = "LLM HTTP 500: Internal server error while processing a very long error message that must wrap cleanly";
    auto err_lines = tenso::Tui::layout_block(err, 50);
    assert(err_lines.size() >= 2);
    assert(err_lines[0].prefix == "└ [err] ");
    assert(err_lines[1].prefix == "        ");
    for (const auto& vl : err_lines) {
        (void)vl;
        assert(tenso::visible_cols(vl.prefix) + tenso::visible_cols(vl.text) <= 50);
    }
}

void test_server_error_reflection() {
    assert(tenso::Agent::format_server_error(500, "", R"({"error":{"message":"boom","type":"server_error"}})") ==
           "LLM HTTP 500: boom");
    assert(tenso::Agent::format_server_error(404, "", R"({"detail":"model not found"})") ==
           "LLM HTTP 404: model not found");
    assert(tenso::Agent::format_server_error(502, "", "") == "LLM HTTP 502");
    assert(tenso::Agent::format_server_error(0, "Couldn't connect to server", "") == "Couldn't connect to server");

    assert(tenso::Agent::is_non_retryable_http_status(400));
    assert(tenso::Agent::is_non_retryable_http_status(404));
    assert(!tenso::Agent::is_non_retryable_http_status(429));
    assert(!tenso::Agent::is_non_retryable_http_status(500));

    long sse_status = 0;
    bool got_err = tenso::Agent::extract_sse_chunk_error(
        nlohmann::json::parse(R"({"error":{"message":"bad model","code":404}})"), sse_status);
    (void)got_err;
    assert(got_err);
    assert(sse_status == 404);
    bool no_err = tenso::Agent::extract_sse_chunk_error(nlohmann::json::parse(R"({"choices":[]})"), sse_status);
    (void)no_err;
    assert(!no_err);

    // Mock HTTP server returning:
    // 1) 404 on /v1/models
    // 2) HTTP 200 SSE stream with {"error":{"message":"invalid model","code":400}} on /v1/chat/completions
    int srv_fd = ::socket(AF_INET, SOCK_STREAM, 0);
    assert(srv_fd >= 0);
    int opt = 1;
    ::setsockopt(srv_fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0;
    int bind_rc = ::bind(srv_fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr));
    (void)bind_rc;
    assert(bind_rc == 0);
    socklen_t alen = sizeof(addr);
    int gsn_rc = ::getsockname(srv_fd, reinterpret_cast<sockaddr*>(&addr), &alen);
    (void)gsn_rc;
    assert(gsn_rc == 0);
    int port = ntohs(addr.sin_port);
    int listen_rc = ::listen(srv_fd, 8);
    (void)listen_rc;
    assert(listen_rc == 0);

    std::atomic<bool> stop_server{false};
    std::thread srv_thread([&]() {
        while (!stop_server.load()) {
            pollfd pfd{srv_fd, POLLIN, 0};
            if (::poll(&pfd, 1, 50) <= 0) continue;
            int cfd = ::accept(srv_fd, nullptr, nullptr);
            if (cfd < 0) continue;
            char buf[4096];
            ssize_t n = ::read(cfd, buf, sizeof(buf) - 1);
            std::string req(buf, n > 0 ? static_cast<size_t>(n) : 0);
            std::string resp;
            if (req.find("GET /v1/models") != std::string::npos) {
                std::string body = R"({"error":{"message":"models endpoint disabled"}})";
                resp = "HTTP/1.1 404 Not Found\r\nContent-Type: application/json\r\nContent-Length: " +
                       std::to_string(body.size()) + "\r\nConnection: close\r\n\r\n" + body;
            } else {
                std::string sse = "data: {\"error\":{\"message\":\"invalid model\",\"code\":400}}\n\n";
                resp = "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\nContent-Length: " +
                       std::to_string(sse.size()) + "\r\nConnection: close\r\n\r\n" + sse;
            }
            size_t off = 0;
            while (off < resp.size()) {
                ssize_t w = ::write(cfd, resp.data() + off, resp.size() - off);
                if (w <= 0) break;
                off += static_cast<size_t>(w);
            }
            ::close(cfd);
        }
    });

    tenso::Config cfg;
    cfg.llama_url = "http://127.0.0.1:" + std::to_string(port);
    cfg.model = "missing-model";
    std::vector<std::string> errors;
    tenso::AgentCallbacks cbs;
    cbs.on_error = [&](const std::string& e) { errors.push_back(e); };

    tenso::Agent agent(cfg, cbs);
    std::string models_err;
    auto models = agent.available_models(&models_err);
    assert(models.empty());
    assert(models_err == "LLM HTTP 404: models endpoint disabled");

    agent.run_user_turn("hello");
    assert(errors.size() == 1);
    assert(errors[0] == "LLM HTTP 400: invalid model");

    stop_server.store(true);
    srv_thread.join();
    ::close(srv_fd);
}

int main() {
    test_tool_schema();
    test_summarize_preserves_prefix();
    test_tui_markers_and_truncation();
    test_tui_expanded_python_code_formatting();
    test_server_error_reflection();
    test_python_shell_isolated_venv_and_state();
    test_partial_json_extraction();
    test_tui_bracketed_paste();
    test_python_shell_images_and_multimodal_tool_msg();
    test_http_post_json_cancel();
    test_agent_steering_queue();
    test_tui_image_input_and_multimodal_user_msg();
    test_markdown_inline_and_blocks();
    test_markdown_tables();
    test_latex_dollar_and_bracket_delimiters();
    test_retry_delay_power_of_3();
    test_sanitize_tool_call_arguments();
    test_compaction_keeps_last_tool_and_assistant_call();
    test_reasoning_effort_and_compaction_request();
    test_settings_persistence();
    test_inhouse_memory_store();
    test_dream_scheduler_and_catchup();
    test_streaming_dream_consolidation_and_cancel();
    test_system_events_fallback_and_compaction_tail();
    std::cout << "All tensoharness tests passed!\n";
    return 0;
}
