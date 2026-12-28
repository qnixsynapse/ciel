# AGENTS.md — Ciel Studio

## 1. Project Overview
**Ciel Studio** is the native **C++20** + **Qt 6** (`QtWidgets` + `QPainter`) desktop GUI companion to **Ciel** (the existing C++20 terminal agent and TUI application), built with **CMake**. It shares Ciel's core agent loop, (in future) subagent/helper orchestration, memory store (`~/.local/share/ciel/memories/memory.md`), and inference backend client while providing a minimal, Claude-inspired desktop interface, KDE/system-accent theming, and the signature **Transformer Visor Orb** (`TransformerOrbWidget`) that tracks live token emission and reflects real-time inference telemetry (`Prefill`, `Reasoning`, `ToolCalling`, `Streaming`) synchronized to server chunk arrival rates.

---

## 2. Repository & CMake Build Layout
Keep the existing `ciel` core and TUI target intact, exposing a shared static library (`ciel_core`) consumed by both the `ciel` TUI executable and the `ciel-studio` Qt 6 GUI executable:


### Build & Test Commands

* **Configure (Ninja + compile commands):** `cmake -B build -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo -DCMAKE_EXPORT_COMPILE_COMMANDS=ON -DBUILD_STUDIO=ON`
* **Build TUI + Studio:** `cmake --build build`
* **Build Studio target only:** `cmake --build build --target ciel-studio`
* **Run unit tests:** `ctest --test-dir build --output-on-failure`
* **Format check:** `clang-format -i $(find src -name '*.hpp' -o -name '*.cpp')`
* **Static analysis:** `clang-tidy -p build src/studio/**/*.cpp`

### CMake & Qt 6 Rules

* Enable `set(CMAKE_AUTOMOC ON)` strictly on the `ciel-studio` target (never on `ciel_core` or `ciel` TUI so headless/terminal builds remain completely free of Qt dependencies).
* Require `find_package(Qt6 6.5 REQUIRED COMPONENTS Widgets Network)` inside `src/studio/CMakeLists.txt`.
* Keep `Q_OBJECT` classes cleanly declared in `.hpp` headers so `AUTOMOC` picks them up automatically without manual `moc` boilerplate.

---

## 3. UI & UX Architecture Specifications

### 3.1 Layout & Navigation

* **Collapsible Left Rail (`SidebarWidget`):**
* Top primary actions: **New chat** (`Ctrl+N`) and **Settings**.
* Scrollable **Recent chats** list formatted strictly as `MM/DD:HH:MM: <first message>` (e.g., `12/07:08:56: Explain how the Orb transitions...`), backed by Ciel's local session history.
* Auto-collapses below `760px` viewport width; the main chat viewport must enforce `QSizePolicy::Expanding` with zero horizontal overflow.


* **Main Chat Stage (`ChatView`):**
* **Empty / New Chat State:** Displays a centered welcome prompt (`"What's on your mind?"`, `"Good morning"`, etc.) with the **Transformer Orb** hovering calmly in a larger resting size (`~46px` diameter) directly above the composer bar. While waiting for user input, internal `4×4` causal attention and `3 → 6 → 3` FFN firings remain dormant. Input bar in the middle below the welcome prompt.
* **User Messages:** Right-aligned rounded bubbles styled with the active system/KDE accent color (`QPalette::Highlight` fallback to Breeze Blue `#3daee9`).
* **Assistant Messages:** Left-aligned unbubbled prose (`QTextEdit` / `QTextBrowser` in read-only flow layout) for clean typography.
* **Single-Line Ephemeral Event Strip:** Immediately above the assistant prose block, transient inference and Ciel agent events (`Prefilling context...`, `Reasoning...`, `Running tool: bash...`, `Helper: indexer...`) replace one another in a single compact line as events arrive, collapsing into a subtle summary line (`Thought for 2s · 1 helper call`) once generation completes.


* **Slim Expandable Composer (`ComposerBar`):**
* Defaults to a single thin input row (`1` line height) that expands vertically **only** when the user types multiline text, and collapses immediately upon submission.
* **Left Controls:** `+` / active helpers badge opening a compact popover to toggle **Helpers / Subagents** and inspect the **Active Jobs** queue count.
* **Right Controls:** Model & reasoning-effort selector button (`<ModelName> <Effort> ▾`) opening a popover for model selection and **Reasoning Effort** (`Off`, `Low`, `Medium`, `High`), adjacent to a solid accent-colored circular sphere submit button (`↑`).

* ** Dedicated settings page: **
* Follow similar style as main interface.

* **Theming (`ThemeManager`):**
* Supports **Dark** and **Light** modes, dynamically adapting both widget palettes and `TransformerOrbWidget` bezel contrast, ambient drop shadow, and specular rim highlights.



---

## 4. `TransformerOrbWidget` Behavioral & Rendering Contract

`TransformerOrbWidget` is a frameless, translucent, mouse-passthrough overlay (`Qt::WA_TransparentForMouseEvents`, `Qt::WA_TranslucentBackground`, `Qt::WA_NoSystemBackground`) parented to the chat viewport.

