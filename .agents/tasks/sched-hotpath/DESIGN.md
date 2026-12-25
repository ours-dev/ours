# sched-hotpath: eliminate redundant branches, arithmetic and cross-layer costs on the scheduling path

**Date**: 2026-12-25
**Status**: Implemented

## Problem

Recent structural work (`sched-core`, `sched-block-unlocked`, and making `Fair` the sole `Discipline::Normal` implementation) settled the scheduler's locking and lifetime invariants, leaving substantial evolutionary residue and avoidable arithmetic/dispatch cost along the hot paths of rescheduling, preemption, wakeup, and context switching.

Baseline measurements taken on `.worktrees/perf-sched-hotpath` at `b1646b64` (`SMP=2`):

- **Exact guest instructions per `Thread::Current::yield()`** (`./ours perf step-count` under `switch.bench`, `dbg.1`, `n = 30`): `median = 2920` instructions (`min = 2561`, `p90 = 3003`, `max = 3003`).
- **Instruction-counter timings** (`./ours ktest --icount`, `dbg.1`):
  - `switch.bench` (`n = 50`): `median = 8657` ns (`min = 5573` ns).
  - `preemptdeadline.bench`: `hand-off = 6104` ns/switch (`1.00` deadline sets, `1.00` device writes), `set new = 681` ns/call, `set same = 239` ns/call, `now() = 242` ns/call, `lock` (`IrqSave`) `= 131` ns/call.
