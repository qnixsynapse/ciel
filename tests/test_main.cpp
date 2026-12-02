#include "agent.hpp"
#include "http_client.hpp"
#include "python_shell.hpp"
#include "tui.hpp"

#include <cassert>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <vector>

namespace fs = std::filesystem;

void test_tool_schema() {
    auto schema = tenso::Agent::build_tool_schema();
    assert(schema.is_array());
    assert(schema.size() == 1);
    assert(schema[0]["type"] == "function");
    assert(schema[0]["function"]["name"] == "python_shell");
    auto props = schema[0]["function"]["parameters"]["properties"];
    assert(props.contains("command"));
    assert(props.contains("task_description"));
    auto req = schema[0]["function"]["parameters"]["required"];
    assert(req.size() == 2);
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
    assert(out.back()["role"] == "user");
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

    // Expanded: shows `  ● <task_description>`, `    └ <truncated command>`, and `      │` / `      └` output
    t.expanded = true;
    auto tl_expanded = tenso::Tui::layout_block(t, 60);
    assert(tl_expanded.size() == 4);
    assert(tl_expanded[0].prefix == "  ● ");
    assert(tl_expanded[1].prefix == "    └ ");
    assert(tl_expanded[2].prefix == "      │ ");
    assert(tl_expanded[3].prefix == "      └ ");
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

int main() {
    test_tool_schema();
    test_summarize_preserves_prefix();
    test_tui_markers_and_truncation();
    test_python_shell_isolated_venv_and_state();
    test_partial_json_extraction();
    test_tui_bracketed_paste();
    test_python_shell_images_and_multimodal_tool_msg();
    test_http_post_json_cancel();
    test_agent_steering_queue();
    test_tui_image_input_and_multimodal_user_msg();
    std::cout << "All tensoharness tests passed!\n";
    return 0;
}
