# Tickets

Written by `./ours ticket`; do not edit.

| Ticket | Severity | State | Due | Owner | Module | Title |
|---|---|---|---|---|---|---|
| T-0001 | Low | done | 2027-02-23 | agents/claude/fadcc1d8 | tools/check | The tasks template names Status values the document lint refuses |
| T-0002 | Medium | done | 2027-01-08 | agents/claude/cpp26-refactor | system/lib/eftl | Fix 6 bitrotted eftl host tests and re-enable in //:host_tests |
| T-0003 | Medium | open | 2027-01-08 | - | system/lib/metrics | Fix metrics::MetricArena protected constructor compile error and wire //system/lib/metrics:tests |
| T-0004 | Low | done | 2027-02-23 | agents/claude/425451573994 | docs | kernel-design task.md describes a discipline dispatch that no longer exists |
| T-0005 | Medium | claimed | 2027-01-08 | agents/claude/guard-option-values | kernel/task | FairRunQueue::m_num_queued leaks +1 on every sleep because dequeue_thread skips dec_queued when is_current_thread |
| T-0006 | Low | open | 2027-02-24 | - | kernel/task | Comments still name the removed Scheduler::Balancer::steal_work() (thread.hpp, cpu_local.hpp, steal_test.cpp) |
| T-0007 | Low | open | 2027-02-24 | - | tools/ours | ./ours worktree --help takes --help as a branch name and crashes |
| T-0008 | Low | open | 2027-02-24 | - | tools/ours | debug.py comment pairs the dev images with the wrong kernel binaries |
| T-0009 | Medium | open | 2027-01-09 | - | tools/ours | test_qemu_device.py is always skipped: its paths predate the tools/ours layout |
| T-0010 | Low | open | 2027-02-24 | - | kernel/sync | sync.spinlock.num_held is flagged Monotonic but goes down |
| T-0011 | Low | done | 2027-02-24 | agents/claude/kernel-monitor | kernel | Seven counters are declared and never updated |
| T-0012 | Low | open | 2027-02-25 | - | kernel/commands | The lockup command's comment and the verify skill quote a syntax the shell rejects |
| T-0013 | Medium | open | 2027-01-10 | - | build | gn check fails and 234 headers are unknown to GN |
| T-0014 | Medium | open | 2027-01-10 | - | kernel/task | Nightly: 4 timing ktests and the numa step fail on CI |
| T-0015 | Medium | open | 2027-01-10 | - | tools/ours | A third of kernel sources are in no test scope and run only smoke |
| T-0016 | Low | done | 2027-02-25 | agents/claude/kernel-refactor | kernel/task | Balancer.AWokenThreadTakesAnIdleCpuOfItsNodeBeforeAnother fails on --numa 2: expects one CPU of a node with seven |
| T-0017 | High | done | 2026-12-30 | agents/claude-code/895e2c75 | build | Build, tests and CI require a macOS arm64 host |
| T-0018 | Medium | open | 2027-01-10 | - | kernel | TimerShare.NotStarvedByASlowerTimer is flaky on the Linux CI runner |
| T-0019 | Medium | open | 2027-01-11 | - | tools/ours | A worktree keeps stale submodule copies after taking a newer baseline |
| T-0020 | Low | open | 2027-02-26 | - | tools/ours | ./ours worktree --help raises a traceback |
| T-0021 | Medium | done | 2027-01-12 | agents/cursor/a98c110b | tools/ours | Monitor page draws counters and does not analyse them for optimization |
| T-0022 | Medium | done | 2027-01-13 | agents/claude/sched-balance | kernel/task | A busy CPU never takes a heavy thread: two priority-31 threads share one CPU while a default thread has another to itself |
| T-0023 | Medium | open | 2027-01-13 | - | system/lib/fsio | fsio::list returns only the first 512-byte page of a directory |
| T-0024 | Medium | open | 2027-01-13 | - | system/service/btreefs | btreefs ReadDirents ignores max_bytes, so a small buffer gets InvArgs and loses entries |
| T-0025 | Low | open | 2027-02-28 | - | system/service | The checks of an Open are written out in ioservice, memfs and btreefs |
| T-0026 | Medium | open | 2027-01-13 | - | kernel/task | FairRequest.AThreadAsksForAPeriodUnlessToldOtherwise is flaky: the measured request falls short of a whole one |
| T-0027 | Low | open | 2027-02-28 | - | system/lib/fsio | fsio::write refuses more than one message carries instead of writing part of it |
| T-0028 | Low | done | 2027-02-28 | agents/claude/kernel-monitor | examples/profile | profile typed at the shell by its bare name cannot start its worker |
| T-0029 | Medium | open | 2027-01-13 | - | system/service/btreefs | A full btreefs volume cannot be emptied: truncating a file answers NoSpace |
| T-0030 | Low | open | 2027-02-28 | - | system/service/btreefs | btreefs writes get slower as the volume fills, 17 to 28 ms for 4 KiB on a 2 MiB volume |
| T-0031 | Medium | open | 2027-01-13 | - | system/service/btreefs | btreefs opens a file as a directory and a directory as a file |
| T-0032 | Low | open | 2027-02-28 | - | system/app | There is no command that removes a file |
| T-0033 | Medium | done | 2027-01-13 | agents/claude/24f18bba | tools/ours | The .agents catalogues drift from what they describe |
| T-0034 | Medium | done | 2027-01-13 | agents/claude/24f18bba | tools/ours | A failed nightly run opens no ticket |
| T-0035 | Medium | open | 2027-01-13 | - | kernel | Sleep.SuspendBeforeDeadline fails in the nightly run |
| T-0036 | Low | done | 2027-02-28 | agents/claude/api-docs | tools/ours | A header can change without its docs/api document |
| T-0037 | Low | done | 2027-02-28 | agents/claude/ticket-close | tools/ours | A landed fix leaves its ticket claimed |
| T-0038 | Low | done | 2027-02-28 | agents/claude/task-archive | tools/ours | Finished tasks stay among the active ones |
| T-0039 | Low | done | 2027-02-28 | agents/claude/merge-check | tools/ours | The checks before a merge are done by hand |
| T-0040 | Low | open | 2027-02-28 | - | kernel/mm | A program that runs out of memory is ended by a page fault and cannot be told: VmoOp::Commit is not built |
| T-0041 | Medium | done | 2027-01-13 | agents/claude/fix-T-0041 | tools/ours/emu | A volume-group disk image loses its PV header at the first write to its volume |
| T-0042 | Low | done | 2027-02-28 | agents/claude/kernel-refactor | kernel/mm | Hardly any small object is allocated without the node's lock while programs exchange messages |
| T-0043 | Medium | done | 2027-01-13 | agents/claude/t-0043 | kernel/tests | Two DeadlinePi tests cannot run on one CPU: one fails, one hangs, so the verify profile fails |
| T-0044 | Medium | done | 2027-01-13 | agents/claude/kernel-refactor | kernel/tests | DeadlinePi tests read an owner's inherited profile before the parked waiter has lent it, and fail now and then |
| T-0045 | Low | open | 2027-02-28 | - | system/lib/volume | A striped volume larger than its legs maps past them, into other volumes |
| T-0046 | Low | open | 2027-02-28 | - | tools/ours/tests | The tool tests fail when DISK is set, so a disked ./ours commit does too |
| T-0047 | Low | open | 2027-03-02 | - | examples/profile | profile with no arguments ends at once: starting the worker = BadPath, so the monitor's demo capture fails |
| T-0048 | High | done | 2027-01-03 | agents/claude/event-ring-credit | kernel/lib/event_ring_k | A completion slot is set aside without checking that one is free, so answers are dropped and the caller waits for ever |
| T-0049 | High | done | 2027-01-03 | agents/claude/timer-expiry-dpc | kernel/object | An expiring timer object takes a Mutex in interrupt context and can block the thread it interrupted |
| T-0050 | High | done | 2027-01-03 | agents/claude/ring-slot-reuse | kernel/lib/event_ring_k | Reusing a ring slot resets waiter counts that threads of the old ring still decrement, so a wakeup is lost |
| T-0051 | Medium | done | 2027-01-14 | agents/claude/ring-slot-reuse | kernel/lib/event_ring_k | A sender waiting for space can erase the wakeup meant for it |
| T-0052 | Medium | done | 2027-01-14 | agents/claude/kernel-refactor | kernel/lib/event_ring_k | A rolled-back transfer of a ring leaves the ring delivering handles into the other process |
| T-0053 | Medium | done | 2027-01-14 | agents/claude/kernel-refactor | kernel/kernel/task | Every freed thread runs ~Thread() twice |
| T-0054 | Medium | done | 2027-01-14 | agents/claude/kernel-refactor | kernel/kernel/task | A CPU whose Dpc workers do not stop in time stays online without them |
| T-0055 | Medium | done | 2027-01-14 | agents/claude/kernel-refactor | kernel/mm | Frames in per-CPU caches can leave a waiting allocation asleep with nothing bound to end its wait |
| T-0056 | Medium | done | 2027-01-14 | agents/claude/kernel-refactor | kernel/mm | Draining a per-CPU cache can bring a zone back above Low without waking the waiter |
| T-0057 | Medium | done | 2027-01-14 | agents/antigravity/54e8bc40 | kernel/arch/x86 | InvariantTsc is never set, so the TSC clock source is never enrolled |
| T-0058 | Medium | open | 2027-01-14 | - | kernel/lib/libc | In the kernel, a pure virtual call returns instead of stopping |
| T-0059 | Medium | open | 2027-01-14 | - | kernel/arch/x86/phys | A firmware memory map that already reserves the VGA hole panics the boot |
| T-0060 | Low | open | 2027-03-01 | - | kernel/lib/gktl | Counter::max_across_all_cpus() and min_across_all_cpus() answer 0 or 1 |
| T-0061 | Low | open | 2027-03-01 | - | kernel/mm | Filling a 2 MiB block leaves old shared-zero-page mappings in place |
| T-0062 | Medium | done | 2027-01-14 | agents/claude/kernel-refactor | kernel/tests | A failed check returns while a live thread still reads the test's stack frame |
| T-0063 | Medium | done | 2027-01-14 | agents/claude/kernel-refactor | kernel/tests | A failed check leaves the shell thread pinned, or a scheduler knob changed, for every later test |
| T-0064 | Low | done | 2027-03-01 | agents/claude/syscall-publish | kernel/lib/syscall | Every creating system call writes out by hand how a new handle reaches the program |
| T-0065 | Low | done | 2027-03-01 | agents/claude/kernel-refactor | kernel/kernel/task | DpcRunner::cancel() answers NotFound for a running Dpc where its header promises BadState |
| T-0066 | Low | open | 2027-03-01 | - | tools/ours | Two ktest runs of one worktree at the same time share the boot image directory, and one may not boot |
| T-0067 | High | done | 2027-01-03 | agents/claude/kernel-refactor | kernel/lib/heap | [Refactor 01/14] Separate operator new/kmalloc from sleeping vmalloc and restore MemCache lockless fast path |
| T-0068 | High | done | 2027-01-03 | agents/claude/kernel-refactor | system/lib/ustl | [Refactor 02/14] Give ustl::Vec and ktl::Allocator raw-storage RAII element lifetimes and Gaf-aware fallible growth |
| T-0069 | High | done | 2027-01-03 | agents/claude/kernel-refactor | kernel/lib/ktest | [Refactor 03/14] Add RAII thread/environment guards, cross-thread failure accounting, and per-run KTEST_F lifetimes |
| T-0070 | High | done | 2027-01-03 | agents/claude/kernel-refactor | kernel/kernel/task | [Refactor 04/14] Move thread exit handoff off dying stack, restore Dpc::State::Running/cancel_sync, and make hotplug transactional |
| T-0071 | High | done | 2027-01-03 | agents/claude/kernel-refactor | kernel/kernel/task | [Refactor 05/14] Split per-CPU reschedule pending from PreemptionState and encapsulate WaitQueue batch wakeups |
| T-0072 | High | done | 2027-01-03 | agents/claude/kernel-refactor | kernel/kernel/task | [Refactor 06/14] Retire BOOT_THREAD onto guarded Idle/0 stack, decouple Thread from object, and wire PI exit teardown |
| T-0073 | High | done | 2027-01-03 | agents/claude/kernel-refactor | kernel/mm | [Refactor 07/14] Enforce VMO CachePolicy in VmMapping, split/trim partial unmap(), and stage map_vmo() via Publishing state |
| T-0074 | High | done | 2027-01-03 | agents/claude/kernel-refactor | kernel/mm | [Refactor 08/14] Unify FramePcpuCache and PmZone free-frame watermarks and remove upward MemoryReclaimer call |
| T-0075 | High | done | 2027-01-03 | agents/claude/kernel-refactor | kernel/object | [Refactor 09/14] Make KernelHandle counted, check badge revocation under Dispatcher lock, and decouple DispatcherKind from ObjectType |
| T-0076 | High | done | 2027-01-03 | agents/claude/kernel-refactor | kernel/object | [Refactor 10/14] Absorb EventBroker into EventRingDispatcher with RAII slot reservations and two-phase handle delegation |
| T-0077 | Medium | done | 2027-01-14 | agents/claude/kernel-refactor | kernel/arch/x86 | [Refactor 11/14] Build early CpuTopology before SRAT, add typed CPU_LOCAL_OBJECT constructors, fix InitHook UB, and unmap boot/init RWX |
| T-0078 | Medium | done | 2027-01-14 | agents/claude/kernel-refactor | kernel/kernel/time | [Refactor 12/14] Replace userabi HPET mapping with hardware-agnostic VdsoTimePage, single SteadyClock anchor, and atomic ClockEventDevice callbacks |
| T-0079 | Medium | done | 2027-01-14 | agents/antigravity/54e8bc40 | kernel/mm | [Refactor 13/14] Support COW clones over PageSource roots, preserve source-dirty frame identity, and reclaim empty user page tables |
| T-0080 | Medium | done | 2027-01-14 | agents/antigravity/54e8bc40 | kernel/platform | [Refactor 14/14] Unify Handoff::uart console driver, make logz4 ring preemption/panic-safe, isolate x86 headers, and support sparse HIrqNum |
| T-0081 | Low | open | 2027-03-01 | - | kernel/object | Reading the maps of a process with over 43,690 mappings answers NoMemory |
| T-0082 | Medium | open | 2027-01-15 | - | kernel/task | Count CPU time in user mode and in kernel mode per CPU (cpu.user_ns, cpu.kernel_ns) for the monitor's classic tab |
| T-0083 | Medium | open | 2027-01-15 | - | kernel/task | Count thread wake-ups and the wait from wake-up to first run (schedule.wakes, schedule.wake_ns) |
| T-0084 | Medium | open | 2027-01-15 | - | kernel/arch/x86/mm | Split the page fault count into minor and major (mem.page_faults.minor, mem.page_faults.major) |
| T-0085 | Medium | open | 2027-01-15 | - | system/lib/block-server | Count block requests, bytes and busy time (block.read_ops, block.write_ops, block.read_bytes, block.write_bytes, block.io_ns) |
| T-0086 | Medium | open | 2027-01-14 | - | tools/ours/test | The kernel-ubsan profile never runs the kernel tests: it looks for the kernel of another toolchain |
| T-0087 | Low | open | 2027-03-01 | - | kernel/tests | An early return leaves threads behind in 17 more kernel test files, and one in the heap test panics |
| T-0088 | Low | open | 2027-03-01 | - | kernel/tests | Two kernel tests fail whenever they run a second time in one boot |
| T-0089 | Medium | open | 2027-01-14 | - | kernel/tests | The build with allocation failures on does not compile, and two of its tests fail |
| T-0090 | Medium | done | 2027-01-14 | agents/claude/kernel-refactor | kernel-sync | the count of spin locks held is read from a CPU the thread has left |
| T-0091 | Low | done | 2027-03-02 | agents/claude/guard-option-values | system/lib/lockdep | Guard options are values: Guard guard{lock, IrqSave} |
| T-0092 | Low | done | 2027-03-02 | agents/claude/guard-option-values | kernel | Guards that protect nothing or repeat the enclosing one |
| T-0093 | Low | done | 2027-03-02 | agents/claude/guard-option-values | kernel | One Guard for every lock: RunQueueGuard and ZoneGuard go |
| T-0094 | Low | done | 2027-03-02 | agents/claude/guard-option-values | system/lib/lockdep | lockdep holds a lock that declares no policy with an unsafe default |
| T-0095 | Low | done | 2027-03-02 | agents/claude/guard-option-values | system/lib/lockdep | A lock's class is named by a value, not by a call |
| T-0096 | Low | done | 2027-03-02 | agents/claude/guard-option-values | kernel/task | A PI lock guard repeats the state its caller has saved already |
| T-0097 | Low | open | 2027-03-02 | - | tools/ours/monitor | The monitor finds no NODES symbol in the dbg image, so it reads no runtime structures |
| T-0098 | Low | done | 2027-03-02 | agents/claude/guard-option-values | kernel/sync | Every lock writes out how the CPU's state is saved around it |
| T-0099 | Low | done | 2027-03-02 | agents/claude/guard-option-values | kernel/task | next_in_pi_chain() is declared in a header that only its own .cpp needs |
| T-0100 | Low | done | 2027-03-02 | agents/claude/guard-option-values | kernel/task | Four more helpers of OwnedWaitQueue are in its header for its own .cpp |
| T-0101 | Low | open | 2027-03-03 | - | tools/ours/emu | The debugger check calls a thread that is just parking stuck: Parked with no wait queue |
| T-0102 | Low | done | 2027-03-03 | agents/claude/guard-option-values | system/lib/lockdep | Taking a lock without a Guard goes through lock().lock() |
| T-0103 | Low | done | 2027-03-03 | agents/claude/cpp26-refactor | system/lib/ustl | Write the std names and using in place of ustl's aliases and typedef |
| T-0104 | Low | done | 2027-03-03 | agents/claude/on-cpu-question | kernel/task | is_idle_thread() reads m_flags without the lock while join() and detach() write the same word |
| T-0105 | Low | done | 2027-03-03 | agents/claude/guard-option-values | kernel/task | Every thread carries the Dpc that frees a detached one, and a thread can end without exit() |
| T-0106 | Low | done | 2027-03-02 | agents/claude/cpp26-refactor | kernel | Write operator== alone, without the operator!= that negates it |
| T-0107 | Low | done | 2027-03-02 | agents/claude/cpp26-refactor | system/lib/ustl | Write type traits with requires, concepts and static_assert(false) |
| T-0108 | Low | done | 2027-03-02 | agents/claude/cpp26-refactor | system/lib/ustl | Search and index packs instead of recursing over them |
| T-0109 | Low | done | 2027-03-02 | agents/claude/kernel-refactor | kernel/tests | PiPropagate.TheOwnerRunningOnAnotherCpuIsPlacedAgain panics when its thread shares the runner's CPU |
| T-0110 | Low | done | 2027-03-02 | agents/claude/cpp26-refactor | kernel/object | Dispatch on a dispatcher's kind with template for |
| T-0111 | Low | open | 2027-03-02 | - | kernel/object | A dispatcher's on_zero_handles() with a wrong parameter list is skipped without a diagnostic |
| T-0112 | Low | done | 2027-03-02 | agents/claude/cpp26-refactor | system/lib/eftl | Replace CRTP that only reaches *this with an explicit object parameter |
| T-0113 | Medium | open | 2027-01-15 | - | benches/kernel/ipc | ipc.bench stops at a checksum mismatch on 16-batch-rtt |
| T-0114 | Low | done | 2027-03-02 | agents/claude/cpp26-refactor | system/lib/ustl | Delete copies in the class, with the reason, instead of through a macro |
| T-0115 | Low | open | 2027-03-02 | - | system/lib/lockdep | lockdep still uses the USTL_NOCOPYABLE macros, which keeps their header |
| T-0116 | Low | done | 2027-03-02 | agents/claude/cpp26-refactor | system/lib/ustl | Write a member function once for const and non-const when its body does something |
| T-0117 | Medium | done | 2027-01-15 | agents/claude/thread-exit-wait | kernel/task | The context switch wakes the joiner of an exited thread; whoever frees a thread should wait for on_cpu instead |
| T-0118 | Low | done | 2027-03-02 | agents/claude/cpp26-refactor | kernel/lib/gktl | gktl/batch.hpp is used by nobody and does not compile |
| T-0119 | High | done | 2027-01-04 | agents/antigravity/54e8bc40 | kernel/kernel/task | [Review Fix 1/3] Fix IRQ-off preemption in preempt_if_due/IpiService/PmZone, hotplug wait deadlock, Dpc queue race, and multi-zone PMM drain |
| T-0120 | High | done | 2027-01-04 | agents/antigravity/54e8bc40 | kernel/object | [Review Fix 2/3] Fix EventRing commit TOCTOU rights escalation and stale receiver, malformed chain tail execution, InterruptDispatcher NeedAck, and ThreadDispatcher::current UB |
| T-0121 | High | done | 2027-01-04 | agents/antigravity/54e8bc40 | kernel/lib/ktest | [Review Fix 3/3] Fix ActiveTest unpublish NULL deref, Vec overflow/launder/Hints, VMM Publishing exposure, and CpuLocal::Object::read UB |
| T-0122 | Low | done | 2027-03-02 | agents/antigravity/54e8bc40 | kernel/lib | [V2-01/12] Delete broken gktl/dyn.hpp and ktl/xarray, unify container_of, and clean bare bool APIs and dead helpers |
| T-0123 | Medium | done | 2027-01-15 | agents/antigravity/54e8bc40 | kernel | [V2-02/12] Enforce compile-time RAII guard, RCU proof-token, Box::make, TSA, and no_destroy safety rails across kernel/ |
| T-0124 | High | open | 2027-01-04 | - | kernel/time | [V2-03/12] Fix broken SeqLock protocols in VdsoTimeState, Clock, and logz4::ring, and fix HpetClockSource NMI deadlock |
| T-0125 | High | open | 2027-01-04 | - | kernel/sync | [V2-04/12] Fix RwLock last-reader acquire barrier, CpuAffinity pointer race, Timer callback SBO UAF, and ustl Arc/Rc/Weak UAF |
| T-0126 | Medium | open | 2027-01-15 | - | kernel/task | [V2-05/12] Fix DPC hotplug stranding, inverted IRQ/preempt guard order, IdlePowerThread timeout drain, and Line::finalize_oneshot |
| T-0127 | High | open | 2027-01-04 | - | kernel/arch/x86/mm | [V2-06/12] Fix missing paging-structure cache invalidation on empty-PT reclamation and deepen PageTable FlushPlan seam |
| T-0128 | High | open | 2027-01-04 | - | kernel/mm | [V2-07/12] Fix PageSource unidirectional COW clone isolation break and concurrent cow_page memcpy race |
| T-0129 | High | open | 2027-01-04 | - | kernel/mm | [V2-08/12] Fix MemCache preempt-off CanBlock and missing offline hook, may_block_here preemption check, PmZone IRQ-off relieve, and O(1) SlabHandle::return_freelist |
| T-0130 | High | open | 2027-01-04 | - | kernel/object | [V2-09/12] Close badged capability revocation escape on derived handles and fix ProcessDispatcher::start arg1 early publication |
| T-0131 | High | open | 2027-01-04 | - | kernel/object | [V2-10/12] Fix EventRing SQ TOCTOU/shared-RAM UB, blocking retry overrun, Outcome::Again livelock, uandle_revoke loss, and InlinePayload padding proofs |
| T-0132 | Medium | open | 2027-01-15 | - | system/lib/ustl | [V2-11/12] Recover register returns on ustl::Result/Option and handles (P0848 + trivial_abi) and cut unwind::EvalState IRQ stack from ~5 KiB to <400 B |
| T-0133 | Medium | open | 2027-01-15 | - | kernel/phys | [V2-12/12] Fix start_lifetime_as raw-memory UB sweep, seal BootMem before arch_handoff, close ADR-L1 leaks, and extract host :core seams |
| T-0134 | Medium | done | 2027-01-15 | agents/antigravity/54e8bc40 | kernel/sync | Replace IrqRcu with unified non-IRQ-disabling Per-CPU Epoch-Counter Rcu and decouple x86 PageTable walk guard |
| T-0135 | Medium | done | 2027-01-15 | agents/antigravity/54e8bc40 | tools/ours/monitor | test_monitor_dwarf.py fails on develop: dwarf_fallback reports DWARF layout incomplete (Thread/ChainLock/WaiterState) |
| T-0136 | Medium | done | 2027-01-16 | agents/antigravity/2eed1b20 | kernel/task | Decouple WaitQueueCore/OwnedWaitQueue/PiGraph and deepen OwnedWaitQueue transaction API |
| T-0137 | Low | done | 2027-03-03 | agents/antigravity/owq-api | kernel/task | Replace OwnedWaitQueue::park_with/wake_with callbacks with direct two-phase API |
| T-0138 | Low | done | 2027-03-03 | agents/antigravity/waiter-state | kernel/task | Extract Thread PI edge state out of WaiterState into PiNodeState and drop dead WaiterState::m_canary |
| T-0139 | Low | done | 2027-03-03 | agents/antigravity/simplify-wq | kernel/task | Restore Thread::State::Sleeping, fold PiGraph back into OwnedWaitQueue/WaitQueueBase, and remove redundant PI/sleep state from WaiterState |
| T-0140 | Low | done | 2027-03-03 | agents/antigravity/drop-owq-effective | kernel/task | Remove redundant EffectiveProfile m_effective from OwnedWaitQueue |
| T-0141 | Low | done | 2027-03-03 | agents/antigravity/park-tx | kernel/task | Promote WaitQueueBase::park to public WaitQueueBase::park_transaction and drop using WaitQueueBase::park from OwnedWaitQueue |
| T-0142 | Medium | done | 2027-01-16 | agents/antigravity/sched-discipline | kernel/task | Introduce ours::task::sched::Discipline, thread-only CBS PI (Option A), and remove Scheduler::Pi |
| T-0143 | Medium | done | 2027-01-16 | agents/antigravity/sched-discipline | kernel/task | Move scheduler internals (ISchedule, FairScheduler, DeadlineScheduler, queue options) into ours::task::sched |
| T-0144 | Medium | claimed | 2027-01-16 | agents/antigravity/sched-discipline | kernel/task | Retire ISchedule, split per-CPU FairRunQueue/DeadlineRunQueue data from global 15-method sched::Discipline |
