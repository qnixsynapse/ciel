# tensoharness

A C++20 agent harness for running LLM agents against a local `llama-server`
(OpenAI-compatible API). It provides an interactive TUI, non-interactive mode,
streaming tool-call execution, Python REPL integration, long-term memory with
scheduled "dreaming" consolidation, and markdown rendering.

## Features

- OpenAI-compatible streaming chat completions (SSE) via libcurl
- Interactive terminal UI with tool-action blocks and notices
- Non-interactive mode (`-p` / `--non-interactive`)
- Tool-call parsing/sanitizing and partial-JSON streaming extraction
- Python shell integration for code execution
- Long-term memory directory with topic files and scheduled dreaming
- Markdown rendering in the TUI

## Requirements

- CMake >= 3.20 and a C++20 compiler
- libcurl
- nlohmann/json (fetched automatically via CMake FetchContent)
- POSIX system with libthreads

## Build

```sh
cmake -B build
cmake --build build -j
```

Artifacts:
- `build/tensoharness` — CLI executable
- `build/tensoharness_core` — static library
- `build/tensoharness_tests` — tests (`ctest` / `./build/tensoharness_tests`)

## Usage

```sh
# Interactive
./build/tensoharness

# Non-interactive
./build/tensoharness -p "Summarize this repo"
./build/tensoharness --non-interactive < prompt.txt

# Options
./build/tensoharness --help
```

Key options: `--llama-url`, `--model`, `--effort`, `--venv-dir`,
`--memory-dir`, `--ctx-size`, `--idle-compact-sec`, `--dream-times`,
`--no-auto-dream`. See `--help` for the full list.

## License

MIT. See [LICENSE](LICENSE).
