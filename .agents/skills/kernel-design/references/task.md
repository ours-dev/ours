# Task, scheduling, locking, IRQ, time, and hotplug ADRs

Settled architectural decisions for `ours::task`, `ours::sync`, `ours::irq`,
`ours::time`, CPU hotplug, idle, and profiling. Global lock hierarchy and
context rules live in [contexts-and-locking.md](contexts-and-locking.md).

## ADR-T1: Global `sched::Discipline` policy and per-CPU run queues (2026-12-25, updated 2027-01-02)

- **Decision:** Linux `sched_class` + `rq->cfs/dl` split: per-CPU root
  `Scheduler` owns `m_rqlock`, monotonic queue clock, running/idle slots,
  `SchedDomain` topology, two-lock migration transport (`sched::Puller`), and
  plain per-CPU run-queue data (`sched::FairRunQueue`,
  `sched::DeadlineRunQueue`); global immutable `ours::task::sched::Discipline`
  singletons (`FairDiscipline`, `DeadlineDiscipline`, accessed via
  `Discipline::of(DisciplineKind)`) own all discipline scheduling, balancing,
  placement, and PI policy. `ISchedule` is retired; scheduler internals live in
  `ours::task::sched`.
- **Locking invariant:** Every queue mutation runs under outer `Scheduler`'s
  `m_rqlock`; `sched::Discipline` methods hold no mutable state and never
  acquire locks or send IPIs.
- **Ranking & balancing:** `DISCIPLINES_BY_RANK` orders `Deadline` over
  `Normal`. Cross-CPU migration requires a load gap of at least `1.25x` the
  moved thread's weight (`PullBudget::fits_the_gap()`). Woken threads prefer
  their previous CPU (if idle), then closest idle tier, then fewest threads
  (cross-NUMA only for >= 2 fewer), rather than crowding the waker's CPU.
- **Deadline discipline:** Zircon-style non-throttling CBS/EDF using
  `ffl::Fixed` numerics (`SchedWeight` / `Utilization`), conserving dynamic CBS
  lag and urgent `finish_time` at `Thread` PI sinks across
  `Normal <-> Deadline` transitions. Pure CBS arithmetic lives in host-testable
  `sched/deadline_cbs.hpp`; `OwnedWaitQueue` carries only static
  `InheritedProfile` (no `m_dynamic_deadline`), and root `Scheduler` exposes
  four non-template thread-only PI methods (`thread_base_profile_changed`,
  `upstream_thread_base_profile_changed`, `pi_edge_joined`, `pi_edge_split`)
  with zero discipline arithmetic.
- **Fair/EEVDF protection:** `fair.cpp`/`fair.hpp` is user-owned (Hands Off).
  Slice period is `8 ms` (`scheduling_period()`). A contended lock owner's lag
  debt is set aside while inheriting weight (`FairDiscipline::take_owed()` /
  `collect_debt()`).
- **Designs:** `.agents/tasks/sched-discipline/DESIGN.md`,
  `docs/design/261225/ischedule.md` (superseded),
  `docs/design/261225/deadline-pi.md`.

## ADR-T2: Per-object locking, `ChainLockTransaction`, and `on_cpu` switch (2026-12-15..25)

- **No global thread lock:** `Thread` has `m_pi_lock` (PI/state/wakeups, nests
  outside `m_rqlock`) and `m_resource_lock` (thread resources, never on
  scheduler paths). `WaitQueueBase::m_lock` and `Thread::m_pi_lock` are both
  `ChainLock`s.
- **Transaction invariant:** Every chain-lock acquisition runs inside the
  CPU's non-nesting `kconcurrent::ChainLockTransaction` (`until_done()` owns
  retries; plain `Guard` is a single-lock non-backing-off transaction). **No
  transaction crosses a context switch** (`reschedule_common()` asserts none).
- **PI chain order (departure from Zircon, 2026-12-16):** Acquire parking
  thread `m_pi_lock` before `WaitQueueBase::m_lock` (matching chain-walk
  direction). Old-owner replacement walks use `Waiting::Never` so they never
  deadlock against unyielding plain-queue endpoints.
- **Switch hand-off (Linux `p->on_cpu`, 2026-12-23):** Context switch holds
  `m_rqlock` alone and carries **no** PI lock. `Thread::on_cpu` (cleared after
  `m_rqlock` drops) keeps a thread's stack exclusive to one CPU; wakes,
  migrations, and reapers wait for `on_cpu` outside locks. Chosen over Zircon's
  ChainLock hand-off to avoid PI-lock overhead and order inversion on every
  preemption.
