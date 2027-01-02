# unified-rcu: replace IrqRcu with unified Per-CPU Epoch-Counter Rcu

**Date**: 2027-01-01
**Status**: Implemented

## Problem

`ours::sync::IrqRcu` (`kernel/include/ours/sync/irq_rcu.hpp`, `kernel/kernel/sync/irq_rcu.cpp`) uses an IRQ-disabling shortcut ("disable hardware interrupts on every read + broadcast synchronous IPI to every online CPU on `irq_rcu_synchronize()`"):

1. **Inverted guard teardown bug (`M2` / `T-0126`)**: `IrqRcuReadGuard` declares `arch::AutoInterruptDisabler m_irqs` before `task::AutoPreemptDisabler m_preempt`, so `m_preempt` destroys while interrupts are still disabled and drops pending local reschedules.
2. **Interrupt tail-latency & naming constraint**: disabling hardware interrupts on every thread-context read inflates IRQ latency and prevents calling the primitive general `Rcu`.
3. **Writer IPI storm & idle wakeup**: `irq_rcu_synchronize()` holds `cpu_hotplug_lock()` across the entire grace period, serializes concurrent writers into separate IPI rounds without coalescing, and sends synchronous broadcast IPIs (`IpiService::sync_exec`) that wake halted MWAIT/HLT idle CPUs.
4. **Conflated x86 `PageTable` coupling**: `kernel/arch/x86/mm/page_table.cpp` borrows `IrqRcuReadGuard` without ever calling `irq_rcu_synchronize()`, relying instead on `ArchVmAspace::invalidate_and_reclaim()`'s TLB shootdown IPI.

## Goals and non-goals

**Goals**:
- Replace `IrqRcu` with one unified `ours::sync::Rcu` (`RcuReadGuard`, `RcuPointer<T>`, `rcu_synchronize()`).
- Thread-context readers do **not** disable hardware interrupts; hard-IRQ readers share the exact same `RcuReadGuard` and `RcuPointer<T>`.
- Writers do not send IPIs, do not wake halted idle CPUs, do not hold `cpu_hotplug_lock()`, and coalesce concurrent `rcu_synchronize()` callers into a shared grace period.
- Decouple `x86::PageTable` fast-path walks into an explicit local IRQ-off guard paired with its TLB shootdown IPI.
- Enforce misuse prevention at compile time (`[[nodiscard]]`, `[[clang::lifetimebound]]`, deleted rvalue overload, removal of `read_with_irqs_off()`).
- Formally model-check both the per-CPU epoch reclamation protocol and the multi-writer coordinator before landing code.

**Non-goals**:
- Asynchronous `call_rcu()` callback queues / background reclamation threads (no current callers; left as a clean follow-up extension).
- NMI-context RCU readers (NMI must remain lockless and not touch `PreemptionState`).
- Preemptible/sleepable RCU read sections.

## Design

### Objects and ownership

1. **`RcuReadGuard`** (`kernel/include/ours/sync/rcu.hpp`): non-copyable, non-movable, `[[nodiscard]]` stack RAII guard. Disables preemption in thread context (`AutoPreemptDisabler`, never interrupts), enters the local CPU's `CpuRcu` slot, and on destruction decrements `CpuRcu` depth *before* `m_preempt` re-enables preemption.
2. **`RcuPointer<T>`** (`kernel/include/ours/sync/rcu.hpp`): atomic published pointer supporting `publish()`, `exchange()`, `retract()` (`[[nodiscard]]`), `read(RcuReadGuard const & [[clang::lifetimebound]])` (rvalue deleted), and `read_protected()` (for callers holding the writer lock).
3. **`CpuRcu`** (`CPU_LOCAL`, `alignas(64)` per-CPU slot): single lock-free `std::atomic<u64> state` packing `[48-bit epoch | 16-bit depth]`. Owned for writes solely by its local CPU (thread + nested hard IRQs via atomic CAS/`fetch_sub`).
4. **`RcuCoordinator`** (static immortal singleton in `kernel/kernel/sync/rcu.cpp`):
   - `std::atomic<u64> m_epoch{1}`: monotonic global epoch incremented (`fetch_add(1, seq_cst)`) at the start of each grace period.
   - `task::WaitQueue m_wq` + lock-protected `{m_started_gp, m_completed_gp, m_gp_running}`: elects a single driver per grace period and coalesces concurrent callers arriving during GP `k` onto `target = k + 1`.
5. **x86 `PageTable` walk guard** (`kernel/arch/x86/mm/page_table.cpp`): private `PtWalkGuard` holding `AutoPreemptDisabler` followed by `AutoInterruptDisabler` (correct teardown order: IRQs re-enable before preemption re-enables).

### Reference kernel comparison

