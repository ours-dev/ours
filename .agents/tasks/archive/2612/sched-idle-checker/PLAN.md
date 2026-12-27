# sched-idle-checker: build the checker in eight commits

**Date**: 2026-12-26
**Status**: Proposed

## Request
Reproduce the sanity checker of Lozi et al. (EuroSys 2016) as `DESIGN.md` describes it. Balancing itself is not changed and Fair is not edited.

## Decisions
| Decision | Options | Recommendation | User's prediction | Decided |
|---|---|---|---|---|
| Where the work is done | a branch and worktree of its own, merged into the baseline at the end; the baseline checkout, which holds other sessions' uncommitted changes | own worktree | - | own worktree (2026-12-26) |

## Steps
1. **Branch and documents.** `feat/sched-idle-checker` in `.worktrees/feat-sched-idle-checker`; move this task directory there. Why now: the baseline checkout is shared and dirty. No test. Verified by a clean `git status` after the commit. Commit: `docs(tasks): design and plan for sched-idle-checker`.
2. **`CountLog`.** A pure type: lowest, highest, the 64 earliest entries, the number dropped. Why now: the record and the judgement both rest on it. Test first: `kernel/kernel/task/tests/count_log_test.cpp`, where the bounds follow each change and the 65th change is dropped and counted while the bounds still move. Verified by the host test. Commit: `feat(sched): a log of a run queue's thread count`.
3. **`Scheduler::CountWatch`.** The record in `account_enqueue()` and `account_dequeue()`. Why now: the checker's only source of events. Test first: `kernel/tests/count_watch_test.cpp`, where a wake adds an entry, a block adds one, a priority-inheritance re-place adds none and a destroyed watch adds none. Verified by `./ours test`. Commit: `feat(sched): watch a CPU's thread count`.
4. **`Scheduler::waiter_for`.** The movable rule of `pull_from()` moves into one function for both. Why now: the last thing the checker needs of the scheduler. Test first: in the same test file, a pinned waiter is not offered and an allowed one is, with the count. The existing steal tests stay green, which shows the move changed nothing. Commit: `feat(sched): ask a CPU for a thread another may take`.
5. **The judgement.** A pure function in the new `kernel/lib/sched_checker`. Why now: every verdict is testable on the host before any timer exists. Test first: `kernel/lib/sched_checker/test/judge_test.cpp`, one case per way to be dismissed, "missed" and "allowed by policy". Verified by the host test. Commit: `feat(sched_checker): judge a suspect`.
6. **The checker.** States, timer, suspects, counters. Test first: `kernel/tests/sched_checker_test.cpp`: with stealing off, two spinners on one CPU that an idle CPU may take give "allowed by policy"; with stealing on, both classes stay zero; `off` inside a window gives "abandoned". Verified by `./ours test`. Commit: `feat(sched_checker): look for idle CPUs beside waiting threads`.
7. **`schedcheck`.** The console command in `kernel/commands`. Why now: the checker is proven, this only exposes it. Check first: the name is unknown to the shell. Verified by booting, then `on`, `status` and `off`. Commit: `feat(kshell): the schedcheck command`.
8. **Two nodes and the result.** Run on `--numa 2` and write `RESULT.md` with the counts. Expected: the two-node case counts as "allowed by policy". Commit: `docs(tasks): result of sched-idle-checker`.

## Files
- `kernel/include/ours/task/count_log.hpp`: new.
- `kernel/include/ours/task/scheduler.hpp`, `kernel/kernel/task/scheduler.cpp`: `CountWatch`, the record, `waiter_for`, the shared movable rule.
- `kernel/kernel/task/tests/count_log_test.cpp`, `BUILD.gn`: new test.
- `kernel/lib/sched_checker/`: new library, its headers, source and host test.
- `kernel/tests/count_watch_test.cpp`, `sched_checker_test.cpp`, `BUILD.gn`: new tests.
- `kernel/commands/sched_checker.cpp`, `BUILD.gn`: the command.
- `BUILD.gn`: the new host test group.

## Test plan
`./ours test` (host tests, both boots, kernel tests) passes after every step. `./ours test --numa 2` passes at step 8. No performance number is claimed.
