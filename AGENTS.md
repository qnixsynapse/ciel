# AGENTS.md — Ciel

## 1. Project Overview
**Ciel** is a C++20 agent harness for running LLM agents, built with CMake. It is
remote-API-only: the embedded llama.cpp backend was removed, and inference goes
through provider clients (OpenAI Chat Completions, OpenAI Responses, Anthropic
Messages, and local/remote `llama.cpp` servers over HTTP/SSE).

It ships several frontends sharing the `ciel_core` static library:

- `ciel`: interactive terminal UI (TUI) plus non-interactive modes (`-p`, `--event`).
- `ciel-studio`: native Qt 6 desktop GUI with the **Transformer Visor Orb**
  (`TransformerOrbWidget`) that tracks live token emission and reflects inference
  telemetry (prefill, reasoning, tool calling, streaming), KDE/system-accent
  theming, Quick Ask popup, TTS/STT, and a full-page settings experience.
- **Web UI**: an HTTP-served browser frontend (OpenPencil design) hosted by
  `ciel-studio` (`src/studio/service/web_server.cpp` + `src/studio/web/index.html`),
  with per-message actions (copy/edit/retry) and browser-side TTS.
- `ciel-watch`: resident proactive watcher daemon (log monitors, reminders,
  calendar, webhooks, engine health) that routes triaged events to an agent or
  a desktop toast.

## 2. Repository Layout

```
src/
  agent.{hpp,cpp}        # core agent loop, tool dispatch
  provider/              # openai-responses, anthropic, llama(-remote) providers
  toolset_*.{hpp,cpp}    # MCP toolsets: config, MCP client, OAuth 2.1 PKCE
  python_shell.{hpp,cpp} # python REPL tool + background jobs (jobs.spawn)
  python_worker.py       # extracted python worker script
  memory.{hpp,cpp}       # long-term memory store (~/.local/share/ciel)
  markdown.{hpp,cpp}, http_client, job_sandbox, path_security, slot_state,
  toolset_config, tts, tui, main
  engine/                # hardware probe (hw_probe_linux)
  watch/                 # ciel-watch daemon: sources, triage, webhooks, tray
  studio/
    main_window, main     # Qt 6 widgets app shell
    bridge/               # agent_bridge: core callbacks -> Qt signals
    service/              # web server, quick-ask services, autostart, tray, watch mgr
    ui/                   # theme_manager, markdown_renderer (KaTeX)
    widgets/              # chat_view, composer_bar, sidebar, orb, telemetry, settings, toolsets page, ...
    web/index.html        # Web UI frontend
tests/                    # ctest suites (core, watch, toolset oauth/mcp, studio, studio service)
.github/workflows/ci.yml  # GitHub Actions: gcc+clang matrix, BUILD_STUDIO=OFF
```

### Build & Test Commands

- **Configure (Ninja):** `cmake -B build -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo -DCMAKE_EXPORT_COMPILE_COMMANDS=ON`
  (Studio builds by default; add `-DBUILD_STUDIO=OFF` for a Qt-free build)
- **Build everything:** `cmake --build build -j`
- **Build Studio target only:** `cmake --build build --target ciel-studio`
- **Run unit tests:** `ctest --test-dir build --output-on-failure`
  (suites: `ciel_tests`, `ciel_watch_tests`, `ciel_toolset_oauth_tests`,
  `ciel_toolset_mcp_tests`, `ciel_studio_tests`, `ciel_studio_service_tests`)
- **Format:** `clang-format -i $(find src -name '*.hpp' -o -name '*.cpp')`

### CMake & Qt 6 Rules

- `ciel_core` and the `ciel` TUI must stay completely free of Qt dependencies;
  `set(CMAKE_AUTOMOC ON)` only on `ciel-studio`.
- `find_package(Qt6 6.5 REQUIRED COMPONENTS Widgets Network WebEngineWidgets Multimedia)`
  plus Qt6 DBus on Linux; LayerShellQt optional for Wayland Quick Ask positioning.