Closest counterpart is **Userspace RCU / Epoch-Based RCU (QSBR/MB hybrid)** with a single per-CPU packed `{epoch, depth}` word (similar in spirit to Zircon's per-CPU read-side counters and Linux `synchronize_rcu()` grace-period coalescing via `start_poll_synchronize_rcu`), avoiding Linux `rcu_dynticks` + `ct_irq_enter/exit` overhead across `Scheduler`, `IdlePowerThread`, and `irq::enter_trap`.

### Concurrency & memory ordering

```text
Writer (retract + sync)                 Reader on CPU c (thread or hard IRQ)
-----------------------                 ------------------------------------
ptr.exchange(nullptr, acq_rel)          [thread: m_preempt.disable()]
m_wq lock handoff (hb)                  cur = slot.state.load(relaxed)
target = m_epoch.fetch_add(1, seq_cst)  if depth == 0:
atomic_thread_fence(seq_cst)              e = m_epoch.load(acquire)
mask = Cpu::online_mask()                 CAS(cur -> (e<<16)|1, acq_rel)
for c in mask:                            atomic_thread_fence(seq_cst)
  s = cpu[c].state.load(acquire)        else:
  pass if depth==0 || epoch > target      CAS(cur -> cur+1, relaxed)
  else spin briefly -> backoff sleep    p = ptr.load(acquire)
m_wq notify_all (completed = my_gp)     use(p)
delete old_obj                          slot.state.fetch_sub(1, release)
                                        [thread: m_preempt.~AutoPreemptDisabler()]
```

- **Reader exited before scan (`depth == 0`)**: `fetch_sub(1, release)` synchronizes-with writer's `state.load(acquire)`.
- **Reader exited and newer reader entered (`epoch > target`)**: `R1.fetch_sub(1, release)` -> `R2.CAS(acq_rel)` -> (any nested IRQ `CAS` in `R2`'s release sequence) -> writer's `state.load(acquire)` establishes transitive happens-before; `R2`'s `m_epoch.load(acquire)` sees `>= target + 1`, synchronizing-with `m_epoch.fetch_add(1, seq_cst)`, so `R2` sees `nullptr`.
- **Reader entered after scan saw `depth == 0` (including stale `e` or CPU hotplug online via `Cpu::set_state(Online, true)` `seq_cst`)**: standard C++20 `[atomics.fences]` store-buffering (`SB`) pair between writer's `retract -> fence(seq_cst) -> load(online_mask / state)` and reader's `CAS -> fence(seq_cst) -> load(ptr)` forbids `(writer sees 0 && reader sees old_ptr)`.

### Rule enforcement table

| Rule | Who could break it | Held by | If not the compiler, why not |
|---|---|---|---|
| No discarded temporary `RcuReadGuard{}` | Caller | Compiler: `[[nodiscard]]`, deleted copy/move, `read(RcuReadGuard const &&) = delete` | — |
| Loaded pointer cannot escape guard scope | Caller | Compiler: `[[clang::lifetimebound]]` on `RcuPointer::read(guard)` | — |
| Every reader (including IRQ handler) must hold a guard | Caller | Compiler: remove `read_with_irqs_off()`; writer-locked reads use explicit `read_protected()` | — |
| `retract()` / `exchange()` result not dropped | Writer | Compiler: `[[nodiscard]]` | — |
| `rcu_synchronize()` called only in normal thread context | Writer | Runtime `ASSERT` (active in release builds) | Execution context is dynamic runtime state |
| No CPU migration, nesting overflow/underflow, or offline active read | Implementation | `DEBUG_ASSERT` + `CPU_HOTPLUG_HOOK(Rcu)` offline check | Runtime CPU scheduling and hotplug state |
| `PageTable` fast-path walk pairs with TLB shootdown IPI | x86 MM | Separate local `PtWalkGuard` (`AutoPreemptDisabler` + `AutoInterruptDisabler`) | — |

## Alternatives considered

1. **Preempt-Off QSBR + Dyntick-Idle + Targeted IPI Nudge (Linux Classic RCU)**:
   - Rejected because in `ours`, hard-IRQ handlers (`DomainEndpoint::dispatch`) read RCU directly when waking a halted CPU out of `IdlePowerThread` (`MWAIT`/`HLT`) *before* `end_halt()` executes. Preventing UAF requires adding `seq_cst` `rcu_irq_enter/exit` hooks to *every* hard-IRQ trap entry/exit, plus coupling `Scheduler`, `IdlePowerThread`, `PreemptionState`, `IpiService`, and `CpuHotplugHook`.
2. **In-place optimization of `IrqRcu` (keeping IRQ-off readers)**:
   - Rejected because the user wants a unified general `Rcu` without forcing thread readers to disable hardware interrupts.

## Decisions

| Decision | Options | Recommendation | User's prediction | Decided |
|---|---|---|---|---|
| Unified `Rcu` vs keeping `IrqRcu` | Replace `IrqRcu` with unified `Rcu` vs keep `IrqRcu` | Replace `IrqRcu` with unified `Rcu` and decouple `PageTable` | — | User approved 2027-01-01 |
| Reclamation architecture | Per-CPU Epoch-Counter RCU vs Preempt-Off QSBR + Dyntick-Idle | Per-CPU Epoch-Counter RCU | — | User approved 2027-01-01 |
| Async `call_rcu()` in Phase 1 | Include now vs defer until a caller exists | Defer to follow-up; keep Phase 1 focused on `RcuReadGuard`, `RcuPointer`, coalesced `rcu_synchronize()` | — | User approved 2027-01-01 |

## Testing and verification

1. **Formal verification (`formal-verify`)**: `.agents/tasks/unified-rcu/model.py` exhaustively BFS-verifies both (a) per-CPU epoch reclamation with hard-IRQ reentrancy, stale-epoch CAS, and CPU hotplug, and (b) multi-writer `RcuCoordinator` coalescing, plus mandatory `--mutate` fault checks.
2. **Kernel tests (`ktest`)**: replace `IrqRcu` test with `Rcu` ktest covering pointer publish/exchange/retract, guard non-IRQ-disabling & nesting, reschedule delivery on guard exit (regression for `M2`), idle promptness, cross-CPU barrier, multi-writer concurrent coalescing, multi-CPU stress with zero UAF, and CPU offline/online barrier.
3. **Static & boot checks**: `./ours check`, `clang-tidy`, `./ours check api`, and dual-image QEMU verification via `./ours test`.

## Open questions

None
