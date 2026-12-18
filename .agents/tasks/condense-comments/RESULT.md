# condense-comments: comments describe the commented object and nothing else

**Date**: 2026-12-18

## Delivered

The comments of every non-test C++ file under `kernel/`, `system/`, `benches/` and `examples/` were condensed to a description of the object they sit on: what it is, what it does and where its contract ends. Gone: how other systems do it, history ("used to", dated remarks, "was a slip"), narration of the next statement, bug stories, speculation about later work ("not yet", "will need"), wording that discourages a direction, commented-out code, and references to task plans and commit hashes. SPDX lines, `NOLINT*`, `clang-format` directives and TODO/FIXME stayed as written; `vendor/` and `prebuilt/` were not touched.

One commit per module, 14 commits and 424 files up to `b5dae7e70`, about 7.5k lines added and 12.8k removed, then three more for the rest:

| Module | Commit |
|---|---|
| kernel/commands, kernel/top (pilot) | `d9fba1286` |
| kernel/include | `fd8061163` |
| kernel/kernel | `0550959dc` |
| kernel/mm | `02676ba52` |
| kernel/object | `a4dcb18f9` |
| kernel/arch | `da6af5528` |
| kernel/phys | `86bde0d8b` |
| kernel/platform | `4d9bcf752` |
| kernel/driver | `0fb0de4b5` |
| kernel/lib | `6f600d884` |
| system/public | `6d27eba6a` |
| system/service | `3be6755c2` |
| system/driver, system/app | `700c7127b` |
| system/lib | `b5dae7e70` |
| benches | `c7fbc6668` |
| examples | `27f6755fe` |
| kernel/commands, kernel/top leftovers | `62f4c501b` |

## Verification

Before each commit: every changed file compared against `HEAD` with comments stripped and whitespace collapsed (`CODE-SAME` for all of them, `CODE-DIFF` for none), no line over 100 columns, `scripts/format_cpp.py --check` clean, and `boot_check.py` on `out/comments.x86`. The run before the `system/*` commits: build ok, dbg PASS (48 passed, 0 failed), rel PASS (46 passed, 7/7 required), host-tests PASS (186), ktest PASS (137).

## Deviations from the design

None.

## Found along the way

Comments that had drifted from the code were corrected as they were condensed: the btreefs header claimed dead bits are cleared in the same step as taken bits (`commit()` clears them after the superblock swap); a `btree.hpp` observer doc sat on the wrong declaration; `interrupt.hpp` carried the `InterruptOptions` doc on `ROOT_INTERRUPT_DOMAIN`; `acpi_client.hpp` had a garbled "Otherwise why not:" phrase; `domain.hpp` had typos in its example.

Facts worded from the original comment's meaning and not re-read against the code, worth a look in review: the `rdi` comment in `entry.hpp`, the signal-ordering comment in `faults.cpp`, the MADT entry sizes in `LocalX2ApicEntry` and `InterruptSourceOverrideEntry`, `gktl/init_hook.hpp`, `unwind/unwinder.hpp`, `fde_index.hpp` `init()`, `userboot.cpp` `initial_stack_pointer`, the Arena doc in `nvme.hpp`, and `require_linked` in `slist.hpp`.

## Not done

- The files other sessions had uncommitted edits in are listed in `STATUS.md`; retry them when those edits land.
- No rule has been added to `AGENTS.md` or the `modern-cpp-development` skill about how comments are written; that was offered and not requested.
