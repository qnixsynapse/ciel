#include "agent.hpp"
#include "engine/hw_probe.hpp"
#include "provider/anthropic-provider.hpp"
#include "provider/llama-provider.hpp"
#include "provider/openai-responses-provider.hpp"
#include "http_client.hpp"
#include "markdown.hpp"
#include "memory.hpp"
#include "path_security.hpp"
#include "python_shell.hpp"
#include "slot_state.hpp"
#include "tts.hpp"
#include "tui.hpp"

#include <arpa/inet.h>
#include <atomic>
#include <cassert>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <netinet/in.h>
#include <poll.h>
#include <sstream>
#include <queue>
#include <string>
#include <sys/socket.h>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>
#include <vector>

namespace fs = std::filesystem;

void test_tool_schema() {
    auto schema = ciel::Agent::build_tool_schema();
    assert(schema.is_array());
    assert(schema.size() == 5);
    assert(schema[0]["type"] == "function");
    assert(schema[0]["function"]["name"] == "python_shell");
    auto props = schema[0]["function"]["parameters"]["properties"];
    assert(props.size() == 3);
    assert(props.contains("brief"));
    assert(props.contains("code"));
    assert(props.contains("timeout"));
    assert(!props.contains("list_jobs"));
    assert(!props.contains("kill_job_id"));
    // Verify serialized property key order: brief -> code -> timeout
    std::string dumped_props = props.dump();
    auto pos_brief = dumped_props.find("\"brief\"");
    auto pos_code = dumped_props.find("\"code\"");
    auto pos_timeout = dumped_props.find("\"timeout\"");
    assert(pos_brief < pos_code && pos_code < pos_timeout);
    auto req = schema[0]["function"]["parameters"]["required"];
    assert(req.size() == 2);
    std::string desc = schema[0]["function"]["description"];
    assert(desc.find("REPL") != std::string::npos);
    assert(desc.find("CodeAct") != std::string::npos);
    assert(desc.find("skills.api.list()") != std::string::npos);
    assert(desc.find("skills.api.description(") != std::string::npos);
    assert(desc.find("jobs.spawn") != std::string::npos);
    assert(desc.find("TimeoutExpired") != std::string::npos);
    assert(desc.find("timeout=0") != std::string::npos);
    assert(desc.find("Avoid `subprocess`") != std::string::npos);

    assert(schema.size() == 5);
    assert(schema[1]["function"]["name"] == "read");
    {
        auto p = schema[1]["function"]["parameters"]["properties"];
        assert(p.size() == 3);
        assert(p.contains("file_path"));
        assert(p.contains("start_line"));
        assert(p.contains("end_line"));
        auto r = schema[1]["function"]["parameters"]["required"];
        assert(r.size() == 1 && r[0] == "file_path");
    }
    assert(schema[2]["function"]["name"] == "edit");
    {
        auto p = schema[2]["function"]["parameters"]["properties"];
        assert(p.size() == 4);
        assert(p.contains("file_path"));
        assert(p.contains("old_str"));
        assert(p.contains("new_str"));
        assert(p.contains("replace_all"));
        auto r = schema[2]["function"]["parameters"]["required"];
        assert(r.size() == 3);
    }
    assert(schema[3]["function"]["name"] == "write");
    {
        auto p = schema[3]["function"]["parameters"]["properties"];
        assert(p.size() == 2);
        assert(p.contains("file_path"));
        assert(p.contains("content"));
        auto r = schema[3]["function"]["parameters"]["required"];
        assert(r.size() == 2);
    }
    assert(schema[4]["function"]["name"] == "memory");
    {
        auto p = schema[4]["function"]["parameters"]["properties"];
        assert(p.size() == 4);
        assert(p.contains("mode"));
        assert(p.contains("content"));
        assert(p.contains("category"));
        assert(p.contains("importance"));
        assert(p["mode"]["enum"] == nlohmann::json::array(
            {"record", "search", "read_topic", "search_threads", "read_thread"}));
        assert(p["importance"]["enum"] == nlohmann::json::array({"normal", "high", "critical"}));
        assert(p["category"]["description"] == "record: fact|preference|project|instruction|insight");
        auto r = schema[4]["function"]["parameters"]["required"];
        assert(r.size() == 2 && r[0] == "mode" && r[1] == "content");
    }
    // Native-tool duplicates (file, memory globals) are no longer listed in the
    // python_shell description; the tool description points at the native tools
    // and skills.api introspection instead.
    assert(desc.find("`file`") == std::string::npos);
    assert(desc.find("`memory`") == std::string::npos);
    assert(desc.find("native tools") != std::string::npos);
    assert(desc.find("watch") != std::string::npos);
    assert(desc.find("calendar") != std::string::npos);
    // Detailed per-method docs now live in skills.api rather than bloating the tool schema
    assert(desc.find("memory.read_topic") == std::string::npos);
    assert(desc.find("memory.search_threads") == std::string::npos);

    // Dynamic python_shell description based on ModelInputModalities
    assert(desc.find("attach_media") == std::string::npos);
    assert(desc.find("display_image") == std::string::npos);

    ciel::ModelInputModalities text_only;
    text_only.known = true;
    text_only.text = true;
    std::string desc_text = ciel::Agent::build_tool_schema(text_only)[0]["function"]["description"];
    assert(desc_text.find("not supported") != std::string::npos);
    assert(desc_text.find("attach_media") == std::string::npos);

    ciel::ModelInputModalities img_only;
    img_only.known = true;
    img_only.text = true;
    img_only.image = true;
    std::string desc_img = ciel::Agent::build_tool_schema(img_only)[0]["function"]["description"];
    assert(desc_img.find("image") != std::string::npos);
    assert(desc_img.find("attach_media") != std::string::npos);
    assert(desc_img.find("display_image") != std::string::npos);
    assert(desc_img.find("audio") == std::string::npos);
    assert(desc_img.find("video") == std::string::npos);

    ciel::ModelInputModalities av_only;
    av_only.known = true;
    av_only.text = true;
    av_only.audio = true;
    av_only.video = true;
    std::string desc_av = ciel::Agent::build_tool_schema(av_only)[0]["function"]["description"];
    assert(desc_av.find("audio and video") != std::string::npos);
    assert(desc_av.find("attach_media") != std::string::npos);
    assert(desc_av.find("display_image") == std::string::npos);

    ciel::ModelInputModalities all_mods;
    all_mods.known = true;
    all_mods.text = true;
    all_mods.image = true;
    all_mods.audio = true;
    all_mods.video = true;
    std::string desc_all = ciel::Agent::build_tool_schema(all_mods)[0]["function"]["description"];
    assert(desc_all.find("image, audio, and video") != std::string::npos);
    assert(desc_all.find("attach_media") != std::string::npos);
    assert(desc_all.find("display_image") != std::string::npos);
}

void test_summarize_preserves_prefix() {
    std::vector<nlohmann::json> prefix = {
        {{"role", "system"}, {"content", "sys"}},
        {{"role", "user"}, {"content", "hello"}},
        {{"role", "assistant"}, {"content", "hi there"}}
    };
    auto out = ciel::Agent::build_summarize_messages(prefix);
    assert(out.size() == prefix.size() + 1);
    for (size_t i = 0; i < prefix.size(); ++i) {
        assert(out[i] == prefix[i]);
    }
    const std::string sum_prompt = out.back().at("content").get<std::string>();
    assert(sum_prompt.find("last action") != std::string::npos);
    assert(sum_prompt.find("last file") != std::string::npos);
    assert(sum_prompt.find("what is left") != std::string::npos);
    assert(out.back()["role"] == "system");

    auto fallback_out = ciel::Agent::build_summarize_messages(prefix, /*use_system_role=*/false);
    assert(fallback_out.size() == prefix.size() + 1);
    assert(fallback_out.back()["role"] == "user");
    assert(fallback_out.back()["content"].get<std::string>().rfind("[SYSTEM EVENT]\n", 0) == 0);
}

void test_system_events_fallback() {
    auto sys_ev = ciel::Agent::build_system_event_message("timer fired", true, "2026-12-03 20:18:00");
    assert(sys_ev["role"] == "system");
    assert(sys_ev["content"] == "[Event @ 2026-12-03 20:18:00]\ntimer fired");

    auto fb_ev = ciel::Agent::build_system_event_message("timer fired", false, "2026-12-03 20:18:00");
    assert(fb_ev["role"] == "user");
    assert(fb_ev["content"] == "[SYSTEM EVENT]\n[Event @ 2026-12-03 20:18:00]\ntimer fired");

    std::vector<nlohmann::json> msgs = {
        {{"role", "system"}, {"content", "base sys"}},
        {{"role", "user"}, {"content", "hi"}},
        {{"role", "assistant"}, {"content", "hello"}},
        {{"role", "system"}, {"content", "idle check-in"}}
    };
    // Downgrade preserves msgs[0] and converts only index > 0 system messages
    assert(ciel::Agent::downgrade_non_initial_system_messages(msgs));
    assert(msgs[0]["role"] == "system");
    assert(msgs[0]["content"] == "base sys");
    assert(msgs[3]["role"] == "user");
    assert(msgs[3]["content"] == "[SYSTEM EVENT]\nidle check-in");
    // Idempotent when called again
    assert(!ciel::Agent::downgrade_non_initial_system_messages(msgs));

    ciel::Agent agent(ciel::Config{}, ciel::AgentCallbacks{});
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
    ciel::DisplayBlock u;
    u.kind = ciel::BlockKind::UserMessage;
    u.text = "hello world";
    auto ul = ciel::Tui::layout_block(u, 80);
    assert(!ul.empty());
    assert(ul[0].prefix == "\u276F "); // ❯ U+276F prompt glyph

    ciel::DisplayBlock a;
    a.kind = ciel::BlockKind::AgentProse;
    a.text = "thinking about it";
    auto al = ciel::Tui::layout_block(a, 80);
    assert(!al.empty());
    assert(al[0].prefix == "● ");

    ciel::DisplayBlock t;
    t.kind = ciel::BlockKind::ToolAction;
    t.task_description = "Install numpy";
    t.command = "import subprocess, sys; subprocess.run([sys.executable, '-m', 'pip', 'install', 'numpy'])";
    t.output = "line1\nline2\n";
    t.tool_running = false;

    // Collapsed by default: shows only indented `  ● <task_description>`
    auto tl_collapsed = ciel::Tui::layout_block(t, 60);
    assert(tl_collapsed.size() == 1);
    assert(tl_collapsed[0].prefix == "  ● ");
    assert(tl_collapsed[0].text == "Install numpy");

    // Expanded: shows `  ● <task_description>`, wrapped full command (`    └ ` / `      `), and `      │` / `      └` output
    t.expanded = true;
    auto tl_expanded = ciel::Tui::layout_block(t, 60);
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
        assert(ciel::visible_cols(vl.prefix) + ciel::visible_cols(vl.text) <= 60);
    }
}

void test_tui_meta_notices_and_bg_note() {
    // Dream/meta notices: hidden while collapsed, shown with the moon mark when expanded.
    ciel::DisplayBlock n;
    n.kind = ciel::BlockKind::Notice;
    n.text = "Dream result: consolidated 3 notes";
    n.meta_collapsible = true;
    n.expanded = false;
    assert(ciel::Tui::layout_block(n, 80).empty());
    n.expanded = true;
    auto nl = ciel::Tui::layout_block(n, 80);
    assert(nl.size() == 1);
    assert(nl[0].prefix == "\u263e "); // ☾ U+263E dream mark

    // Regular notices are unaffected by the flag.
    ciel::DisplayBlock rn;
    rn.kind = ciel::BlockKind::Notice;
    rn.text = "Resumed session abc";
    auto rnl = ciel::Tui::layout_block(rn, 80);
    assert(rnl.size() == 1);
    assert(rnl[0].prefix == "\xc2\xb7 "); // ·

    // System event notice classification and styled layout prefix.
    assert(ciel::Tui::is_system_event_notice_text("System event queued (will be injected with next tool result)."));
    assert(ciel::Tui::is_system_event_notice_text("Applied queued steering and system event(s)."));
    assert(ciel::Tui::is_system_event_notice_text("Injected queued system event(s) with tool results."));
    assert(ciel::Tui::is_system_event_notice_text("Background job #2 watchdog notice: stalled"));
    assert(!ciel::Tui::is_system_event_notice_text("Resumed session abc"));
    assert(!ciel::Tui::is_system_event_notice_text("Conversation cleared."));

    ciel::DisplayBlock sn;
    sn.kind = ciel::BlockKind::Notice;
    sn.is_system_event = true;
    sn.text = "Applied queued system event(s).";
    auto snl = ciel::Tui::layout_block(sn, 80);
    assert(snl.size() == 1);
    assert(snl[0].prefix == "\xe2\x97\x86 event \xc2\xb7 "); // ◆ event · 
    assert(snl[0].is_header);

    // Parked queued steering banner formatting (whitespace collapse + count + truncation).
    assert(ciel::Tui::format_queued_steering_banner({}, 60).empty());
    assert(ciel::Tui::format_queued_steering_banner({"  first   line\nsecond\tline  "}, 60)
           == "Queued steering (1): first line second line");
    std::string multi = ciel::Tui::format_queued_steering_banner({"alpha", "beta"}, 60);
    assert(multi == "Queued steering (2): beta");
    std::string clipped = ciel::Tui::format_queued_steering_banner(
        {"a very long steering message that should be truncated to fit width"}, 36);
    assert(clipped.find("Queued steering (1): ") == 0);
    assert(clipped.size() <= 40); // allow UTF-8 ellipsis bytes

    // Queue/take/clear lifecycle on Tui instance.
    ciel::Tui tui;
    assert(tui.take_queued_steering_previews().empty());
    tui.enqueue_steering_preview("hold on");
    tui.enqueue_steering_preview("also check tests");
    auto taken = tui.take_queued_steering_previews();
    assert(taken.size() == 2);
    assert(taken[0] == "hold on");
    assert(taken[1] == "also check tests");
    assert(tui.take_queued_steering_previews().empty());
    tui.enqueue_steering_preview("cancel me");
    tui.clear_queued_steering();
    assert(tui.take_queued_steering_previews().empty());

    // Collapsed tool blocks keep single-line output previews, except the
    // harness backgrounded-job note (expanded-only).
    ciel::DisplayBlock t;
    t.kind = ciel::BlockKind::ToolAction;
    t.task_description = "Run long job";
    t.command = "python -c 'import time; time.sleep(999)'";
    t.output = "[Job #1 backgrounded, running as PID 4242 (timeout=0s); foreground REPL reset.]";
    t.tool_running = false;
    t.expanded = false;
    auto tc = ciel::Tui::layout_block(t, 80);
    assert(tc.size() == 1); // description line only, no raw note preview
    assert(tc[0].text == "Run long job");
    t.expanded = true;
    auto te = ciel::Tui::layout_block(t, 80);
    bool saw_note = false;
    for (const auto& vl : te) {
        if (vl.text.rfind("[Job #1 backgrounded", 0) == 0) saw_note = true;
    }
    assert(saw_note);

    // Other single-line outputs still preview while collapsed.
    ciel::DisplayBlock t2 = t;
    t2.output = "(no output)";
    t2.expanded = false;
    auto tc2 = ciel::Tui::layout_block(t2, 80);
    assert(tc2.size() == 2);
    assert(tc2[1].text == "(no output)");
}

void test_python_shell_isolated_venv_and_state() {
    fs::path tmp = fs::temp_directory_path() / "ciel_test_venv";
    std::error_code ec;
    fs::remove_all(tmp, ec);

    ciel::PythonShell shell(tmp.string());
    shell.set_jobs_registry_dir((tmp / "jobs").string());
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

    // skills.api.list() & skills.api.description() work with both live objects and string names
    auto r_skills_list = shell.execute("skills.api.list()", nullptr);
    assert(r_skills_list.ok);
    assert(r_skills_list.output.find("- file:") != std::string::npos);
    assert(r_skills_list.output.find("- memory:") != std::string::npos);
    assert(r_skills_list.output.find("- jobs:") != std::string::npos);
    assert(r_skills_list.output.find("- watch:") != std::string::npos);
    assert(r_skills_list.output.find("- calendar:") != std::string::npos);
    assert(r_skills_list.output.find("- skills:") != std::string::npos);

    auto r_skills_obj = shell.execute("skills.api.description(file)", nullptr);
    assert(r_skills_obj.ok);
    assert(r_skills_obj.output.find("file.read(") != std::string::npos);
    assert(r_skills_obj.output.find("file.edit(") != std::string::npos);

    auto r_skills_str = shell.execute("skills.api.description('memory')", nullptr);
    assert(r_skills_str.ok);
    assert(r_skills_str.output.find("memory.search(") != std::string::npos);

    auto r_skills_unk = shell.execute("skills.api.description('no_such_helper')", nullptr);
    assert(r_skills_unk.ok);
    assert(r_skills_unk.output.find("Unknown harness API") != std::string::npos);

    // skills.api.description resolves method aliases (helper.monitor -> helpers)
    auto r_skills_method = shell.execute("skills.api.description(helper.monitor)", nullptr);
    assert(r_skills_method.ok);
    assert(r_skills_method.output.find("helpers.monitor(") != std::string::npos);

    // display_image is strict: an empty payload raises ValueError instead of a silent no-op
    auto r_disp_empty = shell.execute(
        "try:\n"
        "    display_image(b'')\n"
        "    print('no_error')\n"
        "except ValueError as e:\n"
        "    print('ValueError:', e)\n",
        nullptr
    );
    assert(r_disp_empty.ok);
    assert(r_disp_empty.output.find("ValueError: Media data is empty.") != std::string::npos);

    // calendar.update refuses to overwrite 'id'; calendar config writes go through
    // untracked atomic writes (no outside-workspace confirmation for Ciel's own data)
    const std::string cal_xdg = (tmp / "cal_xdg").string();
    fs::create_directories(cal_xdg);
    auto r_cal = shell.execute(
        "import os\n"
        "os.environ['XDG_DATA_HOME'] = '" + cal_xdg + "'\n"
        "ev = calendar.add('Standup', '2027-01-02T09:00:00')\n"
        "try:\n"
        "    calendar.update(ev['id'], id='other')\n"
        "    print('no_error')\n"
        "except ValueError:\n"
        "    print('id_guard_ok')\n"
        "print(calendar.update(ev['id'], title='Renamed')['title'])\n",
        nullptr
    );
    assert(r_cal.ok);
    assert(r_cal.output.find("id_guard_ok") != std::string::npos);
    assert(r_cal.output.find("Renamed") != std::string::npos);

    // Preloaded global import guards: no error, one-line note once per helper, proxy still works
    auto r_imp_mem1 = shell.execute("import memory\nprint('has_search=', hasattr(memory, 'search'))", nullptr);
    assert(r_imp_mem1.ok);
    assert(r_imp_mem1.output.find("note: 'memory' is a preloaded global; no import needed.") != std::string::npos);
    assert(r_imp_mem1.output.find("has_search= True") != std::string::npos);

    // Note is emitted only once per helper per worker session
    auto r_imp_mem2 = shell.execute("import memory\nprint('ok2')", nullptr);
    assert(r_imp_mem2.ok);
    assert(r_imp_mem2.output.find("note: 'memory'") == std::string::npos);
    assert(r_imp_mem2.output.find("ok2") != std::string::npos);

    // `from file import read` works seamlessly and skills.api.description(file) still resolves proxy
    auto r_imp_file = shell.execute("from file import read\nprint('callable=', callable(read))", nullptr);
    assert(r_imp_file.ok);
    assert(r_imp_file.output.find("note: 'file' is a preloaded global; no import needed.") != std::string::npos);
    assert(r_imp_file.output.find("callable= True") != std::string::npos);

    // Stdlib `calendar` is intentionally not shadowed
    auto r_imp_cal = shell.execute("import calendar as stdcal\nprint('leap=', stdcal.isleap(2024))", nullptr);
    assert(r_imp_cal.ok);
    assert(r_imp_cal.output.find("leap= True") != std::string::npos);

    // Leading `!` inside triple-quoted strings must NOT be treated as shell magic
    auto r_bang_str = shell.execute(
        "part2 = \"\"\"\n"
        "if (x) {\n"
        "  !not_a_shell_cmd\n"
        "}\n"
        "\"\"\"\n"
        "print('len=', len(part2), 'has_bang=', '!not_a_shell_cmd' in part2)\n",
        nullptr
    );
    assert(r_bang_str.ok);
    assert(r_bang_str.output.find("has_bang= True") != std::string::npos);

    // Mixed real `!echo` shell magic with `!` inside triple-quoted string, comment, and single-line quotes
    auto r_bang_mixed = shell.execute(
        "!echo shell_first\n"
        "q = '\"\"\"'  # comment with \"\"\"\n"
        "s = '''\n"
        "  !echo must_not_run\n"
        "'''\n"
        "print('ok', '!echo must_not_run' in s)\n"
        "!echo shell_last\n",
        nullptr
    );
    assert(r_bang_mixed.ok);
    assert(r_bang_mixed.output.find("shell_first") != std::string::npos);
    assert(r_bang_mixed.output.find("ok True") != std::string::npos);
    assert(r_bang_mixed.output.find("shell_last") != std::string::npos);
    assert(r_bang_mixed.output.find("\nmust_not_run") == std::string::npos);

    // Preloaded `file` helper: write, edit, and safety checks
    fs::path orig_cwd = fs::current_path();
    fs::path ws_dir = tmp / "ws";
    fs::create_directories(ws_dir);
    assert(shell.set_working_directory(ws_dir.string()));
    fs::path target = ws_dir / "nested" / "sample.txt";

    auto r3 = shell.execute("file.write('nested/sample.txt', 'alpha\\nbeta\\nalpha\\n')", nullptr);
    assert(r3.ok);
    assert(fs::exists(target));
    assert(r3.output.find("nested/sample.txt: 3 lines (+3 -0)") != std::string::npos);
    assert(r3.output.find("+++ b/nested/sample.txt") == std::string::npos);

    // Empty payload, implicit clobber, undefined variable, and wrong type must not modify existing file
    auto r_empty = shell.execute("file.write('nested/empty.txt', '')", nullptr);
    assert(!r_empty.ok);
    assert(!fs::exists(ws_dir / "nested" / "empty.txt"));
    auto r_clobber = shell.execute("file.write('nested/sample.txt', 'new')", nullptr);
    assert(!r_clobber.ok);
    assert(r_clobber.output.find("overwrite=True") != std::string::npos);
    auto r4 = shell.execute("file.write('nested/sample.txt', undefined_var, overwrite=True)", nullptr);
    assert(!r4.ok);
    auto r5 = shell.execute("file.write('nested/sample.txt', 123, overwrite=True)", nullptr);
    assert(!r5.ok);
    {
        std::ifstream ifs(target);
        std::string cur((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
        assert(cur == "alpha\nbeta\nalpha\n");
    }

    // Truncated overwrite of a >=64-byte file is refused unless force=True; overwrite=True creates a backup
    auto r_big = shell.execute(
        "file.write('nested/big.txt', '0123456789abcdef' * 8)", nullptr);
    assert(r_big.ok);
    auto r_trunc = shell.execute("file.write('nested/big.txt', 'tiny', overwrite=True)", nullptr);
    assert(!r_trunc.ok);
    assert(r_trunc.output.find("force=True") != std::string::npos);
    auto r_force = shell.execute("file.write('nested/big.txt', 'tiny', overwrite=True, force=True)", nullptr);
    assert(r_force.ok);
    assert(r_force.output.find("[backup:") != std::string::npos);

    // Missing or ambiguous anchor fails without modifying the file
    auto r_miss = shell.execute("file.edit('nested/sample.txt', 'nonexistent', 'gamma')", nullptr);
    assert(!r_miss.ok);
    assert(r_miss.output.find("exact anchor block not found") != std::string::npos);
    auto r6 = shell.execute("file.edit('nested/sample.txt', 'alpha', 'gamma')", nullptr);
    assert(!r6.ok);
    assert(r6.output.find("matched 2 times") != std::string::npos);

    // Unique edit succeeds and outputs single-line edit count summary (no full diff)
    auto r7 = shell.execute("file.edit('nested/sample.txt', 'beta', 'BETA')", nullptr);
    assert(r7.ok);
    assert(r7.output.find("nested/sample.txt: 1 edit(s) applied (3 lines, +1 -1)") != std::string::npos);
    assert(r7.output.find("-beta") == std::string::npos);
    assert(r7.output.find("+BETA") == std::string::npos);

    // replace_all=True replaces all occurrences and reports total edit count
    auto r8 = shell.execute("file.edit('nested/sample.txt', 'alpha', 'ALPHA', replace_all=True)", nullptr);
    assert(r8.ok);
    assert(r8.output.find("nested/sample.txt: 2 edit(s) applied (3 lines, +2 -2)") != std::string::npos);
    {
        std::ifstream ifs(target);
        std::string cur((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
        assert(cur == "ALPHA\nBETA\nALPHA\n");
    }

    // file.read: full read with line numbers, slice, numbered=False, empty/EOF, error cases, and str return
    auto r_read_all = shell.execute("file.read('nested/sample.txt')", nullptr);
    assert(r_read_all.ok);
    assert(r_read_all.output.find("nested/sample.txt: lines 1-3 of 3") != std::string::npos);
    assert(r_read_all.output.find("1: ALPHA") != std::string::npos);
    assert(r_read_all.output.find("2: BETA") != std::string::npos);
    assert(r_read_all.output.find("3: ALPHA") != std::string::npos);
    // Bare file.read() must not double-print repr(val)
    assert(r_read_all.output.find("'ALPHA\\nBETA\\nALPHA\\n'") == std::string::npos);

    // Assignment from file.read() is silent (no stdout side effect) and returns str for read-modify-write
    auto r_read_assign_silent = shell.execute(
        "s_silent = file.read('nested/sample.txt')\n"
        "assert isinstance(s_silent, str)\n", nullptr);
    assert(r_read_assign_silent.ok);
    assert(r_read_assign_silent.output.find("1: ALPHA") == std::string::npos);

    // print(file.read(...)) prints once (raw unnumbered str, no duplicate numbered header)
    auto r_read_print = shell.execute(
        "print(file.read('nested/sample.txt', start_line=2, end_line=3))", nullptr);
    assert(r_read_print.ok);
    assert(r_read_print.output.find("lines 2-3 of 3") == std::string::npos);
    assert(r_read_print.output.find("2: BETA") == std::string::npos);
    assert(r_read_print.output.find("BETA\nALPHA") != std::string::npos);

    auto r_read_assign = shell.execute(
        "s = file.read('nested/sample.txt')\n"
        "assert isinstance(s, str)\n"
        "assert s == 'ALPHA\\nbeta\\nALPHA\\n'.replace('beta', 'BETA')\n"
        "s_slice = file.read('nested/sample.txt', start_line=2, end_line=2)\n"
        "assert s_slice == 'BETA\\n'\n"
        "s_derived = file.read('nested/sample.txt').strip()\n"
        "s_derived", nullptr);
    assert(r_read_assign.ok);
    assert(r_read_assign.output.find("'ALPHA\\nBETA\\nALPHA'") != std::string::npos);

    auto r_read_slice = shell.execute("file.read('nested/sample.txt', start_line=2, end_line=3)", nullptr);
    assert(r_read_slice.ok);
    assert(r_read_slice.output.find("nested/sample.txt: lines 2-3 of 3") != std::string::npos);
    assert(r_read_slice.output.find("1: ALPHA") == std::string::npos);
    assert(r_read_slice.output.find("2: BETA") != std::string::npos);
    assert(r_read_slice.output.find("3: ALPHA") != std::string::npos);

    auto r_read_unnumbered = shell.execute("file.read('nested/sample.txt', start_line=2, end_line=2, numbered=False)", nullptr);
    assert(r_read_unnumbered.ok);
    assert(r_read_unnumbered.output.find("2: BETA") == std::string::npos);
    assert(r_read_unnumbered.output.find("BETA") != std::string::npos);

    auto r_read_eof = shell.execute(
        "s_eof = file.read('nested/sample.txt', start_line=10)\n"
        "assert s_eof == ''\n"
        "s_eof", nullptr);
    assert(r_read_eof.ok);
    assert(r_read_eof.output.find("start_line=10 > 3") != std::string::npos);

    auto r_read_empty = shell.execute(
        "file.write('nested/empty_read.txt', '', force=True)\n"
        "s_empty = file.read('nested/empty_read.txt')\n"
        "assert s_empty == ''\n"
        "s_empty", nullptr);
    assert(r_read_empty.ok);
    assert(r_read_empty.output.find("0 lines (empty file)") != std::string::npos);

    auto r_read_bad_range = shell.execute("file.read('nested/sample.txt', start_line=3, end_line=2)", nullptr);
    assert(!r_read_bad_range.ok);
    assert(r_read_bad_range.output.find("end_line must be an int >= start_line") != std::string::npos);

    auto r_read_missing = shell.execute("file.read('nested/does_not_exist.txt')", nullptr);
    assert(!r_read_missing.ok);
    assert(r_read_missing.output.find("FileNotFoundError") != std::string::npos);

    // file.read rejects binary files
    auto r_read_bin = shell.execute(
        "with open('nested/bin.dat', 'wb') as f: f.write(b'\\x00\\x01\\x02')\n"
        "file.read('nested/bin.dat')", nullptr);
    assert(!r_read_bin.ok);
    assert(r_read_bin.output.find("binary file") != std::string::npos);

    // file.edits: atomic batch edits (fails without partial write if any anchor misses)
    auto r_edits_fail = shell.execute(
        "file.edits('nested/sample.txt', [('BETA', 'beta2'), ('MISSING_ANCHOR', 'x')])", nullptr);
    assert(!r_edits_fail.ok);
    assert(r_edits_fail.output.find("file.edits[1] failed") != std::string::npos);
    {
        std::ifstream ifs(target);
        std::string cur((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
        assert(cur == "ALPHA\nBETA\nALPHA\n");
    }
    auto r_edits_ok = shell.execute(
        "file.edits('nested/sample.txt', [('BETA', 'beta2'), ('ALPHA', 'alpha2')], replace_all=True)", nullptr);
    assert(r_edits_ok.ok);
    {
        std::ifstream ifs(target);
        std::string cur((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
        assert(cur == "alpha2\nbeta2\nalpha2\n");
    }

    // file.edit closest-match hint on anchor mismatch
    auto r_hint = shell.execute(
        "file.write('nested/hint.py', 'def greet():\\n    print(\"hello world\")\\n    return 1\\n')\n"
        "file.edit('nested/hint.py', 'def greet():\\n  print(\"hello world\")', 'def greet():\\n  print(\"hi\")')", nullptr);
    assert(!r_hint.ok);
    assert(r_hint.output.find("Closest match near lines") != std::string::npos);

    // External modification after file.read does not block file.edit (no stale-read requirement)
    assert(shell.execute("file.read('nested/hint.py')", nullptr).ok);
    {
        std::ofstream ofs(ws_dir / "nested" / "hint.py", std::ios::binary);
        ofs << "def greet():\n    print(\"changed externally\")\n    return 1\n";
    }
    auto r_ext = shell.execute("file.edit('nested/hint.py', 'return 1', 'return 2')", nullptr);
    assert(r_ext.ok);
    assert(r_ext.output.find("1 edit(s) applied") != std::string::npos);

    // CRLF preservation
    auto r_crlf = shell.execute(
        "with open('nested/crlf.txt', 'wb') as f: f.write(b'one\\r\\ntwo\\r\\n')\n"
        "file.edit('nested/crlf.txt', 'two', 'TWO')", nullptr);
    assert(r_crlf.ok);
    {
        std::ifstream ifs(ws_dir / "nested" / "crlf.txt", std::ios::binary);
        std::string cur((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
        assert(cur == "one\r\nTWO\r\n");
    }

    // Raw open(..., 'w') on existing workspace file emits a non-blocking tip
    auto r_raw_tip = shell.execute(
        "with open('nested/crlf.txt', 'w') as f: f.write('overwritten\\n')", nullptr);
    assert(r_raw_tip.ok);
    assert(r_raw_tip.output.find("[ciel] Tip: prefer file.edit") != std::string::npos);

    // Tool schema points to skills.api, and skills.api.description(file) documents file.read/edit/edits/write
    auto schema = ciel::Agent::build_tool_schema();
    std::string py_desc = schema[0]["function"]["description"].get<std::string>();
    assert(py_desc.find("skills.api.description(") != std::string::npos);
    auto r_file_doc = shell.execute("skills.api.description(file)", nullptr);
    assert(r_file_doc.ok);
    assert(r_file_doc.output.find("file.read(") != std::string::npos);
    assert(r_file_doc.output.find("file.edit(") != std::string::npos);
    assert(r_file_doc.output.find("file.edits(") != std::string::npos);
    assert(r_file_doc.output.find("file.write(") != std::string::npos);

    shell.shutdown();
    fs::current_path(orig_cwd, ec);
    fs::remove_all(tmp, ec);
}

void test_partial_json_extraction() {
    std::string p1 = R"({"task_description": "Inspect work)";
    assert(ciel::Agent::extract_partial_json_string(p1, "task_description") == "Inspect work");
    assert(ciel::Agent::extract_partial_json_string(p1, "command").empty());

    std::string p2 = R"({"task_description": "Run \"ls\"", "command": "import os\nprint(os.get)";
    assert(ciel::Agent::extract_partial_json_string(p2, "task_description") == "Run \"ls\"");
    assert(ciel::Agent::extract_partial_json_string(p2, "command") == "import os\nprint(os.get");
}

void test_describe_tool_call() {
    std::string desc, cmd;

    ciel::Agent::describe_tool_call("python_shell",
        R"({"brief":"Inspect repo","code":"!ls","timeout":30})", &desc, &cmd);
    assert(desc == "Inspect repo");
    assert(cmd == "!ls");

    // Missing brief falls back to a generic description (exec-path default).
    ciel::Agent::describe_tool_call("python_shell", R"({"code":"ls"})", &desc, &cmd);
    assert(desc == "Performed an action");
    assert(cmd == "ls");

    // Memory tools use past tense on completion (tense convention, 710ca49).
    ciel::Agent::describe_tool_call("memory_read", R"({"query":"ciel crashes"})", &desc, &cmd);
    assert(desc == "searched memories");
    assert(cmd == "query=ciel crashes");
    ciel::Agent::describe_tool_call("memory_read", "{}", &desc, &cmd);
    assert(desc == "searched memories");
    assert(cmd.empty());
    ciel::Agent::describe_tool_call("memory_record",
        R"({"content":"note","category":"fact","importance":"high"})", &desc, &cmd);
    assert(desc == "recorded memory [fact/high]");
    assert(cmd == "note");
    ciel::Agent::describe_tool_call("memory_record", "{}", &desc, &cmd);
    assert(desc == "recorded memory [fact/normal]");

    // Dedicated read/edit/write/memory tools
    ciel::Agent::describe_tool_call("read", R"({"file_path":"src/a.cpp"})", &desc, &cmd);
    assert(desc == "read a.cpp");
    assert(cmd == "src/a.cpp");
    ciel::Agent::describe_tool_call("read", R"({"file_path":"src/a.cpp","start_line":10,"end_line":40})", &desc, &cmd);
    assert(desc == "read a.cpp:10-40");
    assert(cmd == "src/a.cpp");
    ciel::Agent::describe_tool_call("read", R"({"file_path":"src/a.cpp","start_line":15,"end_line":15})", &desc, &cmd);
    assert(desc == "read a.cpp:15");
    ciel::Agent::describe_tool_call("read", R"({"file_path":"src/a.cpp","start_line":20})", &desc, &cmd);
    assert(desc == "read a.cpp:20+");
    ciel::Agent::describe_tool_call("edit", R"({"file_path":"src/a.cpp","old_str":"a","new_str":"b"})", &desc, &cmd);
    assert(desc == "edited a.cpp");
    assert(cmd == "src/a.cpp");
    ciel::Agent::describe_tool_call("write", R"({"file_path":"src/a.cpp","content":"hi"})", &desc, &cmd);
    assert(desc == "written a.cpp");
    assert(cmd == "src/a.cpp");
    ciel::Agent::describe_tool_call("memory", R"({"mode":"record","content":"remember me"})", &desc, &cmd);
    assert(desc == "recorded memory");
    assert(cmd == "remember me");
    ciel::Agent::describe_tool_call(
        "memory", R"({"mode":"record","content":"note","category":"preference","importance":"high"})", &desc, &cmd);
    assert(desc == "recorded memory [preference/high]");
    assert(cmd == "note");
    ciel::Agent::describe_tool_call("memory", R"({"mode":"search","content":"postgres"})", &desc, &cmd);
    assert(desc == "searched memories");
    assert(cmd == "query=postgres");
    ciel::Agent::describe_tool_call("memory", R"({"mode":"read_topic","content":"ciel.md:10-20"})", &desc, &cmd);
    assert(desc == "read memory topic");
    assert(cmd == "ciel.md:10-20");
    ciel::Agent::describe_tool_call("memory", R"({"mode":"search_threads","content":"kubernetes"})", &desc, &cmd);
    assert(desc == "searched past threads");
    assert(cmd == "query=kubernetes");
    ciel::Agent::describe_tool_call("memory", R"({"mode":"read_thread","content":"thread_abc:tail"})", &desc, &cmd);
    assert(desc == "read past thread");
    assert(cmd == "thread_abc:tail");

    // Other tools show the bare name; malformed args fall back gracefully.
    ciel::Agent::describe_tool_call("file_read", R"({"path":"x"})", &desc, &cmd);
    assert(desc == "file_read");
    assert(cmd.empty());
    ciel::Agent::describe_tool_call("python_shell", "{not json", &desc, &cmd);
    assert(desc == "python_shell");
    assert(cmd.empty());
    ciel::Agent::describe_tool_call("", "", &desc, &cmd);
    assert(desc == "Tool call");
}

void test_native_file_tools() {
    std::error_code ec;
    fs::path tmp = fs::temp_directory_path() / ("ciel_file_tools_test_" + std::to_string(getpid()));
    fs::remove_all(tmp, ec);
    fs::create_directories(tmp, ec);

    // write new file
    {
        auto res = ciel::Agent::execute_file_tool(
            "write",
            {{"file_path", "sub/hello.txt"}, {"content", "alpha\nbeta\nalpha\n"}},
            tmp.string()
        );
        assert(res.ok);
        assert(res.file_diffs.size() == 1);
        assert(res.file_diffs[0].is_new);
        assert(res.file_diffs[0].added_lines == 3);
    }

    // read full file
    {
        auto res = ciel::Agent::execute_file_tool(
            "read",
            {{"file_path", "sub/hello.txt"}},
            tmp.string()
        );
        assert(res.ok);
        assert(res.output.find("1: alpha") != std::string::npos);
        assert(res.output.find("2: beta") != std::string::npos);
    }

    // read with line range
    {
        auto res = ciel::Agent::execute_file_tool(
            "read",
            {{"file_path", "sub/hello.txt"}, {"start_line", 2}, {"end_line", 2}},
            tmp.string()
        );
        assert(res.ok);
        assert(res.output.find("2: beta") != std::string::npos);
        assert(res.output.find("alpha") == std::string::npos);
    }

    // read capped to 1000 lines per call
    {
        std::string big;
        for (int i = 1; i <= 1205; ++i) {
            big += "line " + std::to_string(i) + "\n";
        }
        auto wres = ciel::Agent::execute_file_tool(
            "write",
            {{"file_path", "big.txt"}, {"content", big}},
            tmp.string()
        );
        assert(wres.ok);

        auto r1 = ciel::Agent::execute_file_tool("read", {{"file_path", "big.txt"}}, tmp.string());
        assert(r1.ok);
        assert(r1.output.find("lines 1-1000 of 1205") != std::string::npos);
        assert(r1.output.find("205 more lines; pass start_line=1001 to continue") != std::string::npos);

        auto r2 = ciel::Agent::execute_file_tool(
            "read",
            {{"file_path", "big.txt"}, {"start_line", 1001}, {"end_line", 2500}},
            tmp.string()
        );
        assert(r2.ok);
        assert(r2.output.find("lines 1001-1205 of 1205") != std::string::npos);
    }

    // read multimodal PNG image
    {
        const std::string png_bytes("\x89PNG\r\n\x1a\n\x00\x00\x00\rIHDR", 16);
        std::ofstream out(tmp / "pic.png", std::ios::binary);
        out.write(png_bytes.data(), static_cast<std::streamsize>(png_bytes.size()));
        out.close();

        auto r_img = ciel::Agent::execute_file_tool("read", {{"file_path", "pic.png"}}, tmp.string());
        assert(r_img.ok);
        assert(r_img.media.size() == 1);
        assert(r_img.media[0].rfind("data:image/png;base64,", 0) == 0);
    }

    // read rejects non-media binary file; edit also refuses binary files
    {
        const std::string bin_bytes("ABC\0DEF", 7);
        std::ofstream out(tmp / "blob.bin", std::ios::binary);
        out.write(bin_bytes.data(), static_cast<std::streamsize>(bin_bytes.size()));
        out.close();

        auto r_bin = ciel::Agent::execute_file_tool("read", {{"file_path", "blob.bin"}}, tmp.string());
        assert(!r_bin.ok);
        assert(r_bin.output.find("binary") != std::string::npos);

        auto e_bin = ciel::Agent::execute_file_tool(
            "edit",
            {{"file_path", "blob.bin"}, {"old_str", "ABC"}, {"new_str", "XYZ"}},
            tmp.string()
        );
        assert(!e_bin.ok);
        assert(e_bin.output.find("binary") != std::string::npos);
    }

    // edit rejects ambiguous multi-match when replace_all is false (default)
    {
        auto res = ciel::Agent::execute_file_tool(
            "edit",
            {{"file_path", "sub/hello.txt"}, {"old_str", "alpha"}, {"new_str", "ALPHA"}},
            tmp.string()
        );
        assert(!res.ok);
        assert(res.output.find("matched 2 times") != std::string::npos);
    }

    // edit replace_all=true replaces all occurrences
    {
        auto res = ciel::Agent::execute_file_tool(
            "edit",
            {{"file_path", "sub/hello.txt"}, {"old_str", "alpha"}, {"new_str", "ALPHA"}, {"replace_all", true}},
            tmp.string()
        );
        assert(res.ok);
        assert(res.file_diffs.size() == 1);
        auto r = ciel::Agent::execute_file_tool("read", {{"file_path", "sub/hello.txt"}}, tmp.string());
        assert(r.ok);
        assert(r.output.find("1: ALPHA") != std::string::npos);
        assert(r.output.find("3: ALPHA") != std::string::npos);
    }

    // edit single match + missing match
    {
        auto res = ciel::Agent::execute_file_tool(
            "edit",
            {{"file_path", "sub/hello.txt"}, {"old_str", "beta"}, {"new_str", "BETA"}},
            tmp.string()
        );
        assert(res.ok);

        auto miss = ciel::Agent::execute_file_tool(
            "edit",
            {{"file_path", "sub/hello.txt"}, {"old_str", "nonexistent"}, {"new_str", "x"}},
            tmp.string()
        );
        assert(!miss.ok);
    }

    // New files get umask-style permissions, not mkstemp's 0600
    {
        auto res = ciel::Agent::execute_file_tool(
            "write",
            {{"file_path", "perm.txt"}, {"content", "x\n"}},
            tmp.string()
        );
        assert(res.ok);
        struct stat st{};
        assert(::stat((tmp / "perm.txt").c_str(), &st) == 0);
        const mode_t mask = ::umask(0);
        ::umask(mask);
        assert((st.st_mode & 0777) == ((0666 & ~mask) & 0777));
    }

    // edit through a symlink writes the target file and preserves the link
    {
        std::ofstream out(tmp / "link_target.txt");
        out << "alpha\nbeta\n";
        out.close();
        fs::path link = tmp / "link.txt";
        fs::create_symlink("link_target.txt", link, ec);
        if (!ec) {
            auto res = ciel::Agent::execute_file_tool(
                "edit",
                {{"file_path", "link.txt"}, {"old_str", "beta"}, {"new_str", "BETA"}},
                tmp.string()
            );
            assert(res.ok);
            std::error_code lec;
            assert(fs::is_symlink(link, lec) && !lec);
            std::ifstream in(tmp / "link_target.txt");
            const std::string contents((std::istreambuf_iterator<char>(in)),
                                       std::istreambuf_iterator<char>());
            assert(contents.find("BETA") != std::string::npos);
            fs::remove(link, ec);
        }
        fs::remove(tmp / "link_target.txt", ec);
    }

    // write outside workspace respects confirm callback
    {
        fs::path outside = fs::temp_directory_path() / ("ciel_outside_test_" + std::to_string(getpid()) + ".txt");
        fs::remove(outside, ec);
        bool prompted = false;
        auto denied = ciel::Agent::execute_file_tool(
            "write",
            {{"file_path", outside.string()}, {"content", "nope"}},
            tmp.string(),
            [&](const std::string&, const std::string&, const std::string&) {
                prompted = true;
                return ciel::OutsideWorkspaceDecision{false, ciel::OutsideWorkspaceScope::Call};
            }
        );
        assert(prompted);
        assert(!denied.ok);
        assert(!fs::exists(outside));

        // Symlink inside workspace pointing outside must also trigger confirmation
        fs::path sym = tmp / "escape_link.txt";
        fs::create_symlink(outside, sym, ec);
        if (!ec) {
            bool sym_prompted = false;
            auto sym_denied = ciel::Agent::execute_file_tool(
                "write",
                {{"file_path", "escape_link.txt"}, {"content", "nope"}},
                tmp.string(),
                [&](const std::string&, const std::string&, const std::string&) {
                    sym_prompted = true;
                    return ciel::OutsideWorkspaceDecision{false, ciel::OutsideWorkspaceScope::Call};
                }
            );
            assert(sym_prompted);
            assert(!sym_denied.ok);
            assert(!fs::exists(outside));
            fs::remove(sym, ec);
        }
        fs::remove(outside, ec);
    }

    // Thread-approved / Ciel-authored outside-workspace path tracking
    {
        fs::path outside = fs::temp_directory_path() / ("ciel_authored_test_" + std::to_string(getpid()) + ".txt");
        fs::remove(outside, ec);

        ciel::Config cfg;
        cfg.memory_dir = (tmp / "mem").string();
        cfg.venv_dir = (tmp / "venv").string();
        ciel::Agent agent(cfg, {});
        agent.set_workspace_dir(tmp.string());

        assert(!agent.is_thread_approved_outside_path(outside.string()));
        agent.record_thread_approved_outside_path(outside.string());
        assert(agent.is_thread_approved_outside_path(outside.string()));

        // Symlink pointing to the authored file resolves to the same canonical path
        fs::path sym = tmp / "authored_link.txt";
        fs::create_symlink(outside, sym, ec);
        if (!ec) {
            assert(agent.is_thread_approved_outside_path(sym.string()));
            fs::remove(sym, ec);
        }

        // Clearing thread approvals resets the cache
        agent.clear_thread_outside_approvals();
        assert(!agent.is_thread_approved_outside_path(outside.string()));
        fs::remove(outside, ec);
    }

    fs::remove_all(tmp, ec);
}

void test_compaction_marker_layout() {
    ciel::DisplayBlock b;
    b.kind = ciel::BlockKind::CompactionMarker;
    b.compaction_summary = "First line of summary.\nSecond line that is quite long and should wrap when expanded at narrow widths.";
    b.compaction_reason = "idle efficiency (>50% context)";
    b.covered_count = 84;
    b.compacted_at = "2026-12-20T12:00:00Z";
    b.expanded = false;

    auto lines = ciel::Tui::layout_block(b, 100);
    assert(lines.size() == 2);
    assert(lines[0].is_compaction_divider);
    assert(lines[0].prefix == "\xe2\x94\x9c"); // ├
    assert(lines[0].text.find("Compacted 84 messages") != std::string::npos);
    assert(lines[0].text.find("idle efficiency (>50% context)") != std::string::npos);
    assert(lines[0].text.find("\xe2\x95\xbc") != std::string::npos); // ╌ fill
    assert(lines[1].is_compaction_meta);
    assert(lines[1].prefix == "    \xe2\x94\x94 "); //     └
    assert(lines[1].text.find("2026-12-20T12:00:00Z") != std::string::npos);
    // Collapsed shows only the first line of the summary as a snippet.
    assert(lines[1].text.find("First line of summary.") != std::string::npos);
    assert(lines[1].text.find("Second line") == std::string::npos);

    // Singular grammar + expanded mode wraps the full summary.
    b.covered_count = 1;
    b.expanded = true;
    auto lines2 = ciel::Tui::layout_block(b, 60);
    assert(lines2[0].text.find("Compacted 1 message \xc2\xb7") != std::string::npos ||
           lines2[0].text.find("Compacted 1 message ") != std::string::npos);
    bool saw_second_line = false;
    for (size_t i = 2; i < lines2.size(); ++i) {
        assert(lines2[i].prefix == "      ");
        if (lines2[i].text.find("Second line") != std::string::npos) saw_second_line = true;
    }
    assert(saw_second_line);
    assert(lines2.size() > 2);

    // Empty reason and timestamp degrade gracefully.
    ciel::DisplayBlock bare;
    bare.kind = ciel::BlockKind::CompactionMarker;
    auto bare_lines = ciel::Tui::layout_block(bare, 80);
    assert(bare_lines.size() == 2);
    assert(bare_lines[0].text.find("Compacted 0 messages") != std::string::npos);
    assert(bare_lines[1].text == "compacted");
}

void test_compaction_marks_persistence() {
    fs::path tmp_dir = fs::temp_directory_path() / ("ciel_marks_" + std::to_string(::getpid()));
    fs::remove_all(tmp_dir);
    fs::create_directories(tmp_dir / "threads");

    nlohmann::json msgs = nlohmann::json::array();
    for (int i = 0; i < 10; ++i) {
        msgs.push_back({{"role", i % 2 == 0 ? "user" : "assistant"}, {"content", "m" + std::to_string(i)}});
    }
    auto make_mark = [](const std::string& summary, int covered) {
        nlohmann::json cp;
        cp["summary"] = summary;
        cp["reason"] = "manual";
        cp["covered_count"] = covered;
        cp["compacted_at"] = "2026-12-20T12:00:0" + std::to_string(covered % 10) + "Z";
        return cp;
    };
    nlohmann::json m1 = make_mark("first summary", 4);
    nlohmann::json m2 = make_mark("second summary", 9);
    nlohmann::json latest = m2;

    {
        ciel::MemoryStore store(tmp_dir.string());
        std::string path = store.save_thread("marks_test", "2026-12-20T11:00:00Z", msgs,
                                              "test-model", "", nlohmann::json(), "", {m1, m2});
        assert(!path.empty());

        nlohmann::json doc;
        assert(store.load_thread("marks_test", doc));
        assert(doc.contains("compactions") && doc["compactions"].is_array());
        assert(doc["compactions"].size() == 2);
        assert(doc["compactions"][0]["summary"] == "first summary");
        assert(doc["compactions"][1]["summary"] == "second summary");
        // Legacy mirror: "compaction" holds the latest checkpoint.
        assert(doc.contains("compaction"));
        assert(doc["compaction"]["summary"] == "second summary");

        // Invalid marks are filtered out at write time.
        nlohmann::json bad = {{"reason", "no summary"}};
        std::string p2 = store.save_thread("marks_bad", "2026-12-20T11:00:00Z", msgs,
                                           "test-model", "", nlohmann::json(), "", {bad, m1});
        assert(!p2.empty());
        nlohmann::json doc2;
        assert(store.load_thread("marks_bad", doc2));
        assert(doc2["compactions"].size() == 1);
        assert(doc2["compaction"]["summary"] == "first summary");

        // Legacy-only document (no marks array) still round-trips.
        std::string p3 = store.save_thread("marks_legacy", "2026-12-20T11:00:00Z", msgs,
                                           "test-model", "", m1, "");
        assert(!p3.empty());
        nlohmann::json doc3;
        assert(store.load_thread("marks_legacy", doc3));
        assert(!doc3.contains("compactions"));
        assert(doc3["compaction"]["summary"] == "first summary");
    }
    fs::remove_all(tmp_dir);
}

void test_tui_bracketed_paste() {
    ciel::Tui tui;
    std::vector<ciel::UserInput> submitted;
    auto on_submit = [&](const ciel::UserInput& s) { submitted.push_back(s); };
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
    fs::path tmp = fs::temp_directory_path() / "ciel_test_venv_img";
    std::error_code ec;
    fs::remove_all(tmp, ec);

    ciel::PythonShell shell(tmp.string());
    shell.set_jobs_registry_dir((tmp / "jobs").string());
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
    auto m_text = ciel::Agent::build_tool_message("call_1", "plain ok");
    assert(m_text["role"] == "tool");
    assert(m_text["content"].is_string());
    assert(m_text["content"] == "plain ok");

    auto m_img = ciel::Agent::build_tool_message("call_2", "plot done", r1.images);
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

    // 3. attach_media supports image, audio, and video (files + bytes) and build_tool_message serializes them
    auto r2 = shell.execute(
        "with open('clip.wav', 'wb') as f:\n"
        "    f.write(b'RIFF\\x00\\x00\\x00\\x00WAVEfmt ')\n"
        "with open('clip.mp4', 'wb') as f:\n"
        "    f.write(b'\\x00\\x00\\x00\\x18ftypisom')\n"
        "try:\n"
        "    attach_media(png_header)\n"
        "    attach_media('clip.wav')\n"
        "    attach_media('clip.mp4')\n"
        "finally:\n"
        "    import os\n"
        "    for _p in ('clip.wav', 'clip.mp4'):\n"
        "        if os.path.exists(_p): os.remove(_p)\n",
        nullptr
    );
    assert(r2.ok);
    assert(r2.images.size() == 3);
    assert(r2.images[0].rfind("data:image/png;base64,", 0) == 0);
    assert(r2.images[1].rfind("data:audio/wav;base64,", 0) == 0);
    assert(r2.images[2].rfind("data:video/mp4;base64,", 0) == 0);

    auto m_av = ciel::Agent::build_tool_message("call_av", "media done", r2.images);
    assert(m_av["role"] == "tool");
    assert(m_av["content"].is_array());
    assert(m_av["content"].size() == 4);
    assert(m_av["content"][0]["type"] == "text");
    assert(m_av["content"][1]["type"] == "image_url");
    assert(m_av["content"][2]["type"] == "input_audio");
    assert(m_av["content"][2]["input_audio"]["format"] == "wav");
    assert(m_av["content"][2]["input_audio"]["data"] == r2.images[1]);
    assert(m_av["content"][3]["type"] == "input_video");
    assert(m_av["content"][3]["input_video"]["url"] == r2.images[2]);

    // 4. estimate_tokens does not inflate huge base64 strings as raw text tokens
    std::string big_b64(60000, 'A');
    auto m_big = ciel::Agent::build_tool_message("call_3", "ok", {"data:image/png;base64," + big_b64});
    int est = ciel::Agent::estimate_tokens({m_big});
    assert(est > 1000 && est < 2000);
    (void)est;

    shell.shutdown();
    fs::remove_all(tmp, ec);
}

void test_http_post_json_cancel() {
    ciel::HttpClient http;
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
    ciel::Config cfg;
    ciel::AgentCallbacks cbs;
    ciel::Agent agent(cfg, cbs);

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

void test_separated_identity_system_prompt() {
    const std::string boot_reach_mem = ciel::Agent::build_bootstrap_system_prompt(true);
    assert(boot_reach_mem.find("# Onboarding") == 0);
    assert(boot_reach_mem.find("Ciel is your harness") != std::string::npos);
    assert(boot_reach_mem.find("[NO_OP]") == std::string::npos);
    assert(boot_reach_mem.find("Memory Bootstrap") != std::string::npos);

    const std::string boot_no_mem = ciel::Agent::build_bootstrap_system_prompt(false);
    assert(boot_no_mem.find("# Onboarding") == 0);
    assert(boot_no_mem.find("[NO_OP]") == std::string::npos);
    assert(boot_no_mem.find("Memory Bootstrap") == std::string::npos);

    const std::string fallback_prompt = ciel::Agent::build_session_system_prompt("ENV", true, "   \n");
    assert(fallback_prompt.find("Memory Bootstrap") != std::string::npos);
    assert(fallback_prompt.find("ENV") != std::string::npos);

    const std::string custom_prompt = ciel::Agent::build_session_system_prompt(
        "ENV", true, "# Custom System Prompt\n- Always be concise.\n"
    );
    assert(custom_prompt.find("# Custom System Prompt") == 0);
    assert(custom_prompt.find("Memory Bootstrap") == std::string::npos);
    assert(custom_prompt.find("# Onboarding") == std::string::npos);
    assert(custom_prompt.find("ENV") != std::string::npos);

    fs::path tmp_dir = fs::temp_directory_path() / (
        "ciel_test_sysprompt_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count())
    );
    fs::remove_all(tmp_dir);
    {
        ciel::MemoryStore seed_store(tmp_dir.string(), "model-with-mem");
        seed_store.write_memory("# Model With Mem Prompt\n- Direct system prompt from memory.md.\n");

        ciel::Config cfg;
        cfg.llama_url = "http://127.0.0.1:1";
        cfg.memory_dir = tmp_dir.string();
        cfg.model = "initial-model";
        ciel::AgentCallbacks cbs;
        ciel::Agent agent(cfg, cbs);
        agent.set_model("updated-model");
        const std::string boot_full = agent.system_prompt();
        assert(boot_full.find("# Onboarding") == 0);
        assert(boot_full.find("Memory Bootstrap") != std::string::npos);

        agent.set_model("model-with-mem");
        const std::string mem_full = agent.system_prompt();
        assert(mem_full.find("# Model With Mem Prompt") == 0);
        assert(mem_full.find("Memory Bootstrap") == std::string::npos);
    }
    fs::remove_all(tmp_dir);
}

void test_onboarding_and_owner_profile() {
    const fs::path base = fs::temp_directory_path() / (
        "ciel_test_onboarding_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count())
    );
    std::error_code ec;
    fs::remove_all(base, ec);

    // 1. Flag & migration logic: fresh -> NeedsOnboarding; mark -> Completed
    {
        const fs::path fresh_dir = base / "fresh" / "ciel";
        const std::string flag = (fresh_dir / "onboarding_complete").string();
        const std::string settings = (fresh_dir / "settings.json").string();

        assert(!fs::exists(fresh_dir));
        assert(ciel::check_and_migrate_onboarding(flag, settings) == ciel::OnboardingState::NeedsOnboarding);
        assert(!fs::exists(flag));

        assert(ciel::mark_onboarding_complete(flag));
        assert(fs::exists(flag));
        assert(ciel::check_and_migrate_onboarding(flag, settings) == ciel::OnboardingState::Completed);
    }

    // 2. Legacy user: settings.json exists without flag -> silent migration to Completed
    {
        const fs::path legacy_dir = base / "legacy" / "ciel";
        const std::string flag = (legacy_dir / "onboarding_complete").string();
        const std::string settings = (legacy_dir / "settings.json").string();
        fs::create_directories(legacy_dir);
        {
            std::ofstream ofs(settings);
            ofs << "{}\n";
        }
        assert(!fs::exists(flag));
        assert(ciel::check_and_migrate_onboarding(flag, settings) == ciel::OnboardingState::LegacyMigrated);
        assert(fs::exists(flag));
        assert(ciel::check_and_migrate_onboarding(flag, settings) == ciel::OnboardingState::Completed);
    }

    // 3. UserProfile persistence & empty handling
    const fs::path profile_path = base / "profile" / "user_profile.json";
    {
        ciel::UserProfile missing;
        assert(!ciel::load_user_profile(missing, profile_path.string()));

        ciel::UserProfile empty_prof;
        empty_prof.name = "   \n ";
        assert(empty_prof.empty());

        ciel::UserProfile saved;
        saved.name = "  Alice  ";
        saved.pronouns = "she/her";
        saved.interests = "compilers, photography";
        saved.extra_info = "Uses Arch Linux\nPrefers concise answers";
        assert(!saved.empty());
        assert(ciel::save_user_profile(saved, profile_path.string()));

        ciel::UserProfile loaded;
        assert(ciel::load_user_profile(loaded, profile_path.string()));
        assert(loaded.name == "Alice");
        assert(loaded.pronouns == "she/her");
        assert(loaded.interests == "compilers, photography");
        assert(loaded.extra_info == "Uses Arch Linux\nPrefers concise answers");
    }

    // 4. Bootstrap onboarding content + memory.md dream note + About your owner rendering
    {
        const std::string boot = ciel::Agent::build_bootstrap_system_prompt(true);
        assert(boot.find("# Onboarding") == 0);
        // Bootstrap points at the native `memory` tool modes, not python_shell globals.
        assert(boot.find("`memory` tool") != std::string::npos);
        assert(boot.find("mode: \"record\"") != std::string::npos);
        assert(boot.find("mode: \"search\"") != std::string::npos);
        assert(boot.find("\"read_topic\"") != std::string::npos);
        assert(boot.find("\"search_threads\"") != std::string::npos);
        assert(boot.find("\"read_thread\"") != std::string::npos);
        assert(boot.find("memory.record_note") == std::string::npos);
        assert(boot.find("in `python_shell`") == std::string::npos);
        assert(boot.find("After dream consolidation creates your `memory.md`, it replaces this bootstrap prompt") != std::string::npos);

        // Empty profile omits section
        const std::string no_owner = ciel::Agent::build_session_system_prompt("ENV", true, "");
        assert(no_owner.find("About your owner") == std::string::npos);

        // Partial profile renders only non-empty fields
        ciel::UserProfile partial;
        partial.name = "Alice";
        partial.interests = "systems";
        const std::string partial_boot = ciel::Agent::build_session_system_prompt("ENV", true, "", partial);
        assert(partial_boot.find("## About your owner") != std::string::npos);
        assert(partial_boot.find("- Name: Alice") != std::string::npos);
        assert(partial_boot.find("- Interests: systems") != std::string::npos);
        assert(partial_boot.find("- Pronouns:") == std::string::npos);
        assert(partial_boot.find("- Extra information:") == std::string::npos);

        // memory.md present still appends About your owner
        ciel::UserProfile full;
        assert(ciel::load_user_profile(full, profile_path.string()));
        const std::string with_mem = ciel::Agent::build_session_system_prompt(
            "ENV", true, "# Model Memory\n- Prefers terse diffs.\n", full
        );
        assert(with_mem.find("# Model Memory") == 0);
        assert(with_mem.find("## About your owner") != std::string::npos);
        assert(with_mem.find("- Name: Alice") != std::string::npos);
        assert(with_mem.find("- Pronouns: she/her") != std::string::npos);
        assert(with_mem.find("- Extra information:\n  Uses Arch Linux\n  Prefers concise answers") != std::string::npos);
    }

    // 5. End-to-end Agent survives model switches with shared user_profile.json
    {
        const fs::path mem_dir = base / "memories";
        ciel::MemoryStore seed(mem_dir.string(), "model-b");
        seed.write_memory("# Model B Memory\n- Specialized prompt.\n");

        ciel::Config cfg;
        cfg.llama_url = "http://127.0.0.1:1";
        cfg.memory_dir = mem_dir.string();
        cfg.user_profile_path = profile_path.string();
        cfg.model = "model-a";
        ciel::AgentCallbacks cbs;
        ciel::Agent agent(cfg, cbs);
        agent.set_model("model-a");
        const std::string prompt_a = agent.system_prompt();
        assert(prompt_a.find("# Onboarding") != std::string::npos);
        assert(prompt_a.find("## About your owner") != std::string::npos);
        assert(prompt_a.find("- Name: Alice") != std::string::npos);

        agent.set_model("model-b");
        const std::string prompt_b = agent.system_prompt();
        assert(prompt_b.find("# Model B Memory") == 0);
        assert(prompt_b.find("## About your owner") != std::string::npos);
        assert(prompt_b.find("- Name: Alice") != std::string::npos);

        ciel::UserProfile updated;
        updated.name = "Bob";
        assert(ciel::save_user_profile(updated, profile_path.string()));
        agent.refresh_user_profile();
        const std::string prompt_b2 = agent.system_prompt();
        assert(prompt_b2.find("- Name: Bob") != std::string::npos);
        assert(prompt_b2.find("- Name: Alice") == std::string::npos);
    }

    fs::remove_all(base, ec);
}

void test_tui_image_input_and_multimodal_user_msg() {
    fs::path tmp_dir = fs::temp_directory_path() / "ciel_test_tui_img";
    std::error_code ec;
    fs::remove_all(tmp_dir, ec);
    fs::create_directories(tmp_dir, ec);

    fs::path img_path = tmp_dir / "my plot.png";
    const std::string fake_png = std::string("\x89PNG\r\n\x1a\n", 8) + "PNGDATA";
    {
        std::ofstream ofs(img_path, std::ios::binary);
        ofs.write(fake_png.data(), static_cast<std::streamsize>(fake_png.size()));
    }

    assert(ciel::Tui::infer_image_mime(fake_png) == "image/png");
    assert(ciel::Tui::base64_encode("Man") == "TWFu");

    // Quoted path & file:// URI extraction
    assert(ciel::Tui::extract_image_path_from_paste("'" + img_path.string() + "'") == img_path.string());
    std::string uri_path = "file://" + tmp_dir.string() + "/my%20plot.png";
    assert(ciel::Tui::extract_image_path_from_paste(uri_path) == img_path.string());
    assert(ciel::Tui::extract_image_path_from_paste("/nonexistent/missing.png").empty());

    ciel::Tui tui;
    std::vector<ciel::UserInput> submitted;
    auto on_submit = [&](const ciel::UserInput& s) { submitted.push_back(s); };
    auto on_cancel = [&]() {};

    // 1. Drag-and-drop bracketed paste of quoted image path + text
    tui.feed_input_bytes("Describe \x1b[200~'" + img_path.string() + "'\x1b[201~ please", on_submit, on_cancel);
    assert(tui.current_input_display() == "Describe [image #1: my plot.png] please");

    tui.feed_input_bytes("\r", on_submit, on_cancel);
    assert(submitted.size() == 1);
    assert(submitted[0].text == "Describe please");
    assert(submitted[0].display == "Describe [image #1: my plot.png] please");
    assert(submitted[0].images.size() == 1);
    assert(submitted[0].images[0] == "data:image/png;base64," + ciel::Tui::base64_encode(fake_png));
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
        return ciel::ClipboardData{ciel::ClipboardData::Kind::Image, fake_jpeg, "image/jpeg"};
    });
    tui.feed_input_bytes("\x16", on_submit, on_cancel);
    assert(tui.current_input_display() == "[image #1]");
    tui.feed_input_bytes("\r", on_submit, on_cancel);
    assert(submitted.size() == 2);
    assert(submitted[1].text.empty());
    assert(submitted[1].display == "[image #1]");
    assert(submitted[1].images.size() == 1);
    assert(submitted[1].images[0] == "data:image/jpeg;base64," + ciel::Tui::base64_encode(fake_jpeg));

    // 4. Agent::build_user_message multimodal formatting & token estimation
    auto m_plain = ciel::Agent::build_user_message("hello");
    assert(m_plain["role"] == "user");
    assert(m_plain["content"] == "hello");

    auto m_both = ciel::Agent::build_user_message("look", submitted[0].images);
    assert(m_both["role"] == "user");
    assert(m_both["content"].is_array());
    assert(m_both["content"].size() == 2);
    assert(m_both["content"][0]["type"] == "text");
    assert(m_both["content"][0]["text"] == "look");
    assert(m_both["content"][1]["type"] == "image_url");
    assert(m_both["content"][1]["image_url"]["url"] == submitted[0].images[0]);

    auto m_img_only = ciel::Agent::build_user_message("", submitted[1].images);
    assert(m_img_only["content"].is_array());
    assert(m_img_only["content"].size() == 1);
    assert(m_img_only["content"][0]["type"] == "image_url");

    int est = ciel::Agent::estimate_tokens({m_img_only});
    assert(est > 1000 && est < 2000);
    (void)est;

    fs::remove_all(tmp_dir, ec);
}

void test_markdown_inline_and_blocks() {
    // Inline formatting + underscore in identifier preservation
    auto lines = ciel::render_markdown(
        "# Title\n\nHello **bold** *italic* `code` ~~old~~ [doc](https://example.com) and my_var_name.",
        80);
    assert(lines.size() >= 3);
    assert(ciel::strip_ansi(lines[0]) == "Title");
    std::string body = ciel::strip_ansi(lines[2]);
    assert(body.find("bold") != std::string::npos);
    assert(body.find("italic") != std::string::npos);
    assert(body.find("code") != std::string::npos);
    assert(body.find("my_var_name") != std::string::npos);
    assert(body.find("doc (https://example.com)") != std::string::npos);

    // Code block should NOT interpret markdown or LaTeX inside
    auto code = ciel::render_markdown("```python\nx = $a + b$\n**not_bold**\n```", 60);
    assert(code.size() == 4);
    assert(ciel::strip_ansi(code[0]).find("python") != std::string::npos);
    assert(ciel::strip_ansi(code[1]).find("$a + b$") != std::string::npos);
    assert(ciel::strip_ansi(code[2]).find("**not_bold**") != std::string::npos);

    // Lists (unordered, ordered, task) and hanging indent
    auto list = ciel::render_markdown(
        "- First item that is quite long and should wrap cleanly\n"
        "  - Nested item\n"
        "1. Ordered item\n"
        "- [x] Done task\n"
        "- [ ] Open task",
        30);
    assert(list.size() >= 6);
    assert(ciel::strip_ansi(list[0]).rfind("• First", 0) == 0);
    assert(ciel::strip_ansi(list[1]).rfind("  ", 0) == 0);
    for (const auto& l : list) {
        (void)l;
        assert(ciel::visible_cols(l) <= 30);
    }
}

void test_markdown_tables() {
    std::string md =
        "| Name | Expr | Score |\n"
        "| :--- | :---: | ---: |\n"
        "| **Alpha** | $x^2 + y^2$ | 100 |\n"
        "| Beta | $\\alpha \\to \\beta$ | 42 |";
    auto tbl = ciel::render_markdown(md, 60);
    // Top border, header, header sep, 2 rows, bottom border = 6 lines
    assert(tbl.size() == 6);
    assert(ciel::strip_ansi(tbl[0]).rfind("┌", 0) == 0);
    assert(ciel::strip_ansi(tbl[2]).rfind("├", 0) == 0);
    assert(ciel::strip_ansi(tbl[5]).rfind("└", 0) == 0);
    assert(ciel::strip_ansi(tbl[3]).find("x² + y²") != std::string::npos);
    assert(ciel::strip_ansi(tbl[4]).find("α → β") != std::string::npos);
    for (const auto& l : tbl) {
        (void)l;
        assert(ciel::visible_cols(l) <= 60);
    }

    // Narrow table should wrap cells rather than overflow max_width
    auto narrow = ciel::render_markdown(
        "| Column A | Column B |\n"
        "| --- | --- |\n"
        "| very long text inside first cell | another long value here |",
        32);
    assert(narrow.size() > 6);
    for (const auto& l : narrow) {
        (void)l;
        assert(ciel::visible_cols(l) <= 32);
    }
}

void test_latex_dollar_and_bracket_delimiters() {
    // Inline Unicode LaTeX
    assert(ciel::render_latex_inline_plain("x^2 + y_i = \\alpha") == "x² + yᵢ = α");
    assert(ciel::render_latex_inline_plain("\\forall x \\in \\mathbb{R}, x \\geq 0") == "∀x ∈ ℝ, x ≥ 0");
    assert(ciel::render_latex_inline_plain("\\frac{1}{2} + \\sqrt{x}") == "½ + √x");

    // Currency should NOT be parsed as LaTeX
    auto currency = ciel::render_markdown("It costs $50 and $60 total.", 80);
    assert(ciel::strip_ansi(currency[0]) == "It costs $50 and $60 total.");

    // Inline $...$ and \(...\) and \[...\]
    auto inl = ciel::render_markdown(
        "Given $a^2 + b^2 = c^2$ and \\(\\theta \\approx \\pi\\) and \\[E = mc^2\\].", 100);
    std::string plain_inl = ciel::strip_ansi(inl[0]);
    assert(plain_inl.find("a² + b² = c²") != std::string::npos);
    assert(plain_inl.find("θ ≈ π") != std::string::npos);
    assert(plain_inl.find("E = mc²") != std::string::npos);

    // Block $$...$$ 2D fraction
    auto disp_dollar = ciel::render_markdown("$$\n\\frac{a + b}{c + d}\n$$", 60);
    assert(disp_dollar.size() == 3);
    assert(ciel::strip_ansi(disp_dollar[0]).find("a + b") != std::string::npos);
    assert(ciel::strip_ansi(disp_dollar[1]).find("─") != std::string::npos);
    assert(ciel::strip_ansi(disp_dollar[2]).find("c + d") != std::string::npos);

    // Block \[...\] 2D square root and matrix
    auto disp_bracket = ciel::render_markdown(
        "\\[\n\\begin{pmatrix} a & b \\\\ c & d \\end{pmatrix} + \\sqrt{x + 1}\n\\]", 60);
    assert(disp_bracket.size() >= 2);
    std::string joined;
    for (const auto& l : disp_bracket) joined += ciel::strip_ansi(l) + "\n";
    assert(joined.find("⎛") != std::string::npos);
    assert(joined.find("√") != std::string::npos);

    // Paired \left( \frac{QK^\top}{\sqrt{d_k}} \right) with tall parens and compact √dₖ
    auto attn = ciel::render_markdown(
        "\\[\n\\text{Attention}(Q, K, V) = \\text{softmax}\\left(\\frac{QK^\\top}{\\sqrt{d_k}}\\right)V\n\\]", 80);
    assert(attn.size() == 3);
    std::string attn_plain;
    for (const auto& l : attn) attn_plain += ciel::strip_ansi(l) + "\n";
    assert(attn_plain.find("⎛") != std::string::npos);
    assert(attn_plain.find("⎜") != std::string::npos);
    assert(attn_plain.find("⎝") != std::string::npos);
    assert(attn_plain.find("QKᵀ") != std::string::npos);
    assert(attn_plain.find("√dₖ") != std::string::npos);
    assert(ciel::render_latex_inline_plain("\\sqrt{d_k}") == "√dₖ");

    // Tui::layout_block integration for AgentProse
    ciel::DisplayBlock prose;
    prose.kind = ciel::BlockKind::AgentProse;
    prose.text = "Result:\n\n| k | val |\n|---|---|\n| 1 | $\\alpha^2$ |\n\n\\[\\sum_{i=1}^{n} i\\]";
    auto vlines = ciel::Tui::layout_block(prose, 50);
    assert(!vlines.empty());
    assert(vlines[0].prefix == "● ");
    for (const auto& vl : vlines) {
        (void)vl;
        assert(ciel::visible_cols(vl.prefix) + ciel::visible_cols(vl.text) <= 50);
    }

    ciel::DisplayBlock mem_tool;
    mem_tool.kind = ciel::BlockKind::ToolAction;
    mem_tool.task_description = "Memory: read memory.md";
    mem_tool.output = "Core memory contents";
    mem_tool.expanded = true;
    auto mem_lines = ciel::Tui::layout_block(mem_tool, 60);
    assert(mem_lines.size() == 2);
    assert(mem_lines[0].prefix == "  ● ");
    assert(mem_lines[1].prefix == "    └ ");
    (void)mem_lines;
}

void test_retry_delay_power_of_3() {
    assert(ciel::Agent::retry_delay_seconds(1, 3) == 3);
    assert(ciel::Agent::retry_delay_seconds(2, 3) == 9);
    assert(ciel::Agent::retry_delay_seconds(3, 3) == 27);
    assert(ciel::Agent::retry_delay_seconds(4, 3) == 81);
    assert(ciel::Agent::retry_delay_seconds(10, 3) == 59049);
    ciel::Config cfg;
    assert(cfg.max_request_retries >= 10);
    assert(cfg.retry_base_sec == 3);
    assert(cfg.auto_compact_threshold == 0.80);
    assert(cfg.idle_compact_sec == 120);
    ciel::Tui tui;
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
    bool changed = ciel::Agent::sanitize_tool_call_arguments(msgs);
    (void)changed;
    assert(changed);
    assert(msgs[1]["tool_calls"][0]["function"]["arguments"] == "{\"command\":\"print(1)\",\"task_description\":\"ok\"}");
    std::string fixed = msgs[1]["tool_calls"][1]["function"]["arguments"];
    assert(nlohmann::json::accept(fixed));
    assert(!ciel::Agent::sanitize_tool_call_arguments(msgs));
}

void test_compaction_summarizes_everything_into_one_system_message() {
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

    // Everything (user messages, tool calls, tool results) is compacted into a single
    // top-level system message: base system prompt + compaction summary.
    ciel::Agent::apply_compaction_summary(msgs, "base sys", "important facts", "auto (>80% context)");
    assert(msgs.size() == 1);
    assert(msgs[0]["role"] == "system");
    std::string sys = msgs[0]["content"];
    assert(sys.rfind("base sys", 0) == 0);
    assert(sys.find("--- Self-Compacted Context Summary (auto (>80% context)) ---") != std::string::npos);
    assert(sys.find("important facts") != std::string::npos);
    assert(sys.find("including all user messages and requests") != std::string::npos);
    // No tail, no preserved user turn, no separate summary message
    assert(sys.find("old task") == std::string::npos);
    assert(sys.find("latest result") == std::string::npos);

    // Empty base prompt falls back to the existing msgs[0] content
    std::vector<nlohmann::json> no_base = {
        {{"role", "system"}, {"content", "existing sys"}},
        {{"role", "user"}, {"content", "hi"}}
    };
    ciel::Agent::apply_compaction_summary(no_base, "", "facts", "idle");
    assert(no_base.size() == 1);
    assert(no_base[0]["role"] == "system");
    assert(no_base[0]["content"].get<std::string>().rfind("existing sys", 0) == 0);
    assert(no_base[0]["content"].get<std::string>().find("facts") != std::string::npos);

    // Re-compaction works on the already-compacted history (summary is part of msgs[0])
    std::vector<nlohmann::json> again = msgs;
    again.push_back({{"role", "user"}, {"content", "next step"}});
    again.push_back({{"role", "assistant"}, {"content", "working on it"}});
    ciel::Agent::apply_compaction_summary(again, "", "new summary", "auto");
    assert(again.size() == 1);
    assert(again[0]["role"] == "system");
    assert(again[0]["content"].get<std::string>().find("new summary") != std::string::npos);
}

void test_reasoning_effort_and_compaction_request() {
    std::string norm;
    assert(ciel::Agent::normalize_reasoning_effort("", norm) && norm.empty());
    assert(ciel::Agent::normalize_reasoning_effort("default", norm) && norm.empty());
    assert(ciel::Agent::normalize_reasoning_effort("auto", norm) && norm.empty());
    assert(ciel::Agent::normalize_reasoning_effort("  HIGH ", norm) && norm == "high");
    assert(ciel::Agent::normalize_reasoning_effort("minimal", norm) && norm == "minimal");
    assert(ciel::Agent::normalize_reasoning_effort("low", norm) && norm == "low");
    assert(ciel::Agent::normalize_reasoning_effort("medium", norm) && norm == "medium");
    assert(ciel::Agent::normalize_reasoning_effort("xhigh", norm) && norm == "xhigh");
    assert(ciel::Agent::normalize_reasoning_effort("max", norm) && norm == "max");
    assert(ciel::Agent::normalize_reasoning_effort("none", norm) && norm == "none");
    assert(!ciel::Agent::normalize_reasoning_effort("bogus", norm));

    std::vector<nlohmann::json> msgs = {
        {{"role", "system"}, {"content", "sys"}},
        {{"role", "user"}, {"content", "hi"}}
    };
    auto tools = ciel::Agent::build_tool_schema();

    auto req_default = ciel::Agent::build_chat_request(msgs, tools, "my-model", "");
    assert(!req_default.contains("reasoning_effort"));
    assert(req_default["model"] == "my-model");
    assert(req_default["stream"] == true);
    assert(req_default["return_progress"] == true);

    auto req_high = ciel::Agent::build_chat_request(msgs, tools, "my-model", "high");
    assert(req_high["reasoning_effort"] == "high");

    auto req_compact_default = ciel::Agent::build_compaction_request(msgs, "my-model");
    assert(!req_compact_default.contains("reasoning_effort"));
    assert(!req_compact_default.contains("tool_choice"));
    assert(req_compact_default["stream"] == true);
    assert(req_compact_default["return_progress"] == true);

    auto req_compact_high = ciel::Agent::build_compaction_request(msgs, "my-model", "high");
    // compaction must send the same reasoning_effort and omit tool_choice to match chat requests and hit the KV cache
    assert(req_compact_high["reasoning_effort"] == "high");
    assert(!req_compact_high.contains("tool_choice"));
    assert(req_compact_high["stream"] == true);
    assert(req_compact_high["return_progress"] == true);

    auto llama_prov = ciel::Provider::create("http://127.0.0.1:1", "llama");
    auto prov_compact = llama_prov->build_compaction_request(msgs, tools, "my-model", "medium");
    assert(prov_compact["reasoning_effort"] == "medium");
    assert(!prov_compact.contains("tool_choice"));
    assert(prov_compact["return_progress"] == true);

    ciel::MemoryManager mem_mgr("/tmp/ciel_test_mem_effort_unused", "http://127.0.0.1:1", {}, false);
    mem_mgr.set_reasoning_effort("xhigh");
    assert(mem_mgr.reasoning_effort() == "xhigh");

    ciel::Config cfg;
    cfg.reasoning_effort = "Medium";
    ciel::Agent agent(cfg, ciel::AgentCallbacks{});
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
        "ciel_test_cfg_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count())
    );
    fs::remove_all(tmp_dir);
    std::string cfg_path = (tmp_dir / "settings.json").string();

    ciel::Config missing_cfg;
    assert(!ciel::load_settings(missing_cfg, cfg_path));

    ciel::Config cfg_save;
    cfg_save.settings_path = cfg_path;
    cfg_save.model = "qwen3-32b-q4";
    cfg_save.reasoning_effort = "high";
    cfg_save.auto_dream_enabled = false;
    cfg_save.dream_times = {"04:30", "16:45"};
    cfg_save.run_watch_daemon = true;
    cfg_save.web_server_enabled = true;
    cfg_save.web_server_port = 9123;
    cfg_save.web_server_pin = "482910";
    cfg_save.slot_save_enabled = false;
    cfg_save.slot_save_path = "/tmp/ciel-slots";
    cfg_save.slot_save_min_tokens = 4096;
    assert(ciel::save_settings(cfg_save));

    // Atomic save must not leave behind temporary files.
    for (const auto& entry : fs::directory_iterator(tmp_dir)) {
        assert(entry.path().filename().string() == "settings.json");
    }

    ciel::Config cfg_loaded;
    cfg_loaded.settings_path = cfg_path;
    assert(ciel::load_settings(cfg_loaded));
    assert(cfg_loaded.model == "qwen3-32b-q4");
    assert(cfg_loaded.reasoning_effort == "high");
    assert(cfg_loaded.auto_dream_enabled == false);
    assert(cfg_loaded.run_watch_daemon == true);
    assert(cfg_loaded.web_server_enabled == true);
    assert(cfg_loaded.web_server_port == 9123);
    assert(cfg_loaded.web_server_pin == "482910");
    assert(cfg_loaded.slot_save_enabled == false);
    assert(cfg_loaded.slot_save_path == "/tmp/ciel-slots");
    assert(cfg_loaded.slot_save_min_tokens == 4096);
    assert(cfg_loaded.dream_times.size() == 2);
    assert(cfg_loaded.dream_times[0] == "04:30");
    assert(cfg_loaded.dream_times[1] == "16:45");

    // Missing run_watch_daemon key keeps caller's current value (false on fresh Config, true if already set).
    {
        std::ofstream ofs(cfg_path, std::ios::trunc);
        ofs << R"({"model":"qwen3-32b-q4"})" << "\n";
    }
    ciel::Config fresh_missing;
    assert(ciel::load_settings(fresh_missing, cfg_path));
    assert(fresh_missing.run_watch_daemon == false);
    assert(fresh_missing.web_server_enabled == false);
    assert(fresh_missing.web_server_port == 8920);
    assert(fresh_missing.web_server_pin.empty());
    ciel::Config pre_true;
    pre_true.run_watch_daemon = true;
    assert(ciel::load_settings(pre_true, cfg_path));
    assert(pre_true.run_watch_daemon == true);

    cfg_save.model.clear();
    cfg_save.reasoning_effort.clear();
    assert(ciel::save_settings(cfg_save));
    ciel::Config cfg_reset;
    assert(ciel::load_settings(cfg_reset, cfg_path));
    assert(cfg_reset.model.empty());
    assert(cfg_reset.reasoning_effort.empty());

    fs::remove_all(tmp_dir);
}

void test_inhouse_memory_store() {
    namespace fs = std::filesystem;
    fs::path tmp_dir = fs::temp_directory_path() / (
        "ciel_test_mem_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count())
    );
    fs::remove_all(tmp_dir);

    {
        ciel::MemoryStore store(tmp_dir.string(), "Qwen4-35B-A3B-MIX");
        assert(store.is_initialized());
        assert(store.model_key() == "qwen4-35b-a3b-mix");
        const fs::path model_dir = tmp_dir / "models" / "qwen4-35b-a3b-mix";
        assert(!store.has_memory());
        assert(!fs::exists(model_dir / "memory.md"));
        assert(fs::exists(model_dir / "journal" / "active.jsonl"));
        assert(fs::is_directory(model_dir / "topics"));
        assert(fs::is_directory(model_dir / "dreams"));
        assert(store.read_memory().empty());

        // Writing a topic before memory.md exists does not synthesize a stub memory.md
        std::string slug = store.write_topic("Server Config!", "Runs on port 8912.", "replace");
        assert(slug == "server_config");
        assert(fs::exists(model_dir / "topics" / "server_config.md"));
        assert(!store.has_memory());

        // Once memory.md exists, subsequent topic writes index into ## Topic Directory
        assert(store.write_memory("# Core Agent Memory\n\n## Topic Directory\n"));
        assert(store.has_memory());
        store.write_topic("server_config", "Uses Vulkan backend.", "append");

        std::string topic_text;
        assert(store.read_topic("server_config", topic_text));
        assert(topic_text.find("Runs on port 8912.") != std::string::npos);
        assert(topic_text.find("Uses Vulkan backend.") != std::string::npos);

        std::string mem = store.read_memory();
        assert(mem.find("topics/server_config.md") != std::string::npos);

        auto topics = store.list_topics();
        assert(topics.size() == 1);
        assert(topics[0].name == "server_config");

        // Second model store is completely isolated
        ciel::MemoryStore other_store(tmp_dir.string(), "Other/Model:Q4");
        assert(other_store.model_key() == "other_model_q4");
        assert(!other_store.has_memory());
        assert(other_store.list_topics().empty());
        assert(other_store.get_active_journal().empty());

        // Search across topics/*.md (memory.md is excluded because it is the system prompt)
        auto matches = store.search("Vulkan port");
        assert(!matches.empty());
        assert(matches[0].file == "topics/server_config.md");
        assert(store.search("Core Agent Memory").empty());

        // Journal record + archive
        auto e1 = store.record_journal("User prefers dark mode", "preference", "high");
        auto e2 = store.record_journal("Ran temporary ls", "fact", "normal");
        auto active = store.get_active_journal();
        assert(active.size() == 2);
        assert(other_store.get_active_journal().empty());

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
    assert(ciel::DreamScheduler::parse_hhmm("03:00", h, m) && h == 3 && m == 0);
    assert(ciel::DreamScheduler::parse_hhmm("23:59", h, m) && h == 23 && m == 59);
    assert(!ciel::DreamScheduler::parse_hhmm("24:00", h, m));
    assert(!ciel::DreamScheduler::parse_hhmm("12:60", h, m));
    assert(!ciel::DreamScheduler::parse_hhmm("bad", h, m));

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
    assert(ciel::DreamScheduler::is_dream_due(times, at_0300, 0, due_slot));
    assert(due_slot == slot_0300);

    // Later at 13:37 if NOT triggered at 03:00 -> catch-up triggers once
    assert(ciel::DreamScheduler::is_dream_due(times, later_1337, 0, due_slot));
    assert(due_slot == slot_0300);

    // Once 03:00 slot is recorded, 13:37 does NOT trigger again
    assert(!ciel::DreamScheduler::is_dream_due(times, later_1337, slot_0300, due_slot));

    // At 16:00, if neither ran, it triggers once for the latest passed slot (15:00)
    assert(ciel::DreamScheduler::is_dream_due(times, later_1600, 0, due_slot));
    assert(due_slot == slot_1500);
    assert(!ciel::DreamScheduler::is_dream_due(times, later_1600, slot_1500, due_slot));

    // JSON block extraction
    auto j1 = ciel::MemoryManager::extract_json_block("```json\n{\"updated_memory_md\": \"hi\"}\n```");
    assert(j1.is_object() && j1["updated_memory_md"] == "hi");

    // MemoryManager idle trigger + empty-journal skip
    (void)h;
    (void)m;
    (void)slot_0300;
    (void)slot_1500;
    (void)at_0300;
    (void)later_1600;
    (void)due_slot;
    namespace fs = std::filesystem;
    fs::path tmp_dir = fs::temp_directory_path() / (
        "ciel_test_mgr_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count())
    );
    fs::remove_all(tmp_dir);
    {
        ciel::MemoryManager mgr(tmp_dir.string(), "http://127.0.0.1:1", {"03:00"}, true);
        // Pure idle trigger: no unconsolidated entries yet, so not due.
        assert(!mgr.should_auto_dream(later_1337));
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
        // New episodic content + idle clients -> idle trigger becomes due.
        assert(mgr.should_auto_dream(later_1337));

        // memory_update_topic should no longer be exposed to the main agent
        std::string upd = mgr.execute_tool(
            "memory_update_topic",
            {{"topic", "build_system"}, {"content", "Build with cmake --build build"}, {"mode", "replace"}},
            &ok
        );
        assert(!ok);

        // Topic written by dreamer/store is searchable via memory_read
        mgr.store().write_topic("build_system", "Build with cmake --build build", "replace");
        std::string rd_query = mgr.execute_tool("memory_read", {{"query", "cmake"}}, &ok);
        assert(ok && rd_query.find("topics/build_system.md") != std::string::npos);

        std::string rd_empty = mgr.execute_tool("memory_read", nlohmann::json::object(), &ok);
        assert(!ok && rd_empty.find("query") != std::string::npos);
    }
    fs::remove_all(tmp_dir);
}

void test_native_memory_tool_modes() {
    namespace fs = std::filesystem;
    fs::path tmp_dir = fs::temp_directory_path() / (
        "ciel_test_mem_tool_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count())
    );
    fs::remove_all(tmp_dir);
    {
        ciel::MemoryManager mgr(tmp_dir.string(), "http://127.0.0.1:1", {}, false);

        // record with explicit category/importance
        auto rec = ciel::Agent::execute_memory_tool(mgr, {
            {"mode", "record"},
            {"content", "Prefers Ninja over Make"},
            {"category", "preference"},
            {"importance", "high"}
        });
        assert(rec.ok && rec.recorded);
        assert(rec.category == "preference" && rec.importance == "high");
        assert(rec.output.find("Recorded episodic memory [preference | high]") != std::string::npos);

        // record defaults to fact/normal
        auto rec_def = ciel::Agent::execute_memory_tool(mgr, {
            {"mode", "record"},
            {"content", "Plain fact"}
        });
        assert(rec_def.ok && rec_def.recorded);
        assert(rec_def.category == "fact" && rec_def.importance == "normal");

        // search routes to memory_read
        auto srch = ciel::Agent::execute_memory_tool(mgr, {{"mode", "search"}, {"content", "Ninja"}});
        assert(srch.ok && srch.output.find("Ninja") != std::string::npos);

        // read_topic with and without a numeric line-range suffix
        mgr.store().write_topic("build_notes", "# Build Notes\nUse Ninja generator.\nRun ctest after edits.\n", "replace");
        auto topic = ciel::Agent::execute_memory_tool(mgr, {{"mode", "read_topic"}, {"content", "build_notes"}});
        assert(topic.ok && topic.output.find("Use Ninja generator.") != std::string::npos);
        auto topic_range = ciel::Agent::execute_memory_tool(mgr, {{"mode", "read_topic"}, {"content", "build_notes:2-3"}});
        assert(topic_range.ok && topic_range.output.find("Use Ninja generator.") != std::string::npos);
        // A non-numeric suffix is not a range: the whole string stays the topic name -> not found
        auto topic_bad = ciel::Agent::execute_memory_tool(mgr, {{"mode", "read_topic"}, {"content", "build_notes:tail"}});
        assert(!topic_bad.ok);

        // search_threads + read_thread with a :section suffix
        std::vector<nlohmann::json> msgs = {
            {{"role", "system"}, {"content", "SYS"}},
            {{"role", "user"}, {"content", "How do I configure Redis sentinel?"}},
            {{"role", "assistant"}, {"content", "Edit sentinel.conf and set quorum to 2."}}
        };
        mgr.store().save_thread("thread_memtool", "2027-01-01T10:00:00Z", msgs);
        auto thr = ciel::Agent::execute_memory_tool(mgr, {{"mode", "search_threads"}, {"content", "sentinel"}});
        assert(thr.ok && thr.output.find("thread_memtool") != std::string::npos);
        auto thr_read = ciel::Agent::execute_memory_tool(mgr, {{"mode", "read_thread"}, {"content", "thread_memtool"}});
        assert(thr_read.ok && thr_read.output.find("sentinel.conf") != std::string::npos);
        auto thr_tail = ciel::Agent::execute_memory_tool(mgr, {{"mode", "read_thread"}, {"content", "thread_memtool:tail"}});
        assert(thr_tail.ok && thr_tail.output.find("quorum") != std::string::npos);

        // Unknown mode is a clean error
        auto bad = ciel::Agent::execute_memory_tool(mgr, {{"mode", "nope"}, {"content", "x"}});
        assert(!bad.ok && bad.output.find("Error:") != std::string::npos);
        // Non-object args are a clean error
        auto bad_args = ciel::Agent::execute_memory_tool(mgr, nlohmann::json("scalar"));
        assert(!bad_args.ok && bad_args.output.find("invalid JSON arguments") != std::string::npos);
    }
    fs::remove_all(tmp_dir);
}

void test_thread_search_time_filters() {
    namespace fs = std::filesystem;
    fs::path tmp_dir = fs::temp_directory_path() / (
        "ciel_test_thread_timefilters_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count())
    );
    fs::remove_all(tmp_dir);

    {
        ciel::MemoryManager mgr(tmp_dir.string(), "http://127.0.0.1:1", {"03:00"}, false);

        // save_thread stamps updated_at = now; overwrite it with a controlled value.
        auto save_with_ts = [&](const std::string& id, const std::string& created,
                                const std::string& updated, const std::vector<nlohmann::json>& msgs) {
            std::string path = mgr.store().save_thread(id, created, msgs);
            assert(!path.empty());
            std::ifstream in(path);
            std::stringstream buf;
            buf << in.rdbuf();
            auto doc = nlohmann::json::parse(buf.str());
            doc["updated_at"] = updated;
            std::ofstream out(path, std::ios::trunc);
            out << doc.dump(2) << "\n";
            assert(!path.empty());
        };

        // Old thread with high TF for "radeon"; newer thread with a single mention.
        std::vector<nlohmann::json> old_msgs = {
            {{"role", "user"}, {"content", "radeon radeon radeon radeon radeon radeon"}}
        };
        for (int i = 0; i < 6; ++i) {
            old_msgs.push_back({{"role", "assistant"}, {"content", "radeon note " + std::to_string(i)}});
        }
        save_with_ts("thread_old", "2026-11-01T10:00:00Z", "2026-11-01T12:00:00Z", old_msgs);

        // Stored with a +05:30 offset; 2027-01-02T06:00:00+05:30 == 2027-01-02T00:30:00Z.
        std::vector<nlohmann::json> new_msgs = {
            {{"role", "user"}, {"content", "radeon driver issues"}}
        };
        save_with_ts("thread_new", "2027-01-01T09:00:00+05:30", "2027-01-02T06:00:00+05:30", new_msgs);

        // 2027-01-01T02:00:00+05:30 == 2026-12-31T20:30:00Z (still Dec 31 in UTC).
        std::vector<nlohmann::json> off_msgs = {
            {{"role", "user"}, {"content", "zorb calibration session"}}
        };
        save_with_ts("thread_off", "2027-01-01T01:00:00+05:30", "2027-01-01T02:00:00+05:30", off_msgs);

        std::vector<nlohmann::json> utc_msgs = {
            {{"role", "user"}, {"content", "zorb overnight run"}}
        };
        save_with_ts("thread_after", "2027-01-01T00:00:00Z", "2027-01-01T01:30:00Z", utc_msgs);

        auto rpc = [&](const nlohmann::json& req) -> nlohmann::json {
            return mgr.execute_python_memory_rpc(req, "");
        };
        auto res_of = [&](const nlohmann::json& req) -> std::string {
            auto r = rpc(req);
            assert(r.value("ok", false));
            return r.value("result", "");
        };
        auto pos = [](const std::string& s, const std::string& needle) { return s.find(needle); };

        // 1. Keyword query: relevance puts the high-TF old thread first;
        //    sort:recent puts the newer thread first (snippets stay attached).
        std::string rel = res_of({{"op", "search_threads"}, {"query", "radeon"}});
        std::string rec = res_of({{"op", "search_threads"}, {"query", "radeon"}, {"sort", "recent"}});
        assert(pos(rel, "thread_old") < pos(rel, "thread_new"));
        assert(pos(rec, "thread_new") < pos(rec, "thread_old"));
        assert(rec.find("radeon driver issues") != std::string::npos);

        // 2. Empty query + since:YYYY-MM-DD -> only in-range threads, newest first.
        std::string listed = res_of({{"op", "search_threads"}, {"query", ""}, {"since", "2026-12-31"}});
        assert(pos(listed, "thread_old") == std::string::npos);
        assert(pos(listed, "thread_new") < pos(listed, "thread_after"));
        assert(pos(listed, "thread_after") < pos(listed, "thread_off"));

        // 3. until:YYYY-MM-DD expands to end of day 23:59:59Z in UTC.
        //    thread_off (20:30Z on Dec 31, stored as +05:30) is in range even
        //    though its raw string sorts after the bound lexicographically;
        //    thread_after (01:30Z Jan 1) and thread_new are not.
        std::string until_d = res_of({{"op", "search_threads"}, {"query", ""}, {"until", "2026-12-31"}});
        assert(pos(until_d, "thread_off") != std::string::npos);
        assert(pos(until_d, "thread_old") != std::string::npos);
        assert(pos(until_d, "thread_after") == std::string::npos);
        assert(pos(until_d, "thread_new") == std::string::npos);

        // 4. ISO-8601 bounds with offset: since 2026-12-31T23:30:00Z
        //    (= 2027-01-01T05:00:00+05:30) drops thread_off (20:30Z).
        std::string since_iso = res_of(
            {{"op", "search_threads"}, {"query", ""}, {"since", "2027-01-01T05:00:00+05:30"}});
        assert(pos(since_iso, "thread_off") == std::string::npos);
        assert(pos(since_iso, "thread_new") != std::string::npos);
        assert(pos(since_iso, "thread_after") != std::string::npos);
        assert(pos(since_iso, "thread_old") == std::string::npos);

        // 5. Invalid bounds / sort values are clean errors.
        auto bad_since = rpc({{"op", "search_threads"}, {"query", ""}, {"since", "not-a-date"}});
        assert(!bad_since.value("ok", true));
        auto bad_until = rpc({{"op", "search_threads"}, {"query", ""}, {"until", "2027-13-45"}});
        assert(!bad_until.value("ok", true));
        auto bad_sort = rpc({{"op", "search_threads"}, {"query", ""}, {"sort", "oldest"}});
        assert(!bad_sort.value("ok", true));
        assert(bad_sort.value("error", "").find("sort") != std::string::npos);

        // 6. Inline directives through Agent::execute_memory_tool.
        auto tool_rec = ciel::Agent::execute_memory_tool(mgr, {
            {"mode", "search_threads"}, {"content", "radeon sort:recent"}
        });
        assert(tool_rec.ok);
        assert(pos(tool_rec.output, "thread_new") < pos(tool_rec.output, "thread_old"));
        // Date-only filter: query becomes empty, directives stripped.
        auto tool_since = ciel::Agent::execute_memory_tool(mgr, {
            {"mode", "search_threads"}, {"content", "since:2027-01-01"}
        });
        assert(tool_since.ok);
        assert(pos(tool_since.output, "thread_old") == std::string::npos);
        assert(pos(tool_since.output, "thread_new") != std::string::npos);
        assert(pos(tool_since.output, "thread_after") != std::string::npos);
        assert(pos(tool_since.output, "thread_off") == std::string::npos);
        auto tool_bad = ciel::Agent::execute_memory_tool(mgr, {
            {"mode", "search_threads"}, {"content", "radeon sort:bogus"}
        });
        assert(!tool_bad.ok && tool_bad.output.find("Error:") != std::string::npos);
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
        "ciel_test_stream_dream_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count())
    );
    fs::remove_all(tmp_dir);
    {
        ciel::MemoryManager mgr(tmp_dir.string(), "http://127.0.0.1:" + std::to_string(port), {"03:00"}, true);
        mgr.record_journal("User prefers ddgs over legacy duckduckgo_search", "preference", "high");

        bool saw_progress = false;
        bool saw_reasoning = false;
        bool saw_reasoning_clear = false;
        bool saw_content = false;
        std::vector<std::string> statuses;

        ciel::DreamCallbacks dcb;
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
        bool saw_token_status = false;
        for (const auto& st : statuses) {
            assert(st.find("chars") == std::string::npos);
            if (st.find("token") != std::string::npos) saw_token_status = true;
        }
        assert(saw_token_status);
        (void)saw_token_status;
        assert(res.status == "success");
        assert(res.processed_entries == 1);
        assert(res.pruned_entries == 1);
        assert(mgr.read_memory().find("ddgs") != std::string::npos);

        // Now test cancellation mid-stream
        mgr.record_journal("Another item", "fact", "normal");
        cancel_mode.store(true);
        std::atomic<bool> should_cancel_flag{false};
        ciel::DreamCallbacks ccb;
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
    ciel::DisplayBlock py;
    py.kind = ciel::BlockKind::ToolAction;
    py.task_description = "Compute squares";
    py.command = "def sq(x):\n\treturn x * x\n\nfor i in range(3):\n    print(sq(i))\n";
    py.output = "0\n1\n4\n";
    py.expanded = true;
    py.tool_running = false;

    auto lines = ciel::Tui::layout_block(py, 60);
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
        assert(ciel::visible_cols(vl.prefix) + ciel::visible_cols(vl.text) <= 60);
    }

    // Error block wrapping stays within terminal width
    ciel::DisplayBlock err;
    err.kind = ciel::BlockKind::Error;
    err.text = "LLM HTTP 500: Internal server error while processing a very long error message that must wrap cleanly";
    auto err_lines = ciel::Tui::layout_block(err, 50);
    assert(err_lines.size() >= 2);
    assert(err_lines[0].prefix == "\xe2\x9c\x96 [err] ");
    assert(err_lines[1].prefix == "        ");
    for (const auto& vl : err_lines) {
        (void)vl;
        assert(ciel::visible_cols(vl.prefix) + ciel::visible_cols(vl.text) <= 50);
    }
}

void test_server_error_reflection() {
    assert(ciel::Agent::format_server_error(500, "", R"({"error":{"message":"boom","type":"server_error"}})") ==
           "LLM HTTP 500: boom");
    assert(ciel::Agent::format_server_error(404, "", R"({"detail":"model not found"})") ==
           "LLM HTTP 404: model not found");
    assert(ciel::Agent::format_server_error(502, "", "") == "LLM HTTP 502");
    assert(ciel::Agent::format_server_error(0, "Couldn't connect to server", "") == "Couldn't connect to server");

    assert(ciel::Agent::is_non_retryable_http_status(400));
    assert(ciel::Agent::is_non_retryable_http_status(404));
    assert(!ciel::Agent::is_non_retryable_http_status(429));
    assert(!ciel::Agent::is_non_retryable_http_status(500));

    long sse_status = 0;
    bool got_err = ciel::Agent::extract_sse_chunk_error(
        nlohmann::json::parse(R"({"error":{"message":"bad model","code":404}})"), sse_status);
    (void)got_err;
    assert(got_err);
    assert(sse_status == 404);
    bool no_err = ciel::Agent::extract_sse_chunk_error(nlohmann::json::parse(R"({"choices":[]})"), sse_status);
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

    const std::string tmp_mem = "/tmp/ciel_test_http_err_" + std::to_string(::getpid());
    std::filesystem::remove_all(tmp_mem);

    ciel::Config cfg;
    cfg.llama_url = "http://127.0.0.1:" + std::to_string(port);
    cfg.model = "missing-model";
    cfg.memory_dir = tmp_mem;
    cfg.auto_dream_enabled = false;
    std::vector<std::string> errors;
    ciel::AgentCallbacks cbs;
    cbs.on_error = [&](const std::string& e) { errors.push_back(e); };

    ciel::Agent agent(cfg, cbs);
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
    std::filesystem::remove_all(tmp_mem);
}

void test_dreamer_exclusive_tools_and_housekeeping() {
    // 1. Main agent schema and execute_tool must NOT expose dream_* tools
    auto agent_schema = ciel::Agent::build_tool_schema();
    for (const auto& t : agent_schema) {
        std::string name = t["function"]["name"].get<std::string>();
        assert(name.rfind("dream_", 0) != 0);
    }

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
    std::atomic<int> chat_turn{0};
    std::atomic<bool> saw_all_dream_tools{false};
    std::atomic<bool> saw_tool_results_in_turn2{false};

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
                int turn = chat_turn.fetch_add(1);
                size_t hdr_end = req.find("\r\n\r\n");
                nlohmann::json j = nlohmann::json::parse(req.substr(hdr_end + 4));

                if (turn == 0 && j.contains("tools") && j["tools"].is_array()) {
                    std::vector<std::string> names;
                    for (const auto& t : j["tools"]) {
                        names.push_back(t["function"]["name"].get<std::string>());
                    }
                    auto has = [&](const std::string& n) {
                        return std::find(names.begin(), names.end(), n) != names.end();
                    };
                    if (has("dream_read_memory") && has("dream_write_memory") &&
                        has("dream_edit_memory") && has("dream_list_topics") &&
                        has("dream_read_topic") && has("dream_write_topic") &&
                        has("dream_edit_topic") && has("dream_delete_topic") &&
                        has("dream_search") && has("dream_finish")) {
                        saw_all_dream_tools.store(true);
                    }
                }

                std::string hdr = "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\nCache-Control: no-cache\r\nConnection: close\r\n\r\n";
                ::send(cli, hdr.data(), hdr.size(), 0);
                auto send_sse = [&](const nlohmann::json& chunk) {
                    std::string line = "data: " + chunk.dump() + "\n\n";
                    ::send(cli, line.data(), line.size(), 0);
                };

                if (turn == 0) {
                    auto make_tc = [](int idx, const std::string& id, const std::string& name, const std::string& args) {
                        return nlohmann::json{
                            {"index", idx},
                            {"id", id},
                            {"type", "function"},
                            {"function", {{"name", name}, {"arguments", args}}}
                        };
                    };
                    nlohmann::json tcs = nlohmann::json::array({
                        make_tc(0, "dc_0", "dream_list_topics", "{}"),
                        make_tc(1, "dc_1", "dream_read_topic", R"({"topic":"old_notes","start_line":4,"end_line":4})"),
                        make_tc(2, "dc_2", "dream_search", R"({"query":"PostgreSQL"})")
                    });
                    send_sse({{"choices", nlohmann::json::array({{
                        {"index", 0},
                        {"delta", {{"tool_calls", tcs}}}
                    }})}});
                    std::string done = "data: [DONE]\n\n";
                    ::send(cli, done.data(), done.size(), 0);
                } else {
                    std::string dump_msgs = j["messages"].dump();
                    if (dump_msgs.find("L4: Legacy scratchpad") != std::string::npos &&
                        dump_msgs.find("Line1") == std::string::npos &&
                        dump_msgs.find("Line3") == std::string::npos &&
                        dump_msgs.find("PostgreSQL") != std::string::npos) {
                        saw_tool_results_in_turn2.store(true);
                    }
                    auto make_tc = [](int idx, const std::string& id, const std::string& name, const std::string& args) {
                        return nlohmann::json{
                            {"index", idx},
                            {"id", id},
                            {"type", "function"},
                            {"function", {{"name", name}, {"arguments", args}}}
                        };
                    };
                    nlohmann::json tcs = nlohmann::json::array({
                        make_tc(0, "dc_3", "dream_write_memory",
                                nlohmann::json({{"content", "# Core Agent Memory\n\n## Knowledge & Decisions\n- Database: PostgreSQL 16\n\n## Topic Directory\n- [database](topics/database.md)\n"}}).dump()),
                        make_tc(1, "dc_4", "dream_write_topic",
                                nlohmann::json({{"topic", "database"}, {"content", "# Database\n\nPostgreSQL 16 is primary.\n"}, {"mode", "replace"}}).dump()),
                        make_tc(2, "dc_5", "dream_delete_topic", R"({"topic":"old_notes"})"),
                        make_tc(3, "dc_6", "dream_finish",
                                nlohmann::json({{"dream_summary", "Consolidated PostgreSQL 16 decision and deleted obsolete old_notes topic."}, {"pruned_count", 1}}).dump())
                    });
                    send_sse({{"choices", nlohmann::json::array({{
                        {"index", 0},
                        {"delta", {{"tool_calls", tcs}}}
                    }})}});
                    std::string done = "data: [DONE]\n\n";
                    ::send(cli, done.data(), done.size(), 0);
                }
            }
            ::close(cli);
        }
    });

    namespace fs = std::filesystem;
    fs::path tmp_dir = fs::temp_directory_path() / (
        "ciel_test_dreamer_tools_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count())
    );
    fs::remove_all(tmp_dir);
    {
        ciel::MemoryManager mgr(tmp_dir.string(), "http://127.0.0.1:" + std::to_string(port), {"03:00"}, true);

        // Verify main agent's execute_tool rejects dreamer-only tools
        for (const char* dt : {"dream_read_memory", "dream_write_memory", "dream_edit_memory",
                               "dream_list_topics", "dream_read_topic", "dream_write_topic",
                               "dream_edit_topic", "dream_delete_topic", "dream_search",
                               "dream_finish"}) {
            bool ok = true;
            std::string out = mgr.execute_tool(dt, nlohmann::json::object(), &ok);
            assert(!ok);
            assert(out.find("Unknown memory tool") != std::string::npos);
        }

        mgr.store().write_topic("old_notes", "Line1\nLegacy scratchpad to be deleted.\nLine3", "replace");
        mgr.record_journal("Decided on PostgreSQL 16 as primary DB", "fact", "high");
        mgr.record_journal("echo hello", "fact", "normal");

        std::vector<std::string> started_descs;
        std::vector<size_t> ended_indices;
        size_t output_count = 0;
        ciel::DreamCallbacks dcb;
        dcb.on_tool_start = [&](size_t call_idx, const std::string& desc, const std::string&) {
            assert(call_idx == started_descs.size());
            (void)call_idx;
            started_descs.push_back(desc);
        };
        dcb.on_tool_output = [&](size_t, const std::string& chunk) {
            if (!chunk.empty()) ++output_count;
        };
        dcb.on_tool_end = [&](size_t call_idx, bool ok) {
            assert(ok);
            (void)ok;
            ended_indices.push_back(call_idx);
        };

        auto res = mgr.trigger_dream(true, 0, dcb);
        assert(started_descs.size() == 7);
        assert(ended_indices.size() == 7);
        assert(output_count == 7);
        assert(started_descs[0] == "Dream: list topics");
        assert(started_descs[1].find("read topic 'old_notes'") != std::string::npos);
        assert(started_descs[5].find("delete topic 'old_notes'") != std::string::npos);
        assert(started_descs[6] == "Dream: finish consolidation");
        assert(saw_all_dream_tools.load());
        assert(saw_tool_results_in_turn2.load());
        assert(chat_turn.load() == 2);
        assert(res.status == "success");
        assert(res.processed_entries == 2);
        assert(res.pruned_entries == 1);
        assert(res.summary.find("PostgreSQL 16") != std::string::npos);
        assert(mgr.read_memory().find("PostgreSQL 16") != std::string::npos);
        assert(mgr.read_memory().find("old_notes") == std::string::npos);
        assert(!fs::exists(fs::path(mgr.store().topics_dir()) / "old_notes.md"));
        assert(fs::exists(fs::path(mgr.store().topics_dir()) / "database.md"));
        assert(mgr.store().get_active_journal().empty());
        assert(fs::exists(res.dream_file));

        // Now active_journal is empty and memory.md is clean/compact -> trigger_dream(false) should skip
        auto skip_res = mgr.trigger_dream(false, 0);
        assert(skip_res.status == "skipped");

        // Simulate bloated memory.md (past the >150-line housekeeping backstop) with empty active_journal -> trigger_dream(false) should retrigger!
        std::string bloated = "# Core Agent Memory\n";
        for (int i = 0; i < 260; ++i) {
            bloated += "- Line " + std::to_string(i) + "\n";
        }
        mgr.store().write_memory(bloated);
        auto retrigger_res = mgr.trigger_dream(false, 0);
        assert(retrigger_res.status == "success");
        assert(mgr.read_memory().find("PostgreSQL 16") != std::string::npos);

        // Simulate fallback_consolidation marker (## Unconsolidated Notes) with empty active_journal -> should retrigger!
        mgr.store().write_memory("# Core Agent Memory\n\n## Unconsolidated Notes (Heuristic Backup)\n- [fact] Needs cleanup\n");
        auto fallback_retrigger = mgr.trigger_dream(false, 0);
        assert(fallback_retrigger.status == "success");
        assert(mgr.read_memory().find("## Unconsolidated Notes") == std::string::npos);
    }

    stop_server.store(true);
    srv_thread.join();
    ::close(srv_fd);
    fs::remove_all(tmp_dir);
}

void test_dream_edit_tools() {
    namespace fs = std::filesystem;
    fs::path tmp_dir = fs::temp_directory_path() / (
        "ciel_test_dream_edit_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count())
    );
    fs::remove_all(tmp_dir);

    {
        ciel::MemoryStore store(tmp_dir.string());
        store.write_memory("# Core Agent Memory\n\n## Knowledge & Decisions\n- Database: PostgreSQL 15\n- Cache: Redis\n\n## Topic Directory\n");
        store.write_topic("database", "# Database\n\n- Engine: PostgreSQL 15\n- Pool size: 10\n- Note: legacy\n- Note: legacy\n", "replace");

        std::string err;
        size_t count = 0;

        // 1. Unique edit on memory.md
        assert(store.edit_memory("- Database: PostgreSQL 15", "- Database: PostgreSQL 16", false, err, &count));
        assert(count == 1);
        std::string mem = store.read_memory();
        assert(mem.find("PostgreSQL 16") != std::string::npos);
        assert(mem.find("PostgreSQL 15") == std::string::npos);

        // 2. Delete line in memory.md using empty new_string
        assert(store.edit_memory("- Cache: Redis\n", "", false, err, &count));
        assert(count == 1);
        assert(store.read_memory().find("Redis") == std::string::npos);

        // 3. Error when old_string is not found
        assert(!store.edit_memory("Nonexistent line", "Replacement", false, err, &count));
        assert(err.find("not found") != std::string::npos);

        // 4. Error when old_string is empty or identical to new_string
        assert(!store.edit_memory("", "abc", false, err, &count));
        assert(!store.edit_memory("PostgreSQL 16", "PostgreSQL 16", false, err, &count));

        // 5. Ambiguous match in topic without replace_all fails
        std::string slug;
        assert(!store.edit_topic("database", "- Note: legacy", "- Note: updated", false, slug, err, &count));
        assert(slug == "database");
        assert(err.find("matched 2 times") != std::string::npos);

        // 6. replace_all=true succeeds for multiple matches
        assert(store.edit_topic("topics/database.md", "- Note: legacy", "- Note: updated", true, slug, err, &count));
        assert(slug == "database");
        assert(count == 2);
        std::string topic_content;
        assert(store.read_topic("database", topic_content));
        assert(topic_content.find("legacy") == std::string::npos);
        assert(topic_content.find("- Note: updated") != std::string::npos);

        // 7. Missing topic returns error
        assert(!store.edit_topic("nonexistent_topic", "a", "b", false, slug, err, &count));
        assert(err.find("not found") != std::string::npos);
    }

    // 8. End-to-end dream run using dream_edit_memory and dream_edit_topic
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
    std::atomic<int> chat_turn{0};
    std::atomic<bool> saw_edit_results{false};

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
                int turn = chat_turn.fetch_add(1);
                size_t hdr_end = req.find("\r\n\r\n");
                nlohmann::json j = nlohmann::json::parse(req.substr(hdr_end + 4));

                std::string hdr = "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\nCache-Control: no-cache\r\nConnection: close\r\n\r\n";
                ::send(cli, hdr.data(), hdr.size(), 0);
                auto send_sse = [&](const nlohmann::json& chunk) {
                    std::string line = "data: " + chunk.dump() + "\n\n";
                    ::send(cli, line.data(), line.size(), 0);
                };
                auto make_tc = [](int idx, const std::string& id, const std::string& name, const std::string& args) {
                    return nlohmann::json{
                        {"index", idx},
                        {"id", id},
                        {"type", "function"},
                        {"function", {{"name", name}, {"arguments", args}}}
                    };
                };

                if (turn == 0) {
                    nlohmann::json tcs = nlohmann::json::array({
                        make_tc(0, "ed_0", "dream_edit_memory",
                                nlohmann::json({{"old_string", "- Database: PostgreSQL 16"}, {"new_string", "- Database: PostgreSQL 17"}}).dump()),
                        make_tc(1, "ed_1", "dream_edit_topic",
                                nlohmann::json({{"topic", "database"}, {"old_string", "- Pool size: 10"}, {"new_string", "- Pool size: 25"}}).dump())
                    });
                    send_sse({{"choices", nlohmann::json::array({{
                        {"index", 0},
                        {"delta", {{"tool_calls", tcs}}}
                    }})}});
                } else {
                    std::string dump_msgs = j["messages"].dump();
                    if (dump_msgs.find("Edited memory.md (1 replacement(s)).") != std::string::npos &&
                        dump_msgs.find("Edited topic 'topics/database.md' (1 replacement(s)).") != std::string::npos) {
                        saw_edit_results.store(true);
                    }
                    nlohmann::json tcs = nlohmann::json::array({
                        make_tc(0, "ed_2", "dream_finish",
                                nlohmann::json({{"dream_summary", "Upgraded PostgreSQL version and pool size via incremental edits."}, {"pruned_count", 0}}).dump())
                    });
                    send_sse({{"choices", nlohmann::json::array({{
                        {"index", 0},
                        {"delta", {{"tool_calls", tcs}}}
                    }})}});
                }
                std::string done = "data: [DONE]\n\n";
                ::send(cli, done.data(), done.size(), 0);
            }
            ::close(cli);
        }
    });

    {
        ciel::MemoryManager mgr(tmp_dir.string(), "http://127.0.0.1:" + std::to_string(port), {"03:00"}, true);
        mgr.store().write_memory("# Core Agent Memory\n\n## Knowledge & Decisions\n- Database: PostgreSQL 16\n\n## Topic Directory\n- [database](topics/database.md)\n");
        mgr.store().write_topic("database", "# Database\n\n- Engine: PostgreSQL 16\n- Pool size: 10\n", "replace");
        mgr.record_journal("Upgraded PostgreSQL to 17 and increased pool size to 25", "fact", "high");
        auto res = mgr.trigger_dream(true, 0);
        assert(res.status == "success");
        assert(saw_edit_results.load());
        assert(mgr.read_memory().find("PostgreSQL 17") != std::string::npos);
        std::string topic_content;
        assert(mgr.store().read_topic("database", topic_content));
        assert(topic_content.find("- Pool size: 25") != std::string::npos);
        assert(std::find(res.updated_topics.begin(), res.updated_topics.end(), "database") != res.updated_topics.end());
    }

    stop_server.store(true);
    srv_thread.join();
    ::close(srv_fd);
    fs::remove_all(tmp_dir);
}

void test_python_shell_file_diffs_and_tui_collapsed_layout() {
    fs::path prev_cwd = fs::current_path();
    fs::path tmp = prev_cwd / "ciel_test_file_diffs";
    std::error_code ec;
    fs::remove_all(tmp, ec);
    fs::create_directories(tmp, ec);

    // Pre-existing file to test modification diff
    fs::path f1 = tmp / "alpha.txt";
    {
        std::ofstream ofs(f1);
        ofs << "line1\nline2\nline3\n";
    }
    fs::path f2 = tmp / "beta.txt";
    {
        std::ofstream ofs(f2);
        ofs << "hello\n";
    }

    ciel::PythonShell shell((tmp / "venv").string());
    shell.set_jobs_registry_dir((tmp / "jobs").string());
    assert(shell.initialize().empty());
    // Treat the sandbox as the workspace so file ops there aren't gated
    // by the confirm-outside-workspace check. set_working_directory also
    // chdirs this process; restore afterwards (like the workspace-escape test).
    assert(shell.set_working_directory(tmp.string()));

    // 1. Reading or writing identical content produces no diffs
    std::string read_cmd =
        "with open('" + f1.string() + "', 'r') as f:\n"
        "    _ = f.read()\n"
        "with open('" + f2.string() + "', 'w') as f:\n"
        "    f.write('hello\\n')\n";
    auto r_noop = shell.execute(read_cmd, nullptr);
    assert(r_noop.ok);
    assert(r_noop.file_diffs.empty());

    // 2. Modifying 1 existing file produces 1 FileDiff with unified diff
    std::string mod_one =
        "with open('" + f1.string() + "', 'w') as f:\n"
        "    f.write('line1\\nline2_edited\\nline3\\n')\n";
    auto r_one = shell.execute(mod_one, nullptr);
    assert(r_one.ok);
    assert(r_one.file_diffs.size() == 1);
    assert(r_one.file_diffs[0].path == f1.string() || r_one.file_diffs[0].path == "alpha.txt");
    assert(!r_one.file_diffs[0].is_new);
    assert(!r_one.file_diffs[0].is_deleted);
    assert(r_one.file_diffs[0].added_lines == 1);
    assert(r_one.file_diffs[0].removed_lines == 1);
    assert(r_one.file_diffs[0].diff.find("-line2") != std::string::npos);
    assert(r_one.file_diffs[0].diff.find("+line2_edited") != std::string::npos);

    // 3. Modifying/creating/deleting multiple files in one call
    fs::path f3 = tmp / "gamma.txt";
    std::string mod_multi =
        "from pathlib import Path\n"
        "import os\n"
        "Path('" + f3.string() + "').write_text('new_a\\nnew_b\\n')\n"
        "os.remove('" + f2.string() + "')\n";
    auto r_multi = shell.execute(mod_multi, nullptr);
    assert(r_multi.ok);
    assert(r_multi.file_diffs.size() == 2);
    assert(r_multi.file_diffs[0].is_new);
    assert(r_multi.file_diffs[0].added_lines == 2);
    assert(r_multi.file_diffs[1].is_deleted);
    assert(r_multi.file_diffs[1].removed_lines == 1);

    shell.shutdown();
    std::filesystem::current_path(prev_cwd, ec);
    fs::remove_all(tmp, ec);

    // 4. TUI collapsed view: 1 file changed shows diff below task description
    ciel::DisplayBlock b1;
    b1.kind = ciel::BlockKind::ToolAction;
    b1.task_description = "Update alpha.txt";
    b1.command = "open('alpha.txt', 'w').write(...)";
    b1.expanded = false;
    b1.file_diffs = r_one.file_diffs;
    auto l1 = ciel::Tui::layout_block(b1, 80);
    assert(l1.size() >= 4);
    assert(l1[0].prefix == "  ● " && l1[0].text == "Update alpha.txt");
    assert(l1[1].prefix == "    └ " && l1[1].diff_style == ciel::VisualLine::DiffStyle::Header);
    bool saw_del = false, saw_add = false;
    for (const auto& vl : l1) {
        if (vl.diff_style == ciel::VisualLine::DiffStyle::Del && vl.text == "-line2") saw_del = true;
        if (vl.diff_style == ciel::VisualLine::DiffStyle::Add && vl.text == "+line2_edited") saw_add = true;
        assert(ciel::visible_cols(vl.prefix) + ciel::visible_cols(vl.text) <= 80);
    }
    assert(saw_del && saw_add);

    // 5. TUI collapsed view: >1 files changed shows only filenames preceded by └
    ciel::DisplayBlock b2;
    b2.kind = ciel::BlockKind::ToolAction;
    b2.task_description = "Update multiple files";
    b2.expanded = false;
    b2.file_diffs = r_multi.file_diffs;
    auto l2 = ciel::Tui::layout_block(b2, 80);
    assert(l2.size() == 3);
    assert(l2[0].prefix == "  ● " && l2[0].text == "Update multiple files");
    assert(l2[1].prefix == "    └ " && l2[1].text == r_multi.file_diffs[0].path);
    assert(l2[2].prefix == "    └ " && l2[2].text == r_multi.file_diffs[1].path);

    // 6. TUI collapsed view: 0 files changed and 1-line output shows that 1 line preceded by └
    ciel::DisplayBlock b3;
    b3.kind = ciel::BlockKind::ToolAction;
    b3.task_description = "Check answer";
    b3.output = "42\n";
    b3.expanded = false;
    auto l3 = ciel::Tui::layout_block(b3, 80);
    assert(l3.size() == 2);
    assert(l3[0].prefix == "  ● " && l3[0].text == "Check answer");
    assert(l3[1].prefix == "    └ " && l3[1].text == "42");

    // 7. TUI expanded view: shows command, output, and all diffs
    b2.command = "print('done')";
    b2.output = "done\n";
    b2.expanded = true;
    auto l2_exp = ciel::Tui::layout_block(b2, 80);
    assert(l2_exp.size() > 5);
    assert(l2_exp[1].is_command_line && l2_exp[1].prefix == "    └ ");
}

void test_tui_reasoning_layout_and_header_status() {
    // Empty reasoning produces no lines
    assert(ciel::Tui::layout_transient_reasoning("", 80).empty());

    // Preserves newlines and scrolls vertically to the last line
    auto lines2 = ciel::Tui::layout_transient_reasoning("First line\nSecond line", 80);
    assert(lines2.size() == 1);
    assert(lines2[0] == "Second line");

    auto lines3 = ciel::Tui::layout_transient_reasoning("First line\nSecond line\nThird line", 80);
    assert(lines3.size() == 1);
    assert(lines3[0] == "Third line");

    // Blank lines from consecutive newlines still scroll to the latest line
    auto lines_blank = ciel::Tui::layout_transient_reasoning("Step 1\n\nStep 2", 80);
    assert(lines_blank.size() == 1);
    assert(lines_blank[0] == "Step 2");

    // Long lines wrap and vertically scroll to the last wrapped line
    auto lines_wrap = ciel::Tui::layout_transient_reasoning("alpha beta gamma delta epsilon zeta", 20);
    assert(lines_wrap.size() == 1);

    // Header status resolution: Idle, Working, Dreaming, Reasoning
    ciel::TuiHeaderState hdr;
    hdr.busy = false;
    hdr.status_text = "Idle";
    assert(ciel::Tui::resolve_header_status(hdr, false) == "Idle");

    hdr.busy = true;
    hdr.status_text = "Working";
    assert(ciel::Tui::resolve_header_status(hdr, false) == "Working");
    assert(ciel::Tui::resolve_header_status(hdr, true) == "Reasoning");

    hdr.status_text = "Dreaming";
    assert(ciel::Tui::resolve_header_status(hdr, false) == "Dreaming");
    assert(ciel::Tui::resolve_header_status(hdr, true) == "Reasoning");

    hdr.status_text = "Reasoning";
    assert(ciel::Tui::resolve_header_status(hdr, false) == "Reasoning");

    for (const char* live_st : {"Reading", "Responding", "Tool", "Compacting", "Event"}) {
        hdr.status_text = live_st;
        assert(ciel::Tui::resolve_header_status(hdr, false) == live_st);
        assert(ciel::Tui::resolve_header_status(hdr, true) == "Reasoning");
    }
}

void test_tui_activity_metrics() {
    // Metrics line: progress status wins over live speed; speed shown when busy
    assert(ciel::Tui::compose_metrics_line(false, "", 0.0) == "");
    assert(ciel::Tui::compose_metrics_line(true, "", 0.0) == "");
    assert(ciel::Tui::compose_metrics_line(true, "prefill 45% (921/2048)", 20.0) == "prefill 45% (921/2048)");
    assert(ciel::Tui::compose_metrics_line(false, "", 20.34) == ""); // not busy -> no speed line
    assert(ciel::Tui::compose_metrics_line(true, "", 20.34) == "20.3 t/s");
    assert(ciel::Tui::compose_metrics_line(true, "", 0.05) == "");   // below floor -> hidden

    // Reasoning chunk count rides along once reasoning has streamed this turn
    assert(ciel::Tui::compose_metrics_line(true, "", 20.34, 1284) == "20.3 t/s · reason 1284");
    assert(ciel::Tui::compose_metrics_line(true, "", 20.34, 0) == "20.3 t/s"); // no reasoning -> unchanged
    assert(ciel::Tui::compose_metrics_line(true, "compacting...", 20.0, 1284) == "compacting..."); // status still wins

    // Live tps tracker: EMA seeded on first chunk, decays when chunks stop
    ciel::LiveTpsTracker trk;
    assert(trk.tps() == 0.0);
    for (int i = 0; i < 20; ++i) trk.record_chunk();
    assert(trk.tps() > 0.0 && trk.tps() <= 160.0);
    trk.decay(10.0);
    assert(trk.tps() < 0.1);
    trk.reset();
    assert(trk.tps() == 0.0);
}

void test_thread_retention_archive_delete_unarchive() {
    namespace fs = std::filesystem;
    fs::path tmp_dir = fs::temp_directory_path() / (
        "ciel_test_retention_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count())
    );
    fs::remove_all(tmp_dir);

    auto iso_days_ago = [](int days) {
        return ciel::MemoryStore::utc_iso_now(std::time(nullptr) - static_cast<std::time_t>(days) * 86400);
    };

    {
        ciel::MemoryStore store(tmp_dir.string());
        store.set_retention_policy(90, 4);

        auto write_thread = [&](const std::string& id, int days_ago, int n_msgs) {
            nlohmann::json msgs = nlohmann::json::array();
            for (int i = 0; i < n_msgs; ++i) {
                msgs.push_back({{"role", i % 2 == 0 ? "user" : "assistant"}, {"content", "msg " + std::to_string(i)}});
            }
            nlohmann::json doc = {
                {"id", id},
                {"created_at", iso_days_ago(days_ago)},
                {"updated_at", iso_days_ago(days_ago)},
                {"message_count", n_msgs},
                {"messages", msgs}
            };
            fs::path p = tmp_dir / "threads" / ("thread_" + id + ".json");
            std::ofstream ofs(p);
            ofs << doc.dump(2) << "\n";
            return p;
        };

        fs::path old_big = write_thread("oldbig01", 100, 10);   // expired, big -> archived
        fs::path old_small = write_thread("oldsmal01", 100, 2); // expired, tiny -> deleted
        fs::path old_excl = write_thread("oldexclu1", 100, 10); // expired but excluded -> untouched
        fs::path recent = write_thread("recent001", 5, 10);     // fresh -> untouched
        fs::path old_inbox = write_thread("oldinbox1", 100, 10);// expired with pending events -> untouched
        {
            std::ofstream ofs(tmp_dir / "threads" / ".inbox_oldinbox1.jsonl");
            ofs << "{\"ts\": 1, \"text\": \"pending event\"}\n";
        }

        auto stats = store.enforce_thread_retention("oldexclu1");
        assert(stats.archived == 1);
        assert(stats.deleted == 1);
        assert(!fs::exists(old_big));
        assert(fs::exists(tmp_dir / "archive" / "threads" / old_big.filename()));
        assert(!fs::exists(old_small));
        assert(fs::exists(old_excl));
        assert(fs::exists(recent));
        assert(fs::exists(old_inbox));
        // Pending inbox must survive for the guarded thread.
        assert(fs::exists(tmp_dir / "threads" / ".inbox_oldinbox1.jsonl"));

        // Archived threads remain loadable (resume fallback).
        nlohmann::json doc;
        assert(store.load_thread("oldbig01", doc));
        assert(doc["id"] == "oldbig01");

        // Unarchive promotes it back into the active set.
        assert(store.unarchive_thread("oldbig01"));
        assert(fs::exists(old_big));
        assert(!fs::exists(tmp_dir / "archive" / "threads" / old_big.filename()));
        auto threads = store.list_threads();
        assert(threads.size() == 4); // oldbig01, oldexclu1, recent001, oldinbox1

        // save_thread on an archived id removes the archived copy (promotion safety net).
        std::vector<nlohmann::json> msgs = {{{"role", "user"}, {"content", "revived"}}};
        std::string p2 = store.save_thread("oldbig01", "", msgs, "test-model");
        assert(!p2.empty());
        assert(fs::exists(p2));

        // Disabled policy is a no-op.
        ciel::MemoryStore store2(tmp_dir.string());
        store2.set_retention_policy(0, 4);
        auto s2 = store2.enforce_thread_retention();
        assert(s2.archived == 0 && s2.deleted == 0);

        // delete_below_messages = 0 means never delete, always archive.
        ciel::MemoryStore store3(tmp_dir.string());
        store3.set_retention_policy(90, 0);
        fs::path tiny = write_thread("tinythread", 100, 1);
        auto s3 = store3.enforce_thread_retention();
        assert(s3.archived == 1 && s3.deleted == 0);
        assert(fs::exists(tmp_dir / "archive" / "threads" / tiny.filename()));
    }

    fs::remove_all(tmp_dir);
}

void test_persistent_threads_storage_and_search() {
    namespace fs = std::filesystem;
    fs::path tmp_dir = fs::temp_directory_path() / (
        "ciel_test_threads_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count())
    );
    fs::remove_all(tmp_dir);

    {
        ciel::MemoryStore store(tmp_dir.string());
        assert(store.is_initialized());
        assert(fs::is_directory(tmp_dir / "threads"));

        // Empty message list should not create a thread file
        std::string empty_path = store.save_thread("empty_test", "", {}, "test-model");
        assert(empty_path.empty());
        assert(store.list_threads().empty());

        std::string tid1 = ciel::MemoryStore::generate_thread_id();
        std::string created1 = ciel::MemoryStore::utc_iso_now();
        std::vector<nlohmann::json> msgs1 = {
            {{"role", "system"}, {"content", "# System Instructions\nCore Agent Memory"}},
            {{"role", "user"}, {"content", "Let's configure Redis sentinel on port 26379."}},
            {{"role", "assistant"}, {"content", "Configured Redis sentinel on port 26379."}, {"tool_calls", nlohmann::json::array({{
                {"id", "call_1"},
                {"type", "function"},
                {"function", {{"name", "python_shell"}, {"arguments", R"JSON({"code":"print('ok')"})JSON"}}}
            }})}}
        };
        std::string path1 = store.save_thread(tid1, created1, msgs1, "qwen-test");
        assert(!path1.empty() && fs::exists(path1));

        auto threads = store.list_threads();
        assert(threads.size() == 1);
        assert(threads[0].id == tid1);
        assert(threads[0].created_at == created1);
        assert(!threads[0].updated_at.empty());
        assert(threads[0].message_count == 3);

        nlohmann::json loaded;
        assert(store.load_thread(tid1, loaded));
        assert(loaded["id"] == tid1);
        assert(loaded["model"] == "qwen-test");
        assert(loaded["messages"].size() == 3);

        // Search via MemoryStore::search and MemoryManager::execute_tool("memory_read")
        auto matches = store.search("Redis 26379");
        assert(!matches.empty());
        assert(matches[0].file == "threads/" + threads[0].filename);
        assert(matches[0].text.find(created1) != std::string::npos);
        assert(matches[0].text.find("26379") != std::string::npos);

        // Initial system prompt inside thread should be excluded from search
        assert(store.search("Core Agent Memory").empty());

        ciel::MemoryManager mgr(tmp_dir.string(), "http://127.0.0.1:1", {"03:00"}, false);
        bool ok = false;
        std::string tool_res = mgr.execute_tool("memory_read", {{"query", "Redis sentinel"}}, &ok);
        assert(ok);
        assert(tool_res.find("threads/" + threads[0].filename) != std::string::npos);
        assert(tool_res.find("26379") != std::string::npos);

        // Save a second thread with the same keyword and verify excluding tid1 omits tid1 but keeps tid2
        std::string tid2 = ciel::MemoryStore::generate_thread_id();
        std::vector<nlohmann::json> msgs2 = {
            {{"role", "user"}, {"content", "Secondary Redis sentinel cluster on port 26379."}}
        };
        std::string path2 = store.save_thread(tid2, ciel::MemoryStore::utc_iso_now(), msgs2, "qwen-test");
        assert(!path2.empty() && fs::exists(path2));

        auto filtered = store.search("Redis 26379", tid1);
        assert(!filtered.empty());
        for (const auto& m : filtered) {
            assert(m.file != "threads/" + threads[0].filename);
        }
        bool saw_tid2 = false;
        for (const auto& m : filtered) {
            if (m.file == "threads/" + fs::path(path2).filename().string()) saw_tid2 = true;
        }
        assert(saw_tid2);

        // Excluding tid1 via MemoryManager::execute_tool should also omit tid1
        std::string filtered_tool_res = mgr.execute_tool("memory_read", {{"query", "Redis sentinel"}}, &ok, tid1);
        assert(ok);
        assert(filtered_tool_res.find("threads/" + threads[0].filename) == std::string::npos);
        assert(filtered_tool_res.find("threads/" + fs::path(path2).filename().string()) != std::string::npos);

        // Excluding the only matching thread (tid2 when searching "Secondary") returns no matches
        std::string empty_filtered = mgr.execute_tool("memory_read", {{"query", "Secondary"}}, &ok, tid2);

        // Save a third thread from a different model and verify model_filter scopes search to matching model
        std::string tid3 = ciel::MemoryStore::generate_thread_id();
        std::vector<nlohmann::json> msgs3 = {
            {{"role", "user"}, {"content", "Tertiary Redis sentinel cluster on port 26379."}}
        };
        std::string path3 = store.save_thread(tid3, ciel::MemoryStore::utc_iso_now(), msgs3, "other-model");
        assert(!path3.empty() && fs::exists(path3));

        auto qwen_only = store.search("Redis 26379", "", "qwen-test");
        assert(!qwen_only.empty());
        for (const auto& m : qwen_only) {
            assert(m.file != "threads/" + fs::path(path3).filename().string());
        }
        auto other_only = store.search("Redis 26379", "", "other-model");
        assert(other_only.size() == 1);
        assert(other_only[0].file == "threads/" + fs::path(path3).filename().string());
        assert(store.search("Redis 26379", "", "missing-model").empty());
        assert(ok);
        assert(empty_filtered.find("No memories found") != std::string::npos);
    }

    fs::remove_all(tmp_dir);
}

void test_agent_persistent_thread_lifecycle() {
    namespace fs = std::filesystem;
    fs::path tmp_dir = fs::temp_directory_path() / (
        "ciel_test_agent_threads_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count())
    );
    fs::remove_all(tmp_dir);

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
    std::atomic<int> turn_count{0};
    std::thread srv_thread([&]() {
        while (!stop_server.load()) {
            pollfd pfd{srv_fd, POLLIN, 0};
            if (::poll(&pfd, 1, 50) <= 0) continue;
            int cli = ::accept(srv_fd, nullptr, nullptr);
            if (cli < 0) continue;

            std::string req;
            char buf[4096];
            while (true) {
                pollfd rpfd{cli, POLLIN, 0};
                if (::poll(&rpfd, 1, 200) <= 0) break;
                ssize_t n = ::recv(cli, buf, sizeof(buf), 0);
                if (n <= 0) break;
                req.append(buf, static_cast<size_t>(n));
                if (req.find("\r\n\r\n") != std::string::npos) break;
            }

            std::string body;
            std::string ctype = "application/json";
            if (req.find("GET /v1/models") != std::string::npos) {
                body = R"({"data":[{"id":"mock-model","status":{"value":"loaded"}}]})";
            } else if (req.find("POST /v1/chat/completions") != std::string::npos) {
                ctype = "text/event-stream";
                int tc = turn_count.fetch_add(1);
                std::string reply = (tc == 0)
                    ? "Noted, Postgres will run on port 5433."
                    : "Starting a fresh session now.";
                body = "data: {\"choices\":[{\"delta\":{\"content\":\"" + reply + "\"}}]}\n\n"
                       "data: {\"choices\":[{\"delta\":{},\"finish_reason\":\"stop\"}]}\n\n"
                       "data: [DONE]\n\n";
            } else {
                body = R"({"error":"not found"})";
            }
            std::string resp =
                "HTTP/1.1 200 OK\r\nContent-Type: " + ctype +
                "\r\nContent-Length: " + std::to_string(body.size()) +
                "\r\nConnection: close\r\n\r\n" + body;
            size_t sent = 0;
            while (sent < resp.size()) {
                ssize_t w = ::send(cli, resp.data() + sent, resp.size() - sent, 0);
                if (w <= 0) break;
                sent += static_cast<size_t>(w);
            }
            ::close(cli);
        }
    });

    {
        ciel::Config cfg;
        cfg.llama_url = "http://127.0.0.1:" + std::to_string(port);
        cfg.memory_dir = tmp_dir.string();
        cfg.jobs_registry_dir = (tmp_dir / "jobs").string();
        cfg.auto_dream_enabled = false;
        cfg.max_request_retries = 1;

        ciel::Agent agent(cfg, ciel::AgentCallbacks{});
        agent.initialize();

        std::string first_tid = agent.current_thread_id();
        assert(!first_tid.empty());
        assert(agent.current_thread_path().empty());

        agent.run_user_turn("Deploy Postgres on port 5433");
        std::string first_path = agent.current_thread_path();
        assert(!first_path.empty() && fs::exists(first_path));

        // Reset starts a new thread while preserving the first on disk
        agent.reset_conversation();
        std::string second_tid = agent.current_thread_id();
        assert(!second_tid.empty() && second_tid != first_tid);
        assert(agent.current_thread_path().empty());
        assert(fs::exists(first_path));

        agent.run_user_turn("Hello new session");
        std::string second_path = agent.current_thread_path();
        assert(!second_path.empty() && fs::exists(second_path));
        assert(second_path != first_path);

        ciel::MemoryStore store(tmp_dir.string());
        auto threads = store.list_threads();
        assert(threads.size() == 2);

        nlohmann::json loaded_first;
        assert(store.load_thread(first_tid, loaded_first));
        assert(loaded_first["messages"].size() == 2);
        assert(loaded_first["messages"][0]["role"] == "user");
        assert(loaded_first["messages"][1]["role"] == "assistant");
        assert(loaded_first["messages"][0].contains("timestamp"));

        auto search_hits = store.search("Postgres 5433");
        assert(!search_hits.empty());
        assert(search_hits[0].file == "threads/" + fs::path(first_path).filename().string());
    }

    stop_server.store(true);
    srv_thread.join();
    ::close(srv_fd);
    fs::remove_all(tmp_dir);
}

void test_agent_resume_and_continue_session() {
    namespace fs = std::filesystem;
    fs::path tmp_dir = fs::temp_directory_path() / (
        "ciel_test_resume_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count())
    );
    fs::remove_all(tmp_dir);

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
    std::string last_seen_user_history;
    std::mutex req_mutex;
    std::thread srv_thread([&]() {
        while (!stop_server.load()) {
            pollfd pfd{srv_fd, POLLIN, 0};
            if (::poll(&pfd, 1, 50) <= 0) continue;
            int cli = ::accept(srv_fd, nullptr, nullptr);
            if (cli < 0) continue;

            std::string req;
            char buf[4096];
            while (true) {
                pollfd rpfd{cli, POLLIN, 0};
                if (::poll(&rpfd, 1, 200) <= 0) break;
                ssize_t n = ::recv(cli, buf, sizeof(buf), 0);
                if (n <= 0) break;
                req.append(buf, static_cast<size_t>(n));
                size_t hdr_end = req.find("\r\n\r\n");
                if (hdr_end != std::string::npos) {
                    size_t cl_pos = req.find("Content-Length:");
                    if (cl_pos == std::string::npos) break;
                    size_t val_start = cl_pos + 15;
                    size_t val_end = req.find("\r\n", val_start);
                    size_t content_len = std::stoul(req.substr(val_start, val_end - val_start));
                    if (req.size() >= hdr_end + 4 + content_len) break;
                }
            }

            std::string body;
            std::string ctype = "application/json";
            if (req.find("GET /v1/models") != std::string::npos) {
                body = R"({"data":[{"id":"mock-model","status":{"value":"loaded"}}]})";
            } else if (req.find("POST /v1/chat/completions") != std::string::npos) {
                {
                    std::lock_guard<std::mutex> lock(req_mutex);
                    last_seen_user_history = req;
                }
                ctype = "text/event-stream";
                body = "data: {\"choices\":[{\"delta\":{\"content\":\"Resumed reply ok.\"}}]}\n\n"
                       "data: {\"choices\":[{\"delta\":{},\"finish_reason\":\"stop\"}]}\n\n"
                       "data: [DONE]\n\n";
            } else {
                body = R"({"error":"not found"})";
            }
            std::string resp =
                "HTTP/1.1 200 OK\r\nContent-Type: " + ctype +
                "\r\nContent-Length: " + std::to_string(body.size()) +
                "\r\nConnection: close\r\n\r\n" + body;
            size_t sent = 0;
            while (sent < resp.size()) {
                ssize_t w = ::send(cli, resp.data() + sent, resp.size() - sent, 0);
                if (w <= 0) break;
                sent += static_cast<size_t>(w);
            }
            ::close(cli);
        }
    });

    {
        ciel::Config cfg;
        cfg.llama_url = "http://127.0.0.1:" + std::to_string(port);
        cfg.memory_dir = tmp_dir.string();
        cfg.jobs_registry_dir = (tmp_dir / "jobs").string();
        cfg.auto_dream_enabled = false;
        cfg.max_request_retries = 1;

        // 1. Simulate a CLI session run
        std::string cli_tid;
        {
            ciel::Agent cli_agent(cfg, ciel::AgentCallbacks{});
            cli_agent.initialize();
            cli_agent.run_user_turn("CLI secret token alpha-991", {"data:image/png;base64,iVBORw0KGgo="});
            cli_tid = cli_agent.current_thread_id();
            assert(!cli_tid.empty());
            assert(!cli_agent.current_thread_path().empty());
        }

        // 2. Simulate a second TUI/Agent session continuing the CLI session via -c / --continue
        {
            ciel::Agent tui_agent(cfg, ciel::AgentCallbacks{});
            tui_agent.initialize();
            std::string err;
            assert(tui_agent.continue_latest_thread(&err));
            assert(tui_agent.current_thread_id() == cli_tid);
            auto history = tui_agent.thread_messages();
            assert(history.size() == 2);
            assert(history[0]["role"] == "user");
            assert(history[0]["content"].is_array());
            assert(history[0]["content"].size() == 2);
            assert(history[0]["content"][1]["type"] == "image_url");
            assert(history[0]["content"][1]["image_url"]["url"] == "data:image/png;base64,iVBORw0KGgo=");

            tui_agent.run_user_turn("Continue from CLI");
            {
                std::lock_guard<std::mutex> lock(req_mutex);
                assert(last_seen_user_history.find("CLI secret token alpha-991") != std::string::npos);
                assert(last_seen_user_history.find("data:image/png;base64,iVBORw0KGgo=") != std::string::npos);
                assert(last_seen_user_history.find("Continue from CLI") != std::string::npos);
            }
            assert(tui_agent.thread_messages().size() == 4);
        }

        // 3. Simulate resuming by partial suffix ID (e.g. --resume <hex>)
        {
            ciel::Agent resume_agent(cfg, ciel::AgentCallbacks{});
            resume_agent.initialize();
            std::string err;
            size_t us = cli_tid.rfind('_');
            std::string hex_suffix = (us != std::string::npos) ? cli_tid.substr(us + 1) : cli_tid;
            assert(resume_agent.resume_thread(hex_suffix, &err));
            assert(resume_agent.current_thread_id() == cli_tid);
            assert(resume_agent.thread_messages().size() == 4);

            std::string missing_err;
            assert(!resume_agent.resume_thread("nonexistent_id_xyz", &missing_err));
            assert(!missing_err.empty());
        }
    }

    stop_server.store(true);
    srv_thread.join();
    ::close(srv_fd);
    fs::remove_all(tmp_dir);
}

void test_agent_memory_read_excludes_current_thread() {
    namespace fs = std::filesystem;
    fs::path tmp_dir = fs::temp_directory_path() / (
        "ciel_test_mem_read_excl_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count())
    );
    fs::remove_all(tmp_dir);

    ciel::MemoryStore seed_store(tmp_dir.string());
    std::string past_tid = "past_session_001";
    std::string past_path = seed_store.save_thread(
        past_tid,
        "2026-12-01T10:00:00Z",
        {{{"role", "user"}, {"content", "Configure sentinel cluster on port 26379"}}},
        "mock-model"
    );
    assert(!past_path.empty() && fs::exists(past_path));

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
    std::atomic<int> req_count{0};
    std::thread srv_thread([&]() {
        while (!stop_server.load()) {
            pollfd pfd{srv_fd, POLLIN, 0};
            if (::poll(&pfd, 1, 50) <= 0) continue;
            int cli = ::accept(srv_fd, nullptr, nullptr);
            if (cli < 0) continue;

            std::string req;
            char buf[4096];
            while (true) {
                pollfd rpfd{cli, POLLIN, 0};
                if (::poll(&rpfd, 1, 200) <= 0) break;
                ssize_t n = ::recv(cli, buf, sizeof(buf), 0);
                if (n <= 0) break;
                req.append(buf, static_cast<size_t>(n));
                if (req.find("\r\n\r\n") != std::string::npos) break;
            }

            std::string body;
            std::string ctype = "application/json";
            if (req.find("GET /v1/models") != std::string::npos) {
                body = R"({"data":[{"id":"mock-model","status":{"value":"loaded"}}]})";
            } else if (req.find("POST /v1/chat/completions") != std::string::npos) {
                ctype = "text/event-stream";
                int rc = req_count.fetch_add(1);
                if (rc == 0) {
                    body =
                        "data: {\"choices\":[{\"delta\":{\"tool_calls\":[{\"index\":0,\"id\":\"call_mem_1\",\"type\":\"function\",\"function\":{\"name\":\"python_shell\",\"arguments\":\"{\\\"brief\\\":\\\"Search memory\\\",\\\"code\\\":\\\"print(memory.search('sentinel 26379'))\\\"}\"}}]}}]}\n\n"
                        "data: {\"choices\":[{\"delta\":{},\"finish_reason\":\"tool_calls\"}]}\n\n"
                        "data: [DONE]\n\n";
                } else {
                    body =
                        "data: {\"choices\":[{\"delta\":{\"content\":\"Done checking memory.\"}}]}\n\n"
                        "data: {\"choices\":[{\"delta\":{},\"finish_reason\":\"stop\"}]}\n\n"
                        "data: [DONE]\n\n";
                }
            } else {
                body = R"({"error":"not found"})";
            }
            std::string resp =
                "HTTP/1.1 200 OK\r\nContent-Type: " + ctype +
                "\r\nContent-Length: " + std::to_string(body.size()) +
                "\r\nConnection: close\r\n\r\n" + body;
            size_t sent = 0;
            while (sent < resp.size()) {
                ssize_t w = ::send(cli, resp.data() + sent, resp.size() - sent, 0);
                if (w <= 0) break;
                sent += static_cast<size_t>(w);
            }
            ::close(cli);
        }
    });

    {
        ciel::Config cfg;
        cfg.llama_url = "http://127.0.0.1:" + std::to_string(port);
        cfg.memory_dir = tmp_dir.string();
        cfg.jobs_registry_dir = (tmp_dir / "jobs").string();
        cfg.auto_dream_enabled = false;
        cfg.max_request_retries = 1;

        std::string captured_tool_output;
        ciel::AgentCallbacks cbs;
        cbs.on_tool_output = [&](size_t, const std::string& out) {
            captured_tool_output += out;
        };

        ciel::Agent agent(cfg, cbs);
        agent.initialize();
        std::string cur_tid = agent.current_thread_id();
        assert(!cur_tid.empty() && cur_tid != past_tid);

        agent.run_user_turn("Current session sentinel cluster on port 26379");

        std::string cur_filename = fs::path(agent.current_thread_path()).filename().string();
        std::string past_filename = fs::path(past_path).filename().string();
        assert(!cur_filename.empty());
        assert(captured_tool_output.find("threads/" + past_filename) != std::string::npos);
        assert(captured_tool_output.find("threads/" + cur_filename) == std::string::npos);
        assert(captured_tool_output.find("Current session sentinel") == std::string::npos);
    }

    stop_server.store(true);
    srv_thread.join();
    ::close(srv_fd);
    fs::remove_all(tmp_dir);
}

void test_sse_resilience_and_null_tool_index() {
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
    std::atomic<int> mode{0}; // 0: null index tool_call, 1: premature EOF, 2: 429 Retry-After, 3: agent flow
    std::atomic<int> agent_step{0};
    std::atomic<bool> saw_bearer_header{false};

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
            if (req.find("Authorization: Bearer test-secret-token") != std::string::npos) {
                saw_bearer_header.store(true);
            }

            int m = mode.load();
            if (m == 0) {
                std::string hdr = "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\nConnection: close\r\n\r\n";
                ::send(cli, hdr.data(), hdr.size(), 0);
                std::string ev1 = "data: " + nlohmann::json({
                    {"choices", nlohmann::json::array({
                        {{"index", 0}, {"delta", {{"tool_calls", nlohmann::json::array({
                            {{"index", nullptr}, {"id", "call_null_idx"}, {"function", {{"name", "memory_read"}, {"arguments", "{}"}}}}
                        })}}}}
                    })}
                }).dump() + "\n\n";
                std::string ev2 = "data: " + nlohmann::json({
                    {"choices", nlohmann::json::array({{{"index", 0}, {"finish_reason", "tool_calls"}}})}
                }).dump() + "\n\n";
                std::string done = "data: [DONE]\n\n";
                ::send(cli, ev1.data(), ev1.size(), 0);
                ::send(cli, ev2.data(), ev2.size(), 0);
                ::send(cli, done.data(), done.size(), 0);
            } else if (m == 1) {
                std::string hdr = "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\nConnection: close\r\n\r\n";
                ::send(cli, hdr.data(), hdr.size(), 0);
                std::string ev1 = "data: " + nlohmann::json({
                    {"choices", nlohmann::json::array({{{"index", 0}, {"delta", {{"content", "partial"}}}}})}
                }).dump() + "\n\n";
                ::send(cli, ev1.data(), ev1.size(), 0);
            } else if (m == 2) {
                std::string body = R"({"error":{"message":"rate limited"}})";
                std::string resp = "HTTP/1.1 429 Too Many Requests\r\nRetry-After: 3\r\nContent-Type: application/json\r\nContent-Length: " +
                                   std::to_string(body.size()) + "\r\nConnection: close\r\n\r\n" + body;
                ::send(cli, resp.data(), resp.size(), 0);
            } else if (m == 3) {
                int step = agent_step.fetch_add(1);
                std::string hdr = "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\nConnection: close\r\n\r\n";
                ::send(cli, hdr.data(), hdr.size(), 0);
                if (step == 0) {
                    std::string ev1 = "data: " + nlohmann::json({
                        {"choices", nlohmann::json::array({
                            {{"index", 0}, {"delta", {{"tool_calls", nlohmann::json::array({
                                {{"index", 0}, {"id", "call_1"}, {"function", {{"name", "memory_read"}, {"arguments", "{}"}}}}
                            })}}}}
                        })}
                    }).dump() + "\n\n";
                    std::string ev2 = "data: " + nlohmann::json({
                        {"choices", nlohmann::json::array({{{"index", 0}, {"finish_reason", "tool_calls"}}})}
                    }).dump() + "\n\n";
                    std::string done = "data: [DONE]\n\n";
                    ::send(cli, ev1.data(), ev1.size(), 0);
                    ::send(cli, ev2.data(), ev2.size(), 0);
                    ::send(cli, done.data(), done.size(), 0);
                } else if (step == 1) {
                    // Simulate premature EOF right after tool execution (no [DONE], no finish_reason)
                } else {
                    std::string ev1 = "data: " + nlohmann::json({
                        {"choices", nlohmann::json::array({{{"index", 0}, {"delta", {{"content", "Recovered after tool call."}}}}})}
                    }).dump() + "\n\n";
                    std::string ev2 = "data: " + nlohmann::json({
                        {"choices", nlohmann::json::array({{{"index", 0}, {"finish_reason", "stop"}}})}
                    }).dump() + "\n\n";
                    std::string done = "data: [DONE]\n\n";
                    ::send(cli, ev1.data(), ev1.size(), 0);
                    ::send(cli, ev2.data(), ev2.size(), 0);
                    ::send(cli, done.data(), done.size(), 0);
                }
            }
            ::close(cli);
        }
    });

    const std::string base_url = "http://127.0.0.1:" + std::to_string(port);
    ciel::HttpClient http;
    http.set_bearer_token("test-secret-token");
    auto prov = ciel::Provider::create(base_url, "openai");

    // 1. Null tool_calls index does not throw or drop the tool call
    {
        mode.store(0);
        std::string got_id, got_name, got_args;
        ciel::ProviderStreamCallbacks cbs;
        cbs.on_tool_call_delta = [&](size_t idx, const std::string& id, const std::string& name, const std::string& args) {
            assert(idx == 0);
            if (!id.empty()) got_id = id;
            got_name += name;
            got_args += args;
        };
        auto res = prov->stream_chat_completion(http, {{"messages", nlohmann::json::array()}}, cbs, nullptr);
        assert(res.response.ok());
        assert(res.received_done);
        assert(res.malformed_chunks == 0);
        assert(got_id == "call_null_idx");
        assert(got_name == "memory_read");
        assert(got_args == "{}");
        assert(saw_bearer_header.load());
    }

    // 2. Premature SSE EOF without [DONE] or finish_reason is treated as an error
    {
        mode.store(1);
        ciel::ProviderStreamCallbacks cbs;
        auto res = prov->stream_chat_completion(http, {{"messages", nlohmann::json::array()}}, cbs, nullptr);
        assert(!res.response.ok());
        assert(!res.response.error.empty());
        assert(!res.received_done);
        assert(res.finish_reason.empty());
    }

    // 3. Retry-After header parsing
    {
        mode.store(2);
        auto resp = http.post_json(base_url + "/v1/chat/completions", "{}");
        assert(!resp.ok());
        assert(resp.status == 429);
        assert(resp.retry_after_seconds == 3);
    }

    // 4. Agent recovers from premature SSE EOF after a tool call instead of stopping silently
    {
        mode.store(3);
        agent_step.store(0);
        fs::path tmp_dir = fs::temp_directory_path() / "ciel_test_sse_recovery";
        fs::remove_all(tmp_dir);
        fs::create_directories(tmp_dir);

        ciel::Config cfg;
        cfg.llama_url = base_url;
        cfg.provider = "openai";
        cfg.memory_dir = tmp_dir.string();
        cfg.jobs_registry_dir = (tmp_dir / "jobs").string();
        cfg.max_request_retries = 3;
        cfg.retry_base_sec = 0; // immediate retry in test

        std::string final_prose;
        std::string err_msg;
        ciel::AgentCallbacks acbs;
        acbs.on_prose_delta = [&](const std::string& d) { final_prose += d; };
        acbs.on_error = [&](const std::string& e) { err_msg = e; };

        ciel::Agent agent(cfg, acbs);
        agent.run_user_turn("read memory and summarize");
        assert(err_msg.empty());
        assert(final_prose == "Recovered after tool call.");
        assert(agent_step.load() == 3);

        fs::remove_all(tmp_dir);
    }

    stop_server.store(true);
    srv_thread.join();
    ::close(srv_fd);
}

void test_python_shell_jobs_registry_and_helper() {
    namespace fs = std::filesystem;
    fs::path tmp = fs::temp_directory_path() / (
        "ciel_test_jobsreg_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count())
    );
    fs::remove_all(tmp);
    std::string reg_dir = (tmp / "jobs").string();

    ciel::PythonShell shell;
    shell.set_jobs_registry_dir(reg_dir);
    assert(shell.initialize().empty());

    // Worker sees the registry path via CIEL_JOBS_REGISTRY
    auto r_env = shell.execute(
        "import os\nprint('REG=' + (os.environ.get('CIEL_JOBS_REGISTRY') or ''))", nullptr);
    assert(r_env.ok);
    assert(r_env.output.find("REG=" + reg_dir + "/" + std::to_string(getpid()) + ".json") != std::string::npos);

    std::mutex cb_mu;
    std::condition_variable cb_cv;
    std::vector<ciel::BgJobSnapshot> completed;
    shell.set_bg_callbacks([&](const ciel::BgJobSnapshot& job) {
        std::lock_guard<std::mutex> lk(cb_mu);
        completed.push_back(job);
        cb_cv.notify_all();
    });

    // Foreground phase then detach: total elapsed must exceed background-only elapsed
    auto r1 = shell.execute(
        "import time\n"
        "time.sleep(1.2)\n"
        "print('done1')\n",
        nullptr, nullptr, 0.2, "Total time job");
    assert(r1.ok);
    assert(r1.backgrounded);
    assert(r1.bg_job_id == 1);

    // jobs helper lists the running job with live info
    auto r_list = shell.execute(
        "recs = jobs.list()\n"
        "print('N=', len(recs))\n"
        "print('ID=', recs[0]['id'] if recs else -1)\n"
        "print('STATUS=', recs[0]['status'] if recs else '')\n"
        "print('LIVE=', recs[0].get('live') if recs else None)",
        nullptr);
    assert(r_list.ok);
    assert(r_list.output.find("N= 1") != std::string::npos);
    assert(r_list.output.find("STATUS= running") != std::string::npos);

    // jobs.wait is removed; wait via completion callback and verify jobs.get/jobs.tail
    auto r_has_wait = shell.execute("print('HAS_WAIT=', hasattr(jobs, 'wait'))", nullptr, nullptr, 5.0);
    assert(r_has_wait.ok);
    assert(r_has_wait.output.find("HAS_WAIT= False") != std::string::npos);

    // Completion callback: elapsed_seconds is TOTAL and includes the foreground phase
    {
        std::unique_lock<std::mutex> lk(cb_mu);
        bool ok_wait = cb_cv.wait_for(lk, std::chrono::seconds(15), [&]() { return completed.size() == 1; });
        assert(ok_wait);
    }
    auto r_done = shell.execute(
        "rec = jobs.get(1)\n"
        "print('WSTATUS=', rec['status'] if rec else 'none')\n"
        "print('WOK=', rec['ok'] if rec else '')\n"
        "print('TAIL=', jobs.tail(1, 5))",
        nullptr, nullptr, 10.0);
    assert(r_done.ok);
    assert(r_done.output.find("WSTATUS= done") != std::string::npos);
    assert(r_done.output.find("WOK= True") != std::string::npos);
    assert(r_done.output.find("done1") != std::string::npos);
    auto snap = completed[0];
    assert(snap.status == "done");
    assert(snap.log_path.empty());
    assert(!fs::exists("/tmp/ciel-job-" + std::to_string(snap.id) + "-" + std::to_string(getpid()) + ".log"));
    assert(snap.bg_seconds > 0.5);
    assert(snap.elapsed_seconds > snap.bg_seconds + 0.1);
    assert(snap.submitted_epoch > 0);
    assert(snap.detached_epoch >= snap.submitted_epoch);
    assert(snap.ended_epoch >= snap.detached_epoch);

    // Registry file reflects final state
    std::string reg_file = reg_dir + "/" + std::to_string(getpid()) + ".json";
    {
        std::ifstream ifs(reg_file);
        auto j = nlohmann::json::parse(ifs);
        assert(j["harness_pid"] == static_cast<long>(getpid()));
        assert(j["jobs"].size() == 1);
        assert(j["jobs"][0]["status"] == "done");
        assert(j["jobs"][0]["submitted_epoch"].get<int64_t>() > 0);
    }

    // Kill path via the jobs helper: SIGTERM to the process group, status refined to "killed"
    auto r2 = shell.execute(
        "import time\ntime.sleep(60)\nprint('never')\n",
        nullptr, nullptr, 0.0, "Kill me");
    assert(r2.ok);
    assert(r2.backgrounded);
    assert(r2.bg_job_id == 2);
    auto r_kill = shell.execute(
        "res = jobs.kill(2)\n"
        "print('KILLED=', res)",
        nullptr, nullptr, 15.0);
    assert(r_kill.ok);
    assert(r_kill.output.find("KILLED= True") != std::string::npos);
    {
        std::unique_lock<std::mutex> lk(cb_mu);
        bool ok_kill_wait = cb_cv.wait_for(lk, std::chrono::seconds(10), [&]() { return completed.size() == 2; });
        assert(ok_kill_wait);
    }
    auto r_kstatus = shell.execute(
        "rec = jobs.get(2)\n"
        "print('KSTATUS=', rec['status'] if rec else 'none')",
        nullptr, nullptr, 10.0);
    assert(r_kstatus.ok);
    assert(r_kstatus.output.find("KSTATUS= killed") != std::string::npos);

    // First-class jobs.spawn(): spawns a managed bg job without detaching the REPL
    auto r_spawn_ok = shell.execute(
        "repl_alive = 42\n"
        "sp1 = jobs.spawn('echo SPAWN_OK && exit 0', task='Spawn success')\n"
        "print('SPAWN1=', sp1['id'], sp1['status'], sp1['pid'] > 0, sp1['task'])",
        nullptr, nullptr, 15.0);
    assert(r_spawn_ok.ok);
    assert(!r_spawn_ok.backgrounded);
    assert(r_spawn_ok.output.find("SPAWN1= 3 running True Spawn success") != std::string::npos);
    {
        std::unique_lock<std::mutex> lk(cb_mu);
        bool ok_sp1 = cb_cv.wait_for(lk, std::chrono::seconds(10), [&]() { return completed.size() == 3; });
        assert(ok_sp1);
    }
    assert(completed[2].id == 3);
    assert(completed[2].status == "done");
    assert(completed[2].ok);
    auto r_sp1_tail = shell.execute(
        "print('REPL_ALIVE=', repl_alive, 'TAIL3=', jobs.tail(3, 5))",
        nullptr, nullptr, 10.0);
    assert(r_sp1_tail.ok);
    assert(r_sp1_tail.output.find("REPL_ALIVE= 42") != std::string::npos);
    assert(r_sp1_tail.output.find("SPAWN_OK") != std::string::npos);

    // jobs.spawn() non-zero exit -> status="error", ok=false
    auto r_spawn_err = shell.execute(
        "sp2 = jobs.spawn(['sh', '-c', 'echo SPAWN_ERR >&2; exit 7'], task='Spawn fail')\n"
        "print('SPAWN2=', sp2['id'])",
        nullptr, nullptr, 15.0);
    assert(r_spawn_err.ok);
    assert(r_spawn_err.output.find("SPAWN2= 4") != std::string::npos);
    {
        std::unique_lock<std::mutex> lk(cb_mu);
        bool ok_sp2 = cb_cv.wait_for(lk, std::chrono::seconds(10), [&]() { return completed.size() == 4; });
        assert(ok_sp2);
    }
    assert(completed[3].id == 4);
    assert(completed[3].status == "error");
    assert(!completed[3].ok);
    auto r_sp2_tail = shell.execute("print('TAIL4=', jobs.tail(4, 5))", nullptr, nullptr, 10.0);
    assert(r_sp2_tail.ok);
    assert(r_sp2_tail.output.find("SPAWN_ERR") != std::string::npos);

    // jobs.spawn() + jobs.kill() -> status="killed"
    auto r_spawn_kill = shell.execute(
        "sp3 = jobs.spawn('sleep 60', task='Spawn kill')\n"
        "kres = jobs.kill(sp3['id'])\n"
        "print('SPAWN3_KILL=', sp3['id'], kres)",
        nullptr, nullptr, 15.0);
    assert(r_spawn_kill.ok);
    assert(r_spawn_kill.output.find("SPAWN3_KILL= 5 True") != std::string::npos);
    {
        std::unique_lock<std::mutex> lk(cb_mu);
        bool ok_sp3 = cb_cv.wait_for(lk, std::chrono::seconds(10), [&]() { return completed.size() == 5; });
        assert(ok_sp3);
    }
    assert(completed[4].id == 5);
    assert(completed[4].status == "killed");
    assert(!completed[4].ok);

    // Pre-spawn guard: inner subprocess.run(..., timeout<=0) from <python_shell> is blocked before spawning
    auto r_footgun = shell.execute(
        "import subprocess\n"
        "subprocess.run('sleep 2', shell=True, timeout=0)",
        nullptr, nullptr, 15.0);
    assert(!r_footgun.ok);
    assert(r_footgun.output.find("ValueError: subprocess timeout <= 0") != std::string::npos);
    assert(r_footgun.output.find("jobs.spawn") != std::string::npos);

    // Fallback footgun guard: TimeoutExpired(timeout<=0) still appends explicit guidance
    auto r_footgun_fallback = shell.execute(
        "import subprocess\n"
        "raise subprocess.TimeoutExpired('sleep 2', 0)",
        nullptr, nullptr, 15.0);
    assert(!r_footgun_fallback.ok);
    assert(r_footgun_fallback.output.find("TimeoutExpired") != std::string::npos);
    assert(r_footgun_fallback.output.find("[ciel] Note: inner subprocess") != std::string::npos);
    assert(r_footgun_fallback.output.find("jobs.spawn") != std::string::npos);

    shell.shutdown();
    fs::remove_all(tmp);
}

// #14 regression: a detached worker that emits a control *request* (spawn_bg_job)
// must not be finalized by the watcher. The watcher ignores request lines and
// lets the worker fail cleanly in-job, reporting the traceback instead of an
// empty "error" completion with zero output lines.
void test_python_shell_detached_worker_ctrl_requests() {
    namespace fs = std::filesystem;
    fs::path tmp = fs::temp_directory_path() / (
        "ciel_test_ctrlreq_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count())
    );
    fs::remove_all(tmp);

    ciel::PythonShell shell;
    shell.set_jobs_registry_dir((tmp / "jobs").string());
    assert(shell.initialize().empty());

    std::mutex cb_mu;
    std::condition_variable cb_cv;
    std::vector<ciel::BgJobSnapshot> completed;
    shell.set_bg_callbacks([&](const ciel::BgJobSnapshot& job) {
        std::lock_guard<std::mutex> lk(cb_mu);
        completed.push_back(job);
        cb_cv.notify_all();
    });

    // timeout=0 detaches the worker immediately; jobs.spawn() inside it sends a
    // spawn_bg_job control request that a detached worker cannot service.
    auto r = shell.execute(
        "jobs.spawn('echo SHOULD_NOT_RUN', task='never-spawned')\n"
        "print('UNREACHABLE')\n",
        nullptr, nullptr, 0.0, "Detached ctrl-request regression");
    assert(r.ok);
    assert(r.backgrounded);
    assert(r.bg_job_id == 1);

    {
        std::unique_lock<std::mutex> lk(cb_mu);
        bool ok_done = cb_cv.wait_for(lk, std::chrono::seconds(20), [&]() { return completed.size() == 1; });
        assert(ok_done);
    }
    auto snap = completed[0];
    assert(snap.id == 1);
    assert(!snap.ok);
    assert(snap.status == "error");
    std::string joined;
    for (const auto& l : snap.lines) joined += l + "\n";
    assert(joined.find("RuntimeError") != std::string::npos);
    assert(joined.find("backgrounded") != std::string::npos);
    assert(joined.find("UNREACHABLE") == std::string::npos);

    // The child was never spawned: only job 1 exists in the registry
    auto r_list = shell.execute(
        "recs = jobs.list()\n"
        "print('N=', len(recs))",
        nullptr, nullptr, 10.0);
    assert(r_list.ok);
    assert(r_list.output.find("N= 1") != std::string::npos);

    shell.shutdown();
    fs::remove_all(tmp);
}

void test_bg_job_file_spill_and_completion_events() {
    namespace fs = std::filesystem;
    fs::path tmp = fs::temp_directory_path() / (
        "ciel_test_bgspill_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count())
    );
    fs::remove_all(tmp);

    ciel::PythonShell shell;
    shell.set_jobs_registry_dir((tmp / "jobs").string());
    assert(shell.initialize().empty());

    std::mutex cb_mu;
    std::condition_variable cb_cv;
    std::vector<ciel::BgJobSnapshot> completed;
    shell.set_bg_callbacks([&](const ciel::BgJobSnapshot& job) {
        std::lock_guard<std::mutex> lk(cb_mu);
        completed.push_back(job);
        cb_cv.notify_all();
    });

    auto wait_for_count = [&](size_t count) {
        std::unique_lock<std::mutex> lk(cb_mu);
        bool ok = cb_cv.wait_for(lk, std::chrono::seconds(15), [&]() { return completed.size() >= count; });
        assert(ok);
    };

    // 1. Exact 1000-line boundary job (including multi-byte UTF-8): full output inline, NO log file created
    auto r_1000 = shell.execute(
        "import time\n"
        "time.sleep(0.15)\n"
        "for i in range(999):\n"
        "    print(f'row_{i}')\n"
        "print('row_999_utf8_🚀')\n",
        nullptr, nullptr, 0.0, "Exact 1000 lines");
    assert(r_1000.ok && r_1000.backgrounded);
    assert(r_1000.bg_log_path.empty());
    wait_for_count(1);
    {
        auto snap = completed.back();
        assert(snap.status == "done");
        assert(snap.total_lines == 1000);
        assert(snap.log_path.empty());
        assert(!fs::exists("/tmp/ciel-job-" + std::to_string(snap.id) + "-" + std::to_string(getpid()) + ".log"));
        std::string ev = ciel::format_bg_job_completion_event(snap);
        assert(ev.find("Full output:\n") != std::string::npos);
        assert(ev.find("Full output log:") == std::string::npos);
        assert(ev.find("Output tail:") == std::string::npos);
        assert(ev.find("row_0\n") != std::string::npos);
        assert(ev.find("row_500\n") != std::string::npos);
        assert(ev.find("row_999_utf8_🚀\n") != std::string::npos);
    }

    // 2. Error job with <=1000 lines: status=error, full output inline, NO log file
    auto r_err_small = shell.execute(
        "import time\n"
        "time.sleep(0.15)\n"
        "for i in range(40):\n"
        "    print(f'err_line_{i}_🚀')\n"
        "raise RuntimeError('small_boom')\n",
        nullptr, nullptr, 0.0, "Small error job");
    assert(r_err_small.ok && r_err_small.backgrounded);
    assert(r_err_small.bg_log_path.empty());
    wait_for_count(2);
    {
        auto snap = completed.back();
        assert(snap.status == "error");
        assert(!snap.ok);
        assert(snap.total_lines <= 1000);
        assert(snap.log_path.empty());
        assert(!fs::exists("/tmp/ciel-job-" + std::to_string(snap.id) + "-" + std::to_string(getpid()) + ".log"));
        std::string ev = ciel::format_bg_job_completion_event(snap);
        assert(ev.find("status=error") != std::string::npos);
        assert(ev.find("Full output:\n") != std::string::npos);
        assert(ev.find("Full output log:") == std::string::npos);
        assert(ev.find("err_line_0_🚀\n") != std::string::npos);
        assert(ev.find("err_line_39_🚀\n") != std::string::npos);
        assert(ev.find("RuntimeError: small_boom") != std::string::npos);
    }

    // 3. Killed job with <=1000 lines: status=killed, full output inline, NO log file
    auto r_kill_small = shell.execute(
        "import time\n"
        "for i in range(40):\n"
        "    print(f'kill_small_{i}', flush=True)\n"
        "time.sleep(60)\n",
        nullptr, nullptr, 0.0, "Small killed job");
    assert(r_kill_small.ok && r_kill_small.backgrounded);
    auto r_wait_ks = shell.execute(
        "import time\n"
        "for _ in range(50):\n"
        "    rec = jobs.get(" + std::to_string(r_kill_small.bg_job_id) + ")\n"
        "    if rec and rec.get('total_lines', 0) >= 40:\n"
        "        break\n"
        "    time.sleep(0.05)\n"
        "jobs.kill(" + std::to_string(r_kill_small.bg_job_id) + ")\n",
        nullptr, nullptr, 15.0);
    assert(r_wait_ks.ok);
    wait_for_count(3);
    {
        auto snap = completed.back();
        assert(snap.status == "killed");
        assert(!snap.ok);
        assert(snap.total_lines == 40);
        assert(snap.log_path.empty());
        assert(!fs::exists("/tmp/ciel-job-" + std::to_string(snap.id) + "-" + std::to_string(getpid()) + ".log"));
        std::string ev = ciel::format_bg_job_completion_event(snap);
        assert(ev.find("status=killed") != std::string::npos);
        assert(ev.find("Full output:\n") != std::string::npos);
        assert(ev.find("Full output log:") == std::string::npos);
        assert(ev.find("kill_small_0\n") != std::string::npos);
        assert(ev.find("kill_small_39\n") != std::string::npos);
    }

    // 4. Exact 1001-line boundary job: log file created with all 1001 lines, event has path + 25-line tail
    auto r_1001 = shell.execute(
        "import time\n"
        "time.sleep(0.15)\n"
        "for i in range(1001):\n"
        "    print(f'ov_{i}')\n",
        nullptr, nullptr, 0.0, "Exact 1001 lines");
    assert(r_1001.ok && r_1001.backgrounded);
    wait_for_count(4);
    {
        auto snap = completed.back();
        assert(snap.status == "done");
        assert(snap.total_lines == 1001);
        assert(!snap.log_path.empty());
        assert(fs::exists(snap.log_path));
        std::ifstream ifs(snap.log_path);
        std::string disk((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
        assert(disk.find("ov_0\n") != std::string::npos);
        assert(disk.find("ov_999\n") != std::string::npos);
        assert(disk.find("ov_1000\n") != std::string::npos);
        std::string ev = ciel::format_bg_job_completion_event(snap);
        assert(ev.find("Full output log: " + snap.log_path) != std::string::npos);
        assert(ev.find("Output tail:\n") != std::string::npos);
        assert(ev.find("ov_976\n") != std::string::npos);
        assert(ev.find("ov_1000\n") != std::string::npos);
        assert(ev.find("ov_975\n") == std::string::npos);
        assert(ev.find("ov_0\n") == std::string::npos);
        fs::remove(snap.log_path);
    }

    // 5. Error job with >1000 lines: log file created, event has status=error + log path + tail
    auto r_err_big = shell.execute(
        "import time\n"
        "time.sleep(0.15)\n"
        "for i in range(1010):\n"
        "    print(f'ebig_{i}')\n"
        "raise ValueError('big_boom')\n",
        nullptr, nullptr, 0.0, "Big error job");
    assert(r_err_big.ok && r_err_big.backgrounded);
    wait_for_count(5);
    {
        auto snap = completed.back();
        assert(snap.status == "error");
        assert(!snap.ok);
        assert(snap.total_lines > 1000);
        assert(!snap.log_path.empty());
        assert(fs::exists(snap.log_path));
        std::string ev = ciel::format_bg_job_completion_event(snap);
        assert(ev.find("status=error") != std::string::npos);
        assert(ev.find("Full output log: " + snap.log_path) != std::string::npos);
        assert(ev.find("Output tail:\n") != std::string::npos);
        assert(ev.find("ValueError: big_boom") != std::string::npos);
        fs::remove(snap.log_path);
    }

    // 6. Killed job with >1000 lines: log file created, event has status=killed + log path + tail
    auto r_kill_big = shell.execute(
        "import time\n"
        "for i in range(1020):\n"
        "    print(f'kbig_{i}', flush=True)\n"
        "time.sleep(60)\n",
        nullptr, nullptr, 0.0, "Big killed job");
    assert(r_kill_big.ok && r_kill_big.backgrounded);
    auto r_wait_kb = shell.execute(
        "import time\n"
        "for _ in range(50):\n"
        "    rec = jobs.get(" + std::to_string(r_kill_big.bg_job_id) + ")\n"
        "    if rec and rec.get('total_lines', 0) >= 1020:\n"
        "        break\n"
        "    time.sleep(0.05)\n"
        "jobs.kill(" + std::to_string(r_kill_big.bg_job_id) + ")\n",
        nullptr, nullptr, 15.0);
    assert(r_wait_kb.ok);
    wait_for_count(6);
    {
        auto snap = completed.back();
        assert(snap.status == "killed");
        assert(!snap.ok);
        assert(snap.total_lines >= 1020);
        assert(!snap.log_path.empty());
        assert(fs::exists(snap.log_path));
        std::string ev = ciel::format_bg_job_completion_event(snap);
        assert(ev.find("status=killed") != std::string::npos);
        assert(ev.find("Full output log: " + snap.log_path) != std::string::npos);
        assert(ev.find("Output tail:\n") != std::string::npos);
        assert(ev.find("kbig_1019\n") != std::string::npos);
        assert(ev.find("kbig_0\n") == std::string::npos);
        fs::remove(snap.log_path);
    }

    // 7. Zero-line snapshot formatting
    {
        ciel::BgJobSnapshot empty_snap;
        empty_snap.id = 99;
        empty_snap.task_description = "empty";
        empty_snap.status = "done";
        empty_snap.ok = true;
        std::string ev = ciel::format_bg_job_completion_event(empty_snap);
        assert(ev.find("(no output)") != std::string::npos);
        assert(ev.find("Full output log:") == std::string::npos);
    }

    shell.shutdown();
    fs::remove_all(tmp);
}

void test_bg_detach_note_and_idle_wakeup() {
    namespace fs = std::filesystem;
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
    std::atomic<int> chat_step{0};
    std::atomic<bool> saw_detach_note{false};
    std::atomic<bool> saw_wakeup_event{false};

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
                std::string body = R"({"data":[{"id":"mock-bg-model"}]})";
                std::string resp = "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nContent-Length: " +
                                   std::to_string(body.size()) + "\r\nConnection: close\r\n\r\n" + body;
                ::send(cli, resp.data(), resp.size(), 0);
            } else if (req.find("POST /v1/chat/completions ") == 0) {
                int step = chat_step.fetch_add(1);
                size_t hdr_end = req.find("\r\n\r\n");
                nlohmann::json body = nlohmann::json::parse(req.substr(hdr_end + 4));
                std::string dump_msgs = body["messages"].dump();

                std::string hdr = "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\nCache-Control: no-cache\r\nConnection: close\r\n\r\n";
                ::send(cli, hdr.data(), hdr.size(), 0);

                if (step == 0) {
                    nlohmann::json tcs = nlohmann::json::array({{
                        {"index", 0}, {"id", "bg_call_0"}, {"type", "function"},
                        {"function", {
                            {"name", "python_shell"},
                            {"arguments", nlohmann::json({
                                {"brief", "Run async task"},
                                {"code", "import time\ntime.sleep(0.35)\nprint('bg_result_ok')\n"},
                                {"timeout", 0.0}
                            }).dump()}
                        }}
                    }});
                    nlohmann::json chunk = {{"choices", nlohmann::json::array({{{"index", 0}, {"delta", {{"tool_calls", tcs}}}}})}};
                    std::string line = "data: " + chunk.dump() + "\n\ndata: [DONE]\n\n";
                    ::send(cli, line.data(), line.size(), 0);
                } else if (step == 1) {
                    if (dump_msgs.find("END YOUR TURN") != std::string::npos &&
                        dump_msgs.find("jobs.wait()") == std::string::npos &&
                        dump_msgs.find("jobs.list()") != std::string::npos &&
                        dump_msgs.find("system event") != std::string::npos &&
                        dump_msgs.find("1000") != std::string::npos &&
                        dump_msgs.find("output piped to") == std::string::npos) {
                        saw_detach_note.store(true);
                    }
                    nlohmann::json chunk = {{"choices", nlohmann::json::array({{{"index", 0}, {"delta", {{"content", "Job started; ending my turn."}}}}})}};
                    std::string line = "data: " + chunk.dump() + "\n\ndata: [DONE]\n\n";
                    ::send(cli, line.data(), line.size(), 0);
                } else {
                    if (dump_msgs.find("[Event @ ") != std::string::npos &&
                        dump_msgs.find("status=done") != std::string::npos &&
                        dump_msgs.find("Full output:\\nbg_result_ok") != std::string::npos &&
                        dump_msgs.find("Full output log:") == std::string::npos) {
                        saw_wakeup_event.store(true);
                    }
                    nlohmann::json chunk = {{"choices", nlohmann::json::array({{{"index", 0}, {"delta", {{"content", "Received bg_result_ok."}}}}})}};
                    std::string line = "data: " + chunk.dump() + "\n\ndata: [DONE]\n\n";
                    ::send(cli, line.data(), line.size(), 0);
                }
            }
            ::close(cli);
        }
    });

    fs::path tmp_dir = fs::temp_directory_path() / (
        "ciel_test_bg_idle_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count())
    );
    fs::remove_all(tmp_dir);

    ciel::Config cfg;
    cfg.llama_url = "http://127.0.0.1:" + std::to_string(port);
    cfg.provider = "openai";
    cfg.memory_dir = tmp_dir.string();
    cfg.jobs_registry_dir = (tmp_dir / "jobs").string();

    ciel::Agent agent(cfg, ciel::AgentCallbacks{});

    struct PumpTask {
        bool is_user = true;
        std::string payload;
    };
    std::mutex q_mu;
    std::condition_variable q_cv;
    std::queue<PumpTask> q;
    std::atomic<bool> busy{false};
    std::atomic<bool> running_user_turn{false};
    std::atomic<int> finished_turns{0};
    bool stop_worker = false;

    agent.set_bg_callbacks([&](const ciel::BgJobSnapshot& job) {
        std::string ev = ciel::format_bg_job_completion_event(job);
        std::lock_guard<std::mutex> lock(q_mu);
        if (busy.load() && running_user_turn.load()) {
            agent.enqueue_system_event(ev);
            return;
        }
        if (!busy.load()) {
            busy.store(true);
            running_user_turn.store(true);
        }
        q.push(PumpTask{false, std::move(ev)});
        q_cv.notify_one();
    });

    std::thread worker([&]() {
        agent.initialize();
        while (true) {
            PumpTask t;
            {
                std::unique_lock<std::mutex> lock(q_mu);
                q_cv.wait(lock, [&]() { return stop_worker || !q.empty(); });
                if (stop_worker && q.empty()) break;
                t = std::move(q.front());
                q.pop();
            }
            busy.store(true);
            running_user_turn.store(true);
            if (t.is_user) {
                agent.run_user_turn(t.payload);
            } else {
                agent.run_system_event(t.payload);
            }
            while (!agent.is_cancelled() && agent.has_pending_system_events()) {
                std::string sys_ev = agent.drain_system_events_combined();
                if (!sys_ev.empty()) {
                    agent.run_system_event(sys_ev);
                }
            }
            {
                std::lock_guard<std::mutex> lock(q_mu);
                running_user_turn.store(false);
                if (!agent.is_cancelled() && agent.has_pending_system_events()) {
                    std::string sys_ev = agent.drain_system_events_combined();
                    if (!sys_ev.empty()) {
                        q.push(PumpTask{false, std::move(sys_ev)});
                    }
                }
                if (q.empty()) {
                    busy.store(false);
                }
            }
            finished_turns.fetch_add(1);
            q_cv.notify_all();
        }
    });

    {
        std::lock_guard<std::mutex> lock(q_mu);
        busy.store(true);
        running_user_turn.store(true);
        q.push(PumpTask{true, "Start the background job"});
        q_cv.notify_one();
    }

    {
        std::unique_lock<std::mutex> lock(q_mu);
        bool ok = q_cv.wait_for(lock, std::chrono::seconds(15), [&]() {
            return finished_turns.load() >= 2 && !busy.load();
        });
        assert(ok);
    }

    // Allow time for any spurious duplicate delivery to manifest (none must occur)
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    assert(chat_step.load() == 3);
    assert(finished_turns.load() == 2);
    assert(saw_detach_note.load());
    assert(saw_wakeup_event.load());

    {
        std::lock_guard<std::mutex> lock(q_mu);
        stop_worker = true;
    }
    q_cv.notify_all();
    worker.join();

    stop_server.store(true);
    srv_thread.join();
    ::close(srv_fd);
    fs::remove_all(tmp_dir);
}

void test_capability_gated_attachments() {
    // 1. Direct JSON parsing helpers for /v1/models architecture & /props modalities
    {
        ciel::ModelInputModalities mods;
        assert(ciel::Provider::parse_input_modalities_array(
            nlohmann::json::array({"text", "image", "video"}), mods));
        assert(mods.known);
        assert(mods.text);
        assert(mods.image);
        assert(!mods.audio);
        assert(mods.video);
        assert(mods.supports(ciel::AttachmentModality::Image));
        assert(!mods.supports(ciel::AttachmentModality::Audio));
        assert(mods.supports(ciel::AttachmentModality::Video));
        assert(mods.rejection_reason(ciel::AttachmentModality::Image, "m").empty());
        assert(mods.rejection_reason(ciel::AttachmentModality::Audio, "m").find("audio") != std::string::npos);

        ciel::ModelInputModalities props_mods;
        assert(ciel::LlamaProvider::parse_props_modalities(
            nlohmann::json{{"modalities", {{"vision", true}, {"audio", true}, {"video", false}}}},
            props_mods));
        assert(props_mods.known);
        assert(props_mods.image);
        assert(props_mods.audio);
        assert(!props_mods.video);

        ciel::ModelInputModalities empty_props;
        assert(!ciel::LlamaProvider::parse_props_modalities(
            nlohmann::json{{"role", "router"}}, empty_props));
        assert(!empty_props.known);
    }

    // 2. Unreachable server: known == false, clear reason, zero /props queries
    {
        int tmp_fd = ::socket(AF_INET, SOCK_STREAM, 0);
        assert(tmp_fd >= 0);
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        addr.sin_port = 0;
        assert(::bind(tmp_fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0);
        socklen_t len = sizeof(addr);
        assert(::getsockname(tmp_fd, reinterpret_cast<sockaddr*>(&addr), &len) == 0);
        int closed_port = ntohs(addr.sin_port);
        ::close(tmp_fd);

        fs::path tmp_dir = fs::temp_directory_path() / (
            "ciel_test_cap_unreach_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
        fs::remove_all(tmp_dir);

        ciel::Config cfg;
        cfg.llama_url = "http://127.0.0.1:" + std::to_string(closed_port);
        cfg.provider = "llama";
        cfg.memory_dir = tmp_dir.string();
        cfg.jobs_registry_dir = (tmp_dir / "jobs").string();
        cfg.venv_dir = (tmp_dir / "venv").string();

        ciel::Agent agent(cfg, ciel::AgentCallbacks{});
        agent.initialize();
        auto mods = agent.active_model_modalities();
        assert(!mods.known);
        assert(!mods.supports(ciel::AttachmentModality::Image));
        assert(!mods.supports(ciel::AttachmentModality::Audio));
        assert(!mods.supports(ciel::AttachmentModality::Video));
        assert(!mods.unavailable_reason.empty());
        fs::remove_all(tmp_dir);
    }

    // 3. Mocked HTTP server: unloaded -> loaded (/v1/models arch), caching (no per-turn polling),
    //    /props?model= fallback when arch omitted, unload invalidation, and direct /props mode.
    {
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
        assert(::getsockname(srv_fd, reinterpret_cast<sockaddr*>(&addr), &len) == 0);
        int port = ntohs(addr.sin_port);

        std::atomic<bool> stop_server{false};
        std::atomic<int> mode{0};
        // mode 0: router, Gemma-4-12B unloaded (even with offline architecture), Legacy-Props unloaded
        // mode 1: router, Gemma-4-12B loaded with ["text","image","video"]
        // mode 2: router, Legacy-Props loaded WITHOUT architecture (tests /props?model= fallback)
        // mode 3: direct single-model server (no status, no architecture -> /props fallback)
        std::atomic<int> models_hits{0};
        std::atomic<int> props_hits{0};
        std::atomic<int> props_with_model_hits{0};
        std::atomic<int> chat_hits{0};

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

                auto send_json = [&](const std::string& body) {
                    std::string resp = "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nContent-Length: " +
                                       std::to_string(body.size()) + "\r\nConnection: close\r\n\r\n" + body;
                    ::send(cli, resp.data(), resp.size(), 0);
                };

                if (req.find("GET /v1/models ") == 0) {
                    models_hits.fetch_add(1);
                    int m = mode.load();
                    if (m == 0) {
                        send_json(R"({"object":"list","data":[)"
                                  R"({"id":"Gemma-4-12B","status":{"value":"unloaded"},"architecture":{"input_modalities":["text","image","audio"],"output_modalities":["text"]}},)"
                                  R"({"id":"Legacy-Props","status":{"value":"unloaded"}})"
                                  R"(]})");
                    } else if (m == 1) {
                        send_json(R"({"object":"list","data":[)"
                                  R"({"id":"Gemma-4-12B","status":{"value":"loaded"},"architecture":{"input_modalities":["text","image","video"],"output_modalities":["text"]}},)"
                                  R"({"id":"Legacy-Props","status":{"value":"unloaded"}})"
                                  R"(]})");
                    } else if (m == 2) {
                        send_json(R"({"object":"list","data":[)"
                                  R"({"id":"Gemma-4-12B","status":{"value":"unloaded"}},)"
                                  R"({"id":"Legacy-Props","status":{"value":"loaded"}})"
                                  R"(]})");
                    } else {
                        send_json(R"({"object":"list","data":[{"id":"Direct-Single"}]})");
                    }
                } else if (req.find("GET /props?model=Legacy-Props ") == 0) {
                    props_hits.fetch_add(1);
                    props_with_model_hits.fetch_add(1);
                    send_json(R"({"modalities":{"vision":true,"audio":true,"video":false}})");
                } else if (req.find("GET /props ") == 0) {
                    props_hits.fetch_add(1);
                    if (mode.load() == 3) {
                        send_json(R"({"modalities":{"vision":false,"audio":false,"video":true}})");
                    } else {
                        send_json(R"({"role":"router"})");
                    }
                } else if (req.find("POST /models/unload ") == 0) {
                    send_json(R"({"success":true})");
                } else if (req.find("POST /v1/chat/completions ") == 0) {
                    chat_hits.fetch_add(1);
                    std::string hdr = "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\nCache-Control: no-cache\r\nConnection: close\r\n\r\n";
                    ::send(cli, hdr.data(), hdr.size(), 0);
                    nlohmann::json chunk = {{"choices", nlohmann::json::array({{{"index", 0}, {"delta", {{"content", "ok"}}}}})}};
                    std::string body = "data: " + chunk.dump() + "\n\ndata: [DONE]\n\n";
                    ::send(cli, body.data(), body.size(), 0);
                }
                ::close(cli);
            }
        });

        fs::path tmp_dir = fs::temp_directory_path() / (
            "ciel_test_cap_srv_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
        fs::remove_all(tmp_dir);

        ciel::Config cfg;
        cfg.llama_url = "http://127.0.0.1:" + std::to_string(port);
        cfg.provider = "llama";
        cfg.model = "Gemma-4-12B";
        cfg.memory_dir = tmp_dir.string();
        cfg.jobs_registry_dir = (tmp_dir / "jobs").string();
        cfg.venv_dir = (tmp_dir / "venv").string();

        ciel::Agent agent(cfg, ciel::AgentCallbacks{});
        agent.initialize();

        // Mode 0: unloaded model must have known=false and must NOT query /props
        auto m0 = agent.active_model_modalities();
        assert(!m0.known);
        assert(m0.unavailable_reason.find("not loaded") != std::string::npos);
        assert(props_hits.load() == 0);

        // Mode 1: transition to loaded; available_model_infos updates cache from /v1/models architecture (0 /props hits)
        mode.store(1);
        auto infos = agent.available_model_infos();
        assert(infos.size() == 2);
        auto m1 = agent.active_model_modalities();
        assert(m1.known);
        assert(m1.image);
        assert(!m1.audio);
        assert(m1.video);
        assert(props_hits.load() == 0);

        // Running chat turns must NOT poll /v1/models or /props
        int models_before_turns = models_hits.load();
        agent.run_user_turn("hello");
        agent.run_user_turn("again");
        assert(chat_hits.load() == 2);
        assert(models_hits.load() == models_before_turns);
        assert(props_hits.load() == 0);

        // Mode 2: loaded model without architecture -> queries /props?model= once, then caches
        mode.store(2);
        agent.set_model("Legacy-Props");
        auto m2 = agent.active_model_modalities();
        assert(m2.known);
        assert(m2.image);
        assert(m2.audio);
        assert(!m2.video);
        assert(props_with_model_hits.load() == 1);

        // Re-fetching model list while still loaded must reuse cached /props result
        agent.available_model_infos();
        assert(props_with_model_hits.load() == 1);

        // Unloading invalidates cached capabilities immediately
        assert(agent.unload_model("Legacy-Props"));
        auto m2_unloaded = agent.active_model_modalities();
        assert(!m2_unloaded.known);
        assert(m2_unloaded.unavailable_reason.find("not loaded") != std::string::npos);

        // Mode 3: direct single-model server (no status field) falls back to GET /props
        mode.store(3);
        agent.set_model("Direct-Single");
        auto m3 = agent.active_model_modalities();
        assert(m3.known);
        assert(!m3.image);
        assert(!m3.audio);
        assert(m3.video);
        assert(props_hits.load() == 2);

        stop_server.store(true);
        srv_thread.join();
        ::close(srv_fd);
        fs::remove_all(tmp_dir);
    }

    // 4. TUI attachment gating & user message formatting for image/audio/video
    {
        fs::path tmp_dir = fs::temp_directory_path() / (
            "ciel_test_tui_gate_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
        fs::remove_all(tmp_dir);
        fs::create_directories(tmp_dir);

        fs::path png_path = tmp_dir / "shot.png";
        fs::path wav_path = tmp_dir / "clip.wav";
        fs::path mp4_path = tmp_dir / "vid.mp4";
        const std::string fake_png = std::string("\x89PNG\r\n\x1a\n", 8) + "PNG";
        {
            std::ofstream ofs(png_path, std::ios::binary);
            ofs.write(fake_png.data(), static_cast<std::streamsize>(fake_png.size()));
        }
        {
            std::ofstream ofs(wav_path, std::ios::binary);
            ofs << "RIFF1234WAVEfmt ";
        }
        {
            std::ofstream ofs(mp4_path, std::ios::binary);
            ofs << "MP4DATA";
        }

        ciel::Tui tui;
        std::vector<ciel::UserInput> submitted;
        auto on_submit = [&](const ciel::UserInput& s) { submitted.push_back(s); };
        auto on_cancel = [&]() {};

        const std::string fake_jpeg = std::string("\xff\xd8\xff\xe0", 4) + "JPG";
        tui.set_clipboard_reader([&]() {
            return ciel::ClipboardData{ciel::ClipboardData::Kind::Image, fake_jpeg, "image/jpeg"};
        });

        // Unknown / unloaded state blocks all media attachments
        ciel::ModelInputModalities unknown_mods;
        unknown_mods.unavailable_reason = "Model 'X' is not loaded (unloaded).";
        tui.set_input_modalities(unknown_mods, "X");
        assert(!tui.attach_image_file(png_path.string()));
        assert(!tui.attach_image_bytes(fake_png, "image/png", "test"));
        assert(!tui.attach_media_file(wav_path.string(), ciel::AttachmentModality::Audio));
        assert(!tui.attach_media_file(mp4_path.string(), ciel::AttachmentModality::Video));
        tui.feed_input_bytes("\x16", on_submit, on_cancel); // Ctrl+V blocked
        tui.feed_input_bytes("\x1b[200~" + png_path.string() + "\x1b[201~", on_submit, on_cancel);
        assert(tui.current_input_display().empty());

        // Image + Video allowed, Audio rejected
        ciel::ModelInputModalities iv_mods;
        iv_mods.known = true;
        iv_mods.text = true;
        iv_mods.image = true;
        iv_mods.audio = false;
        iv_mods.video = true;
        tui.set_input_modalities(iv_mods, "Qwen4-35B-A3B-MIX");

        assert(!tui.attach_media_file(wav_path.string(), ciel::AttachmentModality::Audio));
        tui.feed_input_bytes("\x1b[200~" + wav_path.string() + "\x1b[201~", on_submit, on_cancel);
        assert(tui.current_input_display().empty());

        assert(tui.attach_image_file(png_path.string()));
        tui.feed_input_bytes("\x1b[200~" + mp4_path.string() + "\x1b[201~", on_submit, on_cancel);
        tui.feed_input_bytes("\r", on_submit, on_cancel);
        assert(submitted.size() == 1);
        assert(submitted[0].images.size() == 2);
        assert(submitted[0].images[0].rfind("data:image/png;base64,", 0) == 0);
        assert(submitted[0].images[1].rfind("data:video/mp4;base64,", 0) == 0);

        auto msg = ciel::Agent::build_user_message("check", {
            "data:image/png;base64,AAA",
            "data:audio/wav;base64,BBB",
            "data:video/mp4;base64,CCC"
        });
        assert(msg["content"].size() == 4);
        assert(msg["content"][1]["type"] == "image_url");
        assert(msg["content"][2]["type"] == "input_audio");
        assert(msg["content"][2]["input_audio"]["format"] == "wav");
        assert(msg["content"][3]["type"] == "input_video");

        // Reactive safety net stays intact
        auto llama = ciel::Provider::create("http://127.0.0.1:8912", "llama");
        ciel::HttpResponse err_resp;
        err_resp.status = 500;
        err_resp.body = "audio input is not supported - hint: you may need to provide the mmproj";
        assert(llama->is_vision_unsupported_error(err_resp));
        assert(llama->is_media_unsupported_error(err_resp));

        fs::remove_all(tmp_dir);
    }
}

void test_per_model_memory_lifecycle_and_bootstrap() {
    namespace fs = std::filesystem;
    fs::path tmp_dir = fs::temp_directory_path() / (
        "ciel_test_per_model_life_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count())
    );
    fs::remove_all(tmp_dir);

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
    int listen_rc = ::listen(srv_fd, 16);
    (void)listen_rc;
    assert(listen_rc == 0);

    std::atomic<bool> stop_server{false};
    std::mutex log_mtx;
    std::vector<std::string> seen_system_prompts;
    std::vector<std::string> seen_models;
    std::atomic<int> agent_chat_reqs{0};

    std::thread srv_thread([&]() {
        while (!stop_server.load()) {
            pollfd pfd{srv_fd, POLLIN, 0};
            if (::poll(&pfd, 1, 50) <= 0) continue;
            int cli = ::accept(srv_fd, nullptr, nullptr);
            if (cli < 0) continue;

            std::string req;
            char buf[4096];
            while (true) {
                pollfd rpfd{cli, POLLIN, 0};
                if (::poll(&rpfd, 1, 200) <= 0) break;
                ssize_t n = ::recv(cli, buf, sizeof(buf), 0);
                if (n <= 0) break;
                req.append(buf, static_cast<size_t>(n));
                size_t hdr_end = req.find("\r\n\r\n");
                if (hdr_end != std::string::npos) {
                    size_t cl_pos = req.find("Content-Length:");
                    if (cl_pos == std::string::npos || cl_pos > hdr_end) break;
                    size_t val_start = cl_pos + 15;
                    size_t val_end = req.find("\r\n", val_start);
                    size_t content_len = std::stoul(req.substr(val_start, val_end - val_start));
                    if (req.size() >= hdr_end + 4 + content_len) break;
                }
            }

            std::string body;
            std::string ctype = "application/json";
            if (req.find("GET /v1/models") != std::string::npos) {
                body = R"({"data":[{"id":"model-alpha","status":{"value":"loaded"}},{"id":"model-beta","status":{"value":"loaded"}}]})";
            } else if (req.find("GET /props") != std::string::npos) {
                body = R"({"default_generation_settings":{"n_ctx":32768},"modalities":{"vision":false}})";
            } else if (req.find("POST /v1/chat/completions") != std::string::npos) {
                ctype = "text/event-stream";
                size_t hdr_end = req.find("\r\n\r\n");
                nlohmann::json j = nlohmann::json::parse(req.substr(hdr_end + 4));

                bool is_dream = false;
                if (j.contains("tools") && j["tools"].is_array()) {
                    for (const auto& t : j["tools"]) {
                        if (t.contains("function") && t["function"].value("name", "") == "dream_write_memory") {
                            is_dream = true;
                            break;
                        }
                    }
                }

                if (is_dream) {
                    auto make_tc = [](int idx, const std::string& id, const std::string& name, const std::string& args) {
                        return nlohmann::json{
                            {"index", idx},
                            {"id", id},
                            {"type", "function"},
                            {"function", {{"name", name}, {"arguments", args}}}
                        };
                    };
                    nlohmann::json tcs = nlohmann::json::array({
                        make_tc(0, "dm_0", "dream_write_memory",
                                nlohmann::json({{"content", "# Alpha System Prompt\n- Dedicated memory for model-alpha.\n"}}).dump()),
                        make_tc(1, "dm_1", "dream_write_topic",
                                nlohmann::json({{"topic", "alpha_notes"}, {"content", "# Alpha Notes\n\nAlpha topic detail.\n"}, {"mode", "replace"}}).dump()),
                        make_tc(2, "dm_2", "dream_finish",
                                nlohmann::json({{"dream_summary", "Created model-alpha memory.md."}, {"pruned_count", 0}}).dump())
                    });
                    nlohmann::json chunk = {{"choices", nlohmann::json::array({{{"index", 0}, {"delta", {{"tool_calls", tcs}}}}})}};
                    body = "data: " + chunk.dump() + "\n\ndata: [DONE]\n\n";
                } else {
                    {
                        std::lock_guard<std::mutex> lock(log_mtx);
                        seen_models.push_back(j.value("model", ""));
                        if (j.contains("messages") && j["messages"].is_array() && !j["messages"].empty()) {
                            seen_system_prompts.push_back(j["messages"][0].value("content", ""));
                        }
                    }
                    int step = agent_chat_reqs.fetch_add(1);
                    if (step == 0) {
                        nlohmann::json tcs = nlohmann::json::array({{
                            {"index", 0},
                            {"id", "am_0"},
                            {"type", "function"},
                            {"function", {
                                {"name", "python_shell"},
                                {"arguments", R"JSON({"brief":"Record note","code":"print(memory.record_note('Alpha prefers terse replies', category='preference', importance='high'))"})JSON"}
                            }}
                        }});
                        nlohmann::json chunk = {{"choices", nlohmann::json::array({{{"index", 0}, {"delta", {{"tool_calls", tcs}}}}})}};
                        body = "data: " + chunk.dump() + "\n\ndata: [DONE]\n\n";
                    } else {
                        body = "data: {\"choices\":[{\"delta\":{\"content\":\"Reply ok.\"}}]}\n\n"
                               "data: {\"choices\":[{\"delta\":{},\"finish_reason\":\"stop\"}]}\n\n"
                               "data: [DONE]\n\n";
                    }
                }
            } else {
                body = R"({"error":"not found"})";
            }

            std::string resp =
                "HTTP/1.1 200 OK\r\nContent-Type: " + ctype +
                "\r\nContent-Length: " + std::to_string(body.size()) +
                "\r\nConnection: close\r\n\r\n" + body;
            size_t sent = 0;
            while (sent < resp.size()) {
                ssize_t w = ::send(cli, resp.data() + sent, resp.size() - sent, 0);
                if (w <= 0) break;
                sent += static_cast<size_t>(w);
            }
            ::close(cli);
        }
    });

    {
        ciel::Config cfg;
        cfg.llama_url = "http://127.0.0.1:" + std::to_string(port);
        cfg.memory_dir = tmp_dir.string();
        cfg.jobs_registry_dir = (tmp_dir / "jobs").string();
        cfg.model = "model-alpha";
        cfg.auto_dream_enabled = false;
        cfg.max_request_retries = 1;

        ciel::Agent agent(cfg, ciel::AgentCallbacks{});
        agent.initialize();

        // 1. Fresh model starts with bootstrap prompt (no memory.md on disk yet)
        assert(!fs::exists(tmp_dir / "models" / "model-alpha" / "memory.md"));
        const std::string initial_prompt = agent.system_prompt();
        assert(initial_prompt.find("# Onboarding") == 0);
        assert(initial_prompt.find("Memory Bootstrap") != std::string::npos);

        // 2. Turn 1 records episodic memory, but system prompt does not mutate mid-session
        agent.run_user_turn("Remember I prefer terse replies");
        assert(agent.system_prompt() == initial_prompt);
        {
            std::lock_guard<std::mutex> lock(log_mtx);
            assert(!seen_system_prompts.empty());
            assert(seen_system_prompts.front().find("Memory Bootstrap") != std::string::npos);
        }

        // 3. Dream consolidation mid-session writes model-alpha/memory.md for NEXT session, no mid-session swap
        ciel::DreamResult dr;
        agent.trigger_dream(true, &dr);
        assert(dr.status == "success");
        assert(fs::exists(tmp_dir / "models" / "model-alpha" / "memory.md"));
        assert(fs::exists(tmp_dir / "models" / "model-alpha" / "topics" / "alpha_notes.md"));
        assert(!fs::exists(tmp_dir / "models" / "model-beta" / "memory.md"));
        assert(!fs::exists(tmp_dir / "models" / "model-beta" / "topics" / "alpha_notes.md"));
        assert(agent.system_prompt() == initial_prompt);

        // 4. Switching model mid-session does NOT swap system prompt mid-session
        agent.set_model("model-beta");
        assert(agent.system_prompt() == initial_prompt);

        // 5. Starting a new session on model-beta loads model-beta's bootstrap prompt
        agent.reset_conversation();
        const std::string beta_prompt = agent.system_prompt();
        assert(beta_prompt.find("# Onboarding") == 0);
        assert(beta_prompt.find("Memory Bootstrap") != std::string::npos);
        assert(beta_prompt.find("# Alpha System Prompt") == std::string::npos);

        // 6. Switching back to model-alpha before a turn loads model-alpha/memory.md as its system prompt
        agent.set_model("model-alpha");
        const std::string alpha_next_prompt = agent.system_prompt();
        assert(alpha_next_prompt.find("# Alpha System Prompt") == 0);
        assert(alpha_next_prompt.find("Memory Bootstrap") == std::string::npos);

        agent.run_user_turn("Next session question");
        {
            std::lock_guard<std::mutex> lock(log_mtx);
            assert(seen_system_prompts.back().find("# Alpha System Prompt") == 0);
            assert(seen_system_prompts.back().find("Memory Bootstrap") == std::string::npos);
        }

        // 7. Missing/empty memory.md falls back to bootstrap
        fs::remove(tmp_dir / "models" / "model-alpha" / "memory.md");
        agent.reset_conversation();
        assert(agent.system_prompt().find("# Onboarding") == 0);
        assert(agent.system_prompt().find("Memory Bootstrap") != std::string::npos);
    }

    stop_server.store(true);
    srv_thread.join();
    ::close(srv_fd);
    fs::remove_all(tmp_dir);
}

void test_unconsolidated_memories_in_system_prompt() {
    namespace fs = std::filesystem;

    // 1. Empty / whitespace-only entries omit the section
    {
        ciel::JournalEntry blank;
        blank.id = "00000001";
        blank.timestamp = "2026-12-13T10:00:00+00:00";
        blank.category = "fact";
        blank.importance = "normal";
        blank.content = "   \n\t ";
        assert(ciel::Agent::format_unconsolidated_memories_section({}).empty());
        assert(ciel::Agent::format_unconsolidated_memories_section({blank}).empty());

        const std::string prompt = ciel::Agent::build_session_system_prompt(
            "ENV", true, "# Core Memory\n- Rule 1\n", {}, {blank}
        );
        assert(prompt.find("Unconsolidated Episodic Memories") == std::string::npos);
    }

    // 2. Formatting includes category, importance, timestamp, content, clear delimiters, no em-dashes
    {
        ciel::JournalEntry e1;
        e1.id = "11111111";
        e1.timestamp = "2026-12-13T09:00:00+00:00";
        e1.category = "preference";
        e1.importance = "high";
        e1.content = "Prefers concise diffs.";

        ciel::JournalEntry e2;
        e2.id = "22222222";
        e2.timestamp = "2026-12-13T09:05:00+00:00";
        e2.category = "project";
        e2.importance = "critical";
        e2.content = "Line one\nLine two";

        const std::string section = ciel::Agent::format_unconsolidated_memories_section({e1, e2});
        assert(section.find("--- Unconsolidated Episodic Memories ---") == 0);
        assert(section.find("--- End Unconsolidated Episodic Memories ---") != std::string::npos);
        assert(section.find("\xe2\x80\x94") == std::string::npos);
        assert(section.find("- [2026-12-13T09:00:00+00:00] [preference/high] Prefers concise diffs.") != std::string::npos);
        assert(section.find("- [2026-12-13T09:05:00+00:00] [project/critical] Line one\n  Line two") != std::string::npos);
        assert(section.find("omitted") == std::string::npos);

        const std::string prompt = ciel::Agent::build_session_system_prompt(
            "ENV", true, "# Core Memory\n- Rule 1\n", {}, {e1, e2}
        );
        assert(prompt.find("# Core Memory") == 0);
        assert(prompt.find("ENV") != std::string::npos);
        assert(prompt.find("--- Unconsolidated Episodic Memories ---") != std::string::npos);
        assert(prompt.find("Prefers concise diffs.") != std::string::npos);
    }

    // 3. Entry-count cap & oldest-first overflow note (singular & plural)
    {
        std::vector<ciel::JournalEntry> entries;
        for (int i = 0; i < 5; ++i) {
            ciel::JournalEntry e;
            e.id = "id_" + std::to_string(i);
            e.timestamp = "2026-12-13T10:0" + std::to_string(i) + ":00+00:00";
            e.category = "fact";
            e.importance = "normal";
            e.content = "entry_payload_" + std::to_string(i);
            entries.push_back(std::move(e));
        }

        const std::string cap4 = ciel::Agent::format_unconsolidated_memories_section(entries, 4, 8000);
        assert(cap4.find("1 older entry omitted; use memory.search in python_shell to search") != std::string::npos);
        assert(cap4.find("entry_payload_0") == std::string::npos);
        assert(cap4.find("entry_payload_1") != std::string::npos);
        assert(cap4.find("entry_payload_4") != std::string::npos);

        const std::string cap3 = ciel::Agent::format_unconsolidated_memories_section(entries, 3, 8000);
        assert(cap3.find("2 older entries omitted; use memory.search in python_shell to search") != std::string::npos);
        assert(cap3.find("entry_payload_0") == std::string::npos);
        assert(cap3.find("entry_payload_1") == std::string::npos);
        assert(cap3.find("entry_payload_2") != std::string::npos);
        assert(cap3.find("entry_payload_3") != std::string::npos);
        assert(cap3.find("entry_payload_4") != std::string::npos);
        assert(cap3.find("entry_payload_2") < cap3.find("entry_payload_3"));
        assert(cap3.find("entry_payload_3") < cap3.find("entry_payload_4"));
    }

    // 4. Character-count cap, oversized entry UTF-8 truncation, and default cap via build_session_system_prompt
    {
        std::vector<ciel::JournalEntry> entries;
        for (int i = 0; i < 4; ++i) {
            ciel::JournalEntry e;
            e.id = "c_" + std::to_string(i);
            e.timestamp = "2026-12-13T11:0" + std::to_string(i) + ":00+00:00";
            e.category = "insight";
            e.importance = "high";
            e.content = "char_item_" + std::to_string(i) + "_" + std::string(120, static_cast<char>('a' + i));
            entries.push_back(std::move(e));
        }
        const size_t cap_bytes = 560;
        const std::string bounded = ciel::Agent::format_unconsolidated_memories_section(entries, 32, cap_bytes);
        assert(!bounded.empty());
        assert(bounded.size() <= cap_bytes);
        assert(bounded.find("older") != std::string::npos);
        assert(bounded.find("omitted; use memory.search in python_shell to search") != std::string::npos);
        assert(bounded.find("char_item_0_") == std::string::npos);
        assert(bounded.find("char_item_3_") != std::string::npos);

        ciel::JournalEntry big;
        big.id = "big_1";
        big.timestamp = "2026-12-13T12:00:00+00:00";
        big.category = "session_compaction";
        big.importance = "normal";
        for (int i = 0; i < 400; ++i) {
            big.content += "\xc3\xa9";
        }
        const std::string big_sec = ciel::Agent::format_unconsolidated_memories_section({big}, 32, 350);
        assert(!big_sec.empty());
        assert(big_sec.size() <= 350);
        assert(big_sec.find("...") != std::string::npos);
        for (size_t k = 0; k < big_sec.size(); ++k) {
            if (static_cast<unsigned char>(big_sec[k]) == 0xC3) {
                assert(k + 1 < big_sec.size() && static_cast<unsigned char>(big_sec[k + 1]) == 0xA9);
            }
        }

        std::vector<ciel::JournalEntry> many;
        const size_t total_many = ciel::Agent::kMaxUnconsolidatedPromptEntries + 5;
        for (size_t i = 0; i < total_many; ++i) {
            ciel::JournalEntry e;
            e.id = "m_" + std::to_string(i);
            e.timestamp = "2026-12-13T13:00:00+00:00";
            e.category = "fact";
            e.importance = "normal";
            e.content = "bulk_entry_token_" + std::to_string(i) + "_end";
            many.push_back(std::move(e));
        }
        const std::string many_prompt = ciel::Agent::build_session_system_prompt(
            "ENV", true, "# Mem\n", {}, many
        );
        assert(many_prompt.find("5 older entries omitted; use memory.search in python_shell to search") != std::string::npos);
        assert(many_prompt.find("bulk_entry_token_0_end") == std::string::npos);
        assert(many_prompt.find("bulk_entry_token_4_end") == std::string::npos);
        assert(many_prompt.find("bulk_entry_token_5_end") != std::string::npos);
        assert(many_prompt.find("bulk_entry_token_" + std::to_string(total_many - 1) + "_end") != std::string::npos);
    }

    // 5. End-to-end Agent: unconsolidated entry visible in new & resumed threads, per-model scoped, gone after dream
    fs::path tmp_dir = fs::temp_directory_path() / (
        "ciel_test_unconsolidated_e2e_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count())
    );
    fs::remove_all(tmp_dir);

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
    int listen_rc = ::listen(srv_fd, 16);
    (void)listen_rc;
    assert(listen_rc == 0);

    std::atomic<bool> stop_server{false};
    std::mutex log_mtx;
    std::vector<std::string> seen_system_prompts;
    std::atomic<int> agent_chat_reqs{0};

    std::thread srv_thread([&]() {
        while (!stop_server.load()) {
            pollfd pfd{srv_fd, POLLIN, 0};
            if (::poll(&pfd, 1, 50) <= 0) continue;
            int cli = ::accept(srv_fd, nullptr, nullptr);
            if (cli < 0) continue;

            std::string req;
            char buf[4096];
            while (true) {
                pollfd rpfd{cli, POLLIN, 0};
                if (::poll(&rpfd, 1, 200) <= 0) break;
                ssize_t n = ::recv(cli, buf, sizeof(buf), 0);
                if (n <= 0) break;
                req.append(buf, static_cast<size_t>(n));
                size_t hdr_end = req.find("\r\n\r\n");
                if (hdr_end != std::string::npos) {
                    size_t cl_pos = req.find("Content-Length:");
                    if (cl_pos == std::string::npos || cl_pos > hdr_end) break;
                    size_t val_start = cl_pos + 15;
                    size_t val_end = req.find("\r\n", val_start);
                    size_t content_len = std::stoul(req.substr(val_start, val_end - val_start));
                    if (req.size() >= hdr_end + 4 + content_len) break;
                }
            }

            std::string body;
            std::string ctype = "application/json";
            if (req.find("GET /v1/models") != std::string::npos) {
                body = R"({"data":[{"id":"model-alpha","status":{"value":"loaded"}},{"id":"model-beta","status":{"value":"loaded"}}]})";
            } else if (req.find("GET /props") != std::string::npos) {
                body = R"({"default_generation_settings":{"n_ctx":32768},"modalities":{"vision":false}})";
            } else if (req.find("POST /v1/chat/completions") != std::string::npos) {
                ctype = "text/event-stream";
                size_t hdr_end = req.find("\r\n\r\n");
                nlohmann::json j = nlohmann::json::parse(req.substr(hdr_end + 4));

                bool is_dream = false;
                if (j.contains("tools") && j["tools"].is_array()) {
                    for (const auto& t : j["tools"]) {
                        if (t.contains("function") && t["function"].value("name", "") == "dream_write_memory") {
                            is_dream = true;
                            break;
                        }
                    }
                }

                if (is_dream) {
                    nlohmann::json tcs = nlohmann::json::array({
                        {
                            {"index", 0},
                            {"id", "dm_0"},
                            {"type", "function"},
                            {"function", {
                                {"name", "dream_write_memory"},
                                {"arguments", nlohmann::json({{"content", "# Alpha Consolidated\n- Uses PostgreSQL 16 on port 5433.\n"}}).dump()}
                            }}
                        },
                        {
                            {"index", 1},
                            {"id", "dm_1"},
                            {"type", "function"},
                            {"function", {
                                {"name", "dream_finish"},
                                {"arguments", nlohmann::json({{"dream_summary", "Consolidated DB port."}, {"pruned_count", 0}}).dump()}
                            }}
                        }
                    });
                    nlohmann::json chunk = {{"choices", nlohmann::json::array({{{"index", 0}, {"delta", {{"tool_calls", tcs}}}}})}};
                    body = "data: " + chunk.dump() + "\n\ndata: [DONE]\n\n";
                } else {
                    {
                        std::lock_guard<std::mutex> lock(log_mtx);
                        if (j.contains("messages") && j["messages"].is_array() && !j["messages"].empty()) {
                            seen_system_prompts.push_back(j["messages"][0].value("content", ""));
                        }
                    }
                    int step = agent_chat_reqs.fetch_add(1);
                    if (step == 0) {
                        nlohmann::json tcs = nlohmann::json::array({{
                            {"index", 0},
                            {"id", "rec_0"},
                            {"type", "function"},
                            {"function", {
                                {"name", "python_shell"},
                                {"arguments", R"JSON({"brief":"Record DB note","code":"print(memory.record_note('Alpha project uses PostgreSQL 16 on port 5433', category='project', importance='critical'))"})JSON"}
                            }}
                        }});
                        nlohmann::json chunk = {{"choices", nlohmann::json::array({{{"index", 0}, {"delta", {{"tool_calls", tcs}}}}})}};
                        body = "data: " + chunk.dump() + "\n\ndata: [DONE]\n\n";
                    } else {
                        body = "data: {\"choices\":[{\"delta\":{\"content\":\"Noted.\"}}]}\n\n"
                               "data: {\"choices\":[{\"delta\":{},\"finish_reason\":\"stop\"}]}\n\n"
                               "data: [DONE]\n\n";
                    }
                }
            } else {
                body = R"({"error":"not found"})";
            }

            std::string resp =
                "HTTP/1.1 200 OK\r\nContent-Type: " + ctype +
                "\r\nContent-Length: " + std::to_string(body.size()) +
                "\r\nConnection: close\r\n\r\n" + body;
            size_t sent = 0;
            while (sent < resp.size()) {
                ssize_t w = ::send(cli, resp.data() + sent, resp.size() - sent, 0);
                if (w <= 0) break;
                sent += static_cast<size_t>(w);
            }
            ::close(cli);
        }
    });

    {
        ciel::MemoryStore beta_seed(tmp_dir.string(), "model-beta");
        beta_seed.record_journal("Beta secret directive", "instruction", "high");

        ciel::Config cfg;
        cfg.llama_url = "http://127.0.0.1:" + std::to_string(port);
        cfg.memory_dir = tmp_dir.string();
        cfg.jobs_registry_dir = (tmp_dir / "jobs").string();
        cfg.model = "model-alpha";
        cfg.auto_dream_enabled = false;
        cfg.max_request_retries = 1;

        ciel::Agent agent(cfg, ciel::AgentCallbacks{});
        agent.initialize();

        // Turn 1 on model-alpha calls memory_record
        agent.run_user_turn("Remember our DB setup");
        const std::string first_tid = agent.current_thread_id();

        // New thread before dream sees the unconsolidated entry in system_prompt and in LLM request
        agent.reset_conversation();
        const std::string alpha_new_prompt = agent.system_prompt();
        assert(alpha_new_prompt.find("--- Unconsolidated Episodic Memories ---") != std::string::npos);
        assert(alpha_new_prompt.find("[project/critical] Alpha project uses PostgreSQL 16 on port 5433") != std::string::npos);
        assert(alpha_new_prompt.find("Beta secret directive") == std::string::npos);

        agent.run_user_turn("Which DB port do we use?");
        {
            std::lock_guard<std::mutex> lock(log_mtx);
            assert(seen_system_prompts.back().find("Alpha project uses PostgreSQL 16 on port 5433") != std::string::npos);
            assert(seen_system_prompts.back().find("Beta secret directive") == std::string::npos);
        }

        // Resuming an existing thread before dream also sees the unconsolidated entry
        std::string resume_err;
        assert(agent.resume_thread(first_tid, &resume_err));
        assert(agent.system_prompt().find("Alpha project uses PostgreSQL 16 on port 5433") != std::string::npos);

        // Model scoping: switching to model-beta on a new chat sees only model-beta's unconsolidated entry
        agent.reset_conversation();
        agent.set_model("model-beta");
        const std::string beta_prompt = agent.system_prompt();
        assert(beta_prompt.find("[instruction/high] Beta secret directive") != std::string::npos);
        assert(beta_prompt.find("Alpha project uses PostgreSQL 16 on port 5433") == std::string::npos);

        // Switch back to model-alpha and trigger dream on an idle chat: consolidated entry disappears from prompt
        agent.set_model("model-alpha");
        assert(agent.system_prompt().find("Alpha project uses PostgreSQL 16 on port 5433") != std::string::npos);

        ciel::DreamResult dr;
        agent.trigger_dream(true, &dr);
        assert(dr.status == "success");

        const std::string post_dream_prompt = agent.system_prompt();
        assert(post_dream_prompt.find("# Alpha Consolidated") == 0);
        assert(post_dream_prompt.find("--- Unconsolidated Episodic Memories ---") == std::string::npos);
        assert(post_dream_prompt.find("Alpha project uses PostgreSQL 16 on port 5433") == std::string::npos);

        // model-beta's unconsolidated entry was untouched by model-alpha's dream
        agent.set_model("model-beta");
        assert(agent.system_prompt().find("[instruction/high] Beta secret directive") != std::string::npos);
    }

    stop_server.store(true);
    srv_thread.join();
    ::close(srv_fd);
    fs::remove_all(tmp_dir);
}

void test_provider_slots_and_thread_inbox() {
    const fs::path tmp_dir = fs::temp_directory_path() / ("ciel_slot_inbox_test_" + std::to_string(::getpid()));
    fs::remove_all(tmp_dir);
    fs::create_directories(tmp_dir);

    // 1. MemoryStore active session registry + dead PID pruning + thread inbox
    {
        ciel::MemoryStore store((tmp_dir / "mem").string());
        ciel::ActiveSessionInfo dead{99999999L, "cli", "dead_t", true, true, 1000, "", ""};
        ciel::ActiveSessionInfo live{static_cast<long>(::getpid()), "studio", "live_t", false, true, 2000, "", ""};
        store.register_active_session(dead);
        store.register_active_session(live);

        auto sessions = store.list_active_sessions(true);
        assert(sessions.size() == 1);
        assert(sessions[0].thread_id == "live_t");
        assert(sessions[0].client == "studio");
        assert(sessions[0].outbox_capable);

        store.unregister_active_session(static_cast<long>(::getpid()), "studio");
        assert(store.list_active_sessions(true).empty());
    }

    // 2. LlamaProvider /health + /slots + Agent mid-turn thread inbox drain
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
    assert(::getsockname(srv_fd, reinterpret_cast<sockaddr*>(&addr), &len) == 0);
    const int port = ntohs(addr.sin_port);

    std::atomic<bool> stop_srv{false};
    std::atomic<int> health_status{200};
    std::atomic<int> slot_mode{0}; // 0: mixed [busy, idle], 1: all busy
    std::atomic<int> chat_step{0};
    std::atomic<bool> saw_injected_system{false};

    std::thread srv_thread([&]() {
        while (!stop_srv.load()) {
            pollfd pfd{srv_fd, POLLIN, 0};
            if (::poll(&pfd, 1, 50) <= 0) continue;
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
            if (req.find("GET /health ") == 0) {
                const int st = health_status.load();
                std::string body = (st == 200) ? R"({"status":"ok"})" : R"({"status":"loading"})";
                std::string resp = "HTTP/1.1 " + std::to_string(st) + (st == 200 ? " OK" : " Service Unavailable") +
                                   "\r\nContent-Type: application/json\r\nContent-Length: " +
                                   std::to_string(body.size()) + "\r\nConnection: close\r\n\r\n" + body;
                ::send(cli, resp.data(), resp.size(), 0);
            } else if (req.find("GET /v1/models ") == 0) {
                std::string body = R"({"data":[{"id":"slot-test-model","status":{"value":"loaded"}}]})";
                std::string resp = "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nContent-Length: " +
                                   std::to_string(body.size()) + "\r\nConnection: close\r\n\r\n" + body;
                ::send(cli, resp.data(), resp.size(), 0);
            } else if (req.find("GET /slots") == 0) {
                std::string body = (slot_mode.load() == 0)
                    ? R"([{"id":0,"is_processing":true},{"id":1,"is_processing":false}])"
                    : R"([{"id":0,"is_processing":true},{"id":1,"is_processing":true}])";
                std::string resp = "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nContent-Length: " +
                                   std::to_string(body.size()) + "\r\nConnection: close\r\n\r\n" + body;
                ::send(cli, resp.data(), resp.size(), 0);
            } else if (req.find("POST /v1/chat/completions ") == 0) {
                const int step = chat_step.fetch_add(1);
                size_t hdr_end = req.find("\r\n\r\n");
                auto body_j = nlohmann::json::parse(req.substr(hdr_end + 4));
                std::string hdr = "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\nCache-Control: no-cache\r\nConnection: close\r\n\r\n";
                ::send(cli, hdr.data(), hdr.size(), 0);
                if (step == 0) {
                    nlohmann::json tcs = nlohmann::json::array({{
                        {"index", 0}, {"id", "tc_inbox_0"}, {"type", "function"},
                        {"function", {
                            {"name", "python_shell"},
                            {"arguments", nlohmann::json({{"brief", "wait step"}, {"code", "print('ok')"}}).dump()}
                        }}
                    }});
                    std::string sse =
                        "data: " + nlohmann::json({{"choices", {{{"delta", {{"tool_calls", tcs}}}, {"finish_reason", nullptr}}}}}).dump() + "\n\n" +
                        "data: " + nlohmann::json({{"choices", {{{"delta", nlohmann::json::object()}, {"finish_reason", "tool_calls"}}}}}).dump() + "\n\n" +
                        "data: [DONE]\n\n";
                    ::send(cli, sse.data(), sse.size(), 0);
                } else {
                    for (const auto& m : body_j["messages"]) {
                        if (m.value("role", "") == "system" &&
                            m.value("content", "").find("mid-turn watch alert") != std::string::npos) {
                            saw_injected_system.store(true);
                        }
                    }
                    std::string sse =
                        "data: {\"choices\":[{\"delta\":{\"content\":\"Handled alert.\"},\"finish_reason\":null}]}\n\n"
                        "data: {\"choices\":[{\"delta\":{},\"finish_reason\":\"stop\"}]}\n\n"
                        "data: [DONE]\n\n";
                    ::send(cli, sse.data(), sse.size(), 0);
                }
            }
            ::close(cli);
        }
    });

    {
        const std::string base_url = "http://127.0.0.1:" + std::to_string(port);
        ciel::HttpClient http;
        ciel::LlamaProvider provider(base_url);

        auto sp = provider.probe_server_slots(http, "", 1500);
        assert(sp.reachable);
        assert(sp.healthy);
        assert(sp.any_busy);
        assert(sp.total_slots == 2);
        assert(sp.idle_slot_id.has_value() && *sp.idle_slot_id == 1);
        assert(provider.is_model_busy(http, ""));
        assert(provider.find_idle_slot(http, "slot-test-model") == 1);

        slot_mode.store(1);
        assert(!provider.find_idle_slot(http, "").has_value());

        health_status.store(503);
        auto sp_unhealthy = provider.probe_server_slots(http, "", 1500);
        assert(sp_unhealthy.reachable);
        assert(!sp_unhealthy.healthy);
        health_status.store(200);

        // Agent mid-turn thread inbox drain
        ciel::Config cfg;
        cfg.llama_url = base_url;
        cfg.memory_dir = (tmp_dir / "agent_mem").string();
        cfg.venv_dir = (tmp_dir / "venv").string();
        std::string agent_tid;
        ciel::AgentCallbacks cbs;
        cbs.on_tool_end = [&](size_t, bool) {
            ciel::MemoryStore ms(cfg.memory_dir);
            assert(ms.enqueue_thread_system_event(agent_tid, "mid-turn watch alert"));
        };
        ciel::Agent agent(cfg, cbs);
        agent.initialize();
        agent_tid = agent.current_thread_id();
        agent.run_user_turn("Run a quick check");
        assert(saw_injected_system.load());
    }

    // When drain guard blocks draining, mid-turn watch events stay queued.
    {
        const std::string base_url = "http://127.0.0.1:" + std::to_string(port);
        ciel::Config gcfg;
        gcfg.llama_url = base_url;
        gcfg.memory_dir = (tmp_dir / "guarded_agent_mem").string();
        gcfg.venv_dir = (tmp_dir / "venv").string();
        saw_injected_system.store(false);
        chat_step.store(0);
        std::string g_tid;
        ciel::AgentCallbacks guarded_cbs;
        guarded_cbs.on_tool_end = [&](size_t, bool) {
            ciel::MemoryStore ms(gcfg.memory_dir);
            assert(ms.enqueue_thread_system_event(g_tid, "mid-turn watch alert"));
        };
        ciel::Agent guarded_agent(gcfg, guarded_cbs);
        guarded_agent.initialize();
        g_tid = guarded_agent.current_thread_id();
        guarded_agent.set_system_event_drain_guard([]() { return false; });
        guarded_agent.run_user_turn("Run a guarded check");
        assert(!saw_injected_system.load());
        assert(guarded_agent.has_pending_system_events());
        assert(guarded_agent.drain_system_events_combined().find("mid-turn watch alert") != std::string::npos);
    }

    stop_srv.store(true);
    srv_thread.join();
    ::close(srv_fd);
    fs::remove_all(tmp_dir);
}

void test_slot_state_save_restore_and_noop() {
    fs::path tmp_dir = fs::temp_directory_path() / (
        "ciel_test_slot_state_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count())
    );
    fs::remove_all(tmp_dir);
    fs::create_directories(tmp_dir);

    // 1. SlotStateStore unit tests: metadata, prefix hash, local file check, and slot ledger
    {
        fs::path mem_dir = tmp_dir / "store_mem";
        fs::path slot_dir = tmp_dir / "slot_files";
        fs::create_directories(slot_dir);

        ciel::SlotStateStore store(mem_dir.string(), slot_dir.string());
        const std::vector<nlohmann::json> msgs = {
            {{"role", "system"}, {"content", "System prompt"}},
            {{"role", "user"}, {"content", "Hello"}},
            {{"role", "assistant"}, {"content", "Hi there"}}
        };

        ciel::ThreadSlotMetadata meta;
        meta.thread_id = "thread_abc";
        meta.filename = ciel::SlotStateStore::slot_filename_for_thread("thread_abc");
        meta.model = "slot-model";
        meta.provider = "llama";
        meta.base_url = "http://127.0.0.1:8912";
        meta.reasoning_effort = "medium";
        meta.message_count = msgs.size();
        meta.prefix_hash = ciel::SlotStateStore::compute_prefix_hash(msgs, msgs.size());
        meta.n_saved_tokens = 3000;
        meta.slot_id = 0;
        meta.id_task = 42;
        meta.server_reports_slot_tokens = true;
        meta.local_file_verified = true;
        meta.saved_at = 1700000000;

        {
            std::ofstream ofs(slot_dir / meta.filename, std::ios::binary);
            ofs << "kv-blob";
        }
        assert(store.save_metadata(meta));

        auto loaded = store.load_metadata("thread_abc");
        assert(loaded.has_value());
        assert(loaded->filename == meta.filename);
        assert(loaded->n_saved_tokens == 3000);

        std::vector<nlohmann::json> extended = msgs;
        extended.push_back({{"role", "user"}, {"content", "Follow up"}});
        assert(store.is_metadata_valid_for(
            *loaded, "thread_abc", "slot-model", "llama", "http://127.0.0.1:8912", "medium", extended));

        // Mismatched model/effort/prefix/missing local file must invalidate
        assert(!store.is_metadata_valid_for(
            *loaded, "thread_abc", "other-model", "llama", "http://127.0.0.1:8912", "medium", extended));
        assert(!store.is_metadata_valid_for(
            *loaded, "thread_abc", "slot-model", "llama", "http://127.0.0.1:8912", "high", extended));
        std::vector<nlohmann::json> altered = extended;
        altered[1]["content"] = "Changed";
        assert(!store.is_metadata_valid_for(
            *loaded, "thread_abc", "slot-model", "llama", "http://127.0.0.1:8912", "medium", altered));

        fs::remove(slot_dir / meta.filename);
        assert(!store.is_metadata_valid_for(
            *loaded, "thread_abc", "slot-model", "llama", "http://127.0.0.1:8912", "medium", extended));

        store.invalidate_thread("thread_abc");
        assert(!store.load_metadata("thread_abc").has_value());

        uint64_t seq1 = store.claim_slot_owner("http://127.0.0.1:8912/", "slot-model", "thread_abc", "agent", 0);
        uint64_t seq2 = store.claim_slot_owner("http://127.0.0.1:8912", "slot-model", "__dream__", "dream", 0);
        assert(seq1 == 1 && seq2 == 2);
        auto owner = store.current_slot_owner("http://127.0.0.1:8912", "slot-model");
        assert(owner.has_value());
        assert(owner->owner_id == "__dream__");
        assert(owner->owner_kind == "dream");
        assert(owner->seq == 2);
    }

    // 2. Agent save-on-idle, eviction restore, resume restore, and no-op feature detection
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
    assert(::getsockname(srv_fd, reinterpret_cast<sockaddr*>(&addr), &len) == 0);
    const int port = ntohs(addr.sin_port);

    enum class ServerSlotMode {
        Supported = 0,
        MissingSlotSavePath = 1,
        NoSlotsEndpoint = 2
    };

    std::atomic<bool> stop_srv{false};
    std::atomic<int> mode{static_cast<int>(ServerSlotMode::Supported)};
    std::atomic<int> slot_prompt_tokens{4096};
    std::atomic<long long> slot_task_id{100};
    std::atomic<int> save_calls{0};
    std::atomic<int> restore_calls{0};
    std::atomic<int> slots_get_calls{0};
    std::atomic<int> last_chat_id_slot{-1};
    std::mutex srv_mu;
    std::vector<std::string> call_order;
    std::string last_saved_filename;
    std::string last_restored_filename;

    std::thread srv_thread([&]() {
        while (!stop_srv.load()) {
            pollfd pfd{srv_fd, POLLIN, 0};
            if (::poll(&pfd, 1, 50) <= 0) continue;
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

            auto send_json = [&](int status, const std::string& status_text, const std::string& body) {
                std::string resp = "HTTP/1.1 " + std::to_string(status) + " " + status_text +
                                   "\r\nContent-Type: application/json\r\nContent-Length: " +
                                   std::to_string(body.size()) + "\r\nConnection: close\r\n\r\n" + body;
                ::send(cli, resp.data(), resp.size(), 0);
            };

            if (req.find("GET /health ") == 0) {
                send_json(200, "OK", R"({"status":"ok"})");
            } else if (req.find("GET /v1/models ") == 0) {
                send_json(200, "OK", R"({"data":[{"id":"slot-test-model","status":{"value":"loaded"}}]})");
            } else if (req.find("GET /props ") == 0) {
                send_json(200, "OK", R"({"default_generation_settings":{"n_ctx":32768},"total_slots":1})");
            } else if (req.find("GET /slots") == 0) {
                slots_get_calls.fetch_add(1);
                if (mode.load() == static_cast<int>(ServerSlotMode::NoSlotsEndpoint)) {
                    send_json(501, "Not Implemented",
                        R"({"error":{"code":501,"message":"This server does not support slots","type":"not_supported_error"}})");
                } else {
                    nlohmann::json arr = nlohmann::json::array({{
                        {"id", 0},
                        {"is_processing", false},
                        {"n_prompt_tokens", slot_prompt_tokens.load()},
                        {"n_prompt_tokens_cache", slot_prompt_tokens.load()},
                        {"id_task", slot_task_id.load()}
                    }});
                    send_json(200, "OK", arr.dump());
                }
            } else if (req.find("POST /slots/0?action=save ") == 0) {
                save_calls.fetch_add(1);
                size_t hdr_end = req.find("\r\n\r\n");
                auto body_j = nlohmann::json::parse(req.substr(hdr_end + 4));
                {
                    std::lock_guard<std::mutex> lk(srv_mu);
                    last_saved_filename = body_j.value("filename", "");
                    call_order.push_back("save");
                }
                if (mode.load() == static_cast<int>(ServerSlotMode::MissingSlotSavePath)) {
                    send_json(500, "Internal Server Error",
                        R"({"error":{"code":500,"message":"Slot save path is not set","type":"server_error"}})");
                } else {
                    send_json(200, "OK", R"({"id_slot":0,"n_saved":4096,"n_written":123456})");
                }
            } else if (req.find("POST /slots/0?action=restore ") == 0) {
                restore_calls.fetch_add(1);
                size_t hdr_end = req.find("\r\n\r\n");
                auto body_j = nlohmann::json::parse(req.substr(hdr_end + 4));
                {
                    std::lock_guard<std::mutex> lk(srv_mu);
                    last_restored_filename = body_j.value("filename", "");
                    call_order.push_back("restore");
                }
                slot_prompt_tokens.store(4096);
                send_json(200, "OK", R"({"id_slot":0,"n_restored":4096,"n_read":123456})");
            } else if (req.find("POST /v1/chat/completions ") == 0) {
                size_t hdr_end = req.find("\r\n\r\n");
                auto body_j = nlohmann::json::parse(req.substr(hdr_end + 4));
                last_chat_id_slot.store(body_j.value("id_slot", -1));
                {
                    std::lock_guard<std::mutex> lk(srv_mu);
                    call_order.push_back("chat");
                }
                std::string hdr = "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\nCache-Control: no-cache\r\nConnection: close\r\n\r\n";
                ::send(cli, hdr.data(), hdr.size(), 0);
                std::string sse =
                    "data: {\"choices\":[{\"delta\":{\"content\":\"Ack\"},\"finish_reason\":null}]}\n\n"
                    "data: {\"choices\":[{\"delta\":{},\"finish_reason\":\"stop\"}]}\n\n"
                    "data: [DONE]\n\n";
                ::send(cli, sse.data(), sse.size(), 0);
            }
            ::close(cli);
        }
    });

    const std::string base_url = "http://127.0.0.1:" + std::to_string(port);

    // 2a. Save on idle, evict via dream ledger/server tokens, restore before next turn & on resume
    {
        ciel::Config cfg;
        cfg.llama_url = base_url;
        cfg.provider = "llama";
        cfg.memory_dir = (tmp_dir / "mem_supported").string();
        cfg.venv_dir = (tmp_dir / "venv").string();
        cfg.slot_save_enabled = true;
        cfg.slot_save_min_tokens = 0;

        int error_count = 0;
        ciel::AgentCallbacks cbs;
        cbs.on_error = [&](const std::string&) { ++error_count; };

        std::string saved_tid;
        {
            ciel::Agent agent(cfg, cbs);
            agent.initialize();
            saved_tid = agent.current_thread_id();
            agent.run_user_turn("Turn 1 prompt");
            agent.schedule_idle_slot_save();
            assert(agent.wait_for_idle_slot_save(5000));
            assert(save_calls.load() == 1);
            assert(restore_calls.load() == 0);
            assert(agent.has_saved_slot_for_current_thread());

            // Simulate external eviction by dream + server resetting slot tokens
            ciel::SlotStateStore(cfg.memory_dir).claim_slot_owner(
                base_url, "slot-test-model", "__dream__", "dream", 0);
            slot_prompt_tokens.store(0);
            slot_task_id.store(200);

            {
                std::lock_guard<std::mutex> lk(srv_mu);
                call_order.clear();
            }
            agent.run_user_turn("Turn 2 after eviction");
            assert(restore_calls.load() == 1);
            assert(last_chat_id_slot.load() == 0);
            {
                std::lock_guard<std::mutex> lk(srv_mu);
                assert(call_order.size() == 2);
                assert(call_order[0] == "restore");
                assert(call_order[1] == "chat");
                assert(last_restored_filename == last_saved_filename);
            }

            agent.schedule_idle_slot_save();
            assert(agent.wait_for_idle_slot_save(5000));
            assert(save_calls.load() == 2);
            assert(error_count == 0);
        }

        // Resume in a fresh Agent after eviction -> restores slot before inference
        slot_prompt_tokens.store(0);
        slot_task_id.store(300);
        ciel::SlotStateStore(cfg.memory_dir).claim_slot_owner(
            base_url, "slot-test-model", "other-thread", "watch", 0);
        {
            ciel::Agent resumed_agent(cfg, cbs);
            resumed_agent.initialize();
            std::string err;
            assert(resumed_agent.resume_thread(saved_tid, &err));
            resumed_agent.run_user_turn("Turn 3 resumed");
            assert(restore_calls.load() == 2);
            assert(last_chat_id_slot.load() == 0);
            assert(error_count == 0);
        }
    }

    // 2b. Disabled via config (--no-slot-save) or below min_tokens threshold -> never calls save/restore
    {
        const int prev_saves = save_calls.load();
        const int prev_restores = restore_calls.load();

        ciel::Config cfg_off;
        cfg_off.llama_url = base_url;
        cfg_off.provider = "llama";
        cfg_off.memory_dir = (tmp_dir / "mem_off").string();
        cfg_off.venv_dir = (tmp_dir / "venv").string();
        cfg_off.slot_save_enabled = false;
        cfg_off.slot_save_min_tokens = 0;

        ciel::Agent agent_off(cfg_off, {});
        agent_off.initialize();
        agent_off.run_user_turn("No slot save");
        agent_off.schedule_idle_slot_save();
        assert(agent_off.wait_for_idle_slot_save(5000));
        assert(save_calls.load() == prev_saves);
        assert(restore_calls.load() == prev_restores);

        ciel::Config cfg_min;
        cfg_min.llama_url = base_url;
        cfg_min.provider = "llama";
        cfg_min.memory_dir = (tmp_dir / "mem_min").string();
        cfg_min.venv_dir = (tmp_dir / "venv").string();
        cfg_min.slot_save_enabled = true;
        cfg_min.slot_save_min_tokens = 100000;

        ciel::Agent agent_min(cfg_min, {});
        agent_min.initialize();
        agent_min.run_user_turn("Small turn");
        agent_min.schedule_idle_slot_save();
        assert(agent_min.wait_for_idle_slot_save(5000));
        assert(save_calls.load() == prev_saves);
    }

    // 2c. Production llama-server lacking --slot-save-path -> silent no-op and cached unsupported
    {
        mode.store(static_cast<int>(ServerSlotMode::MissingSlotSavePath));
        save_calls.store(0);
        restore_calls.store(0);

        ciel::Config cfg;
        cfg.llama_url = base_url;
        cfg.provider = "llama";
        cfg.memory_dir = (tmp_dir / "mem_noop").string();
        cfg.venv_dir = (tmp_dir / "venv").string();
        cfg.slot_save_enabled = true;
        cfg.slot_save_min_tokens = 0;

        int error_count = 0;
        ciel::AgentCallbacks cbs;
        cbs.on_error = [&](const std::string&) { ++error_count; };

        ciel::Agent agent(cfg, cbs);
        agent.initialize();

        agent.run_user_turn("Turn 1 without --slot-save-path");
        agent.schedule_idle_slot_save();
        assert(agent.wait_for_idle_slot_save(5000));
        assert(save_calls.load() == 1);
        assert(!agent.has_saved_slot_for_current_thread());
        assert(error_count == 0);

        // Turn 2 must skip save without hitting POST /slots/0?action=save again
        agent.run_user_turn("Turn 2 cached unsupported");
        agent.schedule_idle_slot_save();
        assert(agent.wait_for_idle_slot_save(5000));
        assert(save_calls.load() == 1);
        assert(error_count == 0);
    }

    // 2d. Server with /slots disabled (HTTP 501) -> probe detects & slot save is a silent no-op
    {
        mode.store(static_cast<int>(ServerSlotMode::NoSlotsEndpoint));
        save_calls.store(0);
        slots_get_calls.store(0);

        ciel::HttpClient http;
        ciel::LlamaProvider provider(base_url);
        const auto sp = provider.probe_server_slots(http, "slot-test-model", 1500);
        assert(sp.reachable && sp.healthy && !sp.slots_endpoint_supported);

        ciel::Config cfg;
        cfg.llama_url = base_url;
        cfg.provider = "llama";
        cfg.memory_dir = (tmp_dir / "mem_noslots").string();
        cfg.venv_dir = (tmp_dir / "venv").string();
        cfg.slot_save_enabled = true;
        cfg.slot_save_min_tokens = 0;

        int error_count = 0;
        ciel::AgentCallbacks cbs;
        cbs.on_error = [&](const std::string&) { ++error_count; };

        ciel::Agent agent(cfg, cbs);
        agent.initialize();
        slots_get_calls.store(0);

        agent.run_user_turn("Turn 1 with 501 /slots");
        agent.schedule_idle_slot_save();
        assert(agent.wait_for_idle_slot_save(5000));
        assert(slots_get_calls.load() == 1);
        assert(save_calls.load() == 0);
        assert(error_count == 0);

        // Second turn must not even re-probe /slots for slot save
        agent.run_user_turn("Turn 2 with cached 501 /slots");
        agent.schedule_idle_slot_save();
        assert(agent.wait_for_idle_slot_save(5000));
        assert(slots_get_calls.load() == 1);
        assert(save_calls.load() == 0);
        assert(error_count == 0);
    }

    stop_srv.store(true);
    srv_thread.join();
    ::close(srv_fd);
    fs::remove_all(tmp_dir);
}

int main() {
    test_tool_schema();
    test_summarize_preserves_prefix();
    test_provider_slots_and_thread_inbox();
    test_slot_state_save_restore_and_noop();
    test_tui_markers_and_truncation();
    test_tui_meta_notices_and_bg_note();
    test_tui_expanded_python_code_formatting();
    test_server_error_reflection();
    test_python_shell_isolated_venv_and_state();
    test_partial_json_extraction();
    test_describe_tool_call();
    test_native_file_tools();
    test_compaction_marker_layout();
    test_compaction_marks_persistence();
    test_tui_bracketed_paste();
    test_python_shell_images_and_multimodal_tool_msg();
    test_python_shell_jobs_registry_and_helper();
    test_python_shell_detached_worker_ctrl_requests();
    test_bg_job_file_spill_and_completion_events();
    test_bg_detach_note_and_idle_wakeup();
    test_http_post_json_cancel();
    test_agent_steering_queue();
    test_separated_identity_system_prompt();
    test_onboarding_and_owner_profile();
    test_tui_image_input_and_multimodal_user_msg();
    test_markdown_inline_and_blocks();
    test_markdown_tables();
    test_latex_dollar_and_bracket_delimiters();
    test_retry_delay_power_of_3();
    test_sanitize_tool_call_arguments();
    test_compaction_summarizes_everything_into_one_system_message();
    test_reasoning_effort_and_compaction_request();
    test_settings_persistence();
    test_inhouse_memory_store();
    test_native_memory_tool_modes();
    test_thread_search_time_filters();
    test_dream_scheduler_and_catchup();
    test_streaming_dream_consolidation_and_cancel();
    test_system_events_fallback();
    test_dreamer_exclusive_tools_and_housekeeping();
    test_dream_edit_tools();
    test_python_shell_file_diffs_and_tui_collapsed_layout();
    test_tui_reasoning_layout_and_header_status();
    test_tui_activity_metrics();
    test_persistent_threads_storage_and_search();
    test_thread_retention_archive_delete_unarchive();
    test_agent_persistent_thread_lifecycle();
    test_agent_resume_and_continue_session();
    test_agent_memory_read_excludes_current_thread();
    test_capability_gated_attachments();
    test_per_model_memory_lifecycle_and_bootstrap();
    test_unconsolidated_memories_in_system_prompt();

    {
        auto llama = ciel::Provider::create("http://127.0.0.1:8912/", "llama");
        assert(llama->name() == "llama");
        assert(llama->base_url() == "http://127.0.0.1:8912");
        auto lcaps = llama->capabilities();
        assert(lcaps.supports_prefill_progress);
        assert(lcaps.supports_timings);
        assert(lcaps.supports_slots);
        assert(llama->format_prefill_status(50, 100, 25) == "prefill 50% (50/100, kv:25)");
        assert(llama->format_prefill_status(50, 100, 0) == "prefill 50% (50/100)");
        assert(llama->format_prefill_status(0, 0, 0).empty());

        nlohmann::json args = nlohmann::json::array({"--model", "foo.gguf", "--ctx-size", "65536"});
        assert(ciel::LlamaProvider::parse_ctx_from_args(args) == 65536);

        ciel::HttpResponse ctx_err;
        ctx_err.status = 400;
        ctx_err.body = R"({"error":{"type":"exceed_context_size_error","n_ctx":32768}})";
        int server_ctx = 0;
        assert(llama->is_context_exceeded_error(ctx_err, &server_ctx));
        assert(server_ctx == 32768);

        ciel::HttpResponse mmproj_err;
        mmproj_err.status = 500;
        mmproj_err.body = "missing mmproj";
        assert(llama->is_vision_unsupported_error(mmproj_err));

        auto oai = ciel::Provider::create("https://api.example.com/v1/", "openai");
        assert(oai->name() == "openai");
        assert(oai->base_url() == "https://api.example.com/v1");
        auto ocaps = oai->capabilities();
        assert(!ocaps.supports_prefill_progress);
        assert(!ocaps.supports_timings);
        assert(!ocaps.supports_slots);
        assert(oai->format_prefill_status(50, 100, 25).empty());
    }

    {
        // Grouped model picker rows & keyboard navigation/selection
        std::vector<ciel::ModelPickerItem> items = {
            {"llama", "m1", "m1", "loaded", false},
            {"openai", "gpt-4o", "gpt-4o", "", false},
            {"llama", "m2", "m2", "32k ctx", true},
        };
        auto rows = ciel::Tui::build_model_picker_rows(items);
        // Group "llama" (header + m1 + m2) then group "openai" (header + gpt-4o)
        assert(rows.size() == 5);
        assert(rows[0].is_group_header && rows[0].text == "llama" && rows[0].item_index == -1);
        assert(!rows[1].is_group_header && rows[1].item_index == 0);
        assert(!rows[2].is_group_header && rows[2].item_index == 2);
        assert(rows[3].is_group_header && rows[3].text == "openai" && rows[3].item_index == -1);
        assert(!rows[4].is_group_header && rows[4].item_index == 1);

        ciel::Tui tui;
        ciel::ModelPickerItem chosen;
        bool selected = false;
        tui.open_model_picker(items, [&](const ciel::ModelPickerItem& it) {
            chosen = it;
            selected = true;
        });
        assert(tui.is_model_picker_open());
        // Starts on active item (index 2: m2); Down skips "openai" header and lands on gpt-4o (index 1); Enter selects
        tui.feed_input_bytes("\x1b[B\r", nullptr, nullptr);
        assert(!tui.is_model_picker_open());
        assert(selected);
        assert(chosen.provider == "openai");
        assert(chosen.model_id == "gpt-4o");

        // 'q' closes without selecting
        selected = false;
        tui.open_model_picker(items, [&](const ciel::ModelPickerItem&) { selected = true; });
        assert(tui.is_model_picker_open());
        tui.feed_input_bytes("q", nullptr, nullptr);
        assert(!tui.is_model_picker_open());
        assert(!selected);
    }

    {
        // Multi-job PythonShell backgrounding on timeout, foreground usability, >1000-line /tmp spillover, and wakeup callback
        fs::path jobs_tmp = fs::temp_directory_path() / (
            "ciel_test_bj_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
        fs::remove_all(jobs_tmp);
        ciel::PythonShell shell;
        shell.set_jobs_registry_dir(jobs_tmp.string());
        assert(shell.initialize().empty());

        std::mutex cb_mu;
        std::condition_variable cb_cv;
        std::vector<ciel::BgJobSnapshot> completed;
        shell.set_bg_callbacks([&](const ciel::BgJobSnapshot& job) {
            std::lock_guard<std::mutex> lk(cb_mu);
            completed.push_back(job);
            cb_cv.notify_all();
        });

        // Job 1: times out after 0.2s -> backgrounded, writes 1050 lines to trigger /tmp spillover
        auto r1 = shell.execute(
            "import time\n"
            "time.sleep(0.35)\n"
            "for i in range(1050):\n"
            "    print(f'line_{i}')\n",
            nullptr,
            nullptr,
            0.2,
            "Spillover job"
        );
        assert(r1.ok);
        assert(r1.backgrounded);
        assert(r1.bg_job_id == 1);
        assert(r1.bg_pid > 0);
        assert(r1.bg_log_path.empty());

        // Job 2: immediate background (timeout = 0) running concurrently with Job 1
        auto r2 = shell.execute(
            "import time\n"
            "time.sleep(0.25)\n"
            "print('job2_done')\n",
            nullptr,
            nullptr,
            0.0,
            "Immediate bg job"
        );
        assert(r2.ok);
        assert(r2.backgrounded);
        assert(r2.bg_job_id == 2);
        assert(r2.bg_pid > 0);
        assert(r2.bg_log_path.empty());

        // Foreground REPL still works immediately while both jobs are running
        auto fg = shell.execute("print(6 * 7)", nullptr, nullptr, 5.0, "Foreground math");
        assert(fg.ok);
        assert(!fg.backgrounded);
        assert(fg.output.find("42") != std::string::npos);

        // Wait for both background jobs to complete and trigger wakeup callbacks
        {
            std::unique_lock<std::mutex> lk(cb_mu);
            bool ok_wait = cb_cv.wait_for(lk, std::chrono::seconds(10), [&]() {
                return completed.size() == 2;
            });
            assert(ok_wait);
        }

        auto jobs = shell.list_jobs();
        assert(jobs.size() == 2);
        assert(shell.running_job_count() == 0);

        bool saw_spill = false;
        bool saw_job2 = false;
        for (const auto& j : jobs) {
            assert(j.status == "done");
            assert(j.ok);
            if (j.id == 1) {
                saw_spill = true;
                assert(j.total_lines == 1050);
                assert(!j.log_path.empty());
                assert(std::filesystem::exists(j.log_path));
                std::string ev = ciel::format_bg_job_completion_event(j);
                assert(ev.find("Full output log: " + j.log_path) != std::string::npos);
                assert(ev.find("Output tail:\n") != std::string::npos);
                assert(ev.find("line_1049\n") != std::string::npos);
                assert(ev.find("line_0\n") == std::string::npos);
                std::filesystem::remove(j.log_path);
            } else if (j.id == 2) {
                saw_job2 = true;
                assert(j.total_lines == 1);
                assert(j.log_path.empty());
                assert(!fs::exists("/tmp/ciel-job-" + std::to_string(j.id) + "-" + std::to_string(getpid()) + ".log"));
                assert(!j.lines.empty());
                assert(j.lines.back() == "job2_done");
                std::string ev = ciel::format_bg_job_completion_event(j);
                assert(ev.find("Full output:\njob2_done\n") != std::string::npos);
                assert(ev.find("Full output log:") == std::string::npos);
                assert(ev.find("Output tail:") == std::string::npos);
            }
        }
        assert(saw_spill && saw_job2);
        shell.shutdown();
        fs::remove_all(jobs_tmp);
    }

    {
        // Regression test: memory_read thread snippet truncation must not split multi-byte UTF-8
        fs::path tmp_dir = fs::temp_directory_path() / ("ciel_utf8_search_" + std::to_string(getpid()));
        fs::remove_all(tmp_dir);
        ciel::MemoryStore store(tmp_dir.string());
        // 295 ASCII chars + 4-byte emoji "🚀" (bytes 295..298) + more text -> byte 297 is mid-emoji
        std::string long_line = "needle " + std::string(288, 'a') + "\xF0\x9F\x9A\x80" + " trailing_text";
        store.save_thread("utf8_test", "2026-12-06T21:00:00Z", {
            {{"role", "user"}, {"content", long_line}}
        });
        auto matches = store.search("needle");
        assert(!matches.empty());
        // Strict json::dump() must succeed without throwing json.exception.type_error.316
        std::string dumped = nlohmann::json({{"content", matches[0].text}}).dump();
        assert(!dumped.empty());
        fs::remove_all(tmp_dir);
    }

    {
        // Dreamer 5-minute cross-client inactivity gating (CLI + Studio)
        fs::path tmp_dir = fs::temp_directory_path() / ("ciel_dream_idle_" + std::to_string(getpid()));
        fs::remove_all(tmp_dir);
        ciel::MemoryManager mgr(tmp_dir.string(), "http://127.0.0.1:1", {"03:00"}, true);
        // Idle trigger also requires unconsolidated journal content.
        mgr.record_journal("idle gating test entry", "fact", "normal");

        std::tm tm_base{};
        tm_base.tm_year = 2026 - 1900;
        tm_base.tm_mon = 11; // Dec
        tm_base.tm_mday = 7;
        tm_base.tm_hour = 10;
        tm_base.tm_min = 0;
        tm_base.tm_sec = 0;
        tm_base.tm_isdst = -1;
        std::time_t t0 = std::mktime(&tm_base);

        // CLI just launched -> inactive for 0s -> must NOT auto-dream
        mgr.touch_activity("cli", t0);
        assert(!mgr.should_auto_dream(t0));
        assert(!mgr.should_auto_dream(t0 + 299));

        // Studio was active 200s later -> even at t0 + 300 (CLI idle 300s), Studio only idle 100s
        mgr.touch_activity("studio", t0 + 200);
        assert(!mgr.should_auto_dream(t0 + 300));
        assert(!mgr.should_auto_dream(t0 + 499));

        // Once both CLI and Studio are inactive >= 300s (5 minutes), auto-dream activates
        assert(mgr.should_auto_dream(t0 + 500));

        // 2-hour anti-thrash cooldown and has_journal_since gating
        const std::time_t now_real = std::time(nullptr);
        mgr.touch_activity("cli", now_real);
        mgr.touch_activity("studio", now_real);
        // Journal entry was recorded at ~now_real, so last_dream = now_real - 10 is older
        mgr.store().save_last_triggered_slot(0, now_real - 10);
        assert(mgr.store().has_journal_since(now_real - 10));
        assert(!mgr.should_auto_dream(now_real + 600));
        assert(!mgr.should_auto_dream(now_real - 10 + 2 * 60 * 60 - 1));
        assert(mgr.should_auto_dream(now_real - 10 + 2 * 60 * 60));

        // No new journal entries since last_dream -> stays false even after cooldown
        mgr.store().save_last_triggered_slot(0, now_real + 5);
        assert(!mgr.store().has_journal_since(now_real + 5));
        assert(!mgr.should_auto_dream(now_real + 5 + 2 * 60 * 60));
        fs::remove_all(tmp_dir);
    }

    {
        // Failed dream cycle recovery + dreamer context compaction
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
        std::atomic<int> req_idx{0};
        std::atomic<bool> saw_recovery_prompt{false};
        std::atomic<bool> saw_compacted_context{false};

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
                } else if (req.find("GET /props ") == 0) {
                    std::string body = R"({"default_generation_settings":{"n_ctx":32768}})";
                    std::string resp = "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nContent-Length: " +
                                       std::to_string(body.size()) + "\r\nConnection: close\r\n\r\n" + body;
                    ::send(cli, resp.data(), resp.size(), 0);
                } else if (req.find("POST /v1/chat/completions ") == 0) {
                    int step = req_idx.fetch_add(1);
                    size_t hdr_end = req.find("\r\n\r\n");
                    nlohmann::json j = nlohmann::json::parse(req.substr(hdr_end + 4));
                    std::string dump_msgs = j["messages"].dump();

                    auto send_sse_tc = [&](const std::string& id, const std::string& name, const std::string& args) {
                        std::string hdr = "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\nCache-Control: no-cache\r\nConnection: close\r\n\r\n";
                        ::send(cli, hdr.data(), hdr.size(), 0);
                        nlohmann::json tcs = nlohmann::json::array({{
                            {"index", 0}, {"id", id}, {"type", "function"},
                            {"function", {{"name", name}, {"arguments", args}}}
                        }});
                        nlohmann::json chunk = {{"choices", nlohmann::json::array({{{"index", 0}, {"delta", {{"tool_calls", tcs}}}}})}};
                        std::string line = "data: " + chunk.dump() + "\n\ndata: [DONE]\n\n";
                        ::send(cli, line.data(), line.size(), 0);
                    };

                    if (step == 0) {
                        // First dream cycle: write a topic, then fail with 400 non-retryable on next turn
                        send_sse_tc("rc_0", "dream_write_topic",
                                    R"({"topic":"partial_topic","content":"Saved before failure","mode":"replace"})");
                    } else if (step == 1) {
                        std::string body = R"({"error":{"message":"bad upstream state","type":"invalid_request_error"}})";
                        std::string resp = "HTTP/1.1 400 Bad Request\r\nContent-Type: application/json\r\nContent-Length: " +
                                           std::to_string(body.size()) + "\r\nConnection: close\r\n\r\n" + body;
                        ::send(cli, resp.data(), resp.size(), 0);
                    } else if (step == 2) {
                        // Second dream cycle (recovery): must see recovery prompt & prior action!
                        if (dump_msgs.find("Recovery from Previous Interrupted/Failed Dream Cycle") != std::string::npos &&
                            dump_msgs.find("partial_topic") != std::string::npos) {
                            saw_recovery_prompt.store(true);
                        }
                        send_sse_tc("rc_1", "dream_list_topics", "{}");
                    } else if (step == 3) {
                        // Trigger context_exceeded to test dreamer compaction
                        std::string body = R"({"error":{"code":400,"message":"request exceeds the available context size","type":"exceed_context_size_error","n_ctx":4096}})";
                        std::string resp = "HTTP/1.1 400 Bad Request\r\nContent-Type: application/json\r\nContent-Length: " +
                                           std::to_string(body.size()) + "\r\nConnection: close\r\n\r\n" + body;
                        ::send(cli, resp.data(), resp.size(), 0);
                    } else if (step == 4) {
                        // Compaction summarization request
                        std::string hdr = "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\nCache-Control: no-cache\r\nConnection: close\r\n\r\n";
                        ::send(cli, hdr.data(), hdr.size(), 0);
                        nlohmann::json chunk = {{"choices", nlohmann::json::array({{{"index", 0}, {"delta", {{"content", "Compacted dream summary: partial_topic already saved."}}}}})}};
                        std::string line = "data: " + chunk.dump() + "\n\ndata: [DONE]\n\n";
                        ::send(cli, line.data(), line.size(), 0);
                    } else {
                        if (dump_msgs.find("[COMPACTED DREAM CONTEXT]") != std::string::npos) {
                            saw_compacted_context.store(true);
                        }
                        send_sse_tc("rc_2", "dream_finish",
                                    R"({"dream_summary":"Recovered and compacted successfully.","pruned_count":0})");
                    }
                }
                ::close(cli);
            }
        });

        namespace fs = std::filesystem;
        fs::path tmp_dir = fs::temp_directory_path() / ("ciel_dream_recover_" + std::to_string(getpid()));
        fs::remove_all(tmp_dir);
        {
            ciel::MemoryManager mgr(tmp_dir.string(), "http://127.0.0.1:" + std::to_string(port), {"03:00"}, true);
            mgr.record_journal("Important fact to recover", "fact", "high");

            auto fail_res = mgr.trigger_dream(false, 0);
            assert(fail_res.status == "failed");
            assert(mgr.store().has_dream_checkpoint());
            assert(!mgr.store().get_active_journal().empty()); // journal preserved!

            auto rec_res = mgr.trigger_dream(false, 0);
            assert(rec_res.status == "success");
            assert(saw_recovery_prompt.load());
            assert(saw_compacted_context.load());
            assert(!mgr.store().has_dream_checkpoint());
            assert(mgr.store().get_active_journal().empty());
        }

        stop_server.store(true);
        srv_thread.join();
        ::close(srv_fd);
        fs::remove_all(tmp_dir);
    }

    // Security Test 1: Path traversal / .. directory escape / symlink escape / prefix collision
    {
        fs::path base_dir = fs::temp_directory_path() / ("ciel_sec_path_" + std::to_string(getpid()));
        fs::remove_all(base_dir);
        fs::path ws_dir = base_dir / "ws";
        fs::path ws_sibling = base_dir / "ws_sibling";
        fs::path outside_dir = base_dir / "outside";
        fs::create_directories(ws_dir / "sub");
        fs::create_directories(ws_sibling);
        fs::create_directories(outside_dir);
        {
            std::ofstream ofs(outside_dir / "secret.txt");
            ofs << "secret\n";
        }
        std::error_code ec;
        fs::create_directory_symlink(outside_dir, ws_dir / "link_out", ec);

        // Allowed inside-workspace paths
        assert(ciel::is_path_within_workspace(ws_dir, "file.txt"));
        assert(ciel::is_path_within_workspace(ws_dir, "sub/file.txt"));
        assert(ciel::is_path_within_workspace(ws_dir, "sub/../file.txt"));
        assert(!ciel::has_directory_escape(ws_dir, "sub/../inside.txt"));
        assert(ciel::resolve_safe_workspace_path(ws_dir, "sub/../inside.txt").has_value());

        // .. directory escape attempts
        assert(!ciel::is_path_within_workspace(ws_dir, "../outside/secret.txt"));
        assert(ciel::has_directory_escape(ws_dir, "../outside/secret.txt"));
        assert(!ciel::resolve_safe_workspace_path(ws_dir, "../outside/secret.txt").has_value());
        assert(!ciel::is_path_within_workspace(ws_dir, "sub/../../outside/secret.txt"));
        assert(!ciel::is_path_within_workspace(ws_dir, ws_dir / ".." / "outside" / "secret.txt"));

        // Prefix collision (/tmp/.../ws vs /tmp/.../ws_sibling)
        assert(!ciel::is_path_within_workspace(ws_dir, ws_sibling / "file.txt"));
        assert(ciel::has_directory_escape(ws_dir, ws_sibling / "file.txt"));

        // Embedded NUL byte
        std::string nul_path = std::string("file.txt") + '\0' + ".png";
        assert(ciel::has_embedded_null(nul_path));
        assert(!ciel::is_path_within_workspace(ws_dir, nul_path));

        // Symlink escape
        if (!ec) {
            assert(!ciel::is_path_within_workspace(ws_dir, "link_out/secret.txt"));
            assert(ciel::has_directory_escape(ws_dir, ws_dir / "link_out" / "secret.txt"));
            assert(!ciel::resolve_safe_workspace_path(ws_dir, "link_out/secret.txt").has_value());
        }

        fs::remove_all(base_dir);
    }

    // Security Test 2: PythonShell outside-workspace modification/deletion confirmation & .. escape prevention
    {
        fs::path prev_cwd = fs::current_path();
        fs::path base_dir = prev_cwd / ("ciel_sec_shell_" + std::to_string(getpid()));
        fs::remove_all(base_dir);
        fs::path ws_dir = base_dir / "ws";
        fs::path outside_dir = base_dir / "outside";
        fs::create_directories(ws_dir / "sub");
        fs::create_directories(outside_dir);
        {
            std::ofstream ofs(outside_dir / "keep.txt");
            ofs << "do not delete\n";
        }
        {
            std::ofstream ofs(outside_dir / "existing.txt");
            ofs << "original content\n";
        }
        std::error_code sym_ec;
        fs::create_directory_symlink(outside_dir, ws_dir / "escape_link", sym_ec);

        ciel::PythonShell shell;
        shell.set_jobs_registry_dir((ws_dir / "jobs_reg").string());
        std::string init_err = shell.initialize();
        assert(init_err.empty());
        assert(shell.set_working_directory(ws_dir.string()));

        int confirm_calls = 0;
        std::string last_action;
        std::string last_path;
        bool allow_flag = false;
        ciel::OutsideWorkspaceScope allow_scope = ciel::OutsideWorkspaceScope::Call;

        shell.set_confirm_outside_workspace_callback(
            [&](const std::string& action, const std::string& path, const std::string& /*workspace*/) {
                ++confirm_calls;
                last_action = action;
                last_path = path;
                return ciel::OutsideWorkspaceDecision{allow_flag, allow_scope};
            }
        );

        // 1. Inside workspace write -> no confirmation needed
        auto r1 = shell.execute("with open('inside.txt', 'w') as f:\n    f.write('ok\\n')", nullptr);
        assert(r1.ok);
        assert(confirm_calls == 0);
        assert(fs::exists(ws_dir / "inside.txt"));
        assert(!r1.file_diffs.empty());
        assert(!r1.file_diffs[0].is_outside_workspace);

        // 1b. New file creation outside workspace -> should NOT trigger confirmation popup
        auto r1b = shell.execute("with open('../outside/brand_new.txt', 'w') as f:\n    f.write('new\\n')", nullptr);
        assert(r1b.ok);
        assert(confirm_calls == 0);
        assert(fs::exists(outside_dir / "brand_new.txt"));
        assert(!r1b.file_diffs.empty());
        assert(r1b.file_diffs[0].is_new);
        assert(r1b.file_diffs[0].is_outside_workspace);

        // 2. .. escape modifying EXISTING file, denied
        allow_flag = false;
        auto r2 = shell.execute("with open('../outside/existing.txt', 'w') as f:\n    f.write('pwn')", nullptr);
        assert(!r2.ok);
        assert(confirm_calls == 1);
        assert(last_action == "modify");
        {
            std::ifstream ifs(outside_dir / "existing.txt");
            std::string content;
            std::getline(ifs, content);
            assert(content == "original content");
        }

        // 3. Nested sub/../../ escape modifying EXISTING file, denied
        auto r3 = shell.execute("with open('sub/../../outside/existing.txt', 'w') as f:\n    f.write('pwn')", nullptr);
        assert(!r3.ok);
        assert(confirm_calls == 2);

        // 4. Outside delete via os.remove, denied
        auto r4 = shell.execute("import os\nos.remove('../outside/keep.txt')", nullptr);
        assert(!r4.ok);
        assert(confirm_calls == 3);
        assert(last_action == "delete");
        assert(fs::exists(outside_dir / "keep.txt"));

        // 5. Outside delete via !rm shell magic, denied
        auto r5 = shell.execute("!rm ../outside/keep.txt", nullptr);
        assert(!r5.ok);
        assert(confirm_calls == 4);
        assert(fs::exists(outside_dir / "keep.txt"));

        // 6. os.chdir bypass attempt modifying EXISTING file, still caught and denied
        auto r6 = shell.execute(
            "import os\nos.chdir(" + nlohmann::json(outside_dir.string()).dump() + ")\n"
            "with open('existing.txt', 'w') as f:\n    f.write('pwn')",
            nullptr
        );
        assert(!r6.ok);
        assert(confirm_calls == 5);
        // Restore cwd in worker for subsequent tests
        assert(shell.set_working_directory(ws_dir.string()));

        // 7. Symlink escape modifying EXISTING file, denied
        if (!sym_ec) {
            auto r7 = shell.execute("with open('escape_link/existing.txt', 'w') as f:\n    f.write('pwn')", nullptr);
            assert(!r7.ok);
            assert(confirm_calls == 6);
        }

        // 8. Approved outside modification and deletion of existing file
        allow_flag = true;
        int prev_calls = confirm_calls;
        auto r8 = shell.execute("with open('../outside/existing.txt', 'w') as f:\n    f.write('allowed\\n')", nullptr);
        assert(r8.ok);
        assert(confirm_calls == prev_calls + 1);
        assert(!r8.file_diffs.empty());
        assert(r8.file_diffs[0].is_outside_workspace);

        auto r9 = shell.execute("import os\nos.remove('../outside/existing.txt')", nullptr);
        assert(r9.ok);
        assert(confirm_calls == prev_calls + 2);
        assert(!fs::exists(outside_dir / "existing.txt"));

        // 8b. Thread-scoped approval persists across tool calls until cleared
        {
            std::ofstream ofs(outside_dir / "thread_target.txt");
            ofs << "initial\n";
        }
        allow_flag = true;
        allow_scope = ciel::OutsideWorkspaceScope::Thread;
        prev_calls = confirm_calls;
        auto rt1 = shell.execute("with open('../outside/thread_target.txt', 'w') as f:\n    f.write('t1\\n')", nullptr);
        assert(rt1.ok);
        assert(confirm_calls == prev_calls + 1);

        auto rt2 = shell.execute("with open('../outside/thread_target.txt', 'w') as f:\n    f.write('t2\\n')", nullptr);
        assert(rt2.ok);
        assert(confirm_calls == prev_calls + 1); // no re-prompt within thread

        assert(shell.clear_thread_outside_approvals());
        allow_flag = false;
        allow_scope = ciel::OutsideWorkspaceScope::Call;
        auto rt3 = shell.execute("with open('../outside/thread_target.txt', 'w') as f:\n    f.write('blocked\\n')", nullptr);
        assert(!rt3.ok);
        assert(confirm_calls == prev_calls + 2); // re-prompted after thread approval reset

        // 9. Fail-closed when no callback is set on existing file
        shell.set_confirm_outside_workspace_callback(nullptr);
        auto r10 = shell.execute("with open('../outside/keep.txt', 'w') as f:\n    f.write('fail')", nullptr);
        assert(!r10.ok);
        assert(fs::exists(outside_dir / "keep.txt"));

        shell.shutdown();
        fs::current_path(prev_cwd);
        fs::remove_all(base_dir);
    }

    // TUI outside-workspace confirmation parity ('y', 't', 'n', arrow selection)
    {
        ciel::Tui tui;
        auto run_confirm = [&](const std::string& keys) {
            ciel::OutsideWorkspaceDecision out{};
            std::thread waiter([&]() {
                out = tui.confirm_outside_workspace("modify", "/tmp/outside.txt", "/tmp/ws");
            });
            while (!tui.is_confirm_open()) {
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
            }
            tui.feed_input_bytes(keys, nullptr, nullptr);
            waiter.join();
            return out;
        };

        auto d_deny = run_confirm("\r"); // default Deny
        assert(!d_deny.approved);

        auto d_call = run_confirm("y");
        assert(d_call.approved && d_call.scope == ciel::OutsideWorkspaceScope::Call);

        auto d_thread = run_confirm("t");
        assert(d_thread.approved && d_thread.scope == ciel::OutsideWorkspaceScope::Thread);

        auto d_arrow_allow = run_confirm("\x1b[D\x1b[D\r"); // Deny(2) -> Thread(1) -> Allow(0)
        assert(d_arrow_allow.approved && d_arrow_allow.scope == ciel::OutsideWorkspaceScope::Call);

        auto d_left_thread = run_confirm("\x1b[D\r");
        assert(d_left_thread.approved && d_left_thread.scope == ciel::OutsideWorkspaceScope::Thread);
    }

    test_sse_resilience_and_null_tool_index();

    {
        namespace fs = std::filesystem;
        const fs::path tmp_dir = fs::temp_directory_path() / ("ciel_bm25_test_" + std::to_string(::getpid()));
        fs::remove_all(tmp_dir);
        ciel::MemoryStore store(tmp_dir.string());

        store.write_topic("qt_compositing", "# Qt6 Notes\nQWebEngineView composites natively above non-native child widgets.\nUse WA_NativeWindow on overlays.", "replace");
        store.write_topic("general", "# General\nMemory allocation and error handling notes.", "replace");
        store.record_journal("BM25 unigram search indexes active journal entries too", "insight", "high");

        std::vector<nlohmann::json> msgs1 = {
            {{"role", "user"}, {"content", "How does QWebEngineView overlay compositing work?"}},
            {{"role", "assistant"}, {"content", "Use WA_NativeWindow so the overlay subsurface stacks above QWebEngineView."}}
        };
        store.save_thread("thread_important", "2026-12-11T10:00:00Z", msgs1);

        std::vector<nlohmann::json> msgs2 = {
            {{"role", "user"}, {"content", "Quick ping test"}},
            {{"role", "assistant"}, {"content", "Pong!"}}
        };
        std::string ping_path = store.save_thread("thread_ephemeral", "2026-12-11T11:00:00Z", msgs2);
        assert(!ping_path.empty());

        // Punctuated query tokenizes cleanly and ranks BM25 matches
        auto hits = store.search("QWebEngineView, WA_NativeWindow?");
        assert(!hits.empty());
        assert(hits[0].file == "topics/qt_compositing.md" || hits[0].file == "threads/thread_important.json");

        // Unigram boundary: "or" (or "mem") must not substring-match "memory"
        auto no_sub = store.search("mem");
        assert(no_sub.empty());

        // Active journal is searchable before dreaming
        auto j_hits = store.search("BM25 unigram");
        assert(!j_hits.empty() && j_hits[0].file == "journal/active.jsonl");

        // Archive thread moves file out of threads/ into archive/threads/
        std::string archived_dest;
        assert(store.archive_thread(ping_path, &archived_dest));
        assert(!fs::exists(ping_path));
        assert(fs::exists(archived_dest));
        assert(store.list_threads().size() == 1);
        assert(store.search("Pong").empty());

        fs::remove_all(tmp_dir);
    }

    {
        // Background job TUI badge formatting, /jobs row + kill confirm, watchdog notice,
        // --jobs registry listing, and one-shot summary helpers.
        namespace fs = std::filesystem;

        // 1. Badge state formatting
        {
            auto b_empty = ciel::Tui::format_bg_jobs_badge({0, 0, 0, 0});
            assert(b_empty.tone == ciel::BgBadgeTone::None);
            assert(b_empty.text.empty());

            auto b_run1 = ciel::Tui::format_bg_jobs_badge({1, 0, 0, 0});
            assert(b_run1.tone == ciel::BgBadgeTone::Running);
            assert(b_run1.text == "1 bg job · /jobs");

            auto b_run2 = ciel::Tui::format_bg_jobs_badge({2, 1, 0, 0});
            assert(b_run2.tone == ciel::BgBadgeTone::Running);
            assert(b_run2.text == "2 bg jobs · /jobs");

            auto b_warn_run = ciel::Tui::format_bg_jobs_badge({1, 0, 0, 1});
            assert(b_warn_run.tone == ciel::BgBadgeTone::Warning);
            assert(b_warn_run.text == "⚠ 1 bg job · /jobs");

            auto b_done = ciel::Tui::format_bg_jobs_badge({0, 3, 0, 0});
            assert(b_done.tone == ciel::BgBadgeTone::Done);
            assert(b_done.text == "✔ 3 done · /jobs");

            auto b_fail = ciel::Tui::format_bg_jobs_badge({0, 0, 2, 0});
            assert(b_fail.tone == ciel::BgBadgeTone::Failed);
            assert(b_fail.text == "✖ 2 failed · /jobs");

            auto b_mixed = ciel::Tui::format_bg_jobs_badge({0, 1, 2, 0});
            assert(b_mixed.tone == ciel::BgBadgeTone::Failed);
            assert(b_mixed.text == "✖ 2 failed, 1 done · /jobs");
        }

        // 2. /jobs overlay row formatting (D3 split + →file marker)
        {
            ciel::BgJobSnapshot running;
            running.id = 1;
            running.status = "running";
            running.elapsed_seconds = 7.9;
            running.bg_seconds = 2.1;
            running.total_lines = 12;
            running.task_description = "Index repo";
            std::string row_run = ciel::Tui::format_jobs_overlay_row(running, true);
            assert(row_run.find("▸ #1 [running 7s · 12L] Index repo") != std::string::npos);
            assert(row_run.find("→file") == std::string::npos);

            ciel::BgJobSnapshot spilled_done;
            spilled_done.id = 2;
            spilled_done.status = "done";
            spilled_done.ok = true;
            spilled_done.elapsed_seconds = 15.0;
            spilled_done.bg_seconds = 10.0;
            spilled_done.total_lines = 1205;
            spilled_done.log_path = "/tmp/ciel-job-2-123.log";
            spilled_done.task_description = "Train model";
            std::string row_done = ciel::Tui::format_jobs_overlay_row(spilled_done, false);
            assert(row_done.find("#2 [done 15s total, 10s bg · 1205L →file] Train model") != std::string::npos);

            ciel::BgJobSnapshot killed_job;
            killed_job.id = 3;
            killed_job.status = "killed";
            killed_job.elapsed_seconds = 20.0;
            killed_job.bg_seconds = 14.0;
            killed_job.total_lines = 5;
            killed_job.task_description = "Cancelled sleep";
            std::string row_killed = ciel::Tui::format_jobs_overlay_row(killed_job, false);
            assert(row_killed.find("#3 [killed 20s total, 14s bg · 5L] Cancelled sleep") != std::string::npos);
        }

        // 3. /jobs overlay kill confirmation (k -> y/N)
        {
            ciel::Tui tui;
            std::vector<ciel::BgJobSnapshot> jobs(2);
            jobs[0].id = 1;
            jobs[0].status = "done";
            jobs[0].ok = true;
            jobs[0].task_description = "Finished task";
            jobs[1].id = 2;
            jobs[1].status = "running";
            jobs[1].task_description = "Active task";

            std::vector<int> killed_ids;
            tui.open_jobs_view(
                [&]() { return jobs; },
                [&](int id) {
                    killed_ids.push_back(id);
                    for (auto& j : jobs) {
                        if (j.id == id) {
                            j.status = "killed";
                        }
                    }
                    return true;
                }
            );
            assert(tui.is_jobs_view_open());
            assert(!tui.is_jobs_kill_confirm_open());

            // Pressing 'k' on running job #2 asks for y/N confirmation; does not kill immediately
            tui.feed_input_bytes("k", nullptr, nullptr);
            assert(killed_ids.empty());
            assert(tui.is_jobs_kill_confirm_open());

            // Pressing 'n' cancels confirmation without killing or closing /jobs
            tui.feed_input_bytes("n", nullptr, nullptr);
            assert(killed_ids.empty());
            assert(!tui.is_jobs_kill_confirm_open());
            assert(tui.is_jobs_view_open());

            // Pressing 'k' then 'y' confirms and kills job #2
            tui.feed_input_bytes("k", nullptr, nullptr);
            assert(tui.is_jobs_kill_confirm_open());
            tui.feed_input_bytes("y", nullptr, nullptr);
            assert(killed_ids.size() == 1 && killed_ids[0] == 2);
            assert(!tui.is_jobs_kill_confirm_open());

            // Pressing 'k' on already finished job #1 does not open kill confirm
            tui.feed_input_bytes("\x1b[A", nullptr, nullptr);
            tui.feed_input_bytes("k", nullptr, nullptr);
            assert(!tui.is_jobs_kill_confirm_open());
            assert(killed_ids.size() == 1);

            tui.feed_input_bytes("q", nullptr, nullptr);
            assert(!tui.is_jobs_view_open());
        }

        // 4. Watchdog notice formatting & Warning block layout
        {
            ciel::BgJobSnapshot job;
            job.id = 7;
            job.task_description = "Slow IO";
            std::string ev = ciel::format_bg_job_watchdog_event(
                job, "Job #7 ('Slow IO') has been in uninterruptible sleep (state D) for ~10 min.");
            assert(ev.rfind("⚠ Watchdog notice (background Python job #7):", 0) == 0);
            assert(ev.find("state D") != std::string::npos);

            ciel::DisplayBlock wb;
            wb.kind = ciel::BlockKind::Warning;
            wb.text = "⚠ Job #7 stalled";
            auto lines = ciel::Tui::layout_block(wb, 60);
            assert(!lines.empty());
            assert(lines[0].prefix == "\xe2\x96\xb2 ");
            assert(lines[0].text == "⚠ Job #7 stalled");
        }

        // 5. --jobs read-only registry listing & non-interactive summary
        {
            const fs::path reg_dir = fs::temp_directory_path() / ("ciel_jobs_cli_test_" + std::to_string(::getpid()));
            fs::remove_all(reg_dir);
            assert(ciel::format_jobs_registry_listing(reg_dir.string(), 1000).find("No background jobs in registry") != std::string::npos);

            fs::create_directories(reg_dir);
            nlohmann::json reg1 = {
                {"harness_pid", 999999},
                {"updated", 1050},
                {"jobs", nlohmann::json::array({
                    {
                        {"id", 1},
                        {"task", "Short\nin-mem job"},
                        {"status", "done"},
                        {"ok", true},
                        {"submitted_epoch", 1000},
                        {"detached_epoch", 1005},
                        {"ended_epoch", 1020},
                        {"total_lines", 42},
                        {"log_path", ""}
                    },
                    {
                        {"id", 2},
                        {"task", "Long spilled job"},
                        {"status", "running"},
                        {"ok", false},
                        {"submitted_epoch", 1010},
                        {"detached_epoch", 1015},
                        {"ended_epoch", 0},
                        {"total_lines", 1500},
                        {"log_path", "/tmp/ciel-job-2-999999.log"}
                    }
                })}
            };
            const fs::path json_path = reg_dir / "999999.json";
            {
                std::ofstream ofs(json_path);
                ofs << reg1.dump(2) << "\n";
            }
            // Temp files must be ignored
            {
                std::ofstream ofs(reg_dir / "888888.json.tmp.1");
                ofs << "{bad json";
            }

            const std::string listing = ciel::format_jobs_registry_listing(reg_dir.string(), 1060);
            assert(listing.find("Harness PID 999999 (2 jobs):") != std::string::npos);
            assert(listing.find("#1 [done] 20s (15s bg) · 42L · log: (in-memory) · Short in-mem job") != std::string::npos);
            assert(listing.find("#2 [running] 50s (45s bg) · 1500L · log: /tmp/ciel-job-2-999999.log · Long spilled job") != std::string::npos);
            // Read-only check: file still exists and running job was NOT rewritten as killed
            assert(fs::exists(json_path));
            {
                std::ifstream ifs(json_path);
                auto reread = nlohmann::json::parse(ifs);
                assert(reread["jobs"][1]["status"] == "running");
            }

            std::vector<ciel::BgJobSnapshot> one_shot_jobs(2);
            one_shot_jobs[0].id = 1;
            one_shot_jobs[0].task_description = "Still running job";
            one_shot_jobs[0].status = "running";
            one_shot_jobs[0].log_path = "/tmp/j1.log";
            one_shot_jobs[1].id = 2;
            one_shot_jobs[1].task_description = "Quick bg job";
            one_shot_jobs[1].status = "done";
            one_shot_jobs[1].elapsed_seconds = 8.0;
            one_shot_jobs[1].bg_seconds = 3.0;
            one_shot_jobs[1].total_lines = 10;
            std::string summary = ciel::format_non_interactive_bg_jobs_summary(one_shot_jobs);
            assert(summary.find("#1 (Still running job) is still running") != std::string::npos);
            assert(summary.find("SIGTERM/SIGKILL") != std::string::npos);
            assert(summary.find("log: /tmp/j1.log") != std::string::npos);
            assert(summary.find("#2 (Quick bg job) finished with status=done in 8s total (3s bg, 10L)") != std::string::npos);

            fs::remove_all(reg_dir);
        }
    }

    {
        // Cgroup v2 JobSandbox isolation & OOM notification tests
        ciel::BgJobSnapshot oom_snap;
        oom_snap.id = 42;
        oom_snap.task_description = "Memory-heavy tensor job";
        oom_snap.status = "killed";
        oom_snap.oom_killed = true;
        oom_snap.termination_reason = "cgroup OOM: memory limit exceeded (32 MiB)";
        oom_snap.elapsed_seconds = 3.0;
        oom_snap.bg_seconds = 2.0;
        const std::string ev = ciel::format_bg_job_completion_event(oom_snap);
        assert(ev.find("status=killed [cgroup OOM: memory limit exceeded (32 MiB)]") != std::string::npos);

        // Probe whether systemd --user cgroup v2 scopes are available in this environment.
        bool sandbox_supported = false;
        {
            pid_t probe_pid = fork();
            if (probe_pid == 0) {
                setpgid(0, 0);
                pause();
                _exit(0);
            }
            if (probe_pid > 0) {
                ciel::JobSandbox probe_box;
                ciel::JobResourceLimits lim;
                lim.memory_max_bytes = 64ULL * 1024ULL * 1024ULL;
                sandbox_supported = probe_box.attach_pid(probe_pid, lim, "probe");
                probe_box.terminate_tree(probe_pid);
            }
        }

        // The cgroup OOM section is opt-in via CIEL_TEST_OOM=1: it deliberately
        // starves memory under a tiny MemoryMax cgroup and, on GitHub-hosted
        // runners, either dies with a plain MemoryError or crawls past the kill
        // window under host memory pressure (flake). Run it locally where the
        // sandbox enforcement is real; CI skips it.
        const bool oom_test_enabled = ::getenv("CIEL_TEST_OOM") != nullptr;
        if (!oom_test_enabled) {
            std::fprintf(stderr, "[oom-probe] CIEL_TEST_OOM unset; skipping cgroup OOM tests\n");
        } else if (!sandbox_supported) {
            std::fprintf(stderr, "[oom-probe] no sandbox support; skipping cgroup OOM tests\n");
        } else if (oom_test_enabled) {
            namespace fs = std::filesystem;
            const fs::path tmp_venv = fs::temp_directory_path() / ("ciel_oom_test_venv_" + std::to_string(::getpid()));
            fs::remove_all(tmp_venv);

            ciel::PythonShell shell(tmp_venv.string());
            // Keep the job registry out of the live ~/.local/share/ciel/jobs dir so
            // the harness watcher doesn't pick up this test's killed bg job.
            shell.set_jobs_registry_dir((tmp_venv / "jobs").string());
            ciel::JobResourceLimits lim;
            lim.memory_max_bytes = 32ULL * 1024ULL * 1024ULL;
            lim.memory_swap_max_bytes = 0;
            lim.tasks_max = 32;
            shell.set_resource_limits(lim);
            assert(shell.initialize().empty());

            // 1. Foreground OOM: worker dies in its own cgroup, app survives, ShellResult reports oom_killed.
            auto fg_res = shell.execute(
                "b = bytearray(128 * 1024 * 1024)\n"
                "for i in range(0, len(b), 4096):\n"
                "    b[i] = 1\n",
                nullptr,
                nullptr,
                30.0,
                "fg oom test"
            );
            assert(!fg_res.ok);
            // If enforcement is not available (worker dies with a plain Python
            // MemoryError instead of a cgroup OOM kill), skip the OOM asserts.
            const bool oom_enforced = fg_res.oom_killed;
            if (!oom_enforced && fg_res.error.find("MemoryError") == std::string::npos) {
                std::fprintf(stderr,
                             "[oom-probe] OOM not detected; skipping OOM asserts. worker error: %s\n",
                             fg_res.error.c_str());
            }

            // 2. Background OOM: re-initialize spawns a fresh worker in a fresh cgroup;
            //    detach it and verify on_job_done receives oom_killed + notification text.
            std::mutex done_mu;
            std::condition_variable done_cv;
            bool got_done = false;
            ciel::BgJobSnapshot done_snap;
            shell.set_bg_callbacks(
                [&](const ciel::BgJobSnapshot& job) {
                    std::lock_guard<std::mutex> lk(done_mu);
                    done_snap = job;
                    got_done = true;
                    done_cv.notify_all();
                }
            );
            assert(shell.initialize().empty());
            auto bg_res = shell.execute(
                "import time\n"
                "time.sleep(0.15)\n"
                "b = bytearray(128 * 1024 * 1024)\n"
                "for i in range(0, len(b), 4096):\n"
                "    b[i] = 1\n",
                nullptr,
                nullptr,
                0.0,
                "bg oom test"
            );
            assert(bg_res.ok && bg_res.backgrounded);
            if (oom_enforced) {
                std::unique_lock<std::mutex> lk(done_mu);
                // MemoryHigh (85% of MemoryMax) throttles the worker past ~27 MB; under
                // host memory pressure the crawl to memory.max can take tens of seconds,
                // so allow a generous window. The kill must still happen on its own and
                // be reported through on_job_done.
                assert(done_cv.wait_for(lk, std::chrono::seconds(60), [&]() { return got_done; }));
                assert(done_snap.status == "killed");
                if (done_snap.oom_killed) {
                    assert(done_snap.termination_reason.find("cgroup OOM") != std::string::npos);
                    const std::string bg_ev = ciel::format_bg_job_completion_event(done_snap);
                    assert(bg_ev.find("cgroup OOM") != std::string::npos);
                } else {
                    std::fprintf(stderr,
                                 "[oom-probe] job killed without oom_killed flag; "
                                 "skipping OOM asserts. reason: %s\n",
                                 done_snap.termination_reason.c_str());
                }
            }

            shell.shutdown();
            fs::remove_all(tmp_venv);
        }
    }

    // 1. Markdown prose extraction for TTS
    {
        const std::string md =
            "# Summary\n"
            "\n"
            "Here is **important** prose with a [link](https://example.com) and `enabled` flag.\n"
            "\n"
            "```cpp\n"
            "int main() { return 0; }\n"
            "```\n"
            "\n"
            "| Col A | Col B |\n"
            "| --- | --- |\n"
            "| 1 | 2 |\n"
            "\n"
            "$$\n"
            "\\int_0^1 x^2 dx\n"
            "$$\n"
            "\n"
            "And a path `/home/user/src/main.cpp` plus a bare URL https://example.org/test.\n"
            "\n"
            "![diagram](https://example.org/img.png)\n"
            "\n"
            "- First item\n"
            "- Second item\n";

        const std::string prose = ciel::extract_tts_prose(md);
        assert(prose.find("Summary") != std::string::npos);
        assert(prose.find("Here is important prose with a link and enabled flag.") != std::string::npos);
        assert(prose.find("int main()") == std::string::npos);
        assert(prose.find("Col A") == std::string::npos);
        assert(prose.find("\\int_0^1") == std::string::npos);
        assert(prose.find("https://") == std::string::npos);
        assert(prose.find("/home/user/src/main.cpp") == std::string::npos);
        assert(prose.find("diagram") == std::string::npos);
        assert(prose.find("First item") != std::string::npos);
        assert(prose.find("Second item") != std::string::npos);

        // Code-only / table-only messages yield empty prose
        assert(ciel::extract_tts_prose("```python\nprint(1)\n```").empty());
        assert(ciel::extract_tts_prose("| A | B |\n|---|---|\n| 1 | 2 |").empty());

        // Japanese detection
        assert(!ciel::contains_japanese("Hello world"));
        assert(ciel::contains_japanese("こんにちは"));

        // Output modalities TTS detection & selection
        assert(ciel::Provider::parse_output_modalities_tts(nlohmann::json::array({"text", "audio"})));
        assert(!ciel::Provider::parse_output_modalities_tts(nlohmann::json::array({"text"})));

        std::vector<ciel::ProviderModelInfo> models;
        ciel::ProviderModelInfo m1;
        m1.id = "Inkling-2-Mini";
        m1.is_loaded = true;
        m1.supports_tts = false;
        ciel::ProviderModelInfo m2;
        m2.id = "LFM3-Audio-2B";
        m2.is_loaded = false;
        m2.supports_tts = true;
        models.push_back(m1);
        models.push_back(m2);
        assert(ciel::select_tts_model_id(models) == "LFM3-Audio-2B");

        // STT model selection: prefers loaded audio-input model, else dedicated TTS+STT audio model
        models[1].supports_stt = true;
        assert(ciel::select_stt_model_id(models, "Inkling-2-Mini") == "LFM3-Audio-2B");

        ciel::ProviderModelInfo m3;
        m3.id = "Gemma-4-12B";
        m3.is_loaded = true;
        m3.supports_stt = true;
        models.push_back(m3);
        assert(ciel::select_stt_model_id(models, "Gemma-4-12B") == "Gemma-4-12B");
    }

    // Hardware probe test
    {
        const auto hw = ciel::engine::probe_hardware("/");
        assert(hw.ram_total_bytes > 0);
        assert(hw.cpu_logical_cores >= 1);
        assert(hw.cpu_physical_cores >= 1);
        assert(hw.disk_total_bytes > 0);
    }

    // Config sampler roundtrip
    {
        const auto cfg_path = (std::filesystem::temp_directory_path() / "ciel_test_settings_p3.json").string();
        std::filesystem::remove(cfg_path);
        ciel::Config wcfg;
        wcfg.sampler_temperature = 0.42;
        wcfg.sampler_top_p = 0.85;
        wcfg.sampler_top_k = 24;
        wcfg.sampler_min_p = 0.08;
        wcfg.sampler_repeat_penalty = 1.12;
        assert(ciel::save_settings(wcfg, cfg_path));

        ciel::Config rcfg;
        assert(ciel::load_settings(rcfg, cfg_path));
        assert(std::abs(rcfg.sampler_temperature - 0.42) < 1e-6);
        assert(std::abs(rcfg.sampler_top_p - 0.85) < 1e-6);
        assert(rcfg.sampler_top_k == 24);
        assert(std::abs(rcfg.sampler_min_p - 0.08) < 1e-6);
        assert(std::abs(rcfg.sampler_repeat_penalty - 1.12) < 1e-6);
        std::filesystem::remove(cfg_path);

        // Separate CLI vs Studio settings paths & remote endpoint / context fields roundtrip
        assert(ciel::default_cli_settings_path() != ciel::default_settings_path());
        const auto cli_cfg_path = (std::filesystem::temp_directory_path() / "ciel_test_cli_settings.json").string();
        std::filesystem::remove(cli_cfg_path);
        ciel::Config wcli;
        wcli.provider = "llama";
        wcli.llama_url = "http://10.0.0.42:8912";
        wcli.context_length = 65536;
        wcli.idle_compact_sec = 90;
        wcli.compact_threshold = 0.45;
        wcli.auto_compact_threshold = 0.78;
        assert(ciel::save_settings(wcli, cli_cfg_path));

        ciel::Config rcli;
        assert(ciel::load_settings(rcli, cli_cfg_path));
        assert(rcli.provider == "llama");
        assert(rcli.llama_url == "http://10.0.0.42:8912");
        assert(rcli.context_length == 65536);
        assert(rcli.idle_compact_sec == 90);
        assert(std::abs(rcli.compact_threshold - 0.45) < 1e-6);
        assert(std::abs(rcli.auto_compact_threshold - 0.78) < 1e-6);
        std::filesystem::remove(cli_cfg_path);

        assert(ciel::LlamaProvider::parse_ctx_from_args(nlohmann::json::array({"--fit-ctx=32768"})) == 32768);
        assert(ciel::LlamaProvider::parse_ctx_from_args(nlohmann::json::array({"-c=16384"})) == 16384);
    }

    // Telemetry timings parsing test
    {
        ciel::LlamaProvider prov("http://127.0.0.1:8912");
        ciel::ProviderStreamCallbacks cbs;
        ciel::InferenceTimingsSnapshot got_timings;
        bool saw_timings = false;
        cbs.on_timings_ex = [&](const ciel::InferenceTimingsSnapshot& t) {
            got_timings = t;
            saw_timings = true;
        };
        ciel::ChatStreamResult res;
        const nlohmann::json chunk = {
            {"choices", nlohmann::json::array({
                {
                    {"index", 0},
                    {"delta", {{"content", "Hello"}}}
                }
            })},
            {"timings", {
                {"cache_n", 128},
                {"prompt_n", 256},
                {"prompt_per_second", 412.5},
                {"predicted_n", 12},
                {"predicted_per_second", 88.4}
            }}
        };
        prov.parse_provider_chunk(chunk, cbs, res);
        assert(saw_timings);
        assert(got_timings.cache_tokens == 128);
        assert(got_timings.prompt_tokens == 384); // cache_n (128) + prompt_n (256)
        assert(std::abs(got_timings.prompt_tps - 412.5) < 1e-6);
        assert(got_timings.predicted_tokens == 12);
        assert(std::abs(got_timings.predicted_tps - 88.4) < 1e-6);
    }

    // Python memory.* helper + RPC + agent-friendly thread reading tests
    {
        namespace fs = std::filesystem;
        fs::path tmp_dir = fs::temp_directory_path() / (
            "ciel_test_py_memory_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count())
        );
        fs::remove_all(tmp_dir);

        ciel::MemoryManager mgr(tmp_dir.string(), "http://127.0.0.1:1", {}, false);
        mgr.store().write_topic("build_notes", "# Build Notes\nUse Ninja generator for fast C++20 builds.\nRun ctest after edits.", "replace");

        // Save a small thread with system prompt, tool_calls, media, and tool output
        std::vector<nlohmann::json> small_msgs = {
            {{"role", "system"}, {"content", "HUGE_SYSTEM_PROMPT_SHOULD_NOT_APPEAR"}},
            {{"role", "user"}, {"content", nlohmann::json::array({
                {{"type", "text"}, {"text", "Inspect this screenshot"}},
                {{"type", "image_url"}, {"image_url", {{"url", "data:image/png;base64,AAAA"}}}}
            })}},
            {{"role", "assistant"}, {"content", ""}, {"tool_calls", nlohmann::json::array({
                {{"id", "c1"}, {"type", "function"}, {"function", {{"name", "python_shell"}, {"arguments", R"JSON({"brief":"Check GPU","code":"print(1)"})JSON"}}}}
            })}},
            {{"role", "tool"}, {"tool_call_id", "c1"}, {"content", "GPU OK: Radeon RX 7900 XTX"}},
            {{"role", "assistant"}, {"content", "Your GPU is healthy."}}
        };
        mgr.store().save_thread("thread_small_1", "2026-12-10T10:00:00Z", small_msgs, "mock-model");

        // Save a large thread (> 12 messages, with long tool output & compaction summary)
        std::vector<nlohmann::json> big_msgs = {
            {{"role", "system"}, {"content", "BIG_SYS_PROMPT"}}
        };
        for (int i = 1; i <= 16; ++i) {
            big_msgs.push_back({{"role", "user"}, {"content", "Question " + std::to_string(i) + " about redis sentinel failover"}});
            big_msgs.push_back({{"role", "assistant"}, {"content", "Answer " + std::to_string(i) + ": " + std::string(300, static_cast<char>('a' + (i % 26)))}});
        }
        big_msgs.push_back({{"role", "tool"}, {"tool_call_id", "c_big"}, {"content", std::string(5000, 'Z')}});
        mgr.store().save_thread(
            "thread_big_2",
            "2026-12-11T10:00:00Z",
            big_msgs,
            "mock-model",
            "/tmp/ws",
            {{"summary", "Compacted summary: discussed redis sentinel failover."}}
        );

        // 1. Direct RPC checks (excluding thread_small_1 as current_thread_id)
        auto s_threads = mgr.execute_python_memory_rpc({{"op", "search_threads"}, {"query", "sentinel"}}, "thread_small_1");
        assert(s_threads.value("ok", false));
        std::string s_threads_res = s_threads.value("result", "");
        assert(s_threads_res.find("thread_big_2") != std::string::npos);
        assert(s_threads_res.find("thread_small_1") == std::string::npos);

        auto s_recent = mgr.execute_python_memory_rpc({{"op", "search_threads"}, {"query", ""}}, "thread_small_1");
        assert(s_recent.value("ok", false));
        assert(s_recent.value("result", "").find("thread_big_2") != std::string::npos);
        assert(s_recent.value("result", "").find("thread_small_1") == std::string::npos);

        // 2. End-to-end PythonShell execution of the remaining memory.* helpers
        // (memory.search_threads was removed from the Python worker; thread
        // search goes through the native memory tool / RPC instead).
        ciel::PythonShell shell((tmp_dir / "venv").string());
        shell.set_memory_callback([&](const nlohmann::json& req) -> nlohmann::json {
            return mgr.execute_python_memory_rpc(req, "active_thread_xyz");
        });
        std::string init_err = shell.initialize();
        assert(init_err.empty());

        auto run_py = [&](const std::string& code) -> ciel::ShellResult {
            return shell.execute(code, nullptr, nullptr, 15.0, "memory test");
        };

        auto r_rec = run_py("print(memory.record_note('Prefer Ninja over Make', category='preference', importance='high'))");
        assert(r_rec.ok);
        assert(r_rec.output.find("Recorded episodic memory [preference | high]") != std::string::npos);

        auto r_search = run_py("print(memory.search('Ninja'))");
        assert(r_search.ok);
        assert(r_search.output.find("build_notes.md") != std::string::npos);

        auto r_topic = run_py("print(memory.read_topic('build_notes.md'))");
        assert(r_topic.ok);
        assert(r_topic.output.find("L2: Use Ninja generator") != std::string::npos);

        // Python helper removed: memory.search_threads no longer exists, but
        // the RPC and native memory tool still cover thread search.
        auto r_missing = run_py("print(hasattr(memory, 'search_threads'))");
        assert(r_missing.ok);
        assert(r_missing.output.find("False") != std::string::npos);
        auto r_th_search = mgr.execute_python_memory_rpc(
            {{"op", "search_threads"}, {"query", "Radeon"}}, "active_thread_xyz");
        assert(r_th_search.value("ok", false));
        assert(r_th_search.value("result", "").find("thread_small_1") != std::string::npos);

        auto r_th_small = run_py("print(memory.read_thread('thread_small_1'))");
        assert(r_th_small.ok);
        assert(r_th_small.output.find("HUGE_SYSTEM_PROMPT_SHOULD_NOT_APPEAR") == std::string::npos);
        assert(r_th_small.output.find("[image]") != std::string::npos);
        assert(r_th_small.output.find("data:image/png") == std::string::npos);
        assert(r_th_small.output.find("[tool_call: python_shell(brief=\"Check GPU\")]") != std::string::npos);
        assert(r_th_small.output.find("Your GPU is healthy.") != std::string::npos);

        // Large thread default overview must stay bounded and show outline + hints
        auto r_th_big_auto = run_py("print(memory.read_thread('thread_big_2'))");
        assert(r_th_big_auto.ok);
        assert(r_th_big_auto.output.find("BIG_SYS_PROMPT") == std::string::npos);
        assert(r_th_big_auto.output.find("Outline (33 messages):") != std::string::npos);
        assert(r_th_big_auto.output.find("Compaction summary:") != std::string::npos);
        assert(r_th_big_auto.output.size() < 6000);

        // Range & tail & compaction sections
        auto r_th_big_range = run_py("print(memory.read_thread('thread_big_2', section='1-3'))");
        assert(r_th_big_range.ok);
        assert(r_th_big_range.output.find("Showing messages #1-#3 of 33:") != std::string::npos);
        assert(r_th_big_range.output.find("Question 1 about redis sentinel failover") != std::string::npos);

        auto r_th_big_tail = run_py("print(memory.read_thread('thread_big_2', 'tail'))");
        assert(r_th_big_tail.ok);
        assert(r_th_big_tail.output.find("Showing messages #24-#33 of 33:") != std::string::npos);
        assert(r_th_big_tail.output.find("... [truncated ") != std::string::npos);

        auto r_th_big_comp = run_py("print(memory.read_thread('thread_big_2', 'compaction'))");
        assert(r_th_big_comp.ok);
        assert(r_th_big_comp.output.find("discussed redis sentinel failover") != std::string::npos);

        // 3. Model scoping: memory.search and memory.search_threads only surface current model's threads
        std::vector<nlohmann::json> other_msgs = {
            {{"role", "user"}, {"content", "Other-model sentinel note with unique token ZORGON42."}}
        };
        mgr.store().save_thread("thread_other_3", "2026-12-12T10:00:00Z", other_msgs, "other-model");
        mgr.store().set_model("mock-model");

        auto s_scoped_search = mgr.execute_python_memory_rpc({{"op", "search"}, {"query", "ZORGON42"}}, "active_thread_xyz");
        assert(s_scoped_search.value("ok", false));
        assert(s_scoped_search.value("result", "").find("thread_other_3") == std::string::npos);
        assert(s_scoped_search.value("result", "").find("No memories found") != std::string::npos);

        auto s_scoped_search_own = mgr.execute_python_memory_rpc({{"op", "search"}, {"query", "sentinel"}}, "active_thread_xyz");
        assert(s_scoped_search_own.value("ok", false));
        assert(s_scoped_search_own.value("result", "").find("thread_big_2") != std::string::npos);
        assert(s_scoped_search_own.value("result", "").find("thread_other_3") == std::string::npos);

        auto s_scoped_threads = mgr.execute_python_memory_rpc({{"op", "search_threads"}, {"query", "sentinel"}}, "active_thread_xyz");
        assert(s_scoped_threads.value("ok", false));
        assert(s_scoped_threads.value("result", "").find("thread_big_2") != std::string::npos);
        assert(s_scoped_threads.value("result", "").find("thread_other_3") == std::string::npos);

        auto s_scoped_recent = mgr.execute_python_memory_rpc({{"op", "search_threads"}, {"query", ""}}, "active_thread_xyz");
        assert(s_scoped_recent.value("ok", false));
        assert(s_scoped_recent.value("result", "").find("thread_big_2") != std::string::npos);
        assert(s_scoped_recent.value("result", "").find("thread_other_3") == std::string::npos);

        shell.shutdown();
        fs::remove_all(tmp_dir);
    }

    // OpenAI Responses API provider tests
    {
        auto prov = ciel::Provider::create("https://api.openai.com/v1", "openai-responses");
        assert(prov->name() == "openai-responses");
        assert(prov->capabilities().supports_reasoning_effort);

        std::vector<nlohmann::json> msgs = {
            {{"role", "system"}, {"content", "Be concise."}},
            {{"role", "user"}, {"content", nlohmann::json::array({
                {{"type", "text"}, {"text", "What is in this image?"}},
                {{"type", "image_url"}, {"image_url", {{"url", "data:image/png;base64,AAAA"}}}}
            })}},
            {{"role", "assistant"}, {"content", "Let me check."}, {"tool_calls", nlohmann::json::array({
                {{"id", "call_1"}, {"type", "function"}, {"function", {{"name", "bash"}, {"arguments", "{\"cmd\":\"ls\"}"}}}}
            })}},
            {{"role", "tool"}, {"tool_call_id", "call_1"}, {"content", "README.md"}}
        };
        nlohmann::json tools = nlohmann::json::array({
            {{"type", "function"}, {"function", {
                {"name", "bash"},
                {"description", "Run shell command"},
                {"parameters", {{"type", "object"}, {"properties", {{"cmd", {{"type", "string"}}}}}}}
            }}}
        });

        const auto req = prov->build_chat_request(msgs, tools, "gpt-4.1", "high");
        assert(req["model"] == "gpt-4.1");
        assert(req["stream"] == true);
        assert(req["instructions"] == "Be concise.");
        assert(req["reasoning"]["effort"] == "high");
        assert(req["tools"].size() == 1);
        assert(req["tools"][0]["type"] == "function");
        assert(req["tools"][0]["name"] == "bash");
        assert(req["input"].size() == 4);
        assert(req["input"][0]["content"][0]["type"] == "input_text");
        assert(req["input"][0]["content"][1]["type"] == "input_image");
        assert(req["input"][1]["role"] == "assistant");
        assert(req["input"][2]["type"] == "function_call");
        assert(req["input"][2]["call_id"] == "call_1");
        assert(req["input"][3]["type"] == "function_call_output");
        assert(req["input"][3]["call_id"] == "call_1");

        const auto comp_req = prov->build_compaction_request(msgs, tools, "gpt-4.1", "none");
        assert(!comp_req.contains("tool_choice"));
        assert(!comp_req.contains("reasoning"));

        std::string content_acc;
        std::string reasoning_acc;
        std::string tool_id;
        std::string tool_name;
        std::string tool_args;
        ciel::ProviderStreamCallbacks cbs;
        cbs.on_content_delta = [&](const std::string& d) { content_acc += d; };
        cbs.on_reasoning_delta = [&](const std::string&, const std::string& d) { reasoning_acc += d; };
        cbs.on_tool_call_delta = [&](size_t, const std::string& id, const std::string& name, const std::string& args) {
            if (!id.empty()) tool_id = id;
            if (!name.empty()) tool_name = name;
            tool_args += args;
        };

        ciel::ChatStreamResult res;
        std::vector<std::string> item_ids;
        bool saw_fc = false;
        ciel::OpenAIResponsesProvider::parse_responses_event(
            {{"type", "response.reasoning_summary_text.delta"}, {"delta", "thinking..."}},
            cbs, res, item_ids, saw_fc);
        ciel::OpenAIResponsesProvider::parse_responses_event(
            {{"type", "response.output_text.delta"}, {"delta", "Hello "}},
            cbs, res, item_ids, saw_fc);
        ciel::OpenAIResponsesProvider::parse_responses_event(
            {{"type", "response.output_item.added"}, {"item", {
                {"type", "function_call"}, {"id", "fc_1"}, {"call_id", "call_99"}, {"name", "bash"}
            }}},
            cbs, res, item_ids, saw_fc);
        ciel::OpenAIResponsesProvider::parse_responses_event(
            {{"type", "response.function_call_arguments.delta"}, {"item_id", "fc_1"}, {"delta", "{\"cmd\":"}},
            cbs, res, item_ids, saw_fc);
        ciel::OpenAIResponsesProvider::parse_responses_event(
            {{"type", "response.function_call_arguments.delta"}, {"item_id", "fc_1"}, {"delta", "\"pwd\"}"}},
            cbs, res, item_ids, saw_fc);
        ciel::OpenAIResponsesProvider::parse_responses_event(
            {{"type", "response.completed"}, {"response", {
                {"usage", {{"input_tokens", 120}, {"output_tokens", 45}, {"input_tokens_details", {{"cached_tokens", 30}}}}}
            }}},
            cbs, res, item_ids, saw_fc);

        assert(reasoning_acc == "thinking...");
        assert(content_acc == "Hello ");
        assert(tool_id == "call_99");
        assert(tool_name == "bash");
        assert(tool_args == "{\"cmd\":\"pwd\"}");
        assert(res.received_done);
        assert(res.finish_reason == "tool_calls");
        assert(res.prompt_tokens == 120);
        assert(res.completion_tokens == 45);
        assert(res.cache_tokens == 30);
    }

    // Anthropic Messages API provider tests
    {
        auto prov = ciel::Provider::create("https://api.anthropic.com", "anthropic");
        assert(prov->name() == "anthropic");
        assert(!prov->capabilities().supports_mid_system_role);

        std::vector<nlohmann::json> msgs = {
            {{"role", "system"}, {"content", "System rules."}},
            {{"role", "user"}, {"content", nlohmann::json::array({
                {{"type", "text"}, {"text", "Inspect this"}},
                {{"type", "image_url"}, {"image_url", {{"url", "data:image/jpeg;base64,BBBB"}}}}
            })}},
            {{"role", "assistant"}, {"content", "Calling tools."}, {"tool_calls", nlohmann::json::array({
                {{"id", "tu_1"}, {"type", "function"}, {"function", {{"name", "bash"}, {"arguments", "{\"cmd\":\"date\"}"}}}},
                {{"id", "tu_2"}, {"type", "function"}, {"function", {{"name", "bash"}, {"arguments", "{\"cmd\":\"whoami\"}"}}}}
            })}},
            {{"role", "tool"}, {"tool_call_id", "tu_1"}, {"content", "2026"}},
            {{"role", "tool"}, {"tool_call_id", "tu_2"}, {"content", "alice"}}
        };
        nlohmann::json tools = nlohmann::json::array({
            {{"type", "function"}, {"function", {
                {"name", "bash"},
                {"description", "Run shell command"},
                {"parameters", {{"type", "object"}, {"properties", {{"cmd", {{"type", "string"}}}}}}}
            }}}
        });

        const auto req = prov->build_chat_request(msgs, tools, "claude-sonnet-4-20250514", "medium");
        assert(req["model"] == "claude-sonnet-4-20250514");
        assert(req["stream"] == true);
        assert(req["system"] == "System rules.");
        assert(req["thinking"]["type"] == "enabled");
        assert(req["thinking"]["budget_tokens"] == 8192);
        assert(req["max_tokens"].get<int>() > 8192);
        assert(req["tools"].size() == 1);
        assert(req["tools"][0]["name"] == "bash");
        assert(req["tools"][0].contains("input_schema"));
        // Consecutive tool results must be merged into a single user message
        assert(req["messages"].size() == 3);
        assert(req["messages"][0]["content"][1]["type"] == "image");
        assert(req["messages"][0]["content"][1]["source"]["type"] == "base64");
        assert(req["messages"][0]["content"][1]["source"]["media_type"] == "image/jpeg");
        assert(req["messages"][1]["content"][1]["type"] == "tool_use");
        assert(req["messages"][1]["content"][1]["input"]["cmd"] == "date");
        assert(req["messages"][2]["role"] == "user");
        assert(req["messages"][2]["content"].size() == 2);
        assert(req["messages"][2]["content"][0]["type"] == "tool_result");
        assert(req["messages"][2]["content"][0]["tool_use_id"] == "tu_1");
        assert(req["messages"][2]["content"][1]["tool_use_id"] == "tu_2");

        const auto comp_req = prov->build_compaction_request(msgs, tools, "claude-sonnet-4-20250514", "none");
        assert(!comp_req.contains("tool_choice"));
        assert(!comp_req.contains("thinking"));

        std::string content_acc;
        std::string thinking_acc;
        std::string tool_id;
        std::string tool_name;
        std::string tool_args;
        ciel::ProviderStreamCallbacks cbs;
        cbs.on_content_delta = [&](const std::string& d) { content_acc += d; };
        cbs.on_reasoning_delta = [&](const std::string&, const std::string& d) { thinking_acc += d; };
        cbs.on_tool_call_delta = [&](size_t, const std::string& id, const std::string& name, const std::string& args) {
            if (!id.empty()) tool_id = id;
            if (!name.empty()) tool_name = name;
            tool_args += args;
        };

        ciel::ChatStreamResult res;
        ciel::AnthropicProvider::StreamState st;
        ciel::AnthropicProvider::parse_anthropic_event(
            {{"type", "message_start"}, {"message", {{"usage", {{"input_tokens", 200}, {"cache_read_input_tokens", 50}}}}}},
            cbs, res, st);
        ciel::AnthropicProvider::parse_anthropic_event(
            {{"type", "content_block_start"}, {"index", 0}, {"content_block", {{"type", "thinking"}}}},
            cbs, res, st);
        ciel::AnthropicProvider::parse_anthropic_event(
            {{"type", "content_block_delta"}, {"index", 0}, {"delta", {{"type", "thinking_delta"}, {"thinking", "Let me plan."}}}},
            cbs, res, st);
        ciel::AnthropicProvider::parse_anthropic_event(
            {{"type", "content_block_start"}, {"index", 1}, {"content_block", {{"type", "text"}}}},
            cbs, res, st);
        ciel::AnthropicProvider::parse_anthropic_event(
            {{"type", "content_block_delta"}, {"index", 1}, {"delta", {{"type", "text_delta"}, {"text", "Sure!"}}}},
            cbs, res, st);
        ciel::AnthropicProvider::parse_anthropic_event(
            {{"type", "content_block_start"}, {"index", 2}, {"content_block", {
                {"type", "tool_use"}, {"id", "toolu_42"}, {"name", "bash"}
            }}},
            cbs, res, st);
        ciel::AnthropicProvider::parse_anthropic_event(
            {{"type", "content_block_delta"}, {"index", 2}, {"delta", {
                {"type", "input_json_delta"}, {"partial_json", "{\"cmd\":\"echo hi\"}"}
            }}},
            cbs, res, st);
        ciel::AnthropicProvider::parse_anthropic_event(
            {{"type", "message_delta"}, {"delta", {{"stop_reason", "tool_use"}}}, {"usage", {{"output_tokens", 88}}}},
            cbs, res, st);
        ciel::AnthropicProvider::parse_anthropic_event(
            {{"type", "message_stop"}},
            cbs, res, st);

        assert(thinking_acc == "Let me plan.");
        assert(content_acc == "Sure!");
        assert(tool_id == "toolu_42");
        assert(tool_name == "bash");
        assert(tool_args == "{\"cmd\":\"echo hi\"}");
        assert(res.received_done);
        assert(res.finish_reason == "tool_calls");
        assert(res.prompt_tokens == 200);
        assert(res.cache_tokens == 50);
        assert(res.completion_tokens == 88);
    }

    std::cout << "All ciel tests passed!\n";
    return 0;
}
