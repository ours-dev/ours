# kernel-cpp-design-review: review of all C++ under kernel/ for object, state and OOP/DOP design

**Date**: 2026-12-31

## Scope and method

All C++ under `kernel/`: 882 tracked files, about 179,000 lines, 48,000 of them tests, as on disk at `fd6c86c93` plus the uncommitted edits of other sessions. Eight read-only reviewers took one area each and applied `cpp-code-review`, `modern-cpp-development` and `kernel-design`; one more pass checked the findings that matter most against the source. Nothing was built, run or reproduced, and clang-tidy was not run: every finding is from reading.

Each finding is one of three kinds:

- **L**, local: touches no interface, state, lock or lifetime. The area report gives the replacement, with a sketch that has not been compiled.
- **D**, design: changes one of those four. By `docs/goals.md` the user designs it first, so the report gives the requirement, the current state, the harm and the constraints, and no solution.
- **Bug**: wrong behaviour met on the way, with its failing sequence.

The findings describe the code at that commit, and so do their line numbers. Fixed since, on the same day: OBJ-1 (T-0048), OBJ-2 (T-0049), OBJ-3 (T-0050), OBJ-4 (T-0051) and OBJ-15 (T-0064). `./ours ticket list --all` has the state of the rest.

| Area | Report | Bug | D | L |
|---|---|---|---|---|
| Physical memory, heap, NUMA | [pmm](PMM.md) | 4 | 2 | 14 |
| Virtual memory, user copies | [vmm](VMM.md) | 1 | 10 | 9 |
| Scheduler, threads, PI, Dpc | [task](TASK.md) | 2 | 7 | 11 |
| Locks, time, interrupts, console, gktl | [core](CORE.md) | 6 | 11 | 7 |
| Objects, system calls, event rings | [obj](OBJ.md) | 6 | 7 | 9 |
| x86, platform, unwinder | [arch](ARCH.md) | 5 | 6 | 12 |
| phys, OBI, ACPI, boot tools | [boot](BOOT.md) | 5 | 9 | 8 |
| ktest and kernel tests | [test](TEST.md) | 4 | 4 | 8 |
| Total | | 33 | 56 | 78 |

Checked a second time against the source: the findings under High severity, and TASK-2, TASK-3, CORE-1, CORE-13, VMM-1, VMM-3, PMM-2, PMM-5, BOOT-1, BOOT-2, BOOT-6, OBJ-4 and OBJ-5. The others rest on their reviewer's reading alone. Each area report lists what was only skimmed or not opened; the largest gap is `kernel/tests`, where about 50 files were seen only as outlines or through grep.

Not reviewed on purpose: round-robin, and edits to `fair.cpp` and `fair.hpp`. No new bug was found in Fair.

## What is done well

- Objects and bulk data are already apart in most places. `VmObject`, `VmMapping` and `VmCowPages` own identity and lifetime, while `VmPageList` and `VmPageOrMarker` are laid out for walks over neighbouring pages (`kernel/mm/include/ours/mm/vm_page_list.hpp`).
- `HandleArena` keeps its live words apart from the handles, which is what a lookup reads (`kernel/object/handle.cpp:44`).
- Dispatch follows the rule of the skill almost everywhere: `Dispatcher` has no virtual functions, `ArchVmAspace` is a plain member, and virtuals remain for open sets such as `SignalObserver`.
- Types already carry rules that C leaves to comments: `UserPtr` has its direction in the type, and `WireKey` limits who may mark a frame reserved.
- The old C vocabulary is nearly gone outside the tests: no `goto`, no `NULL`, 23 lines with `typedef`.

## High severity

### H1. A completion slot is set aside without checking that one is free (OBJ-1, Bug; OBJ-8, D)
`kernel/lib/event_ring_k/src/event_broker.cpp:98-105`, loss at `:890-899`. `reserve_async_slots()` limits the grant by what is reserved and not by what the owner has yet to drain. A client that sends again before it drains has answers dropped after their calls were claimed, and waits for ever. It contradicts invariant 3 of `event_broker.hpp:46-51`. The count is a bare `u32` with no owner (OBJ-8), so the user designs the change.

### H2. An expiring timer takes a Mutex in interrupt context (OBJ-2, Bug)
`kernel/object/timer_dispatcher.cpp:109`, `kernel/object/dispatcher.cpp:151`. `on_timer_expired()` calls `update_state()`, whose header says thread context only and names a timer as the example. If the interrupted thread holds the object's lock, a debug build asserts and a release build parks that thread behind itself.

### H3. Waiter counts outlive the ring they belong to (OBJ-3, Bug; OBJ-7, D)
`kernel/lib/event_ring_k/src/event_broker.cpp:488`, `:496`, decrements at `:1869` and `:1913-1918`. Activating a reused slot sets the counts to 0 while threads of the old ring have still to decrement them, so the new ring's waiter is not counted and not woken. Whether a ring is alive is recorded in five places (OBJ-7).

