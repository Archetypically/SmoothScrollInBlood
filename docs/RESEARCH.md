# Technical Research: SmoothScrollInBlood

Verified against `anomalyco/blood` `v0.0.26` and `anomalyco/switchblade` on December 29, 2026.

## 1. Blood `v0.0.26` & Windows x64 Toolchain

- **Pinned release:** Blood `0.0.26` (pre-alpha; no backwards-compatibility guarantee before 1.0).
  Pinned in `package.blood` via `toolchain: "0.0.26"` and installed by `scripts/setup-env.sh` with SHA-256 verification.
- **Release assets available for `v0.0.26`:**
  - `blood-0.0.26-linux-x86_64.tar.gz`
  - `blood-0.0.26-linux-arm64.tar.gz`
  - `blood-0.0.26-macos-arm64.tar.gz`
  - `blood-0.0.26-windows-x86_64.zip`
- **Windows x64 requirements (experimental in `0.x`):**
  - Windows 10 or 11 (x86-64). Set `BLOOD_CPU=x86-64` on CPUs without AVX2.
  - LLVM Clang 16+ and `lld-link.exe` (`BLOOD_CC` overrides discovery).
  - Visual Studio Build Tools with C++ desktop workload and Windows 10/11 SDK.
  - LF line endings (enforced via `.gitattributes`).
- **Cross-host verification from Linux:**
  - `blood build smoothscroll.main --emit ir --target x86_64-pc-windows-msvc -o build/win-ir` verifies Blood codegen and type/ABI lowering for Windows x64 without requiring a Windows SDK locally.
- **Native PE metadata & subsystem:**
  - Blood supports `windows: Windows { icon, product, description, company, copyright }` directly in `package.blood` (no `rc.exe` needed).
  - Spikes 1–3 keep the console subsystem so stdout logging works directly on Windows. For the tray milestone (Milestone 4), add `ld_flags: ["-Wl,/SUBSYSTEM:WINDOWS"]` to `ffi.windows`.

## 2. Process-Lifetime Callback Contract Risk & Solution

`docs/IDEA.md` highlights the primary technical risk:

> The wheel hook callback is process-lifetime, while Blood's callback context contract assumes call-scoped use.

### Why this happens
- Blood's `extern service` callback context (`mut ctx: HookContext`) is only valid for the duration of the extern call that receives it. Storing that pointer past return is undefined behavior.
- Win32's `LowLevelMouseProc` (`WH_MOUSE_LL`) signature takes no user-data pointer (`int nCode, WPARAM wParam, LPARAM lParam`), so C must locate the callback and context through thread-local or process-global state.

### Architecture
1. **Strictly call-scoped `HookContext`:**
   `ssb_hook_run(on_wheel, on_tick, mut ctx, tick_interval_us)` blocks on the hook thread's Win32 message loop for the utility's lifetime. C stores `on_wheel` and `ctx` in thread-local storage (`__declspec(thread)`) only while the hook is installed and clears both pointers after `UnhookWindowsHookEx` **before** returning to Blood.
2. **Rich owned state via `std.hot` (no `std.Unsafe`, no mutable globals):**
   The Blood `ScrollEngine` (queues, config, counters, pending re-emits) lives in `std.hot.try_box_new` behind an opaque `u64` `state_handle` inside `HookContext`. Event logs for Spikes 1 and 2 buffer in C thread-local `t_log_ring` inside `native/win/hook_win.c` and flush on the message loop. Callbacks use `std.hot.try_with_box_mut`, and the handle is freed with `defer std.hot.box_drop` on exit.
3. **Pure callbacks with C-side dispatch:**
   `on_wheel_cb` and `on_tick_cb` declare zero `needs` and perform zero FFI calls or I/O. Instead, `on_tick_cb` writes `(emit_vertical, emit_horizontal)` into `mut ctx: HookContext` and returns `SSB_TICK_IDLE|WAIT|NOW`. The C message loop calls `ssb_send_wheel` immediately after `on_tick_cb` returns. This avoids re-entrancy and Blood callback effect-restrictions completely.
4. **Cross-platform callback proof:**
   `native/common/test_driver.c` implements `ssb_test_run_scripted`, compiled on Linux, macOS, and Windows. `src/native_tests.blood` invokes the exact Blood callbacks repeatedly across scripted coarse, fine, excluded, and self-injected events, verifying `std.hot` state persistence, conservation, and zero traps on every CI run.

## 3. Win32 Hook, Timing, and Input Strategy

- **Why `WH_MOUSE_LL` instead of Raw Input:**
  Raw Input is observe-only; only a `WH_MOUSE_LL` hook can synchronously swallow coarse wheel notches by returning `1` from `LowLevelMouseProc`.
- **`LowLevelHooksTimeout` (~200–300 ms) safety:**
  - Fast-path pass through non-wheel messages and self-injected events (`(flags & LLMHF_INJECTED) != 0 && dwExtraInfo == SSB_INJECT_TAG`).
  - 16-slot TTL (2 second) PID-to-UTF-8-basename cache avoids calling `OpenProcess` on every notch.
  - Zero blocking I/O, zero config reloads, and zero `SendInput` calls inside `LowLevelMouseProc`. Emission and logging happen on the message loop right after `LowLevelMouseProc` returns.
