# wait-queue-park: the plain queue's park and wake are WaitQueue's own

**Date**: 2026-12-25

## Delivered
On `refactor/wait-queue-park`, not merged into the baseline. One commit per step:

- `022aed04`: the park that adds no edge moved into `OwnedWaitQueueTestAccess::park_without_edge()`, and the `park_and_assign_owner()` overload it replaces is gone.
- `6f468c20`: `park_thread()` and `ParkCheck` moved to `WaitQueue`.
- `c055493e`: `dequeue_front_locked()` and `wake_dequeued_thread()` moved to `WaitQueue`, private; `Thread` befriends `WaitQueue`.
- The commit that carries this file: `park_thread_common()` and `peek()` deleted.

## Verification
After each step `./ours check` and `./ours test` on `bringup.x86` passed: the dbg and rel images boot to the end of the shell's checks, 209 host tests pass, and 133 kernel tests pass in the `sched` and `sync` scopes (42 suites). The 2 skipped are `Balancer` tests that need two NUMA nodes.

No test was added: every step moves or deletes code. The last step changes two headers only, and clang-tidy found no file to check for it; the build compiles them. Not measured: the other profiles of `build/profiles.json`, and CI.

## Deviations from the design
None from the decisions of `PLAN.md`. `park_thread()` now opens with `verify_type(Type::Plain)`, as the other methods of `WaitQueue` do, where it checked the canary alone, so a debug build also asserts the queue's type.

## Found along the way
The document check and `.agents/tasks/TEMPLATE.md` name different statuses for a plan: `docs/repairs/261225/ours-cli.md`.

## Not done
- The `Thread *` parameter of `park_thread()`, which can only name the running thread: out of scope in `PLAN.md`.
- `OwnedWaitQueue::park_and_assign_owner()` with a new owner is called by tests only, since `Mutex` and `RwLock` pair `enqueue_and_assign_owner_locked()` with `park()`. It is kept.
- No entry in `docs/changes/261225/`.
- No merge into the baseline: `./ours commit --base baseline/20260824` comes first.
