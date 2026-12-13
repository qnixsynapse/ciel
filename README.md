# Ciel

A C++20 agent harness for running LLM agents against a local `llama-server`
(OpenAI-compatible API). It ships two frontends sharing one core: an
interactive terminal UI and **Ciel Studio**, a native Qt 6 desktop GUI. Both
support streaming tool-call execution, Python REPL integration, long-term
memory with scheduled "dreaming" consolidation, persistent conversation
threads, and markdown rendering.

<p align="center">
  <!-- TODO: screenshot(s) go here -->
</p>

## Features

### Agent core
- OpenAI-compatible streaming chat completions (SSE) via libcurl, with a
  provider abstraction (`llama` and `openai` backends)
- Tool-call parsing/sanitizing and partial-JSON streaming extraction
- Python shell integration with a dedicated venv, background jobs, and file
  diff capture
- Long-term memory directory with topic files, episodic journal, and
  scheduled dreaming consolidation
- Persistent conversation threads with resume/continue and context
  compaction (prefix-preserving summarize)

### Terminal UI
- Interactive TUI with tool-action blocks, transient reasoning display, and
  markdown rendering
- Non-interactive mode (`-p` / `--non-interactive`) and scheduled system
  events
- Model and reasoning-effort selection

### Ciel Studio (desktop GUI)
- Native C++20 + Qt 6 widgets application with KDE/system-accent theming
- Chat stage with markdown + code blocks, collapsible sidebar with recent
  chats, and an expandable composer with model/effort picker
- Transformer Orb widget that mirrors live inference telemetry (prefill,
  reasoning, tool calls, streaming)
- Built as a separate target: core and TUI stay Qt-free

<p align="center">
  <!-- TODO: Studio screenshot(s) go here -->
</p>

## Requirements

- CMake >= 3.20 and a C++20 compiler
- libcurl
- nlohmann/json (fetched automatically via CMake FetchContent)
- POSIX system with pthreads
- For Ciel Studio only: Qt 6 >= 6.5 (Widgets, Network, WebEngineWidgets)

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
- `build/ciel_core` — static library (no Qt)
- `build/ciel_tests` — tests (`ctest --test-dir build`)
- `build/src/studio/ciel-studio` — Qt 6 desktop GUI

## Usage

```sh
# Interactive TUI
./build/ciel

# Desktop GUI
./build/src/studio/ciel-studio

# Non-interactive
./build/ciel -p "Summarize this repo"
./build/ciel --non-interactive < prompt.txt

# Sessions
./build/ciel --continue
./build/ciel --resume <thread-id>

# Options
./build/ciel --help
```

Key options: `--llama-url`, `--provider`, `--model`, `--effort`,
`--venv-dir`, `--memory-dir`, `--ctx-size`, `--idle-compact-sec`,
`--dream-times`, `--no-auto-dream`, `--no-slot-save`, `--slot-save-path`,
`--slot-save-min-tokens`. See `--help` for the full list.

### KV Slot Save/Restore (`llama-server`)
Ciel automatically saves a thread's KV cache slot when idle and restores it on
resume when another consumer (such as scheduled dreaming, `ciel-watch`, or
another thread) evicted the slot. To enable this on the server side, start
`llama-server` with `--slot-save-path DIR`. If the server is started without
`--slot-save-path`, Ciel detects this and degrades to a silent no-op.

## License

MIT. See [LICENSE](LICENSE).
