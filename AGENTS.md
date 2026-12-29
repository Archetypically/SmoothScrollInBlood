# AGENTS.md

Guidance for coding agents working in `SmoothScrollInBlood`.

## Toolchain

- **Pinned Blood version:** `0.0.26` (set in `package.blood` via `toolchain: "0.0.26"`).
- **Task runner:** `task` (`go-task/task` `v3.55.0`).
- **Setup (Linux/macOS):** `bash scripts/setup-env.sh` installs both tools into `$HOME/.blood/bin` and `$HOME/.local/bin`.
- **Consult Blood docs offline before guessing syntax or stdlib APIs:**
  - `blood guide language|effects|ffi|testing|packages|traps|std`
  - `blood map --sig 'std.<module>.*'`
  - Installed skill (when present): `~/.blood/toolchains/v0.0.26/share/skill/SKILL.md`

## Workflow

- Route routine commands through `task` (see `Taskfile.yml`), not ad-hoc shell commands.
- Run `task verify` before committing or opening a PR (`check`, `lint`, `test`, `build`, smoke checks, and `emit-win-ir` on non-Windows hosts).
- Never commit `build/`, `.blood/`, or `.toolchain/`.
- Keep LF line endings (`.gitattributes`).

## Architecture Boundaries

- **Pure Blood core (`src/`):** `config.blood`, `easing.blood`, `filter.blood`, `queue.blood`, and `engine.blood` must stay free of FFI and OS assumptions, with sibling `*_tests.blood` tests.
- **Minimal C layer (`native/`):**
  - `native/win/hook_win.c`: keep `LowLevelMouseProc` fast and non-blocking (no I/O, no `SendInput`, no config parsing inside the hook callback). Clear thread-local callback/context pointers before `ssb_hook_run` returns.
  - `native/common/test_driver.c`: keep the cross-platform callback test driver working so `src/native_tests.blood` continues proving `std.hot` state across repeated C->Blood callbacks on Linux, macOS, and Windows.
- **Callback contract:** Keep `HookContext` strictly call-scoped inside `ssb_hook_run`; store rich owned Blood state inside `std.hot` behind an opaque `u64` handle with zero `std.Unsafe` and zero mutable globals. Pass emitted deltas back through `HookContext` out-fields so C handles `SendInput`.

## Spike Discipline

Follow `docs/IDEA.md`:
1. Spike 1 (`task spike:1` — observe/log, pass everything through)
2. Spike 2 (`task spike:2` — swallow coarse notches, re-emit unchanged)
3. Spike 3 (`task spike:3` — easing queue)

Each spike must be verified on a real Windows machine before advancing to the next milestone (tray icon, live reload, packaging).
