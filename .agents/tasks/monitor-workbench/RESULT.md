# monitor-workbench: live kernel runtime inspection, derived bandwidth analytics, on-demand flame graphs, and the React page

**Date**: 2026-12-29

## Delivered

On `feat/monitor-page` (`T-0021`), not merged, in three commits: the kernel's counters `5433b4319`, `profile` `0d76c4406`, and the monitor, with this file. Everything but the first item leaves `kernel/` alone:

- **Kernel counters (2026-12-30)**: the page had no figure for system calls, context switches,
  interrupts, page faults, lock waits, messages or TLB shootdowns, and four allocator counters
  that always read zero (`T-0011`). Each is one `gktl::Counter` added to at the event, with no new
  state, lock or lifetime.

  | Counter | Adds at |
  |---|---|
  | `syscall.calls`, `irq.interrupts`, `mem.page_faults`, `schedule.context_switches` | the dispatcher, the vector dispatch, the fault handler's entry, the switch (this one replaces `Scheduler::m_num_switches`) |
  | `mem.object_cache.{allocate,free}.{fast,slow}_path` | `MemCache::allocate()`, `MemCache::free()` |
  | `mem.tlb.shootdowns`, `mem.tlb.shootdown_ns` | each flush asked of a set of CPUs, until the last has answered |
  | `sync.{mutex,rwlock}.contended`, `sync.{mutex,rwlock}.wait_ns` | the end of an acquire that did not get its lock at once |
  | `channel.messages`, `channel.bytes`, `port.packets` | a message or packet put on its queue |

  `gen_ids.py` did not read `GKTL_COUNTER_DEFINE_EX`, the form with a unit, so the four counters in
  nanoseconds and bytes had no enumerator in user space; it does now. `总调度速率` was the sum of
  four counters of which two never move; it is now switches plus passes that kept the thread, and
  the share of preemptions, worked out from one of the two, is gone.

- **B1 Live Kernel Runtime Inspector**:
  - `tools/ours/monitor/runtime.py`: zero-intrusion QMP `memsave` reader decoding per-CPU `Scheduler`, `FairScheduler`, `DeadlineScheduler`, current `Thread` (runnable/queued counts, load/weight, lock holders `rqlock`/`resource_lock`/`pi_lock`, kernel stack bounds/usage, structural alarms), and `PmNode`/`PmZone` capacity + `min`/`low`/`high` watermarks using `llvm-nm` + DWARF layouts.
  - `tools/ours/monitor/dwarf_fallback.py`: pure-Python ELF64 + DWARF v2-v5 struct/enum parser removing external `dwarfdump` dependency (~308 ms on 43 MiB `vmours`, exact field equality with `dwarfdump`).
  - `tools/ours/monitor/runtime_consistency.py`: lockless-read consistency retry logic (zero overhead on healthy snapshots; bounded retry on `curr_mismatch`, thread alarms, bad stack canary, or zone frame anomalies).
- **Derived Bandwidth & System Efficiency Analytics**:
  - `tools/ours/monitor/catalogue.py` & `tools/ours/monitor/serve.py`: added `RateSum` metric class, rolling aggregate `PmZone` `(used, free, present)` history, `snapshot["analytics"]` (`memory` allocation/remote/signed-net KiB/s bandwidth + NUMA local hit % + physical MiB/%; `scheduler` total reschedules/s, IPI/s, steal overhead/hit %, avg steal latency ns, avg halt residency ms; `timers` run/program rate, reprogram ratio, hold overhead %; `objects` churn rate + live process/thread/VMO/VMA counts), and 7 derived Metrics Explorer charts (`schema: 1` preserved).
  - `tools/ours/monitor/analysis.py`: added 6 findings (`error.thread_alarm`, `error.zone_below_min`, `saturation.zone_below_low`, `saturation.runqueue_backlog`, `saturation.steal_overhead_high`, `saturation.numa_remote_heavy`).