- **Static call-closure size within `ours::task::`** (`./ours perf code-size`, `dbg.0` release-like ELF):
  - `yield`: `7709` bytes across `24` functions (`18` indirect calls, `10` external callees).
  - `preempt`: `7546` bytes across `22` functions (`18` indirect calls).
  - `park`: `4406` bytes across `17` functions (`12` indirect calls).
  - `unpark`: `2064` bytes across `8` functions (`5` indirect calls).
  - `Fair::slice_left()` alone compiles to `2938` bytes (`0xb7a`), `Scheduler::pull_queued()` to `1785` bytes (pulled into `yield()`'s closure through `~AutoPreemptDisabler`), `Fair::adjust_vlag()` to `1149` bytes, `Scheduler::reschedule_common()` to `877` bytes, `Scheduler::prepare_next_thread()` to `792` bytes, and `Fair::update_thread()` to `735` bytes.

Disassembly of `dbg.0` (`vmours`) traces this cost to six concrete root causes:

1. **Duplicate runtime charging, self-cancelling preemption marks, and idle-thread discipline dispatch**:
   - `RunQueueGuard` calls `Scheduler::update_runtime()`, updating the run-queue clock and calling `Fair::update_thread()`. Under that same lock hold (with the clock frozen), `Fair::yield_thread()`, `Fair::evaluate_next_thread()`, `Fair::put_prev_thread()`, `Fair::dequeue_thread()`, and `Fair::enqueue_thread()` each call `Fair::update_thread()` again (`4` calls per `yield()`).
   - `Fair::update_thread()` runs `to_virtual_time(elapsed, weight)` even when `elapsed == 0`, executing two 128-bit software divisions (`__divti3`) on zero for each redundant call.
   - `Fair::yield_thread()` calls `RunQueue::mark_preempt_pending()`, which calls out-of-line `Cpu::id()` and executes an `xchgq` (`seq_cst` store) on `m_pendings`, only for `Scheduler::reschedule_common()` to immediately clear that same bit via another `Cpu::id()` and `xchgq`.
   - `m_idle_thread` carries `Discipline::Normal` (`fair_schedule()`) despite never being active in `FairRunQueue`. Every `RunQueueGuard` on an idle CPU (including remote wakeups) runs `Fair::update_thread()` on the idler, sees `m_timeslice.m_base == 0` (`vruntime >= vdeadline` always true, `docs/repairs/261103/kernel-task-sched.md` item 7), and non-atomically writes `mark_preempt_pending()` on the idler from remote CPUs (item 33).
2. **128-bit software division (`__divti3`) and redundant fixed-point conversions in `Fair`**:
   - Clang does not fold 128-bit `ffl::Fixed` division by `MID_WEIGHT` (`0xC32 = 3122`) into multiplies: `to_virtual_time()` (`real / (weight / MID_WEIGHT)`) emits **two** `callq __divti3` -> `__udivmodti4` sites, and `to_real_time()` emits **one** `callq __divti3` site. `Fair::slice_left()` contains `7` `callq __divti3` sites; one `yield()` executes `11` to `17` `__divti3` calls.
   - `weighted_offset(offset, weight)` evaluates `WeightedTime(offset) * weight`, shifting `offset << 16` with 128-bit saturation (~20 instructions) and then multiplying and rounding `>> 16` (~25 instructions), when the exact result in `WeightedTime` is `weight * offset.raw()` (`6` instructions).
   - `FairRunQueue::is_eligible()` recomputes `sums()` (including `term_of(*current_)`) on every loop step of `evaluate_next_thread()` and `slice_left()`, and `slice_left()` calls `sums()` two more times via `total_vruntime()` and `total_weight()`.
3. **Dead branches, repeated `read_once` loads, and redundant `pushfq`/`popfq` in `Scheduler`**:
   - `reschedule_common()` calls out-of-line `has_feature(Feature::HpTick)` for an empty `if` body, tests `Mode::Idle` (passed by zero callers anywhere in the tree), and repeats `curr->is_state_running()` (`ktl::read_once(m_state)`, which the compiler cannot CSE) `5` times across `reschedule_common()`, `prepare_next_thread()`, `pick_next_thread()`, and `put_prev_thread()`.
   - `enqueue_thread()` and `dequeue_thread()` carry empty `Restore`/`Save` `if` statements.
   - `is_misplaced()` runs on every non-blocking reschedule and dereferences both `m_hard_affinity` and `m_soft_affinity` via `get_available_mask()`, although soft affinity cannot make a thread misplaced.
   - `RunQueueGuard` unconditionally uses `IrqSave` (`pushfq; cli` / `popfq`) even inside `reschedule_common()` and `place_woken_thread()` where interrupts are already disabled.
   - `pick_next_thread()` looks up the local `IdleThread` via `CPU_OFFSETS[m_which_cpu]` instead of `%gs` and unconditionally writes `nullptr` to `m_next_thread` even when already null.
   - `Thread::Current::yield()` reloads `%gs` (`Thread::Current::get()`) three times and exits via `enable_preemption()` -> `flush_pending_local()` right after `reschedule_common()` already cleared `pending_local` with interrupts still off.
4. **`PreemptionState` bitfield overhead, `seq_cst` stores, non-atomic remote race, and out-of-line `Cpu::id()`**:
   - `PreemptionState::m_counter` packs dead `NoReschedEager` (never cleared or read) and duplicate `NoReschedPreempt` (out of sync whenever a remote CPU calls `mark_preempt_pending()`, breaking `Mutex` optimistic-spin preemption detection). `disable_preemption()` takes `7` instructions of bitfield masking; `enable_preemption()` takes `13` instructions and still calls out-of-line `flush_pending_local()` even when no local request exists.
   - `m_pendings` (`std::atomic<CpuMask>`) uses default `memory_order_seq_cst` (`xchgq` on x86) and non-atomic `store(load() | mask)` (`docs/repairs/261103/kernel-task-sched.md` item 33).
   - `reschedule_common()` unconditionally calls out-of-line `flush_pending_remote()` and `Cpu::id()` even when `m_pendings` is empty (`99.9%+` of switches).
   - `Cpu::id()` is out-of-line in `kernel/kernel/cpu.cpp` (`callq Cpu::id()` everywhere in `task/`), whereas `mm::CpuLocal::current_cpu()` is a single inline `%gs` load.
   - `Balancer::balance_if_due()` calls `SteadyClock::now()` before checking `period.count() == 0`; `Scheduler::reschedule_mask()` runs full setup and calls `IpiService::send_resched()` even on an empty `CpuMask`.
5. **Type-erased discipline dispatch overhead (`ustl::Ref<Schedule>`)**:
   - Every discipline operation hops through `ustl::Method<...>::thunk<Fair>`, preventing inlining of small operations (`put_prev_thread`, `set_next_thread`, `on_thread_unpark`, `evaluate_preempt`) and costing `16` bytes per `Thread`.
   - `pick_next_thread()` loops `DISCIPLINES_BY_RANK` over unimplemented `Deadline` and calls out-of-line `fair_schedule()` on every pick; `Balancer::select_target_cpu()` makes an indirect call to `Schedule::select_target_cpu()` on every wakeup only to execute `ustl::dyn::Returns<INVALID_CPU_NUM>`.
6. **Low-level switch and timer-reprogramming overhead**:
   - `Scheduler::switch_context()` calls out-of-line `VmAspace::switch_aspace()` even when `curr->aspace() == next->aspace()` (including kernel-to-kernel switches where both are `nullptr`).
   - `X86Thread::switch_thread()` tests `FEATURE_HAS_FSGSBASE` twice and executes `4` MSR instructions (`2x rdmsr`, `2x wrmsr`) or `4` `fsgsbase`/`swapgs` sequences even when switching between kernel threads that never enter ring 3.
   - `SchedClock::set_preemption_deadline()` takes `TimerQueue::m_lock` with `IrqSave` (a third `pushfq`/`popfq` on a switch) and `ClockEventDevice::program_event()` calls `SteadyClock::now()` a second time instead of reusing the run queue's clock reading (`docs/repairs/261013/kernel-time.md` item 1).

## Goals and non-goals

Goals:

- Eliminate redundant branches, dead checks, duplicate charging, `128`-bit `__divti3` calls on the common range, `seq_cst` `xchgq` stores, redundant `pushfq`/`popfq` pairs, out-of-line `Cpu::id()` hops, and avoidable indirect/cross-TU calls across `yield`, `preempt`, `park`, `unpark`, and context switches.
- Preserve all observable EEVDF scheduling semantics (`scheduling_period()`, priority-to-weight ratios, lag preservation, PI debt set-aside, wakeup CPU selection, and affinity enforcement) and all locking/lifetime invariants (`I1`–`I5` of `sched-block-unlocked`).
- Fix the two latent defects directly on these paths: idle threads triggering `mark_preempt_pending()` on every charge (`docs/repairs/261103/kernel-task-sched.md` item 7) and non-atomic remote `PreemptionState::add_pending()` updates (item 33, plus remote visibility in `has_preempt_request()`).
- Land in single-responsibility, individually measured stages so every instruction and time reduction is attributable.

Non-goals:

- Changing EEVDF policy parameters (time-slice length, weight ratio `49/40`, `MAX_LAG_REQUESTS`, or `StealPolicy` thresholds).
- Lazy TLB (`user -> kernel` skipping `CR3` switch): `~VmAspace()` frees page-table pages once a dead process's threads have switched away without an extra shootdown (`kernel/mm/vm_aspace.cpp`), so switching to a kernel thread must still leave a user `CR3`.
- Reworking `sched_delay_dequeue` (disabled by default; open semantics tracked separately in `docs/repairs/261103/kernel-task-sched.md` item 17).

## Design

### Overview of the six pillars

| Pillar | Scope | Core mechanism | Counterpart |
|---|---|---|---|
| P1. Single-point charging & idle exclusion | `scheduler.cpp`, `fair.cpp`, `run_queue.hpp` | `RunQueueGuard` (`Scheduler::update_runtime()`) alone charges `m_exec_runtime` and calls discipline `update_thread(rq, curr, elapsed)` only for non-idle threads; remove 6 duplicate internal `Fair::update_thread()` calls and `Fair::yield_thread()`'s self-cancelling `mark_preempt_pending()` | Linux `update_rq_clock()` + separate `idle_sched_class`; Zircon `Scheduler::EvaluateNextThread()` `is_idle()` |
| P2. Exact rational EEVDF arithmetic & loop hoisting | `scheduler_common.hpp`, `fair.hpp`, `fair.cpp` | Replace `weight / MID_WEIGHT` intermediate `Fixed` division with exact integer ratio `W / M` (`64`-bit `divq` in `to_virtual_time`, constant magic-multiply in `to_real_time`, zero `__divti3`); direct `weight * offset.raw()` in `weighted_offset`; `64`-bit integer `weighted_mean_offset` and `time_until_*`; hoist `sums()` out of loops and add empty-tree fast paths | Zircon `ffl` width discipline without `i128` division; Linux `avg_vruntime()` hoisting |
| P3. Scheduler control-flow & lock-policy streamlining | `scheduler.hpp`, `scheduler.cpp`, `scheduler_state.hpp`, `thread.cpp` | Remove dead `HpTick`/`Mode::Idle`/`Save`/`Restore` branches; derive `is_blocking` from `Mode` without 5x `read_once(m_state)` loads; `CpuAffinity::hard_allows()` fast path in `is_misplaced()`; `RunQueueGuard(..., NoIrqSave)` where IRQs are already off; local `%gs` `IdleThread::Current::get()` and read-before-clear `m_next_thread`; single `%gs` read + `enable_preemption_delay_resched()` in `Thread::Current::yield/preempt/reschedule` | Linux `__schedule()` single `prev_state` read and `raw_spin_lock` (no redundant `irqsave`) |
| P4. Single-word `PreemptionState` & fast IPI/CPU helpers | `preemption_state.hpp`, `preemption_state.cpp`, `balancer.cpp`, `ipi_service.cpp` | Plain `u32 m_counter` (`m_counter == 0` means preemptible, `1`-insn `disable_preemption()`); `std::atomic<u64> m_pendings` with `fetch_or`/`fetch_and` (`relaxed`) fixing remote race and `has_preempt_request()`; inline `m_pendings == 0` short-circuits; `mm::CpuLocal::current_cpu()` inline `%gs` reads; `balance_if_due()` period check before `now()`; `reschedule_mask()` empty-mask exit | Zircon `PreemptionState` single-word state + atomic pending mask |
| P5. Discipline dispatch streamlining (Decision D1) | `schedule.hpp`, `scheduler.cpp`, `scheduler_state.hpp`, `balancer.cpp` | **Option 5A (recommended)**: direct closed-enum dispatch over `Discipline` (zero indirect thunk hops, `-16` bytes/thread, `Deadline` slot kept in enum). **Option 5B**: keep `ustl::Ref<Schedule>`, skip unimplemented `Deadline` in `pick_next_thread()` and remove no-op indirect `select_target_cpu()` call | Linux direct `fair_sched_class` fast path (`likely(prev->sched_class == &fair_sched_class)`) |
| P6. Arch switch & timer deadline clock pass-through (Decisions D3, D4) | `scheduler.cpp`, `arch/x86/kernel/task/thread.cpp`, `sched_clock.*`, `timer_queue.*`, `tick_device.*`, `clock_event_device.*` | Inline `prev_aspace != next_aspace` guard; skip user FS/GS save/restore for kernel threads (`!is_user_thread()`) and merge duplicate `FEATURE_HAS_FSGSBASE` check; pass `now` (`m_sched_clock`) + `NoIrqSave` through `TimerQueue::set_preemption_deadline()` to `ClockEventDevice::program_event()` | Linux `save_fsgs()` / Zircon `x86_64_context_switch()`; Zircon `TimerQueue::PreemptReset()` reusing scheduler timestamp |

### Objects and invariants

| Object | Owns | Invariants kept | Never does |
|---|---|---|---|
| `RunQueueGuard` / `Scheduler::update_runtime()` | Per-acquisition clock update (`m_clock_source`) and real-time slice accounting (`m_curr_started_time`, `m_exec_runtime`) | Every critical section under `m_rqlock` sees one monotonic `clock()` reading, `m_curr_started_time == clock()`, and `curr`'s real and virtual runtime charged up to `clock()` before any queue mutation or pick | Calls discipline hooks on `m_idle_thread` or saves RFLAGS under `NoIrqSave` when IRQs are already off |
| `Fair` / `FairRunQueue` | Competitive `Discipline::Normal` entities (`queue_`, `current_`, `weight_sum_`, `total_vruntime_`, `zero_vruntime_`) | `current_` is either `nullptr` (CPU running `m_idle_thread` or non-Fair thread) or an active non-idle Fair thread off `queue_`; `to_real_time()` is the exact ceiling inverse of `to_virtual_time()` | Enqueues, charges, or marks preempt-pending on `m_idle_thread`; re-charges `curr` mid-critical-section |
| `PreemptionState` | Local thread's disable/extension word (`m_counter`, local-CPU only) and cross-CPU pending reschedule bitmask (`m_pendings`, `std::atomic<u64>`) | `is_preemption_enabled() <=> (m_counter == 0)`; bit `c` of `m_pendings` is modified only via atomic RMW (`fetch_or` / `fetch_and` / `exchange`), so concurrent remote `mark_preempt_pending()` and local `add_pending()` / `flush_pending_remote()` never drop a bit | Stores a duplicate non-atomic copy of local pending state in `m_counter`, or uses `seq_cst` `xchgq` for relaxed bit updates |
| `X86Thread` | Kernel stack pointer (`m_sp`) and user TLS segment bases (`m_fs_base`, `m_gs_base`) | For any thread with `is_user_thread() == true`, hardware `FS.base` and `IA32_KERNEL_GS_BASE` match `m_fs_base`/`m_gs_base` whenever the thread runs in or returns to ring 3; `TSS.sp0` always equals `next->kernel_stack().top()` | Executes `rdmsr`/`wrmsr` or `rdfsbase`/`wrfsbase`/`swapgs` for kernel threads (`!is_user_thread()`), which never enter ring 3 (`thread.cpp:851`) |
| `TimerQueue` | Per-CPU timer trees, `m_preemption_deadline`, and `m_armed_deadline` under `m_lock` | `m_armed_deadline` reflects the earliest of active timers (subject to `m_hold_off_until`) and `m_preemption_deadline`; hardware countdown delta is computed against a current monotonic reading `now` | Re-reads hardware `SteadyClock::now()` when the caller has just sampled `now` under interrupts-off |

### States and operations

Two state tables cover the behavioural changes: `Scheduler` + `Fair` treatment of the running thread across operations (P1, P3, P5), and `PreemptionState` transitions under local and remote writers (P4).

#### Table 1: Running thread state × scheduler operation (under `m_rqlock`, IRQs off)

| `m_curr_thread` state \ operation | `RunQueueGuard` entry (`update_runtime`) | `reschedule_common(..., Yield)` | `reschedule_common(..., Preempt / Regular)` | `reschedule_common(..., Block)` | `prepare_next_thread` picks `curr` again | `prepare_next_thread` switches `curr -> next` |
|---|---|---|---|---|---|---|
| `m_idle_thread` (`Ready`/`Running`, never active in `FairRunQueue`, `rq.current_ == nullptr`) | Updates clock; advances `m_curr_started_time` and `m_exec_runtime`; **does not call `Fair`** | Cannot happen (`IdleThread::loop()` only calls `reschedule()`, never `yield()`) | Skips `is_misplaced`; picks active thread or keeps `m_idle_thread` | Only on `exit()` of `Ending::Kept` (unreachable for online CPUs); `dequeue_thread` not active -> cannot happen outside teardown | `SCHEDULE_KEPT++`; `clear_preemption_deadline()`; returns `m_idle_thread` | `put_prev_thread`: clears `Idling`, `m_last_cpu = here`, `mark_off_queue()`, **skips `Fair`**; `set_next_thread(next)` |
| Competitive `Normal` thread, `Mode != Block`, not misplaced | Updates clock; advances `m_curr_started_time` and `m_exec_runtime`; calls `Fair::update_thread(rq, curr, elapsed)` once | `Fair::yield_thread` advances request & sets `has_yielded` (**no second charge, no `mark_preempt_pending()`**); `prepare_next_thread` forces `put_prev` + `set_next` | Skips `detach_thread` via inline `hard_allows(here)` fast path; runs `prepare_next_thread` | Cannot happen (`mode != Block`, `DEBUG_ASSERT` enforces `is_blocking == (mode == Block)`) | `SCHEDULE_KEPT++`; `set_slice_deadline(curr)` (`Fair::slice_left`); returns `curr` | `put_prev_thread`: calls `Fair::put_prev_thread` (inserts into `queue_`, clears `current_`), `mark_queued(here)`; `set_next_thread(next)` |
| Competitive `Normal` thread, `Mode != Block`, hard-affinity misplaced | Same single charge | Same `yield_thread`, then detached onto `m_migrating_threads` before pick | `detach_thread(curr)` (`Migrating`, off queue) + queued in `m_migrating_threads` under `NoIrqSave`; `pick_next_thread` refuses `curr` (`Migrating`) | Cannot happen (`mode != Block`) | Cannot happen (`pick_next_thread` excludes `Migrating` `curr`) | `put_prev_thread` preserves `Migrating`; `complete_context_switch` drains `m_migrating_threads` after `m_on_cpu = false` |
| Competitive `Normal` thread, `Mode == Block` (`Parked`/`Sleeping`/`Suspend`/`Dead`) | Same single charge (charges final slice up to block) | Cannot happen (`mode == Block`) | Cannot happen (`mode == Block`) | `dequeue_thread(curr, Sleep)` once; skips `is_misplaced`; picks another thread or `m_idle_thread` | Cannot happen (`!is_blocking` required to keep `curr`) | `put_prev_thread`: leaves `curr` `OffQueue` (or `Queued` if `SCHED_DELAY_DEQUEUE` delayed); if `next == m_idle_thread`, sets `Idling` + `clear_preemption_deadline()` and **skips `Fair`** |

#### Table 2: `PreemptionState` × local and remote operations

`m_counter` layout (`u32`, touched **only** by the owning thread on its running CPU):
- Bits `0..7`: `PreemptionDisabledCounter` (`0..255`)
- Bits `8..15`: `EagerReschedDisabledCounter` (`0..255`)
- Bit `16`: `TimesliceExtension` (`0` or `1`)
- Bits `17..31`: `0` (reserved, always zero)

`m_pendings` (`std::atomic<u64>`, `static_assert(MAX_CPU <= 64)`): bit `c` is a pending reschedule for CPU `c`.

| State (`m_counter`, `m_pendings`) \ operation | `disable_preemption()` (local) | `enable_preemption()` (local) | `enable_eager_reschedule()` (local) | `add_pending(mask)` (local, or remote under target's `m_rqlock`) | `flush_pending_remote()` (local) | `take_pending_local()` (local, IRQs off) |
|---|---|---|---|---|---|---|
| `m_counter > 1`, `m_pendings == 0` | `m_counter += 1` (`1` insn) | `m_counter -= 1` -> non-zero (`ZF=0`), returns immediately (`2` insns) | Decrements bits `8..15`; if `>= 0x100` or `m_pendings == 0`, returns inline | `m_pendings.fetch_or(bits, relaxed)` | Inline `m_pendings.load(relaxed) == 0` -> returns (`2` insns) | Inline `m_pendings.load(relaxed) == 0` -> returns `false` (`2` insns) |
| `m_counter == 1` (`preempt == 1, eager == 0, ext == 0`), `m_pendings == 0` | `m_counter += 1` | `m_counter -= 1` -> `0` (`ZF=1`); loads `m_pendings` (`0`) -> returns inline (`5` insns, no call) | Cannot happen (`eager == 0` asserts on underflow) | `m_pendings.fetch_or(bits, relaxed)` | Inline returns | Inline returns `false` |
| `m_counter == 1`, local bit set in `m_pendings` | `m_counter += 1` | `m_counter -= 1` -> `0`; sees `m_pendings != 0` -> calls `flush_pending_local()` -> `take_pending_local()` -> `Thread::Current::preempt()` | Cannot happen (`eager == 0`) | `m_pendings.fetch_or(bits, relaxed)` (preserves existing bits atomically) | No remote bits -> returns without IPI | `fetch_and(~local_bit, relaxed)` returns previous bit `true` |
| `m_counter == 0x100` (`preempt == 0, eager == 1, ext == 0`), remote + local bits set | `m_counter += 1` | Cannot happen (`preempt == 0` asserts) | `m_counter -= 0x100` -> `0`; flushes remote bits via `IpiService::send_resched()` **first**, then `m_counter == 0` flushes local preemption | `m_pendings.fetch_or(bits, relaxed)` | Atomically clears remote bits (`fetch_and(local_bit, relaxed)`), sends reschedule IPIs for cleared remote bits | Atomically clears `local_bit` (`fetch_and(~local_bit, relaxed)`), leaves remote bits intact |

Notice the concurrency improvement in `flush_pending_remote()`: using `auto const prev = m_pendings.fetch_and(local_mask, std::memory_order_relaxed)` and sending IPIs for `prev & ~local_mask` ensures a concurrent remote `mark_preempt_pending()` setting `local_bit` during `flush_pending_remote()` is **never** overwritten (fixing the second half of repair item 33, where `m_pendings.store(pending & CpuMask::of(this_cpu))` could clobber a newly arrived bit!).

### Detailed mechanism per pillar

#### Pillar 1: Single-point charging & idle-thread exclusion

1. **`Scheduler::update_runtime()` owns `charge_current()` and `m_exec_runtime`**:
   ```cpp
   auto Scheduler::update_runtime() -> void {
       m_run_queue.m_clock_source.update_clock();
       auto *const curr = m_run_queue.m_curr_thread;
       if (curr == nullptr) [[unlikely]] {
           return;
       }
       auto const elapsed = m_run_queue.charge_current();
       curr->scheduler_state().m_exec_runtime += elapsed;
       if (curr != m_idle_thread) {
           if (auto const schedule = curr->scheduler_state().schedule_or_null()) {
               schedule->update_thread(m_run_queue, curr, elapsed);
           }
       }
   }
   ```
   - `Scheduler::yield_to_thread()` switches its raw `Guard<SpinLock, IrqSave>` to `RunQueueGuard{self, sync::NO_IRQ_SAVE}` (interrupts are already disabled in `Thread::Current::yield_to()`), making `RunQueueGuard` the universal entry to every discipline method.
   - `Fair::update_thread(RunQueue &runtime, Thread *curr, SchedDuration elapsed)`:
     - Only computes `ctx.m_fair.vruntime += to_virtual_time(elapsed, ctx.weight())` when `elapsed > SchedDuration{0}`.
     - Still checks `if (ctx.m_fair.vruntime >= ctx.virtual_deadline())` unconditionally (`1` compare) to replenish spent requests and recenter.
   - Remove the `6` duplicate `update_thread()` calls inside `Fair::dequeue_thread`, `Fair::enqueue_thread`, `Fair::evaluate_next_thread`, `Fair::put_prev_thread`, `Fair::yield_thread`, and `Fair::yield_to_thread`, replacing them with `DEBUG_ASSERT(runtime.m_curr_started_time == runtime.clock())` (via a `RunQueue::is_charged()` debug helper).
   - Remove `runtime.mark_preempt_pending()` from `Fair::yield_thread()`.
   - In `Scheduler::put_prev_thread(prev)` and `Scheduler::set_next_thread(next)`, handle `prev == m_idle_thread` / `next == m_idle_thread` as a self-contained early return (no `Fair::put_prev_thread`, `Fair::set_next_thread`, or `set_slice_deadline` dispatch).
   - In `Fair::enqueue_thread()`, skip calling out-of-line `collect_debt(runtime)` unless `rq.current_ != nullptr && rq.current_->m_fair.debt_aside != WeightedTime{0}` (inline check avoids a function call on every wakeup onto an idle or debt-free CPU).

#### Pillar 2: Exact rational EEVDF arithmetic & `FairRunQueue` loop hoisting

1. **Eliminate `__divti3` in `to_virtual_time()` and `to_real_time()` (`scheduler_common.hpp`)**:
   - Let `W = weight.raw() > 0` and `MID = MID_WEIGHT.raw() = 3122`. Because both share `16` fractional bits, `weight / MID_WEIGHT == W / MID` with no `2^16` scaling factor.
   - `to_virtual_time(real, weight)`:
     - Fast exit: `if (w == MID || r == 0) return real;`.
     - Common `64`-bit hardware path (`r > 0` and `!__builtin_mul_overflow(r, MID, &prod)`, covering up to `2.95e15` ns ≈ `93.7` years, including the `11`-day `static_assert`): `static_cast<i64>(static_cast<u64>(prod) / static_cast<u64>(w))` — **one hardware `divq` instruction**, zero `__divti3`.
     - Fallback (`r < 0` or `> 93.7` years): `128`-bit `(ffl::Wider<i64>(r) * MID) / w` with `clamping_cast<i64>`.
   - `to_real_time(virtual_time, weight)`:
     - Exact ceiling inverse of `to_virtual_time`: for `v > 0`, `ceil((v * W) / MID)`.
     - Common `64`-bit division-free path (`v > 0`, `!__builtin_mul_overflow(v, w, &prod)`, `prod <= INT64_MAX - (MID - 1)`, covering up to `39` hours at `MAX_WEIGHT`): `(static_cast<u64>(prod) + static_cast<u64>(MID - 1)) / static_cast<u64>(MID)`. Because `MID = 3122` is a compile-time constant, Clang lowers `/ 3122u` to a single `mulq` + `shrq` (**zero division instructions, zero `__divti3`**).
     - Mathematical inverse guarantee: $\lfloor \text{real} \cdot M / W \rfloor \ge v \iff \text{real} \cdot M \ge v \cdot W \iff \text{real} \ge \lceil v \cdot W / M \rceil$, satisfying all `scheduler_common.hpp` `static_assert`s identically and without intermediate `16`-bit quantization error.
2. **Direct `weighted_offset(offset, weight)`**:
   - Replace `WeightedTime(offset) * weight` (`45` instructions) with `weight * offset.raw()` (`Fixed::operator*(i64)`, `6` instructions: `imulq` + saturation check).
3. **`64`-bit integer `weighted_mean_offset()`, `time_until_eligible()`, `time_until_ineligible()`**:
   - Because `WeightedTime` and `Weight` both carry `16` fractional bits, their `2^16` scales cancel in integer floor quotients:
     - `weighted_mean_offset(sum, weight_sum)`: `i64 q = s / w; i64 r = s % w; return SchedDuration{q - (r < 0)};` (`1` `idivq`, zero `__divti3`, and strictly satisfies `sum >= weighted_offset(mean, weight_sum)` even for `-2 < s < 0`).
     - `time_until_eligible` and `time_until_ineligible`: numerator and denominator are both positive `Fixed<i64, 16>`, so `(num / den).floor() + 1` is bit-for-bit identical to `static_cast<i64>(static_cast<u64>(num.raw()) / static_cast<u64>(den.raw())) + 1` (`1` `divq`, zero `__divti3`).
4. **Hoist `sums()` and short-circuit empty `FairRunQueue` in `evaluate_next_thread()` and `slice_left()`**:
   - Add `FairRunQueue::empty() const -> bool { return queue_.empty(); }`.
   - In `Fair::evaluate_next_thread()`: if `rq.empty()`, return `wants_to_run_on ? curr : nullptr` immediately (`~5` instructions, no `sums()`). Otherwise compute `auto const terms = rq.sums()` and `auto const zero = rq.zero_vruntime()` **once** before the tree scan and test `offset_is_eligible(terms.total, terms.weight, iter->vruntime() - zero)` inline.
   - In `Fair::slice_left()`: compute `left = to_real_time(ctx.m_fair.vdeadline - ctx.m_fair.vruntime, ctx.weight())`. If `rq.empty()`, return `left` immediately (**zero `sums()`, zero `divq`, skipping the entire waiter scan**). Otherwise compute `auto const terms = rq.sums()` **once** and reuse `(terms.total, terms.weight)` for both the eligibility loop and `until_owed` / `until_next_owes`.

#### Pillar 3: Scheduler control-flow & lock-policy streamlining

1. **Remove dead/empty checks**:
   - Delete the empty `if constexpr (SCHED_HPTICK) { if (has_feature(Feature::HpTick)) {} }` call in `reschedule_common()`.
   - Retire unused `Scheduler::Mode::Idle` (zero callers) and its unreachable branch in `reschedule_common()`.
   - Delete empty `Restore` / `Save` `if` statements in `Scheduler::enqueue_thread()` / `dequeue_thread()`.
2. **Eliminate repeated volatile `m_state` loads**:
   - Compute `auto const is_blocking = (mode == Mode::Block);` in `reschedule_common()`, keep `DEBUG_ASSERT(is_blocking == !curr->is_state_running())`, and pass `is_blocking` (or `mode`) to `prepare_next_thread()` / `pick_next_thread()` / `put_prev_thread()`, cutting `5` volatile `read_once(m_state)` loads per reschedule down to `0` in `dbg.0` (`1` in `dbg.1`).
3. **Fast-path `is_misplaced()` without soft-affinity loads**:
   - Add `CpuAffinity::hard_allows(CpuNum cpu) const -> bool` (`m_hard_affinity->load(relaxed).test(cpu)`) and `CpuAffinity::hard_intersects(CpuMask const &mask) const -> bool`.
   - `is_misplaced(thread, cpu)` becomes `!affinity.hard_allows(cpu) && affinity.hard_intersects(peek_active_mask())`, avoiding `m_soft_affinity` loads altogether and resolving in a single bit test for the `99%+` common case where `curr` is allowed on its current CPU.
4. **`NoIrqSave` `RunQueueGuard` where interrupts are already disabled**:
   - Make `RunQueueGuard` templated on the lock policy (`template <typename Option = IrqSave> class RunQueueGuard`, defaulting to `IrqSave` for callers with interrupts enabled) and pass `sync::NO_IRQ_SAVE` in `reschedule_common()`, `place_woken_thread()` -> `with_target_rq()`, `yield_to_thread()`, `deactivate()`, and `m_migrating_threads_lock` inside `reschedule_common()`. (`NoIrqSavePolicy` asserts `arch::irqs_disabled()` in `dbg.1`).
5. **Local `%gs` access & clean `Thread::Current` wrappers**:
   - In `pick_next_thread()`, read `IdleThread::Current::get().has_pending_transition()` via `%gs` instead of `get(m_which_cpu)`, and test `if (m_run_queue.m_next_thread != nullptr) [[unlikely]]` before clearing it.
   - In `Thread::Current::yield()`, `preempt()`, and `reschedule()`, fetch `current_thread` from `%gs` **once**, call `current_thread->preemption_state().disable_preemption()`, invoke `Scheduler::*`, and exit with `current_thread->preemption_state().enable_preemption_delay_resched()` (with `DEBUG_ASSERT(!current_thread->preemption_state().has_preempt_request())`, valid because interrupts remain disabled since `reschedule_common()`'s `take_pending_local()`). This also drops `Balancer::steal_work` and `Scheduler::pull_queued` (`2779` bytes) out of `yield()`'s static call closure.

#### Pillar 4: Single-word `PreemptionState` & fast CPU/IPI helpers

1. **Single-word `m_counter` & atomic `u64 m_pendings`** (see Table 2 above):
   - Replace `ustl::BitFields` masking with direct shifts/adds on `u32 m_counter` (`0` = preemptible) and `std::atomic<u64> m_pendings` (`relaxed` `fetch_or` / `fetch_and`).
   - `flush_pending_remote()` and `take_pending_local()` check `m_pendings.load(std::memory_order_relaxed) == 0` inline before calling out-of-line helpers or reading `current_cpu()`.
2. **Inline `mm::CpuLocal::current_cpu()` across `task/` and `ipi_service.cpp`**:
   - Replace out-of-line `Cpu::id()` calls in `scheduler.cpp`, `preemption_state.*`, `balancer.cpp`, `run_queue.hpp`, and `ipi_service.cpp` with `mm::CpuLocal::current_cpu()` (or `m_run_queue.m_which_cpu` where the local scheduler's CPU number is already in a register).
3. **`Balancer::balance_if_due()` and `reschedule_mask()` / `IpiService::send_resched()`**:
   - Check `StealPolicy::enabled()` and `period.count() == 0` **before** calling `SteadyClock::now()` in `balance_if_due()`.
   - Add `if (mask.none()) return;` at the top of `Scheduler::reschedule_mask()`, and replace `!targets.count()` (popcount) with `targets.none()` in `IpiService::send_resched()`.

#### Pillar 5: Discipline dispatch streamlining (Decision D1)

Two structural options exist for calling discipline operations from `Scheduler`:

- **Option 5A (Recommended — Closed-enum static dispatch)**:
  - `Discipline` (`Normal`, `Deadline`) is already a closed compile-time enum, and `RunQueue` already embeds `FairRunQueue m_normal_queue` statically by enum rather than behind type erasure (`fair.hpp:20`).
  - Remove `ustl::Ref<Schedule> m_schedule` from `SchedulerState` (`-16` bytes per `Thread`) and dispatch `Discipline::Normal` directly to `Fair` (with a `switch (discipline)` helper ready for `Discipline::Deadline` when implemented).
  - Eliminates all `5`–`6` indirect `thunk<Fair>` calls per switch, allows the compiler to inline `Fair::set_next_thread()`, `Fair::put_prev_thread()`, `Fair::on_thread_unpark()`, and `Fair::evaluate_preempt()` straight into `Scheduler`, eliminates `pick_next_thread()`'s loop over empty `Deadline` and out-of-line `fair_schedule()` call, and eliminates `Balancer::select_target_cpu()`'s no-op indirect call.
- **Option 5B (Conservative — Retain `ustl::Ref<Schedule>`, prune dead hops)**:
  - Keep `ustl::Ref<Schedule> m_schedule` in `SchedulerState`, but:
    1. In `pick_next_thread()`, query only implemented disciplines (or a per-`RunQueue` `m_active_disciplines` mask) and reference `FAIR_SCHEDULE` without a loop over empty `Deadline`.
    2. Remove `SelectTargetCpu`, `MigrateThread`, `OnThreadTick`, `OnThreadDead`, and `OverrideThreadBaseProfile` from `Schedule` until a discipline implements them with matching signatures (`docs/repairs/261103/kernel-task-sched.md` item 8), eliminating the guaranteed-miss indirect call in `Balancer::select_target_cpu()` on every wakeup.

#### Pillar 6: Low-level context switch & timer deadline clock pass-through (Decisions D3, D4)

1. **Inline `VmAspace::switch_aspace()` equality guard**:
   - In `Scheduler::switch_context(curr, next)` (or as an inline wrapper in `vm_aspace.hpp`), check `if (curr->aspace() != next->aspace())` before calling out-of-line into `kernel/mm/vm_aspace.cpp`. Kernel-to-kernel and intra-process thread switches skip the cross-TU call completely.
2. **`X86Thread::switch_thread()` user-only FS/GS switching & single feature check (Decision D4)**:
   - Kernel threads never enter ring 3 (`ASSERT(current_thread->m_user_thread)` in `thread.cpp:851`), so they never execute `swapgs`, `wrfsbase`/`wrgsbase`, or user TLS segment accesses, while `x86_set_tss_sp(next->kernel_stack().top())` stays unconditional (`1` per-CPU store).
   - Merge the duplicate `if (FEATURE_HAS_FSGSBASE)` check into one branch:
     - Save `prev`'s `m_fs_base` and `m_gs_base` only when `prev->is_user_thread()` (and when `!FEATURE_HAS_FSGSBASE`, ring 3 cannot execute `wrfsbase`/`wrgsbase` or `wrmsr`, so `m_gs_base` in `IA32_KERNEL_GS_BASE` cannot have changed in ring 3 at all).
     - Restore `next`'s `m_fs_base` and `m_gs_base` only when `next->is_user_thread()`.
   - Kernel-to-kernel, idle-to-kernel, and kernel-to-idle switches execute **zero** `rdmsr`/`wrmsr`/`rdfsbase`/`wrfsbase`/`swapgs` instructions (saving `4` MSR operations per switch on QEMU's default CPU and `4` `fsgsbase` + `2` `swapgs` instructions with `+fsgsbase`).
3. **Pass `now` and `NoIrqSave` through `TimerQueue::set_preemption_deadline()` (Decision D3)**:
   - `SchedClock::set_preemption_deadline(SchedDuration delta)` already has `now = to_time_point(m_sched_clock)` (sampled at `RunQueueGuard` entry with interrupts off).
   - Overload/extend `TimerQueue::set_preemption_deadline(TimePoint<> deadline, TimePoint<> now)` -> `reprogram_locked(ustl::Option<TimePoint<>> now = {})` -> `TickDevice::program_event(TimePoint<> expired, ustl::Option<TimePoint<>> now = {})` -> `ClockEventDevice::program_event(TimePoint<> expiry, LateDeadline late, ustl::Option<TimePoint<>> now = {})` (falling back to `SteadyClock::now()` only when `now` is empty).
   - Inside `TimerQueue::set_preemption_deadline()`, acquire `m_lock` with `sync::NO_IRQ_SAVE` (`DEBUG_ASSERT(arch::irqs_disabled())`, guaranteed by every caller holding `m_rqlock` or running in a test with `AutoInterruptDisabler`).
   - Eliminates **one full hardware clock read (`SteadyClock::now()`, `242` icount-ns)** and **one `pushfq`/`popfq` pair** on every context switch (`docs/repairs/261013/kernel-time.md` item 1).

### Concurrency and lock ordering

No lock order changes:
- `Thread::m_pi_lock` -> `WaitQueueBase::m_lock` -> `RunQueue::m_rqlock` -> `TimerQueue::m_lock` / `RunQueue::m_migrating_threads_lock`.
- Every `NoIrqSave` replacement sits inside a scope that already asserts `arch::irqs_disabled()` (`reschedule_common()`, `place_woken_thread()` under `IrqSave` `m_pi_lock`, `yield_to()`, `deactivate()`, `reactivate()`, and `set_preemption_deadline()`), and `NoIrqSavePolicy::pre_validate()` asserts `arch::irqs_disabled()` in debug builds.
- `PreemptionState::m_counter` is accessed exclusively by the owning thread on its current CPU; cross-CPU writers (`RunQueue::mark_preempt_pending()`) touch **only** `m_pendings` via atomic `fetch_or(relaxed)`, closing the read-modify-write tear of repair item 33.
- `m_on_cpu` acquire/release hand-off (`sched-block-unlocked` invariants `I1`–`I5`) is untouched.

### Failure and overflow paths

- All `64`-bit fast paths in `scheduler_common.hpp` (`to_virtual_time`, `to_real_time`) guard multiplication with `__builtin_mul_overflow` on signed `i64` and fall back to saturating `128`-bit `ffl::Wider<i64>` arithmetic, preserving identical saturation behavior at extreme inputs (`INT64_MIN` / `INT64_MAX`).
- `TimerQueue` device refusal handling (`m_refused` -> `IpiEvent::Timer`) is unchanged.

### Staged rollout (after design review)

1. **Stage 1 (P1)**: Single-point charging in `RunQueueGuard` (`Scheduler::update_runtime()`), `m_idle_thread` discipline exclusion, removal of 6 duplicate `Fair::update_thread()` calls and `Fair::yield_thread()`'s `mark_preempt_pending()`.
2. **Stage 2 (P2)**: Exact rational `to_virtual_time` / `to_real_time` / `weighted_offset` / `weighted_mean_offset` / `time_until_*` without `__divti3`, plus `FairRunQueue::sums()` hoisting and empty-tree fast paths.
3. **Stage 3 (P3)**: `Scheduler` branch cleanup, `is_blocking` propagation, `CpuAffinity::hard_allows()`, `RunQueueGuard<NoIrqSave>`, local `%gs` `IdleThread`, and streamlined `Thread::Current::yield/preempt/reschedule`.
4. **Stage 4 (P4)**: Single-word `PreemptionState` + atomic `m_pendings` (fixing repair item 33), inline `CpuLocal::current_cpu()`, `balance_if_due()` clock-read guard, and `reschedule_mask()` / `send_resched()` fast exits.
5. **Stage 5 (P5)**: Discipline dispatch streamlining per Decision D1 (Option 5A or 5B).
6. **Stage 6 (P6)**: Inline `switch_aspace` equality check, `X86Thread::switch_thread` user-only FS/GS switching (Decision D4), and `TimerQueue::set_preemption_deadline` `now` pass-through + `NoIrqSave` (Decision D3).

Each stage lands as one commit with before/after `step-count`, `icount`, and `code-size` samples recorded in `docs/perf/261225/sched-hotpath.md`.

## Alternatives considered

- **Cached `wmult` reciprocal in `EffectiveProfile` for `to_virtual_time()` (Option 2B vs 2A)**: storing a `64`-bit reciprocal of `weight / MID_WEIGHT` replaces `to_virtual_time()`'s single hardware `divq` with `mulq` + `shrq`, saving ~10–15 cycles on hardware, at the cost of `8` bytes in `EffectiveProfile`, reopening the `no wmult` rule in `kernel-design/references/task.md`, and requiring careful rounding so the `to_real_time()` exact-inverse `static_assert` up to `1` hour (`3.6e12` ns, `~42` bits) still holds at all `32` priorities and arbitrary PI weight sums (where `W` is not drawn from a `32`-entry table, so `recompute_effective_profile()` would still execute a `64`-bit `divq` on every PI boost!). Option 2A already eliminates **all** `__divti3` software divisions (`0` divisions in `to_real_time`, `1` hardware `divq` in `to_virtual_time`) with zero memory overhead, zero PI-path division cost, and exact mathematical inversion. Listed in `Decisions` (D2) in case the user prefers Option 2B.
- **Lazy TLB (`user -> kernel` skipping `CR3` reload)**: switching from a user thread to `m_idle_thread` or a kernel worker without reloading `KERNEL_ASPACE` saves a `CR3` write when the same user process runs next. Rejected because `ProcessDispatcher::finish_dead_transition()` + `~VmAspace()` (`kernel/mm/vm_aspace.cpp:198`) rely on a dead process's page tables being unreferenced by any CPU's `CR3` once its threads have switched out for the last time; lazy TLB would require tracking active `mm` masks and sending teardown TLB shootdowns.
- **Lazy timer reprogramming when the new slice deadline is later than `m_armed_deadline`**: skipping `TickDevice::program_event()` whenever `deadline > m_armed_deadline` avoids an APIC timer write on mid-slice blocking switches, but guarantees an extra spurious timer interrupt before the new thread's slice actually ends and conflicts with tickless idle entry (`docs/perf/261025/pick-cost.md`). Passing `now` + `NoIrqSave` removes the clock read and RFLAGS save/restore with zero spurious interrupts.
- **Lockless `TimerQueue::m_preemption_deadline` slot (Zircon `TimerQueue::PreemptReset()`)**: Zircon writes `preempt_timer_deadline_` without `TimerLock` because it also skips reprogramming for later deadlines; since `ours` reprograms the device for the min across `m_bases` and `m_preemption_deadline`, `earliest_deadline_locked()` must read `m_bases` under `m_lock` anyway. Using `NoIrqSave` keeps `TimerQueue`'s single-lock invariant intact at minimal cost.

## Decisions

| Decision | Options | Recommendation | User's prediction | Decided |
|---|---|---|---|---|
| D1. Discipline dispatch on the hot path (`schedule.hpp`, `scheduler.cpp`) | **5A**: Closed-enum direct dispatch (retire `ustl::Ref<Schedule>` from `SchedulerState`, `-16` B/thread, `0` indirect calls, `Fair` small hooks inlineable, `Deadline` kept in enum); **5B**: Keep `ustl::Ref<Schedule>`, skip empty `Deadline` in `pick_next_thread()` and prune unimplemented/no-op hooks (`SelectTargetCpu`, `OnThreadTick`, etc.) | **5A** if maximizing hot-path speed is primary; **5B** if keeping `ustl::Ref<Schedule>` as an erased facade is still desired | None | 5A (2026-12-25) |
| D2. Real/virtual time conversion & `ffl::Fixed` arithmetic (`ffl`, `scheduler_common.hpp`) | **2A**: Exact rational `(real * MID) / W` inside `to_*_time`; **2B**: Cached reciprocal in `EffectiveProfile`; **2C**: Re-anchor `MID_WEIGHT = Weight{1}`, add `64`-bit `operator/` fast path + `mul_floor`/`mul_ceil`/`div_floor`/`div_ceil` to `ffl::Fixed`, and retire `to_virtual_time` / `to_real_time` | **2C** (eliminates redundant wrapper interfaces, gives `21x` low-priority precision, turns `Virt -> Real` into `1` multiply + `>> 16`, and eliminates all `__divti3`) | None | 2C (2026-12-25, revised from 2A on user review) |
| D3. Cross-subsystem clock pass-through in `TimerQueue::set_preemption_deadline()` | **Yes**: Pass `now` (`m_sched_clock`) through `TimerQueue` -> `TickDevice` -> `ClockEventDevice` and use `NoIrqSave` (`-1` hardware clock read and `-1` `pushfq`/`popfq` per switch); **No**: Keep `TimerQueue` / `ClockEventDevice` signatures untouched | **Yes** | None | Yes (2026-12-25) |
| D4. User-only FS/GS base save/restore in `X86Thread::switch_thread()` | **Yes**: Save FS/GS only when `prev->is_user_thread()` and restore only when `next->is_user_thread()` (`0` MSR/`fsgsbase` ops on kernel thread switches, backed by `thread.cpp:851`); **Conservative**: Always switch FS/GS, only merge the duplicate `FEATURE_HAS_FSGSBASE` check and skip redundant `!FSGSBASE` `rdmsr`s | **Yes** | None | Yes (2026-12-25) |

## Testing and verification

1. **Compile-time & unit tests (test-first before each stage)**:
   - Keep every existing `static_assert` in `scheduler_common.hpp` and add boundary cases (near-`39h` `to_real_time`, `11`-day `to_virtual_time`, negative single-ulp `weighted_mean_offset` eligibility).
   - Add `ktest` cases covering:
     - Idle CPU `RunQueueGuard` acquisition leaves `m_idle_thread->preemption_state().has_preempt_request() == false` (verifies repair item 7 fix).
     - Remote `RunQueue::mark_preempt_pending()` makes `has_preempt_request()` true on the target CPU's running thread and survives concurrent `flush_pending_remote()` / `add_pending()` on that thread (verifies repair item 33 fix).
   - Verify `preemptdeadline.bench` check that `set_preemption_deadline()` requires interrupts disabled (already true in `preemptdeadline.bench:222`).
2. **Full functional & stress verification**:
   - `./ours check` (formatting, `clang-tidy`, `docs`, `comments`, `eyesight`).
   - `./ours test --all` (`dbg` and `rel` boots + all `ktest` suites, including `Charge.*`, `Steal.*`, `Affinity.*`, `Hotplug.*`, `ThreadJoin.*`, `sched.stress`, `mutex.stress`, and user-space process/thread tests exercising ring-3 FS/GS TLS).
3. **Quantitative performance verification (`docs/perf/261225/sched-hotpath.md`)**:
   - After each stage:
     - `SMP=2 ./ours perf step-count` on `ours::task::Thread::Current::yield()` (`100` intervals under `switch.bench`).
     - `./ours perf ab --icount` and wall-clock A/B against baseline on `switch.bench` and `preemptdeadline.bench all csv`.
     - `./ours perf code-size` on `dbg.0` (`vmours`) and `dbg.1` (`vmours.with-tests`) for `yield`, `preempt`, `park`, and `unpark`.
   - What cannot be verified in QEMU TCG: real hardware cycle savings from avoiding `pushfq`/`popfq`, `lock xchg`, `rdmsr`/`wrmsr`, indirect branch mispredictions, and L1i cache pressure; those are tracked via exact instruction counts and `llvm-objdump` verification.

## Open questions

None
