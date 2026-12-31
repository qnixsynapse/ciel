# Ciel

A C++20 agent harness for running LLM agents. It ships three frontends sharing one core:

- an interactive **terminal UI** (`ciel`),
- **Ciel Studio** (`ciel-studio`), a native Qt 6 desktop GUI with a Transformer Orb,
  a Quick Ask popup, live telemetry, TTS/STT, and a full-page settings experience,
- **ciel-watch** (`ciel-watch`), a resident proactive watcher daemon that monitors
  logs, webhooks, reminders, calendar entries, and engine health and routes
  triaged events to an agent or a desktop toast.

Ciel Studio also serves an **HTTP Web UI** (OpenPencil design) with per-message
actions (copy/edit/retry) and browser-side TTS, for use from any browser,
including on phones.

The frontends support streaming tool-call execution, Python REPL integration,
long-term memory with scheduled "dreaming" consolidation, persistent conversation
threads with context compaction, and markdown rendering.

<p align="center">
  <!-- TODO: screenshot(s) go here -->
</p>

## Features

### Agent core
- OpenAI-compatible streaming chat completions (SSE) via libcurl, with a provider
  abstraction: `openai` (remote Chat Completions — OpenRouter, vLLM, etc.),
  `openai-responses` (OpenAI Responses API), `anthropic` (Anthropic Messages API),
  and `llama` / `llama-remote` (local or remote llama.cpp servers)
- Tool-call parsing/sanitizing and partial-JSON streaming extraction
- Toolsets: MCP tool servers with OAuth 2.1 (PKCE S256) auth, connect/enable
  management, and per-toolset model status
- Python shell integration with a dedicated venv, background jobs, file diff
  capture, `jobs.spawn`, `file.read`/`file.write`/`file.edit`, `memory.*`,
  and calendar/watch worker helpers. Workers are isolated in systemd cgroup v2
  scopes with OOM-kill detection and an auto memory limit (~20% of available RAM)
- Long-term memory directory (topics + episodic journal) with scheduled dreaming
  consolidation that includes unconsolidated episodic memories in the system prompt
- Persistent conversation threads with resume/continue, prefix-preserving
  context compaction, idle compaction (>50% context), and deterministic retention
  (archive threads inactive for 90+ days; delete expired threads under 4 messages)

### Terminal UI
- Interactive TUI with tool-action blocks, transient reasoning display, prefill /
  timings metrics, and markdown rendering
- Non-interactive mode (`-p` / `--non-interactive` / `--event`), `--temporary`
  scratch runs, and scheduled system events
- Model and reasoning-effort selection; system-event rendering with dotted gutters

### Ciel Studio (desktop GUI)
- Native C++20 + Qt 6 widgets application with KDE/system-accent theming
- Chat stage with markdown + code blocks (KaTeX math), collapsible sidebar with
  recent chats, model-loading progress, and an expandable composer with a
  model/effort picker and a live context bar
- **Transformer Orb** that mirrors live inference telemetry (prefill, reasoning,
  tool calls, streaming) in a Disney/EVE-style eye-and-FFN visualization
- **Telemetry dashboard**: neural-activity visualizer, token-candidate branching
  tree, resource gauges (VRAM/RAM/disk), KV-cache reuse ring, and sampler badge
- **Quick Ask popup**: global shortcut (default `Meta+Shift+Space`) translucent
  popup with screen capture, file/image/clipboard attachments, popup-position
  setting, Wayland support via LayerShellQt, and tray/dreaming coordination
- **TTS playback and STT dictation** via llama-server audio endpoints (Qt Multimedia)
- Full-page settings (provider & API, remote llama.cpp options, appearance,
  sampling, memory & compaction, background & startup, Quick Ask), toolsets
  page, onboarding dialog, XDG autostart support, system tray with
  dreaming/watcher status
- Built as a separate target: core and TUI stay Qt-free

<p align="center">
  <!-- TODO: Studio screenshot(s) go here -->
</p>

### Proactive Watch Daemon (`ciel-watch`)
- Resident daemon with debounced event queue, quiet-hours support, digest
  batching (scheduled 08:30/18:00 by default), and rules-only / hybrid / small-model
  triage