### H4. Every freed thread is destroyed twice (TASK-1, Bug)
`kernel/kernel/task/thread.cpp:514-517`, `kernel/mm/include/ours/mm/object_cache.hpp:212-217`. `destroy()` runs `~Self()`, then `THREAD_CACHE.put()` runs the destructor again. This is undefined behaviour that works only because every member tolerates it today. `docs/changes/261128/mm.md` mentions it as left alone; it had no ticket or repair item before T-0053.

### H5. A waiting allocation can sleep with nothing bound to end its wait (PMM-1, Bug)
`kernel/mm/pmm.cpp:50-69`, `:215`, `:581`, `kernel/mm/include/ours/mm/pm_zone.hpp:441`. A zone refuses by its buddy count, while the gate and the watchdog also count frames in per-CPU caches. The delay level is one frame above the sum of the floors, so a few cached frames are enough for every zone to refuse while the gate says there is memory. Only machines whose floors raise the levels are exposed, about 6 GiB and up by the 2026-11-14 record. PMM-2 loses a wake on the same path.

### H6. The TSC is never selected as clock source (ARCH-1, Bug, recorded)
`kernel/arch/x86/lib/arch/include/arch/x86/processor/feature.hpp:45`, `:59`. The highest basic CPUID leaf is compared with `0x80000007`, which is an extended leaf, so the test always fails. Recorded as M9 in `.agents/tasks/review-last-three-days/REVIEW.md`, still in the code, now T-0057. Do not fix it alone: M9 says it hides two more bugs, one of which would break user-space clock reads.

### H7. A failed check in a test leaves live threads and changed state behind (TEST-1, TEST-2, Bug)
`kernel/tests/deadline_pi_test.cpp:271-289` and 16 tests listed in the report. An `ASSERT` returns while a spinning thread of the highest priority still reads a flag in the popped frame, or leaves the shell thread pinned for every later test. One failure therefore makes later results wrong.

### H8. States that only a comment or a convention keeps apart (D)
- CORE-3: a CPU without a tick device still points at a detached one, and nothing in the type says so (`kernel/kernel/time/tick_device.cpp:345-356`, `:483-488`). Whether a detached device still answers Ok depends on its driver, which was not checked.
- ARCH-5: the local APIC timer's mode is held in a flag and in a patched operations table (`kernel/arch/x86/apic/local_apic.cpp:244`, `:342`).
- BOOT-6: `ElfImage::relocate()` and `fix_mapping()` do not check that `load_at()` ran (`kernel/phys/elf_image.cpp:143`, `kernel/phys/elf_image_mapping.cpp:248`).

## Medium severity

The remaining Medium findings, by theme. Each name leads to its full text in the area report.