- **Wait-queue ordering & PI propagation:**
  - Effective weight is additive (`base + inherited`); each waiter records its
    exact `pi_contribution()` so edge removal stays consistent.
  - Wait queues order waiters by discipline-neutral `QueueKey` (park time +
    bounded virtual period at effective weight) and re-key on weight changes.
  - `Mutex` participates in PI via `OwnedWaitQueue` (`~Mutex()` waits for the
    queue lock to clear after fast-path hand-off). `RwLock` hands ownership to
    a woken writer before wake and wakes *all* waiting readers on writer
    release (departing from Zircon's `BrwLockPi`).
  - Timeout handlers use `Timer::trylock_or_cancel()` so cancellation under
    IRQ-off never spins behind an unbounded PI chain walk.
- **Design:** `docs/design/261222/chain-lock-transaction.md`.

## ADR-T3: Thread lifetime, reaping, and task/object decoupling (2026-10-10..2027-01-02)

- **Ownership model:** Kernel `Thread::spawn()` returns raw `Thread *` with
  exactly one reaper: the single joiner (`Flags::Joined`) or a stack-embedded
  DPC when Detached. An RAII `JoinHandle` / `UnstartedThread` typestate was
  tried and reverted (2026-10-10): ownership ergonomics belong in userspace
  thread libraries built over thread handles.
- **Teardown & `on_cpu` quiescence (2027-01-01):** Exiting threads transition
  `Dying` (rejecting new owned queues, disowning existing ones) -> `Dead`,
  signal joiner or queue the self-freeing DPC from `exit()`, and the reaper
  waits for `on_cpu == false` in `destroy()` so the context switch knows
  nothing of exits or joins. `kill()` starts an unstarted thread so the
  trampoline exits it; `suspend()` ahead of start parks it at entry.
- **Layer decoupling:** `task` never names `kernel/object`; user threads plug
  in via `task::UserThreadCallbacks` (a member of `ThreadDispatcher`, not a
  base).
- **Designs:** `.agents/tasks/thread-join/DESIGN.md`,
  `.agents/tasks/archive/2612/thread-life/DESIGN.md`.

## ADR-T4: Interrupt lines, owned domains, and IRQ-context port delivery (2026-10-04..11-03)

- **Owned line & domain model:** `irq::Line` owns masking, `Held`/`Dying`
  state, and trigger under `L1`; `Domain` owns boxed lines and maps;
  `DomainRegistry` publishes/revokes domains with `IrqRcu` grace periods and
  destroys removed domains outside the writer lock. `HIrqNum`, `VIrqNum`, and
  CPU vectors are distinct scoped types.
- **Handshake contracts:** `ControllerOps` explicitly declares `Eoi` vs
  `AckEoi` and `Masking::Synchronous` for deferred/oneshot lines; invalid
  combinations fail binding. Level `Oneshot` masks before notifying and stays
  masked until owner completion under `L1`; edge interrupts coalesce at the
  interrupt object.
- **Locking & lifetime:** Every dispatch takes `L1` (`IrqSaveAndPreemptDisable`)
  including permanent lines; detach taking `L1` is the callback drain barrier.
  Callbacks never call line control (no order between two `L1`s).
- **Bounded IRQ-to-Port exception (2026-10-04):** Interrupt objects are the
  sole producer allowed to post directly to a `Port` from hard-IRQ context
  (embedded packet, zero alloc, `Port::L3` spinlock -> `Semaphore::post`),
  avoiding per-interrupt DPC latency; all other IRQ producers use a DPC.
- **Design:** `docs/design/261103/irq-redesign.md`.

## ADR-T5: Hybrid tickless timekeeping (2026-10-09..23)

- **Hybrid split:** Linux device abstraction (`ClockSource` with ratings,
  `ClockEventDevice`, `TickDevice`) underneath Zircon's per-CPU `TimerQueue`
  (no timer wheel, hrtimer bases, or softirq).
- **Tickless scheduling:** Once one-shot mode is active (`kernel.time.oneshot`),
  `TimerQueue` is the sole writer of the CPU's timer device and arms the
  scheduler's preemption deadline from the earliest `ISchedule::next_event()`
  (or `INFINITE_TIME` when idle). Passing a deadline requests a reschedule.
- **Storm & failure protection:** After a slow timer callback pass, `TimerQueue`
  holds off non-preemption timers for the pass duration (up to 100 ms). A
  refused tick device falls back synchronously in-place to a `TickBroadcast`
  group (never via a worker thread). TSC is used only when CPUID reports it
  invariant.
- **Design:** `.agents/tasks/high-res-timers/DESIGN.md`.

## ADR-T6: CPU hotplug, idle MWAIT, and profiling (2026-10-02..12-31)

- **CPU hotplug (Zircon sequence):** One ordered sequence (`mp_unplug_cpu_mask`
  style, no Linux cpuhp state machine): stop DPC workers -> idle thread
  transitions Offline -> migrate timers/DPCs. Boot CPU never goes offline.
  Pinned threads must not remain on an offline CPU. Online failures roll back
  prior hooks cleanly. Subsystems plug in via `ours/cpu_hotplug_hook.hpp`
  (`AddressSpace -> Tick -> Timers -> Ipi`) and take `cpu_hotplug_lock`
  outermost so `task` has no upward dependency.
- **Idle:** Per-CPU MWAIT on an isolated cache-line monitor word (`ArchIdle`
  writes the word instead of sending an IPI when target is Waiting), governed
  by exit-latency vs expected idle duration (`< 1/3` rule); HLT fallback when
  MONITOR is absent.
- **Profiling (`kernel/lib/sampler`):** Single system-wide `SamplerDispatcher`
  session with zero overhead when inactive; per-CPU `time::Timer` triggers
  samples. User stacks walk frame pointers (`-mno-omit-leaf-frame-pointer`
  always on in userspace); kernel stacks unwind via `.eh_frame` in timer IRQ
  (departure from Zircon). Split into host-testable `:core` and kernel-only
  `:sampler`.
- **Small concurrent state:** Lifecycle state + plain config written while
  inactive uses one release/acquire state atomic — never duplicate state flags
  or pack unrelated config into an atomic word.
- **Designs:** `.agents/tasks/archive/2610/cpu-hotplug/DESIGN.md`,
  `idle-power/DESIGN.md`, `prof-sampler-object/DESIGN.md`.