- Keep `Q_OBJECT` classes declared in `.hpp` headers so `AUTOMOC` picks them up.
- CI runs gcc and clang against `BUILD_STUDIO=OFF`; keep that path green.

## 3. Core Invariants

- **Remote-API-only:** no embedded inference engine; providers talk to remote or
  local llama-server over HTTP/SSE via libcurl.
- **Config migrations:** seed defaults only from keys explicitly present in the
  file (`j.contains` guards), never from struct defaults.
- **KV-cache parity:** compaction requests must NOT send `tool_choice`; do not
  revert this.
- **Native tools:** `file.read`/`file.write`/`file.edit`, `memory.*`, and
  `jobs.spawn` are native tools; background jobs run in systemd cgroup v2 scopes
  with OOM-kill detection and a memory limit (~40% of available RAM by default).
- **Toolsets:** MCP tool servers with OAuth 2.1 (PKCE S256); demand OAuth only
  after a real 401, auto-connect on enable. "Toolsets" and subagents are
  distinct concepts; do not conflate them in UI copy.

## 4. UI & UX Architecture

### 4.1 Layout & Navigation

- **Collapsible left rail (`SidebarWidget`):** New chat (`Ctrl+N`), settings,
  scrollable recent-chats list (`MM/DD:HH:MM: <first message>`), auto-collapse
  below ~760px viewport width; chat viewport is `QSizePolicy::Expanding` with no
  horizontal overflow. Thread rows update in place (rebuild, never re-insert
  taken `QListWidgetItems`); QPointer-guard any deferred row operations.
- **Chat stage (`ChatView`):** empty state shows a centered welcome prompt with
  the orb resting above the composer; user messages are right-aligned accent
  bubbles; assistant prose is left-aligned and unbubbled (WebEngine/markdown
  rendering with KaTeX); a single-line ephemeral event strip above each
  assistant block collapses to a summary line after generation.
- **Composer bar:** thin at rest, auto-expands for multiline input, collapses on
  submit; left toolsets/jobs badge; right model & reasoning-effort selector and
  accent-colored submit button. Send/Stop swap in place with no reflow.
- **Per-message actions:** copy/edit/retry, WebUI also has browser TTS.
- **Settings:** full-page settings (provider & API, remote llama.cpp options,
  appearance incl. Auto/Dark/Light, sampling, memory & compaction, background &
  startup, Quick Ask, toolsets), onboarding dialog, XDG autostart, tray with
  dreaming/watcher status.
- **Theming (`ThemeManager`):** centralized tokens for Dark and Light; every new
  color must exist in both palettes with readable contrast.

### 4.2 `TransformerOrbWidget` Behavioral & Rendering Contract

Frameless, translucent, mouse-passthrough overlay (`WA_TransparentForMouseEvents`,
`WA_TranslucentBackground`, `WA_NoSystemBackground`) parented to the chat viewport.

Visual anatomy (`QPainter`): dark radial-gradient sphere with theme-adaptive rim
highlight and drop shadow; top hemisphere causal self-attention grid (`4x4`);
middle visor with parametric Bezier LED eyes (gaze parallax, double-blinks);
bottom hemisphere FFN graph (`3 -> 6 -> 3`).

State lifecycle:

- `Resting`: larger (~46px), gentle hover above the composer, no circuit firing.
- `Prefill`: grows/shrinks rhythmically, curious eyes, bottom-to-top `4x4` sweeps.
- `Reasoning`: breathing oscillation, pondering head tilt, asymmetric eyes, FFN bursts.
- `ToolCalling`: focused squint, telemetry brackets, sonar ring.
- `Streaming`: shrinks to text-line height (~21px), tracks the live
  `QTextCursor` via a critically damped spring-damper (`F = -kx - cv`).
- `Vanished`: fades to zero and `hide()`s; the animation timer stops so zero
  repaint cycles occur while idle.

`ThroughputTracker` computes an EMA of SSE chunk arrival rates and scales the
orb's internal firing frequencies by it.

## 5. C++20 Coding Standards & Guardrails