- **B2 On-Demand Sampling Flame Graph**:
  - `examples/profile/profile.cpp`: extended user-space `profile` with `--seconds`, `--targets`, `--period-us`, `--exec <program> [args...]`, `RECORDS_PER_CPU = 512`, `PROF_BEGIN`/`PROF_END` framing, and `EventRing` (`event_ring_enter`) 25 ms timed wait slices while preserving zero-arg `check_profile()` boot verification.
  - `tools/ours/monitor/profiler.py`, `tools/ours/monitor/serve.py`, `tools/ours/monitor/run.py`: single-flight capture manager over `<console>.lock` FIFO, serial log scanning, `.folded`/raw dump import, `prof-fold` symbolization, 10-capture history, `subsystem_breakdown`, `active_compute_pct`, `meta.drop_rate_pct`, and `/profile` HTTP endpoints.
- **The page in React (2026-12-30)**, in place of the Vue page, which nothing of it follows:
  - `tools/ours/monitor/web/` (sources) and `dist/` (built, checked in); what each tab answers is in DESIGN.md.
  - Plain words for all 63 counters, every metric and seven parts of the kernel (`explain.py`, `health.py`).
  - `/run` and `programs.py`: 系统调用测试 (`syscall_contract`), 纯计算 (`profile --worker`), 计数器自检 (`counters_checks`), run again and again for 5, 10 or 30 seconds, shaded on the timeline, with the numbers before and during.
  - Flame graph: programs by name instead of `pid N;tid M`, found by the build ID in the dump; runs of one program and its threads add up; callers of user code are coloured as user code.
- **Findings (2026-12-30)**: three new ones (`saturation.lock_wait`, `saturation.object_cache_slow`, `saturation.tlb_shootdown`); `saturation.idle_steal` needs threads waiting on another CPU, and a cost skew needs a CPU that spends 10 ms a second on it. Before, an idle machine always had findings.
- **`profile` from the shell (2026-12-30)**: without `--exec` it started its worker from `argv[0]`, which the shell passes as typed, and ended with `starting the worker = BadPath`. It resolves the name first, as `--exec` did (`T-0028`).
- **Tests**:
  - `tools/ours/tests/test_monitor.py` (70 tests), `tools/ours/tests/test_monitor_consistency.py` (20 tests), `tools/ours/tests/test_monitor_dwarf.py` (11 tests), `tools/ours/tests/test_monitor_page.py` (39 tests), `npm test` in `tools/ours/monitor/web` (25 tests).

## Verification

- **Kernel counters (2026-12-30, `out/kmon`)**: `ActivityCounter` 12/12 (the 8 new ones failed first);
  `./ours test`: dbg and rel boots, 242 host tests, 284 kernel tests, debugger; `./ours check`: all
  five; monitor tests 103/103, `test_gen_ids.py` 21/21. Eight runs of `syscall_contract` on a fresh
  boot: 2016 system calls, 8 processes made and destroyed, 1432 kernel objects allocated and 1432
  freed. Cost on the dbg image under QEMU's CPU emulation, two boots a side, medians of
  `slab.bench`: a 64-byte pair 374 to 422 ns (+13%), 1 KiB burst no change, four CPUs +6%, freed on
  another CPU +18%. Not measured: any real CPU, or the rel image.
- **Python unit tests**: 101/101 passed (`test_monitor.py` 70/70, `test_monitor_consistency.py` 20/20, `test_monitor_dwarf.py` 11/11).
- **C++ formatting, lint, and build**:
  - `./ours fmt cpp --check examples/profile/profile.cpp`: clean.
  - `prebuilt/clang/llvm-23/bin/clang-tidy -p out/bringup.x86 examples/profile/profile.cpp`: 0 diagnostics.
  - `ninja -C out/bringup.x86 kernel.dev.obi`: clean build.
  - Fresh QEMU boot (`monitor-page`): confirmed `shell: profile checks passed`, QMP runtime readout (`4/4` CPUs, `Node 0` `Dma`/`Dma32` zones `ok`, ~19 ms/sample), and real derived analytics (`used_mib=9.36`, `free_mib=484.85`, `avg_halt_residency_ms=949-1100`, `reprogram_ratio=1.0-1.1x`).