- Source adapters: reminders, calendar (with recurrence), background jobs, custom
  log-file monitors (`contains`/`icase`/`regex`, per-monitor model override),
  systemd journal (libsystemd), and engine health
- A loopback HTTP webhook listener (`/hooks/...` routes) with optional per-route
  agent instructions and model override
- Agent delivery with per-monitor/webhook model override, plus suppression rules
  (`mute` / `unmute` / `rules`), an audit log, and a StatusNotifierItem tray icon

## Requirements

- CMake >= 3.20 and a C++20 compiler
- libcurl
- OpenSSL (`libcrypto`, used for MCP OAuth 2.1 PKCE S256 & CSPRNG)
- nlohmann/json (fetched automatically via CMake FetchContent)
- POSIX system with pthreads
- Optional: libsystemd (journal sources for `ciel-watch`)
- For Ciel Studio only: Qt 6 >= 6.5 (Widgets, Network, WebEngineWidgets, Multimedia),
  Qt6 DBus on Linux, and optionally LayerShellQt for Wayland Quick Ask positioning

## Build

```sh
cmake -B build -DCMAKE_BUILD_TYPE=RelWithDebInfo
cmake --build build -j
```

Ciel Studio is built by default. Disable it with `-DBUILD_STUDIO=OFF` for a
Qt-free build:

```sh
cmake -B build -DBUILD_STUDIO=OFF
```

Artifacts:
- `build/ciel` — CLI/TUI executable
- `build/ciel-watch` — proactive watch daemon
- `build/ciel_core` — static library (no Qt)
- `build/src/studio/ciel-studio` — Qt 6 desktop GUI
- Tests: `ciel_tests`, `ciel_watch_tests`, `ciel_studio_tests`,
  `ciel_studio_service_tests` (`ctest --test-dir build`)

## Usage

```sh
# Interactive TUI
./build/ciel

# Desktop GUI
./build/src/studio/ciel-studio

# Non-interactive
./build/ciel -p "Summarize this repo"
./build/ciel --non-interactive < prompt.txt
./build/ciel --event "Something needs attention"

# Scratch session (not saved)
./build/ciel --temporary -p "Quick check"

# Sessions
./build/ciel --continue
./build/ciel --resume <thread-id>
./build/ciel open-thread <id>          # or ciel://thread/<id>

# Background jobs and dreaming
./build/ciel --jobs
./build/ciel --dream

# Options
./build/ciel --help
```

Key options: `--llama-url` (legacy), `--provider` (`openai`, `openai-responses`,
`anthropic`, `llama-remote`; `llama` is legacy), `--model`, `--effort`,
`--venv-dir`, `--memory-dir`, `--ctx-size`, `--idle-compact-sec`,
`--idle-event-sec`, `--dream-times`, `--no-auto-dream`, `--no-slot-save`,
`--slot-save-path`, `--slot-save-min-tokens`, `--open-thread`. See `--help` for
the full list.

### KV Slot Save/Restore (`llama-server`)
Ciel automatically saves a thread's KV cache slot when idle and restores it on
resume when another consumer (such as scheduled dreaming, `ciel-watch`, or
another thread) evicted the slot. To enable this on the server side, start
`llama-server` with `--slot-save-path DIR`. If the server is started without
`--slot-save-path`, Ciel detects this and degrades to a silent no-op.

### Proactive Watcher (`ciel-watch`)

```sh
./build/ciel-watch                 # run the daemon (default)
./build/ciel-watch status          # queue, digest, rules, recent audit status
./build/ciel-watch emit --source reminders --text "Ping"
./build/ciel-watch triage-now      # drain and triage queued events immediately
./build/ciel-watch digest-now      # flush the deferred digest batch
./build/ciel-watch mute <pattern>  # suppress a class of events
./build/ciel-watch rules           # list active suppression rules
./build/ciel-watch init-config     # write a default watch.json if absent
```

See `./build/ciel-watch --help` for all commands and options (including
`unmute`, `audit`, `--once`, `--no-tray`, and per-monitor/webhook agent routing).

## License

MIT. See [LICENSE](LICENSE).
