# SmoothScrollInBlood

SmoothScroll for Windows, written in [Blood](https://github.com/anomalyco/blood).

## The idea

Windows mouse-wheel scrolling moves in coarse notches. SmoothScroll-style
utilities intercept each notch, ease it out over a short animation, and
re-emit it as a stream of fine deltas, so every app glides instead of
jumping. This project builds that utility in Blood.

## Requirements

- Written in Blood (anomalyco/blood). Pin a Blood version; it is pre-alpha
  and breaks compatibility between releases.
- Windows first. A small tray utility that stays out of the way.
- A Taskfile manages development: build, test, run, and any other routine
  task goes through `task`, not ad-hoc commands.
- Per-app opt-outs: games and apps that already scroll smoothly (browsers,
  editors with their own easing) must be excludable, and excluded by
  default where that is obviously right.
- Feels native: no added input latency a person can notice, no fighting
  with precision touchpads or high-resolution wheels, which already send
  fine deltas and should pass through untouched.
- Configurable feel (distance per notch, animation time, easing) without
  recompiling.

## Left to the implementing agent

Hook strategy, easing curve, config format, settings UI shape, packaging,
and project layout are open. Use your best judgement; keep it simple.

## Known risks (checked December 29, 2026)

- Blood's Windows x64 support is experimental; native builds need clang
  and the Windows SDK.
- The wheel hook callback is process-lifetime, while Blood's callback
  context contract assumes call-scoped use. Proving state can live safely
  across callbacks is the first spike.
- A non-elevated utility cannot hook elevated windows. That is a Windows
  rule, not a bug; document it rather than fighting it.
- Nobody else in the Blood ecosystem was building this as of the date
  above. The closest neighbor is an in-app wheel-glide request in
  anomalyco/blood itself.

## Suggested first spike

1. Hook the wheel from Blood, log deltas, pass everything through.
2. Swallow notches and re-emit them unchanged.
3. Add the easing queue.

Each step should be runnable through the Taskfile and verified on a real
Windows machine before the next begins.