- **Injection & loop prevention:**
  `SendInput` emits `INPUT_MOUSE` with `MOUSEEVENTF_WHEEL` or `MOUSEEVENTF_HWHEEL`, `mouseData = (DWORD)delta`, and `dwExtraInfo = SSB_INJECT_TAG` (`0x53534257484C3031`). Both the C fast-path and Blood filter pass matching events untouched.
- **Precision touchpads & high-resolution wheels:**
  Windows defines `WHEEL_DELTA = 120`. Deltas where `|delta| < 120` or `|delta| % 120 != 0` are treated as fine/high-resolution input and passed through untouched when `pass_fine_deltas` is `true`.
- **High-resolution animation timer (0% idle CPU):**
  Uses `CreateWaitableTimerExW(..., CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS)` (Windows 10 1803+, falling back to `CreateWaitableTimerW`) paired with `MsgWaitForMultipleObjectsEx`. The one-shot timer is armed only when `on_tick` returns `SSB_TICK_WAIT` or `SSB_TICK_NOW`.
- **Target-app exclusion:**
  Resolves the window under the cursor (`WindowFromPoint` -> `GetAncestor(GA_ROOT)` -> `GetWindowThreadProcessId` -> `OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION)` -> `QueryFullProcessImageNameW`), extracts the basename, and matches case-insensitively against `excluded_apps`.
  Default exclusions cover browsers and editors with built-in smooth scrolling: `chrome.exe`, `msedge.exe`, `firefox.exe`, `brave.exe`, `vivaldi.exe`, `opera.exe`, `zen.exe`, `arc.exe`, `code.exe`, `cursor.exe`, `zed.exe`, `devenv.exe`.
  Fullscreen D3D/busy states are auto-excluded via `SHQueryUserNotificationState` (`QUNS_RUNNING_D3D_FULL_SCREEN` / `QUNS_BUSY`) behind a 500 ms thread-local TTL cache when `exclude_fullscreen` is `true`.
- **UIPI / Elevation limitation (Windows rule):**
  A non-elevated process cannot hook or inject wheel input targeting an elevated (Administrator) window. This is enforced by Windows User Interface Privilege Isolation and should remain documented rather than worked around.

## 4. Easing & Fractional Remainder Conservation

- Supported curves (evaluated over normalized `t` clamped to `[0.0, 1.0]`):
  - `CubicOut`: `1 - (1 - t)^3`
  - `QuintOut`: `1 - (1 - t)^5`
  - `ExpoOut`: normalized exponential ease-out `(1 - 2^(-10t)) / (1 - 2^-10)` so `f(0) = 0` and `f(1) = 1` exactly.
- Overlapping notches add independent `ScrollPulse` entries.
- When `reverse_cancels` is `true`, an impulse opposing the remaining active sum clears the opposite pulses immediately for crisp direction changes.
- Sub-unit fractions accumulate in `remainder: f64`. When the final active pulse completes, the rounded remainder flushes out so the emitted integer delta sum equals the exact target delta sum with zero drift.

## 5. Configuration Format

- JSON using Blood's built-in `std.json` (`@derive(std.Json)`): zero external dependencies, offline-friendly, strict decoding with line/column errors.
- Default user path: `%APPDATA%\SmoothScrollInBlood\config.json` on Windows (`$XDG_CONFIG_HOME/smoothscroll/config.json` or `$HOME/.config/smoothscroll/config.json` on POSIX); initialized on first live run and overridable via `--config PATH`.
- `pkg/toml` is a clean optional alternative later if comment-preserving human editing is needed.

## 6. Tray & Settings UI Roadmap

- Reference pattern: `anomalyco/switchblade`'s `libs/switchblade_host/win/tray_hotkey_win.c` (hidden top-level message window + `Shell_NotifyIconW` notification-area icon).
- Packaging: switch `ffi.windows.ld_flags` to `["-Wl,/SUBSYSTEM:WINDOWS"]` and embed a `.ico` via `package.blood` `windows.icon`.

## 7. Spike Roadmap

| Spike | Mode | Command | Exit Criteria |
| --- | --- | --- | --- |
| 0 (current) | Scaffold + CI + callback proof | `task verify` | Linux & Windows CI green; `native_tests.blood` proves `std.hot` + C callbacks |
| 1 | Observe | `task spike:1` | Verified on real Windows: logs wheel deltas, passes every event through untouched |
| 2 | Re-emit | `task spike:2` | Verified on real Windows: swallows coarse notches, re-emits unchanged, fine & excluded pass through |
| 3 | Smooth | `task spike:3` | Verified on real Windows: smooth eased scrolling, exact delta conservation, 0% idle CPU |
| 4 | Tray & packaging | TBD | Tray icon, live config reload, pause/resume, autostart, `SUBSYSTEM:WINDOWS` |