- **Core / UI decoupling:** everything outside `src/studio/` compiles with zero
  Qt headers; bridge
  `ciel_core` callbacks into Qt signals at the `src/studio/` boundary via
  `QMetaObject::invokeMethod(..., Qt::QueuedConnection)`.
- **RAII ownership:** `std::unique_ptr` for non-`QObject` domain state; Qt
  parent-child ownership (`QPointer<T>` for non-owning observers) for widgets.
  No raw `new`/`delete` without immediate ownership transfer.
- **Modern C++20:** prefer `std::span`, `std::string_view`, `std::array`,
  `std::optional`, `constexpr` tables, `[[nodiscard]]` on pure getters and
  error-returning functions.
- **No blocking on the UI thread:** HTTP/SSE, JSON parsing, tool execution, and
  background work all run off the GUI thread.
- **Render only what is visible:** viewport-driven WebEngine lifecycle and lazy
  CoT drawers; avoid full-window repaints per token chunk.
- **Deduplication:** centralize color interpolation, spring-damper math, and
  palette tokens in `theme_manager` / orb headers, not per-view copies.

## 6. Design Specs (HTML5 canvas prototypes)

- Orb mascot: `/home/qnixsynapse/Downloads/initial draft/compact_transformer_orb_1_1_chat_4x_loupe_studio.html`
- Main interface: `/home/qnixsynapse/Downloads/initial draft/transformer_ai_chat_interface_dark_light_live_orb.html`

## 7. UX Invariants Checklist

### Core design rules
- [ ] No hardcoded colors/spacing; centralized theme tokens, both palettes.
- [ ] Unbubbled assistant prose; only user messages get accent bubbles.
- [ ] Single-line status chrome; no multi-line banners in the transcript.
- [ ] Sidebar rows strictly `date:time: first message` with right-side elision.
- [ ] Composer thin at rest, auto-expanding, inline model/effort/toolsets/jobs controls.

### Streaming & mascot
- [x] State-driven motion from the session-state enum.
- [ ] Zero layout shift on chunks; no reflow of visible prose.
- [x] Smart scroll anchoring: auto-scroll only when pinned to the bottom
      (36px threshold; `programmatic_scroll_` guard vs manual scrolling).
- [x] Frame-rate safety: animations decoupled from blocking I/O (viewport-driven
      WebEngine lifecycle + lazy CoT drawers, #29).

### Qt 6 layout
- [ ] Standard layouts/controls over bespoke geometry math (mascot painting excepted).
- [ ] Renders cleanly at ~720px and 1440px+, light and dark, zero clipping.
- [ ] Keyboard: Tab order, `Ctrl+N`, `Enter` send, `Shift+Enter` newline, `Esc` stop.
- [ ] Scoped diffs: one UI surface per pass; avoid `Q_OBJECT` churn.

### Agentic & tool-call UX
- [ ] Single-turn grouping: reasoning, tool receipts, and prose under one turn.
- [x] Collapsed reasoning by default; long traces collapse to a preview (#28).
- [ ] Receipt-first tool rows (name, target, duration, status); no raw JSON walls.
- [ ] Explicit `cancelled` / `failed` / `succeeded`; preserve partial output on interrupt.
- [ ] Actionable approval cards with deterministic Approve/Deny paths.

### Permission & approval
- [ ] Inline, non-blocking approval cards, not modal popups.
- [ ] Zero hidden payloads: show exact command, cwd, target, or diff.
- [ ] Explicit scope: Allow once / Allow for session (show the rule) / Deny.
- [ ] Steerable denials with an optional user note.
- [ ] Concurrent approvals queued in one compact switcher.

### Buttons & controls
- [ ] Shared control primitives across composer, headers, tool receipts.
- [x] Slot-locked Send/Stop swap; no composer reflow.
- [ ] Consistent `Esc`, `Enter`/`Shift+Enter`, visible focus rings.
- [ ] No toast spam; report outcomes inline.

### Verification before finishing any UI task
- [ ] Clean CMake build, no new Qt runtime warnings in stderr.
- [ ] Check narrow + wide widths and dark + light mode (mentally or via offscreen capture).