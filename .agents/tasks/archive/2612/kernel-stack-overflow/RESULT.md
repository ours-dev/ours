# kernel-stack-overflow: shallow assertion frames and a guard below every kernel stack

**Date**: 2026-12-22

## Delivered

One commit on branch `fix/kstack-overflow`, the one that adds this file. What changed and why is in `docs/changes/261222/mm.md`.

## Verification

`ktest sel=all` 10 of 10 on the default and `ubsan-trap` builds; `verify` passed; deepest stack 8640 bytes (debug) and 8720 (`ubsan-trap`), measured with an uncommitted probe. clang-format and clang-tidy report nothing on the changed files. `verify_full` not run.

## Deviations from the design

None.

## Found along the way

`Sleep.SuspendBeforeDeadline` failed once on `ubsan-trap` with the depth probe, before the change. It passed in every run without the probe and in the probed run after the change. Not investigated.

## Not done

A stack for interrupts, and a guard below the boot stack. The guard and its report come from the work another session left uncommitted in `.worktrees/eval-fair`; that copy is now superseded.
