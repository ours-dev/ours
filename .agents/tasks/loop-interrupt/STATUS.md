# loop-interrupt: event-source prototype and measurements

**Date**: 2026-12-23

## Prototype

Worktree `.worktrees/proto-loop-event-source` (branch `proto/loop-event-source`, from `e01d9cd92`),
nothing committed. `loop::EventSource` is `arm`, `rearm`, `accept`, `disarm`, erased with
`ustl::Dyn`; `WaitSource` and `InterruptSource` model it. `add(handle, signals, waiter)` keeps its
signature, so of the drivers and services only `pc-ps2` changed.

`./ours test` there: both images boot (rel types keys through `InterruptSource`), 203 host tests,
`ktest` 177 passed and 40 skipped. The six new Loop tests were written after the code.

## Fit, against the criteria stated beforehand

Fails if the Loop has to ask which kind a source is, or a method serves one kind only.

| Source | Result |
|---|---|
| handle wait | fits |
| interrupt | fits; a fourth method, `accept()`, was needed, since its packet carries a timestamp where a wait's carries signals. Every source uses it |
| pager (`PageRequest`), on paper | does not fit: the handler needs offset and length, and `on_signals(Signals)` cannot carry them |
| pager and user packets, on paper | does not fit `Suspend`: they arrive with no re-arm, so the Loop would drop them while suspended |

## Cost

Instructions retired per event, host arm64, `-O2`, system calls as empty functions, 1e8 events,
start-up subtracted (`/usr/bin/time -l`):

| Path | Before | Prototype | Difference |
|---|---|---|---|
| handle wait, `Rearm` | 71 | 87 | +16 |
| interrupt, ack | 46 | 84 | +38 |

- The wait path differs only by the abstraction: two indirect calls with their thunks, and
  `accept()` returning `ustl::Option` through memory. The criterion was "at most one indirect call
  per method and nothing else", so the last part is over it, by a few instructions.
- The interrupt path used to skip the slot table. The rest of its +38 is being a slot at all, which
  the flag-based design in `DESIGN.md` would also pay. That split was not measured on its own.
- Not measured: the x86 target dynamically, real system calls (at least two per event), anything on
  hardware.
- x86 `loop.o`: text 1967 to 2404 bytes. `Slot`: 24 to 40 bytes, from a two-pointer `ustl::Ref`
  into inline bytes; `ustl::Own` would have made the static slot tables need destructors.

## What changes in DESIGN.md if this shape is chosen

The Loop core makes no interrupt system call, so the shared fake kernel needs no change.