### 4.1 Internal Visual Anatomy (`QPainter`)

1. **Spherical Obsidian Visor:** Dark radial-gradient sphere with theme-adaptive specular rim highlight and subtle outer drop shadow.
2. **Top Hemisphere — Causal Self-Attention (`4×4` Lower-Triangular Matrix):** Compact glowing grid above the eyes representing causal `Q·Kᵀ` token focus.
3. **Middle Visor — Expressive Disney/EVE-Style LED Eyes:** Parametric Bezier eyelid paths (`openL/R`, `browTiltL/R`, `squintBottomL/R`) with 3D spherical gaze parallax, horizontal foreshortening, involuntary double-blinks, and a dark backdrop halo for crisp legibility at text scale.
4. **Bottom Hemisphere — Feed-Forward Network (`3 → 6 → 3` MLP Graph):** Three input nodes (`d_model`) expanding via 18 `up_proj` edges into 6 curved hidden nodes (`d_ff`), contracting via 18 `down_proj` edges into 3 output nodes, with stochastic exponential-decay activation bursts.

### 4.2 State Lifecycle & Kinetic Signatures

* **`Resting` (New Chat Welcome Screen):** Larger (`~46px`), gentle sinusoidal hover above the composer bar, warm blinking eyes, zero internal circuit firing.
* **`Prefill` (Prompt Processing):** Waits directly on the **first line of the assistant prose block**; rhythmically grows and shrinks (`0.98×–1.30×`), wide curious eyes (`open ~1.25`) with rapid horizontal reading darts, inward context-ingestion streaks, and sequential bottom-to-top `4×4` causal sweeps.
* **`Reasoning` (Thinking):** Remains on the **first line of prose** with breathing grow/shrink oscillation, `±8°` pondering head tilt, asymmetric eyes (one narrowed analytical brow, one open glancing upward-right), and rapid `3 → 6 → 3` FFN cascade bursts.
* **`ToolCalling` (Waiting on Tool / Helper / Subagent):** Remains on the **first line of prose** with grow/shrink pulse, focused squinting eyes scanning left-to-right, `[ ]` visor telemetry brackets, and an expanding emerald sonar ring.
* **`Streaming` (Live Token Emission):** Smoothly shrinks to **chat text-line height (`~21px` diameter)** and tracks the live end-of-document `QTextCursor` (`cursorRect()`) via a critically damped harmonic spring-damper (`F = -kx - cv`, zero overshoot), tilting slightly into the velocity vector as tokens drop.
* **`Vanished` (Generation Complete / Past Chats):** Smoothly interpolates `opacity_` to `0.0` and scales down upon `[DONE]`, calling `hide()` once `opacity_ < 0.01` so zero repaint cycles occur while idle.

### 4.3 Chunk-Throughput Synchronization

* `ThroughputTracker` computes an exponential moving average (`live_tps_ema_`) from `QElapsedTimer` / `std::chrono::steady_clock` deltas between incoming SSE token chunks and decays exponentially (`exp(-3.5 * dt)`) when chunks pause.
* `TransformerOrbWidget::tick()` scales internal causal-sweep and FFN firing frequencies directly by `live_tps_ema_` so visual activity slows down during compute-bound stalls and accelerates during fast speculative bursts.

---

## 5. C++20 Coding Standards & Guardrails

* **Core / UI Decoupling:** `src/core/` must compile with standard C++20 and zero Qt headers so the `ciel` TUI binary stays lightweight and self-contained. Bridge `ciel_core` callbacks (token deltas, tool-call events, subagent job counts) into Qt signals at the `src/studio/` boundary via `QMetaObject::invokeMethod(..., Qt::QueuedConnection)`.
* **Memory & Ownership:** Strictly follow RAII. Use `std::unique_ptr` for non-`QObject` domain state; rely on Qt parent-child ownership (`QPointer<T>` for non-owning observers) for `QWidget` hierarchies. Never use raw `new`/`delete` without immediate ownership transfer.
* **Modern C++20 Idioms:** Prefer `std::span`, `std::string_view`, `std::array`, `std::optional`, `constexpr` lookup tables, and `[[nodiscard]]` on pure getters and error-returning functions.
* **No Blocking on the UI Thread:** All HTTP/SSE inference requests, JSON chunk parsing, bash/tool executions, and background memory consolidation tasks must run off the GUI thread.
* **Zero-Cost Idle Rendering:** Stop the `120 Hz` animation `QTimer` whenever `TransformerOrbWidget` enters `Vanished` state, and restart it automatically on `setState(...)` transitions.
* **Deduplication:** Centralize color interpolation, spring-damper math, and theme palette tokens in `src/studio/ui/theme_manager.hpp` and `src/studio/widgets/transformer_orb_widget.hpp` rather than duplicating styling or math across views.

