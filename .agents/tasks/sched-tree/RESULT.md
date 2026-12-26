# sched-tree: the scheduler is a root with one child per discipline

**Date**: 2026-12-25

## Delivered
On branch `refactor/sched-tree`, from `e384ac45a`. `IScheduleOp`
and `FairScheduler`; the run queue lock and `CpuSlot` in `Scheduler`; `class
Schedule` removed. The files are listed in
`docs/changes/261225/kernel-task-sched.md`.

## Verification
`./ours test --all --force` on the unchanged tree and on the change: both boots,
240 host tests, 282 kernel tests passed and 18 skipped. `./ours check` passes.

| Metric (QEMU TCG, SMP=2) | before | after |
|---|---|---|
| instructions per `yield()`, median | 1665 | 1716 |
| `preemptdeadline.bench` hand-off, ns/switch | 4811 | 4907 |
| indirect call sites in `yield()`'s closure (dbg.0) | 0 | 13 |

Predicted before measuring: 50 to 120 instructions and 100 to 250 ns. The
instructions fell in the range (+51). The time is just under it (+96 ns): the
range came from the 151 ns the static switch had gained, which also removed an
empty indirect call and a cached pointer per thread that did not come back.

## Deviations from the design
None from `DESIGN.md`. Against what was shown to the user in the conversation:
`update_thread()` returns nothing, as `Fair` asks for a preemption through the
view it is handed; `on_thread_unpark()` takes no CPU, for the same reason; the
walk is `for_each_thread()`; `next_event()` is not there.

## Found along the way
- `tools/ours/emu/lldb_ours.py` reads scheduler members by name, and only the
  full test run noticed that they had moved. Fixed.
- T-0004, the stale dispatch entry in `kernel-design`, is corrected by this
  change, whose commit carries `Ticket: T-0004`.

## Not done
- `next_event()`, with the Deadline discipline (`DESIGN.md`, Open questions).
- Fair's functions moving into `FairScheduler`, which would remove `RunQueue`:
  it rewrites `fair.*`, the user's files (same place).
