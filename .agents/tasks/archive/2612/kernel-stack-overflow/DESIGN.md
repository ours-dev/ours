# kernel-stack-overflow: make deep frames shallow, and make an overrun say what it is

**Date**: 2026-12-22
**Status**: Accepted

## Problem

The debug kernel double faults now and then in a full `ktest sel=all` run (`docs/changes/261222/mm.md`). A thread needs more than its 16 KiB stack, and `Stack::init()` leaves nothing unmapped below it, so the overrun writes over whatever is there.

The frames are large for one reason. `panic()` and both `panic_assertion()` in `system/public/ours/assert.hpp` are `FORCE_INLINE` and each has a `char buffer[512]`, so every function with a `DEBUG_ASSERT` carries those bytes whether or not it ever fails. The repair item blames log line buffers; that is wrong.

Deepest use in one `ktest sel=all`, measured with a per-function probe (`-finstrument-functions-after-inlining`) on 32 KiB stacks, so the figures include the probe's own overhead:

| Build | As it is | Panic helpers out of line |
|---|---|---|
| debug | 19360 | 8640 |
| `ubsan-trap` | 20352 | 8720 |

The deepest path before the change is `Steal.IdleCpuTakesQueuedThreadsByNodeAndAffinity`: thread spawn, stack allocation, VMO commit, then a preemption taken there with the scheduler, the timer queue and the clock. It is the test the double faults were seen in. About 25 of its frames are near 640 bytes. Functions with frames of 512 bytes or more fall from 876 to 143.

## Goals and non-goals

Goals: an overrun is reported as a stack overflow of a named thread; a full `ktest` run leaves at least 4 KiB of a stack unused; no overrun can write into another mapping.

Non-goals: a stack for interrupts on each CPU; an overflow guard for the boot stack; the unwinder's frames (`docs/repairs/261005/unwind.md` item 2).

## Design

1. `panic()` and both `panic_assertion()` become `[[noreturn, gnu::noinline, gnu::cold]]`.
2. Each stack is an area of its own with an 8 KiB unmapped guard below the mapping. `Stack::guards(addr)` answers whether an address is in it.
3. `-Wframe-larger-than=6144` in the kernel, so that no frame can step over the guard. The largest frame now is 5120 bytes (a shell bench command).
4. On a #DF or #PF from ring 0 with `cr2` in the running thread's guard, the panic says `Kernel stack overflow`, with the thread, the stack's range and `rip`. The report enters panic mode first, because the thread may hold the serial logger's lock.

| Stack | init | access in the stack | access in the guard | placing a mapping in the guard | destroy |
|---|---|---|---|---|---|
| none | allocates area and mapping | cannot happen: no thread runs on it | cannot happen: `guards()` is false | allowed: nothing is reserved | nothing to do |
| mapped | cannot happen: `DEBUG_ASSERT` | succeeds, pages are committed and pinned | fault, reported as overflow | `AlreadyExists`, by the area | unmaps and frees area, guard included |
| boot stack | cannot happen: `DEBUG_ASSERT` | succeeds | not guarded | not guarded | nothing to do |

A failure to map inside the new area destroys the area, which leaves the stack in state "none".

Counterparts: Zircon `kStackGuardRegionSize` in `zircon/kernel/vm/kstack.cc`; Linux `CONFIG_VMAP_STACK`.

Items 2 to 4 are already written and uncommitted in `.worktrees/eval-fair`, handed over by the session working there, which stopped. That copy also makes debug stacks 32 KiB.

## Alternatives considered

- **32 KiB stacks only**: hides the cost instead of removing it, and pins 16 KiB more for each thread of a debug kernel.
- **Smaller buffers**: cuts each frame and keeps one in most frames.
- **One guard page with `-fstack-clash-protection`**: probes make any frame size safe, at a cost in every large prologue. The frame limit costs nothing at run time and is already written.
- **A stack for interrupts**: removes about 3 KiB from the deepest path. Larger change, and not needed for the 4 KiB margin once item 1 is in.

## Decisions

| Decision | Options | Recommendation | User's prediction | Decided |
|---|---|---|---|---|
| Shrink the frames | panic helpers out of line; leave them | out of line | not asked | out of line, 2026-12-22 |
| Debug stack size | 16 KiB; 32 KiB | 16 KiB | not asked | 16 KiB, 2026-12-22 |
| Guard below each stack | yes; no | yes | not asked | yes, 2026-12-22 |

The user had agreed to the guard and 32 KiB in the other session while the cause was still thought to be log buffers, so the question is put again.

## Testing and verification

- Failing first: `KernelStack.*` (nothing mapped or placeable in the guard) and `crash how=stack-overflow` judged by `scripts/kshell_run.py`.
- `ktest sel=all` repeatedly on the default and `ubsan-trap` builds, and `./ours test`.
- The depth probe again on the final tree, against the 12288-byte bound. The probe is not committed.

## Open questions

- The `ubsan-trap` double fault at `rip=+0x804b4` is in `Clock::now()` at a call, which fits an overrun, but that build's ELF was not the one examined.