## 6. Design specs (html5 canvas)
Orb mascot: /home/qnixsynapse/Downloads/initial draft/compact_transformer_orb_1_1_chat_4x_loupe_studio.html
Main interface: /home/qnixsynapse/Downloads/initial draft/transformer_ai_chat_interface_dark_light_live_orb.html


### TODO Design Upgrade (very important)

# AGENTS.md — Ciel Studio UX & Qt 6 Invariants

## Core Design Rules
- [ ] **No hardcoded colors/spacing:** Use centralized theme tokens for both dark and light modes. Every new color must exist in both palettes with readable contrast.
- [ ] **Unbubbled assistant prose:** Never wrap assistant responses in chat bubbles. Only user messages receive accent bubbles.
- [ ] **Single-line status chrome:** Keep active phase/tool indicators to 1 line max. No multi-line banners or stacked badges in the transcript.
- [ ] **Sidebar format:** Keep chat rows strictly `date:time: first message` with right-side elision.
- [ ] **Composer ergonomics:** Keep the input bar thin at rest, auto-expanding on typing, with inline controls for model, job count, helpers/subagents, and reasoning effort.

## Streaming & Mascot Rules
- [x] **State-driven motion:** Drive animations exclusively from the C++ `SessionState` enum (`idle`, `prefill`, `reasoning`, `streaming`, `tool_running`, `complete`, `error`).
- [ ] **Zero layout shift on chunks:** Appending streamed tokens or disappearing the post-generation indicator must not reflow or jump visible prose above the cursor.
- [ ] **Smart scroll anchoring:** Auto-scroll during `streaming` only when the viewport is already pinned to the bottom; never fight manual scrolling.
- [ ] **Frame-rate safety:** Keep custom `QPainter` / canvas / mascot animations decoupled from blocking I/O and avoid full-window repaints per token chunk.

## Qt 6 Layout Invariants
- [ ] **Prefer standard Qt layouts/controls:** Use `QtQuick.Controls` / `QLayout` primitives over bespoke geometry math unless explicitly needed (e.g., mascot painting).
- [ ] **DPI & resize safety:** Every change must render cleanly at narrow (`~720px`) and wide (`1440px+`) window widths in both light and dark modes with zero clipping or overlap.
- [ ] **Keyboard focus:** Preserve Tab order and shortcuts (`Ctrl/Cmd+K` or `Ctrl+N` if wired, `Enter` to send, `Shift+Enter` for newline, `Esc` to stop streaming).
- [ ] **C++20 / CMake hygiene:** Keep UI state structs small, avoid unnecessary `Q_OBJECT` churn or moc rebuilds, and keep diffs scoped to one UI surface per pass (sidebar, composer, transcript, or mascot).

## Agentic & Tool-Call UX Rules
- [ ] **Single-turn grouping:** Keep reasoning summaries, tool receipts, and final prose grouped under one assistant turn rather than spawning separate message blocks per tool call.
- [ ] **Collapsed reasoning by default:** Do not expand full reasoning traces automatically unless the user toggles inspection; keep active status to one concise line.
- [ ] **Receipt-first tool rows:** Render tool calls as compact single-line receipts (name, target, duration, status) with expandable args/output—no raw multi-line JSON walls inline.
- [ ] **Honest failure & cancel states:** Distinguish `cancelled`, `failed`, and `succeeded` explicitly; preserve partial output on interrupt without losing composer input.
- [ ] **Actionable approval cards:** Gate risky tool calls with clear target info and deterministic `Approve` / `Deny` keyboard/click paths.

## Permission & Approval Dialog Rules
- [ ] **Inline, non-blocking cards:** Render tool approval prompts inside the active turn rather than as modal popups that hide transcript context.
- [ ] **Zero hidden payloads:** Display the exact command, `cwd`, target path, or diff—never summarize or silently truncate destructive arguments.
- [ ] **Explicit scope choices:** Always distinguish `Allow once`, `Allow for session` (showing the exact rule/pattern being allowed), and `Deny`.
- [ ] **Steerable denials:** Let the user attach a short note when denying so the agent can adjust instead of blindly retrying the same call.
- [ ] **Safe queueing:** Queue concurrent subagent approval requests in a single compact switcher instead of stacking overlapping dialogs.

## Button & Control Consistency Rules
- [ ] **Shared control primitives:** Reuse one button/pill/disclosure component set across composer, headers, and tool receipts; no one-off padding, border radii, or hover rules per view.
- [ ] **Slot-locked primary actions:** Swap `Send` ↔ `Stop` in place so the composer does not reflow when a turn starts or finishes.
- [ ] **Predictable keyboard & focus:** Support `Esc` to close popovers/cancel active turns, `Enter` vs `Shift+Enter` consistently, and clear focus rings on every interactive control.
- [ ] **No toast spam:** Report copy/retry/save outcomes inline or in the single status slot instead of stacking transient notifications.


## Verification Before Finishing Any UI Task
- [ ] Build succeeds cleanly via CMake with no new Qt/QML runtime binding-loop warnings in stderr.
- [ ] Verify narrow + wide width and dark + light mode mentally or via screenshot/offscreen capture when possible.




