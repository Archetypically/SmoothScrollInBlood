<img src="assets/icon/png/icon-128.png" width="128" height="128" alt="SmoothScrollInBlood icon" align="right">

# SmoothScrollInBlood

Smooth mouse-wheel scrolling for Windows, written in [Blood](https://github.com/anomalyco/blood).

Intercepts coarse Windows mouse-wheel notches (`WHEEL_DELTA = 120`), eases them across a short animation curve, and re-emits fine deltas via `SendInput` while passing precision touchpads, high-resolution wheels, and excluded apps straight through.

> **Status:** Early scaffold / Spike 0. Blood is pre-alpha with no backward-compatibility guarantees before 1.0. This repo pins **Blood `0.0.26`** (see `toolchain` in [`package.blood`](package.blood)).

## Prerequisites

- **All routine commands use [Task](https://taskfile.dev/) (`v3.55.0`).**
- **Linux x86-64 / arm64 or macOS arm64 (development & cross-IR checks):**
  - `clang` 16+
  - Run `bash scripts/setup-env.sh` (or `task setup`) to install pinned Blood `0.0.26` and Task `v3.55.0`.
- **Windows 10/11 x86-64 (native builds & live hook spikes):**
  - LLVM (`clang.exe` 16+ and `lld-link.exe`)
  - Visual Studio Build Tools with C++ desktop workload and Windows 10/11 SDK
  - Blood `0.0.26` (`blood-0.0.26-windows-x86_64.zip` from `anomalyco/blood` releases)
  - Task `v3.55.0` (`task_windows_amd64.zip` from `go-task/task` releases)
  - Git configured with LF line endings (`core.autocrlf=false`, `core.eol=lf`)

## Quick Start

```sh
# Install Blood 0.0.26 and Task v3.55.0 (Linux/macOS)
bash scripts/setup-env.sh
export PATH="$HOME/.blood/bin:$HOME/.local/bin:$PATH"

# Run full check, lint, tests, native build, smoke checks, and Windows x64 IR emit
task verify
```

### Prebuilt Windows CI Artifact

To test Spikes 1–3 on Windows without installing Blood or LLVM locally, download the `smoothscroll-windows-x64` artifact from any passing **CI** workflow run on GitHub Actions (retained for 14 days). Extract the archive, optionally verify `smoothscroll.exe` against `smoothscroll.exe.sha256`, and run:

```powershell
# Compare SHA-256 with smoothscroll.exe.sha256
Get-FileHash .\smoothscroll.exe -Algorithm SHA256
Get-Content .\smoothscroll.exe.sha256

# Run Spike 1 (observe), Spike 2 (reemit), or Spike 3 (smooth)
.\smoothscroll.exe --mode observe
```

## Task Reference

| Command | Description |
| --- | --- |
| `task` | List available tasks |
| `task setup` | Install pinned Blood `0.0.26` and Task `v3.55.0` (Linux/macOS) |
| `task check` | Typecheck and effect-check with `blood check --all-errors` |
| `task lint` | Lint Blood code with `blood lint` |
| `task test` | Run unit, property, engine, and C-callback tests |
| `task test:verbose` | Run tests with `--show-output` |
| `task test:win-native` | Compile and run headless Win32 C unit tests for `hook_win.c` and `tray_win.c` (Windows) |
| `task build` | Build release binary to `build/smoothscroll` (or `.exe`) |
| `task build:dev` | Build dev binary to `build/smoothscroll` (or `.exe`) |
| `task emit-win-ir` | Emit `x86_64-pc-windows-msvc` LLVM IR to `build/win-ir` |
| `task verify` | Run `check`, `lint`, `test`, `test:win-native` (Windows), `build`, smoke checks, and `emit-win-ir` (non-Windows) |
| `task run -- <args>` | Build and run with arbitrary CLI arguments |
| `task motion-trace` | Run deterministic offline scroll motion trace simulator |
| `task spike:1` | **Spike 1 (Windows):** Hook wheel, log deltas, pass everything through |
| `task spike:2` | **Spike 2 (Windows):** Swallow coarse notches and re-emit unchanged |
| `task spike:3` | **Spike 3 (Windows):** Smooth scrolling with easing queue |
| `task clean` | Remove `build/` |

On Linux and macOS, live hooking is unsupported (`spike:1`/`2`/`3` exit cleanly with status `2` and explain why), while all pure-Blood tests, the C callback test driver, and Windows x64 LLVM IR generation run natively.

## System Tray (Windows)

In live mode on Windows, SmoothScrollInBlood adds a notification-area (system tray) icon backed by a dedicated message thread and a hidden top-level window so `LowLevelMouseProc` stays non-blocking and the icon recovers automatically on Explorer restarts (`TaskbarCreated`).

Context menu actions:
- **Pause / Resume** — toggles runtime pause state and updates the menu label and tooltip
- **Reload Config** — reloads the active `config.json` immediately
- **Open Config** — opens the active `config.json` in the default handler (falling back to `notepad.exe`)
- **Start with Windows** — toggles `HKCU\Software\Microsoft\Windows\CurrentVersion\Run\SmoothScrollInBlood`
- **Quit** — cleanly removes the tray icon and releases the wheel hook and single-instance mutex

Pass `--no-tray` to run without creating a system tray icon.

## Configuration

When `--config` is omitted, SmoothScrollInBlood resolves a default JSON config path:

- **Windows:** `%APPDATA%\SmoothScrollInBlood\config.json`
- **Linux / macOS:** `$XDG_CONFIG_HOME/smoothscroll/config.json` (falling back to `$HOME/.config/smoothscroll/config.json`)

On first run in live hook mode, missing parent directories and a pretty-printed default `config.json` are created automatically. Pass `--config path/to/config.json` to override the default path. Inspection flags (`--version`, `--help`, `--dump-config`, and `--motion-trace`) never create directories or write files to disk.

Inspect the effective configuration or simulate a deterministic notch burst offline with:

```sh
task run -- --dump-config
task motion-trace
```

Example `config.json`:

```json
{
  "step_size": 120,
  "animation_ms": 160,
  "tick_hz": 0,
  "curve": "CubicOut",
  "smooth_horizontal": true,
  "pass_fine_deltas": true,
  "fine_stream_window_ms": 300,
  "pass_ctrl_wheel": true,
  "pass_shift_wheel": false,
  "exclude_fullscreen": true,
  "reverse_cancels": true,
  "accel_enabled": false,
  "accel_max_multiplier": 2.5,
  "accel_window_ms": 120,
  "excluded_apps": [
    "chrome.exe",
    "msedge.exe",
    "firefox.exe",
    "brave.exe",
    "vivaldi.exe",
    "opera.exe",
    "zen.exe",
    "arc.exe",
    "code.exe",
    "cursor.exe",
    "zed.exe",
    "devenv.exe"
  ],
  "app_profiles": {}
}
```

`tick_hz: 0` auto-detects the active monitor's refresh rate on Windows (falling back to `120` Hz when unavailable). Invalid or out-of-range numeric values are clamped (`step_size` 1..2400, `animation_ms` 16..1000, non-zero `tick_hz` 30..500, `fine_stream_window_ms` 0..2000; `0` disables burst hysteresis, `accel_max_multiplier` 1.0..8.0, `accel_window_ms` 20..1000). Per-app `app_profiles` entries are keyed by process basename (case-insensitive) and may override any subset of `step_size`, `animation_ms`, and `curve`; omitted fields fall back to global values, and `excluded_apps` takes precedence over `app_profiles`.

## Repository Layout

| Path | Purpose |
| --- | --- |
| `package.blood` | Blood package manifest (pins `toolchain: "0.0.26"` and platform FFI links) |
| `Taskfile.yml` | Canonical development, test, build, and spike commands |
| `scripts/setup-env.sh` | Idempotent, SHA-256-verified installer for Blood & Task (Linux/macOS) |
| `src/` | Pure-Blood config, easing, filter, queue, engine, C FFI binding, CLI, and `*_tests.blood` |
| `native/include/ssb_hook.h` | Shared C ABI header for Win32 hook, stub, and callback test driver |
| `native/include/ssb_tray.h` | Shared C ABI header for Windows system tray icon and non-Windows stub |
| `native/win/hook_win.c` | Minimal Windows `WH_MOUSE_LL` + high-res waitable timer + `SendInput` shim |
| `native/win/tray_win.c` | Windows `Shell_NotifyIconW` notification-area icon, context menu, and autostart helper |
| `native/win/hook_win_tests.c` | Standalone headless Win32 C unit tests for `hook_win.c` |
| `native/win/tray_win_tests.c` | Standalone headless Win32 C unit tests for `tray_win.c` |
| `native/stub/hook_stub.c` | Non-Windows stub implementation for the wheel hook |
| `native/stub/tray_stub.c` | Non-Windows stub implementation for the system tray |
| `native/common/test_driver.c` | Cross-platform scripted C->Blood callback test driver |
| `docs/IDEA.md` | Original idea, requirements, risks, and spike plan |
| `docs/RESEARCH.md` | Blood `v0.0.26` findings, callback safety design, and Win32 notes |
| `AGENTS.md` | Guidance for coding agents iterating in this repo |

## Known Limitations

- **Elevated windows (Windows UIPI):** A non-elevated utility cannot intercept or inject wheel events for elevated (Administrator) windows. This is a Windows security rule, not a bug.
- **Experimental Windows target:** Blood's `x86_64-pc-windows-msvc` target is experimental throughout `0.x`.
- **Console subsystem during spikes:** Builds currently use the console subsystem for easy delta logging; packaging with `-Wl,/SUBSYSTEM:WINDOWS`, an embedded `.ico`, and a `.com` CLI shim is tracked separately.

## Further Reading

- [`docs/IDEA.md`](docs/IDEA.md) — concept, requirements, and spike sequence
- [`docs/RESEARCH.md`](docs/RESEARCH.md) — technical findings and architecture rationale
- [`AGENTS.md`](AGENTS.md) — agent workflow and repository conventions