### M1. One state machine spread over several fields (D)
TASK-11 (a wait over five fields and one unwritten rule), TASK-13 (opposite sentinels for "no deadline"), TASK-15 (the idle thread told apart in fourteen places), VMM-2 (`VmaFlags` holds four kinds of fact), VMM-4 (a null `m_vmo` means two things), OBJ-9 (an interrupt's target over four members), CORE-6 and CORE-9 (one value with two or three meanings), BOOT-8 and BOOT-9 (no record that an image was validated), PMM-20 ("no node" has three values).

### M2. An order or a lifetime that callers must remember (D)
CORE-2 and TASK-14 (a Dpc reads Idle before its callback ran, and its owner is read outside the lock), CORE-4, CORE-5 (a timer's handler is destroyed while it runs), VMM-3 (the last unmap frees an object's pages under the address-space lock), VMM-5, OBJ-12, BOOT-11, TEST-8 (test hooks in the production interrupt interface).

### M3. State that should have an owner and is a set of globals (L and D)
PMM-12 (vmalloc, L), CORE-8 (the anchor page), ARCH-6 (the HPET), with ARCH-7 (a hand-written lock per page table that lockdep cannot see).

### M4. Where objects and data layouts meet (D unless marked)
No array in `kernel/` was found that is walked in bulk and would gain from being split. What was found:
- Data-oriented storage without types for its rules: the event broker's completion slots, set-aside slots and reply slots (OBJ-8; the local part is OBJ-14, L). H1 and H3 come from this.
- A structure of arrays with no bulk access: `CpuLocal::Mapper` (PMM-15, L).
- Words of different writers side by side: `RingRuntime` (OBJ-10) and a run queue walk that touches two or three lines per thread (TASK-20). Both are judgement and need a measurement first.
- Work on a common path that the data does not need: every `kmalloc()` misses the slab's fast path (PMM-5, L), and the gate sums every CPU's cache on each waiting allocation (PMM-6, L).

### M5. Code that a modern shape would say once (L)
- System calls: "make, copy out, add" written by hand 26 times (OBJ-15, rated High by its reviewer); the quota charge undone by hand (OBJ-17).
- x86: seven hand-written CPUID wrappers (ARCH-10, rated High; the cause of H6), the page-table lock protocol seven times (ARCH-13), register words beside `BitFields` (ARCH-16).
- Virtual memory: `VmPageList` walks (VMM-12), batch reclaim and dedup (VMM-13), near-identical cursors (VMM-14).
- Physical memory: the slab's loose free list (PMM-7), slab creation (PMM-8), reclaim batches (PMM-9), the Low crossing (PMM-11).
- Scheduler: PI arithmetic, sinks and cursor (TASK-5, TASK-6, TASK-7), and `with_thread_rq()` that drops its callback's answer (TASK-8).
- Core: lock policies copied about eight times (CORE-18), bounded text (CORE-19), console options read back by string (CORE-16), a radix tree for nine commands (CORE-17).
- Boot: the LZ4 grammar four times (BOOT-17), the reservation walk three times (BOOT-18), errors nobody can get (BOOT-16).
- Tests: one scope for pins and knobs (TEST-9), one typed worker (TEST-10), one `poll_until` (TEST-11).

### M6. Other bugs
TASK-2, CORE-1, CORE-13, OBJ-4, OBJ-5, OBJ-6, PMM-2, VMM-1, ARCH-2, BOOT-1, BOOT-2, BOOT-3, TEST-3, TEST-4. CORE-1 and CORE-13 have no trigger or caller today, BOOT-1 has no known one, and only tests create the objects VMM-1 needs.

## Minor and style

- Names: `Virtualizatoin`, `lond_mode_cs`, `EALY_IDT_ENTRIES`, and `IrqVec::VmmCommunicationException = 31`, which should be 29 (`kernel/arch/x86/`, see the patterns in [arch](ARCH.md)); names in the APIC timer that say something else than the code (ARCH-20).
- Wrong comments that a reader would act on: `vm_cow_pages.hpp:86-88`, `:332-334` and `:781-783` describe one lock for the whole tree, but each node has its own.
- `arch/paging/options.hpp` and `controls.hpp` share an include guard (VMM-20).
- `PropagatingStream` accepts every pair of types, because its condition sits inside `requires { }` (TASK-3).
- Sweeps with counts are under "Repeated patterns" in each report. The largest: 44 lines that print a `Status` as a number in phys, about 24 factories in `kernel/mm` and 20 in `kernel/object` that return a `Status` and fill an `Arc` or handle (an interface change), 11 `sync_exec` calls with `void *`.

## Teaching opportunities

### T1. A `requires` block asks whether an expression compiles, not whether it is true
`kernel/include/ours/task/owned_wait_queue.hpp:16-20`. `requires { A || B; }` holds as soon as `A || B` is a valid expression, even when it is false. The condition has to be the body of the concept itself, or a nested `requires A || B;`.

### T2. A count belongs to the object that was counted
H3. The protected invariant is "`cq_waiters` is the number of threads waiting on this ring". It is accessed by a waiter leaving and by a slot being reused. In the worst interleaving the slot is reused between a wake and the woken thread's decrement. Every access holds `cq_lock`, so a different lock changes nothing: the count lacks an identity, not exclusion.

### T3. Two counts of one quantity
H5. "Is there memory" is answered by the zone from one number and by the gate from another. Each is right alone. The argument that a wait always ends was made when they were the same number, and broke when the per-CPU caches came in.

## Suggested follow-up order

1. Names, wrong comments and the shared include guard (Minor and style).
2. Bugs: T-0048 to T-0063 hold the sixteen checked twice (OBJ-1 to OBJ-5, TASK-1, TASK-2, PMM-1, PMM-2, ARCH-1, BOOT-1, BOOT-2, CORE-13, VMM-1, TEST-1, TEST-2). The other seventeen need a second check before they get one.
3. Bugs whose fix is local: TASK-1, TASK-3, CORE-13, BOOT-1, PMM-5.
4. Tests: TEST-9 and TEST-10, which also remove TEST-1, TEST-2 and TEST-3, so that later steps have a suite to trust.
5. L refactors, one area per branch: system calls (OBJ-15, OBJ-17), physical memory (PMM-7 to PMM-12), virtual memory (VMM-12 to VMM-17), x86 (ARCH-10 to ARCH-16), boot (BOOT-15 to BOOT-18), core (CORE-16 to CORE-19).
6. TASK-5, TASK-6 and TASK-7 only after `deadline-pi` and `sched-ops-table` have landed: they touch the same code.
7. Designs by the user, one at a time: the event broker's ledgers (H1, H3) first, then the tick device (CORE-3), then a thread's wait (TASK-11).

For the user to decide, apart from the designs:

- TEST-5 reports that `Thread::spawn()` returns a handle without an owner. That was settled on 2026-10-10 (`kernel-design`, `references/task.md`), which asks for a new reason before it is raised again. The report only adds counts: 184 `void *` entries in 58 test files. TEST-10 stays inside the tests and does not depend on it.
- PMM-19: the `kernel-design` skill says the PMM never calls the reclaimer, and commit `8bc9efb5a` made it do so.
- The questions about scaffolding at the end of each area report. Nothing there is proposed for deletion.
