# loop-interrupt: result

**Date**: 2026-12-23

## Delivered

On `baseline/20260824`.

- `loop/source.hpp`: `Source`, `EventSource`, `InlineSource`, `WaitSource`.
- `loop/interrupt_source.hpp`: `InterruptSource`.
- `Loop`: a slot holds a source; `add(source, waiter)`; `watch_interrupts()` and the packet-type
  branch of `run()` are gone; `find()` is private.
- `pc-ps2`: `Keyboard` is a `loop::Waiter`; the driver neither binds nor acks.
- README, the guide's statements about the slot and the fake kernel, the API documents. `run()`'s
  long comment moved to the type comments of `Loop` and `Key`.

## Verification

- `./ours test`: both images boot (rel types keys through `InterruptSource`), 204 host tests,
  `ktest` 185 passed and 40 skipped, at `5f2bd47e2` plus this change.
- `loop` tests: 55 passed.
- clang-format, clang-tidy, `./ours check docs`, `eyesight`, `external-refs`: clean.
- Per event, host arm64: 87 instructions for a handle wait (71 before), 84 for an interrupt (46
  before). `STATUS.md` says how and what was not measured.

## Deviations from the design

None. The interrupt tests were first written after the prototype's code; here they were put in and
seen to fail before the code was.

## Found along the way

Many line numbers into `loop.hpp` in `docs/guide/06-checklist.md` were already wrong before this
change.

## Not done

- Pager and user packets (`DESIGN.md`, open questions).
- Not checked on a machine: a real keyboard, a level-triggered line.
- `REVIEW.md` M2: `KeyboardServer` still duplicates `server::ProtocolServer`.
