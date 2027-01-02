---
name: systematic-debugging
description: Root-cause debugging workflow and kernel defect triage tree for ours. Use when encountering any kernel panic, lockup, page fault, test failure, flaky race, build error, or unexpected behavior ("查根因", "排查 bug", "偶发失败", "挂死了", "为什么报错", "debug this failure"), before proposing any fix. Not for scanning the tree for similar bugs after root cause is known (variant-analysis).
---

# Systematic Debugging

**Iron Law:** never propose or apply a fix before reproducing the failure and
identifying its root cause. A symptom patch that hides an invariant violation
or shifts where a race lands is a failure.

## Kernel defect triage tree

Before guessing, classify the failure mode and grab the highest-signal probe
first (see [references/feedback-loop.md](references/feedback-loop.md) and the
`verify` skill):

| Failure class | First evidence to collect | Likely root-cause domain |
|---------------|---------------------------|--------------------------|
| **Panic / `ASSERT` / `DEBUG_ASSERT`** | Run the printed `look:` command (`./ours run debug --break vpanic --run kthread`); inspect faulting caller and arguments | Broken precondition, invalid state transition, or missing validation at edge |
| **Hang / lockup / NMI dump** | Read lockup report (`interrupts off`, `spin locks held`, `ticks taken`, backtraces); symbolise `+0x...` with `llvm-objdump` | Lock-order inversion, IRQ-enabled spinlock self-deadlock, lost wakeup, or livelock |
| **Page fault / GPF / triple fault** | Inspect faulting VA (`%cr2`), error code, `%rip`, and whether under `*_capture_faults`; attach `./ours run debug` | Null/unmapped deref, freed `.init*` pointer, missing TLB shootdown, stack overflow, or user-copy under lock |
| **Heap / object corruption or UAF** | Check `gktl::Canary` failure, run host `:core` tests under `--profile asan` and `--profile lsan`, boot `--profile kernel-ubsan` | Missing `Arc`/holder/RCU grace period, `[[no_unique_address]]` `memcpy`, wrong `Disposer`, or lifetime escape |
| **Flaky / SMP-only failure** | Rerun with `--smp 1` (if it disappears, it is a race); amplify with `./ours test 'Suite.*' --repeat 50` and `--profile numa` / `--profile tsan` | Data race, wrong memory ordering, torn read, `on_cpu` / teardown race, or timing assumption in test |
| **Userspace / component / IPC failure** | Search `rel.log` with `grep -a` for `init:`, `routing_checks:`, `pc-ps2:`, `volume-manager:` | Capability routing mismatch, missing Execute right, revoked badge, or protocol framing bug |
| **Works in `dbg`, fails in `rel` (or vice versa)** | Compare disassembly with `llvm-objdump`; boot `--profile kernel-ubsan`; inspect `-O2` assumptions | Missing `ASSERT` vs `DEBUG_ASSERT` side effect, UB (aliasing, signed overflow, uninitialized read), or timing window |
| **Stale / ghostly build error** | Rebuild into a fresh `--out` with `compiler_launcher=""` | Orphaned `.o` after rename, or poisoned `ccache` entry |

## The four phases

Complete each phase before advancing.

### Phase 1: Reproduce and isolate

1. **Build a deterministic feedback loop first:** follow
   [references/feedback-loop.md](references/feedback-loop.md) to get one
   command that fails on the bug without manual interpretation.
1. **Read the full failure output:** full panic/lockup block, register dump,
   `reached:` line, and every error line (use `grep -a` on serial logs).
1. **Check recent changes:** `git diff`, `git log -n 10`, or `git bisect run`
   in a separate worktree (`./ours wt`).
1. **Instrument cross-layer boundaries when the fault spans layers** (e.g.
   `syscall -> object -> mm -> arch`, or `init -> fshost -> memfs`): log or
   break at each boundary with one unique temporary prefix so you prove *which*
   seam first emits bad state before inspecting internals.
1. **Trace backward to the source:** do not stop at the crashing line; ask who
   supplied the invalid pointer, handle, state, or lock context, and keep
   tracing up the call chain until you reach the origin of the invariant break.

### Phase 2: Pattern and invariant analysis

1. **Compare against working siblings and settled decisions:** check similar
   paths in the tree and the relevant ADR in `kernel-design` (especially the
   Global Lock-Order DAG and Execution Context Matrix in
   `kernel-design/references/contexts-and-locking.md`).
1. **Identify the violated invariant:** state it as one falsifiable sentence
   ("X must hold whenever Y"). If you cannot state it, you have not found the
   root cause yet.
1. **Check concurrency interleavings:** for lock/wait-queue/RCU/switch races,
   draw the two-CPU timeline or model it with `formal-verify` before guessing
   at barriers or extra locks.

### Phase 3: Single hypothesis and minimal probe

1. **Rank 2 to 4 concrete hypotheses**, each with a falsifiable prediction:
   "if cause is X, then observing/changing Y will produce Z." Drop any
   hypothesis that predicts nothing.
1. **Test one variable at a time** — prefer `./ours run debug` breakpoints and
   register/field inspection (`$current`, `$sched`, `$cpu`, `cl <var>`) over
   sprinkling printfs that change timing.
1. **If the prediction fails**, discard the hypothesis and return to Phase 1
   with the new data. Never stack speculative edits on top of each other.

### Phase 4: Root-cause fix, defense, and siblings

1. **Lock in a failing reproduction test first** (`test-driven-development`):
   host test if the logic is pure/host-buildable, `KTEST` if kernel-only.
   Replace arbitrary `sleep` waits in tests with deterministic condition waits
   (events, counters, barriers) unless explicitly testing a timer interval.
1. **Fix at the source, once:** change only what closes the violated
   invariant; no bundled refactors.
1. **Harden the invariant (defense in depth):** ask via
   `modern-cpp-development` (`references/techniques.md`) whether a type,
   `requires`, `TA_GUARDED`, or `ASSERT` at the owning boundary can rule out
   the whole defect class rather than patching one caller.
1. **Verify:** run the `verify` skill (`./ours test`, `--repeat N` for races,
   relevant profiles such as `numa` or `kernel-ubsan`).
1. **Hunt siblings:** run `variant-analysis` across `kernel/` and `system/` to
   check where else the same broken assumption was made.

## The 3-fix architectural stop rule

Count how many fix attempts have failed on the same bug:
- **< 3:** return to Phase 1 with the new evidence.
- **>= 3:** **STOP.** Repeated fixes that move the symptom or expose new
  coupling signal a flawed ownership, state, or locking model — not a local
  bug. Escalate to the user and revisit the mechanism with `kernel-design`
  (and `formal-verify` for concurrency protocols) before trying fix #4.

## Red flags (stop and return to Phase 1)

- Proposing a fix before reproducing the bug with a failing command
- "Adding a sleep / retry / lock should stop the race" without a timeline proof
- Silencing or weakening an `ASSERT` / `DEBUG_ASSERT` instead of fixing its
  cause
- Combining multiple hypotheses into one edit
- Believing an empty plain `grep` result on a QEMU serial log (always `grep -a`)
- Treating a clean compile or a single-image boot as verification