- **Live on-demand profiling**:
  - Passive watch (`--seconds 3`): `state="ready"`, `error=None`, 2048 symbolized samples.
  - Targeted workload (`--exec syscall_contract --seconds 5`): `state="ready"`, `error=None`, 93 symbolized samples across 12 stacks (`syscall_contract: passed (7 cases)`), generating a live `+487..561 KiB/s` memory allocation bandwidth spike and `-450 KiB/s` reclaim dip on the oscilloscope.
- **The React page (2026-12-30, `kmon` from `out/kmon`)**: `npm test` 25/25; all 711 tool tests; `./ours check`: all five; `./ours test`: rel boot, 242 host tests (dbg image and kernel tests unchanged since they passed).
  In a browser, all four tabs: 1360 wide in light and dark, 390 wide in light, no horizontal overflow. 系统调用测试 for 10 s: 0 to about 10,600 system calls a second, 505 runs, and `saturation.object_cache_slow` raised (13% to 24% of allocations take the fast path). 演示: 434 samples, `spin_inner` first. Not checked: a machine with more than 8 CPUs, opening a file, a screen reader, any browser but Chromium.
- **Against a load (2026-12-30)**: with the six programs of `.agents/tasks/userland-workloads` running, the page's rates added up over time to the counts read directly, and messages and page faults were what the programs' code foretells; the figures are in that task's `RESULT.md`.

## Deviations from the design

- **Pure-Python DWARF parser (`dwarf_fallback.py`)**: added alongside `dwarfdump` because `prebuilt/clang/llvm-23/bin/` does not ship `llvm-dwarfdump`; runs ~2.1x faster (~308 ms vs ~654 ms) and removes host tool portability risk.
- **Timed wait via `EventRing`**: `PLAN.md` originally anticipated `object_wait_one` / `port_wait` with a finite deadline in `examples/profile/profile.cpp`; both return `Status::NotSupported` for finite non-zero deadlines in `ours` user space (`kernel/lib/syscall/src/object.cpp:25`, `kernel/object/port_dispatcher.cpp:126`), so `wait_sampling_window` uses `ours::event_ring_enter(..., Wait, slice_deadline, ...)` in 25 ms slices instead.
- **React and Vite**: the first design had no build and a Vue page with three presets and four overview layouts. The user chose React with Vite, then a new page over moving the old one.

## Found along the way

- **`FairRunQueue::m_num_queued` leak (`T-0005`)**: live QMP inspection observed `m_num_queued` drifting into the thousands on idle CPUs while `Scheduler::m_num_runnable` remained `0`; `saturation.runqueue_backlog` uses authoritative `runnable >= 2` instead of `fair_queued`.
- **Kernel thread identification & uniform-machine NUMA affinity**: `Idle/0..3` hold a non-zero `m_aspace` pointer (distinguished via `m_user_thread == 0`), and non-NUMA machines populate `PmNode::m_work_cpus` while leaving `m_hard_affinity == 0`.
- **One run of a small program is too short to profile**: `syscall_contract` lasts about 25 ms, so a capture of it has about 100 samples of which 5 are not idle, and the page says that this is too few. Programs that work for seconds are what `.agents/tasks/userland-workloads` is for.
- **Lockless QMP torn reads**: identified four non-atomic multi-field write windows in kernel wait-queue/scheduler/zone code (`wait_queue_base.cpp`, `scheduler_profiles.hpp`, `scheduler.cpp`, `pm_zone.cpp`) and mitigated them host-side in `runtime_consistency.py` without touching kernel code.

## Not done

- **Merging**: the baseline has moved the scheduler's own operations to `Scheduler::Impl` in `kernel/kernel/task/scheduler_impl.hpp` since this branch left it, `num_kept()` among them; `num_switches()` goes there beside it when the two meet.
- **Counters that never move**: `schedule.idle_past`, `schedule.preempt_past` and `thread.suspend` (`T-0011`).
- **What the page points at**: almost every small object is allocated under the node's lock while programs exchange messages (`T-0042`).
- **Archiving**: this directory and `monitor-analysis` move to `.agents/tasks/archive/` once the branch is merged.
