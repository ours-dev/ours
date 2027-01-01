# kernel-cpp-design-review: CORE

Paths are relative to the repository root.
`verified` = I opened the lines and grepped the callers. `judgement` = the harm depends on something I did not prove; the entry says what.
Read-only work: greps and file reads. No build, test or clang-tidy was run, so no sketch below has been compiled.

## Coverage: files read fully / skimmed / not opened

**Read fully**
- `kernel/include/ours/{sync,time,irq,boot}` and `kernel/kernel/{sync,time,irq}`
- `kernel/include/ours/{chrono,dpc,hidden,init,ipi_event,ipi_service,koid,lockdep,node_mask,panic,prelude,result,start}.hpp`
- `kernel/top`, `kernel/commands`, `kernel/driver` (i8253)
- `kernel/lib/{mtl,klockdep,kconcurrent,kshell,counter_export,gktl}`; `kernel/lib/lockup_detector` headers and sources; `kernel/lib/sampler` headers and sources

**Read outside the area, for context**: `kernel/kernel/task/dpc.cpp` (implements `ours/dpc.hpp`), and parts of `preemption_state.cpp`, `owned_wait_queue.cpp`, `wait_queue.cpp`, `wait_queue_base.cpp`, `cpu_hotplug.cpp`, `ipi_service.cpp`, `kernel/platform/pc/debug_console.cpp`, `kernel/lib/userabi/src/userboot.cpp` (vDSO), `kernel/lib/syscall/src/command.cpp`, `kernel/lib/sched_checker/src/checker.cpp`.

**Skimmed**: `kernel/lib/sampler/cli/main.cpp` (a hosted tool, normal std C++).
**Not opened**: sampler tests, `lockup_detector/test`, the gktl tests (one file grepped), BUILD.gn files.

## Shape of the subsystem

- **sync**: `Mutex` and `RwLock` each pack holder and flags in one atomic word and sleep on an `OwnedWaitQueue`; `Event` and `Semaphore` are a value guarded by the queue lock. Each lock header also carries the policy types `Guard` uses.
- **time**: per CPU, `TimerQueue` owns the pending timers and is the only one-shot writer. It asks `TickDevice`, which binds the CPU to one `ClockEventDevice`, directly or through a shared `TickBroadcast` group. `ClockSource` feeds `SteadyClock` and `SystemClock` through anchors.
- **irq**: `DomainRegistry` -> `Domain` -> `Line` -> `Registration`; `mod.cpp` is the facade, lookups run under an IRQ-RCU guard.
- **dpc**: per CPU, one `Queue` per level, each with a worker thread; a `Dpc` is owned by its caller.
- **gktl**: linker-section registries (counters, commands, init hooks) and the console option parser. `kshell` reads COM1 and dispatches into it.
- **sampler / lockup_detector**: one global object each over per-CPU buffers or slots. The data layout is sound; the leftovers are in interface shapes.

## Findings

### CORE-1 [Bug] [Medium] `DpcRunner::cancel()` can unlink a Dpc from another CPU's queue under the wrong lock (latent)
- **Where**: `kernel/kernel/task/dpc.cpp:261-265`, `:92-106`, `:134-149`; hotplug path `:243-252`, called from `kernel/kernel/task/cpu_hotplug.cpp:101`.
- **What**: `cancel()` reads the owner CPU and level with no lock, then locks that queue. `take_over()` moves a Dpc to another CPU's list and rewrites the owner. `Queue::cancel()` rechecks only the state, not that the Dpc is still on this queue.
- **Failing sequence**:
  1. The Dpc is Queued on CPU 2. Thread A in `cancel()` reads owner = CPU 2.
  2. CPU 2 goes offline. CPU 0 moves the Dpc to its own list; the state is still Queued.
  3. A locks CPU 2's queue, sees Queued, and runs `m_list.erase(dpc)`. The node is on CPU 0's list, whose lock A does not hold.
  4. CPU 0 pushes or pops at the same time, and its list is corrupted.
- **Evidence**: verified by reading. The doc (`kernel/include/ours/dpc.hpp:156-159`) forbids only a race with `enqueue()`. `TimerQueue::with_queue_locked()` (`kernel/include/ours/time/timer_queue.hpp`) meets the same move for timers and rechecks after locking. **Latent**: `cancel()` has no caller today.

### CORE-2 [D] [Medium] A Dpc's published state contradicts its lifetime contract
- **Requirement**: an owner must be able to tell when a Dpc's storage and context may be freed.
- **Current state**: `dpc.hpp:31-34` tells the owner to keep it alive while `state() != Idle`; `:145` says enqueue holds "until it has either run or been cancelled"; `:153` promises `BadState` while Running. `do_work()` marks it Idle under the lock, before `invoke()` (`dpc.cpp:184-187`), and its comment says Running is not observable. `mark_running()` (`dpc.hpp:172`) has no caller. `state()` reads a plain field without the queue lock.
- **Harm**: the owner polls `Idle`, or gets `NotFound` from `cancel()`, and frees the context while the callback is still using it. Both answers are what the header calls safe.
- **Constraint**: the one production Dpc (`kernel/kernel/task/thread.cpp:993`) lives on the exiting thread's kernel stack, which its own callback frees, so nothing may touch the Dpc after the callback starts.
- verified (contract against code). No production code uses `state()` today, only `kernel/tests/dpc_test.cpp:174`.

### CORE-3 [D] [High] "This CPU has no tick device" is not a state, and a detached device still answers Ok
- **Requirement**: the timer queue must learn when nothing will interrupt for its deadline.
- **Current state**: `release()` (`kernel/kernel/time/tick_device.cpp:345-356`) leaves `m_clkdev` pointing at the device it just detached and stripped of its handler. In the group case it clears `m_group` and leaves `m_clkdev` on the shared device. Two paths then return without a replacement: `replace_with()` when the old device has failed (`:415-419`) and `on_device_refused()` when no candidate is left (`:483-488`). `ClockEventDevice::program_event()` refuses only `Mode::Shutdown` (`kernel/kernel/time/clock_event_device.cpp:195`); `arm_or_park()` (`:290-306`) does not check for Detached either.
- **Invalid state reached**:
  1. The device fails, a candidate is tried and refuses, and no other is left. `m_clkdev` is failed, Detached, without a handler.
  2. The next activation reaches `m_clkdev->arm_or_park()` (`tick_device.cpp:83`), which writes the hardware and can answer Ok.
  3. `TimerQueue` records the deadline as armed (`kernel/kernel/time/timer_queue.cpp:114`). No refusal is raised, and an equal deadline is skipped from then on (`:95`).
  4. In the group case the direct write arms the shared device for one CPU's deadline, past the group's own record of the earliest one.
- "Which device, in what condition" is spread over `m_mode`, nullable `m_group`, `m_clkdev`, the device's own mode, its failed flag and its handler. The comment at `:360` says the device is "kept twice".
- **Constraints**: swaps run on the CPU itself with interrupts off; `TickBroadcast::for_device()` takes a lock this path must not. Having no fallback at all is already recorded and deferred (`docs/repairs/261010/kernel-time.md` #6). The false Ok is not in that record.
- verified by reading; the hardware's answer in step 2 is a judgement per driver.

### CORE-4 [D] [Medium] The refused-deadline protocol is a duty on every caller of the timer queue
- **Requirement**: when the device refuses a deadline, the replacement path must run once the queue and run-queue locks are dropped.
- **Current state**: `reprogram_locked()` sets `m_refused` (`timer_queue.cpp:111`) and each path must later discharge it: `:172/182` (by IPI), `:201/203`, `:211/214` (by exchange), `:253/255`, `:317/320`, `:444/446`, `kernel/kernel/time/timer.cpp:95/99`. There are three ways to do it, and `timer.cpp:86-89` needs an interrupts-off stretch of its own so it asks the right CPU's queue.
- **Harm**: a new path that reprograms and forgets compiles, passes tests on healthy hardware, and leaves a CPU with an unarmed device until some other path notifies.
- **Constraint**: the notification swaps devices under their own locks, so it cannot run under the queue lock or the scheduler's run-queue lock.
- verified (all sites opened); no missing discharge found today.

### CORE-5 [D] [Medium] A timer's handler object is destroyed while it is running
- **Requirement**: a handler may re-arm or cancel its own timer; `kernel/include/ours/time/timer.hpp:206-212, 226-227` says so.
- **Current state**: the queue calls the stored `Function` in place (`timer_queue.cpp:403`). Activating from inside replaces it (`:312`), and cancelling from inside sets it to null (`timer.cpp:76`). Both destroy the callable whose body is on the stack.
- **Harm**: any capture the handler reads after re-arming or cancelling is a read of a destroyed or overwritten object. The documented use is enough to reach it.
- **Reached today**: `kernel/lib/sched_checker/src/checker.cpp:127` re-arms from its handler (`:139`, `:142`, `:148`). It is harmless there only because the lambda reads its one capture before the call and never after.
- **Constraint**: a cancel from another CPU is waiting on `m_active_cpu`, and the timer may be freed as soon as that clears.
- verified.

### CORE-6 [D] [Medium] What the device is armed for is recorded twice, and `TimePoint<>::min()` means three things
- **Requirement**: one reliable answer to "is the hardware armed for this deadline, for another, or unknown".
- **Current state**: the queue keeps `m_armed_deadline` (`timer_queue.cpp:90-115`, `187-215`); `TickBroadcast` keeps its own `m_armed` with the same skip-if-equal and forget-on-refusal logic (`kernel/include/ours/time/tick_broadcast.hpp:95-97,113`, `kernel/kernel/time/tick_broadcast.cpp:132-155,180`). `min()` stands for "unknown" (`timer_queue.hpp:162`, `tick_broadcast.hpp:97`), "no hold-off" (`timer_queue.cpp:35`) and "no reading given" (`timer_queue.hpp:72,241`, `tick_device.hpp:72`, `clock_event_device.cpp:215`).
- **Harm**: all three are the same type, so passing an unknown deadline where a reading is expected compiles and is silently taken as "read the clock". CORE-3 is a case where the first record is wrong.
- **Constraints**: the broadcast's record is shared by several CPUs under the group lock; the queue's is per CPU. The reading is passed to save a clock read on a hot path.
- verified (duplication and sentinels); harm is a judgement, no wrong call found.

### CORE-7 [D] [Medium] `SteadyClock` and `SystemClock` are pinned at different counter reads
- **Requirement**: system time minus steady time equals the published boot offset.
- **Current state**: each clock has its own anchor (`kernel/include/ours/time/clock.hpp:93,139`), pinned one after the other (`kernel/kernel/time/clock_source.cpp:71-75`). `boot_offset()` (`kernel/kernel/time/clock.cpp:117-119`) answers a constant, which is published to the vDSO (`kernel/kernel/time/anchor_page.cpp:96-98`).
- **Harm**: `SystemClock::now() - SteadyClock::now()` differs from the offset user space adds, by the time between the two reads, and again after each change of clock source.
- verified by reading. Latent: nothing outside the clock files calls `SystemClock::now()`; only `boot_offset()` is used (`kernel/object/clock.cpp:17`).

### CORE-8 [D] [Medium] The anchor page is an object written as seven globals
- **Requirement**: the page is written only once it is fully bound, and its target outlives every write.
- **Current state**: `kernel/kernel/time/anchor_page.cpp:9-20` holds the store function, a `void *` context, four offsets with `~0` as "not bound", and the counter address. Separate `bind_*` functions fill them, called from `kernel/lib/userabi/src/userboot.cpp:966-972` and `:786`.
- **Harm**: a partly bound page is representable and only the call order in `userboot.cpp` avoids it. The context is the address of a VMO, passed as `void *`, so neither its type nor its lifetime is visible at the point of use.
- **Constraints**: the time code cannot depend on the VMO type; the page layout is shared with the vDSO. The overlapping-publish problem is already recorded (`docs/repairs/261102/kernel-time.md` #1, #2) and not repeated here.
- verified. The lifetime holds today: the VMO is kept by the static `SHARED_VDSO.image`, which is assigned just after the bind (`userboot.cpp:974`).

### CORE-9 [D] [Medium] The mutex slow path's `bool` has two opposite meanings
- **Requirement**: the caller must know whether it holds the mutex.
- **Current state**: `kernel/include/ours/sync/mutex.hpp:191-193` and `kernel/kernel/sync/mutex.cpp:211-213` use true for "not acquired, retry". On success the function returns `acquired()` (`mutex.cpp:144-150`), which in the timeslice-extension variant is `set_timeslice_extension()`'s answer: true when the extension was set (`kernel/kernel/task/preemption_state.cpp:9-18`).
- **Harm**: in that variant a successful acquire with a positive extension returns true, so a caller following the documented loop acquires a mutex it already holds.
- **Constraint**: only the `<false>` variant is called; `<true>` is explicitly instantiated (`mutex.cpp:523`) for `CriticalMutex`, which is empty scaffolding.
- verified; latent.

### CORE-10 [D] [Low] An impossible park failure is handled two ways
- **Requirement**: one answer to "a wait with no deadline and no interruption did not start".
- **Current state**: `Mutex` turns it into `Attempt::CouldNotPark` and has the caller retry (`mutex.cpp:338-339`, `211-213`). `RwLock` asserts it cannot happen (`kernel/kernel/sync/rwlock.cpp:150-152`).
- **Evidence**: `WaitQueueBase::park_thread_preamble_locked()` (`kernel/kernel/task/wait_queue_base.cpp:71-95`) fails only on a passed deadline or on signals of an interruptible wait. Both locks pass `infinite()` and `Interruptible::No`, so that preamble always answers Ok.
- **Harm**: the mutex carries an unreachable state, and that state is the only reason its slow path returns a retry flag (CORE-9). If it ever became reachable, the mutex would spin silently.
- **Constraint**: a mutex waiter carries wake and hand-off bits between attempts, so whatever happens here must not lose them.
- judgement: I did not trace every status `OwnedWaitQueue::park()` itself can return.

### CORE-11 [D] [Low] COM1's receiver has two owners
- **Requirement**: one reader of the console input.
- **Current state**: `kernel/lib/kshell/src/shell.cpp:22-42,93-99` polls the UART registers directly. `ConsoleInput` (`kernel/platform/pc/debug_console.cpp:21-49`) reads the same FIFO under its own lock and toggles the interrupt enable. Two independent flags turn them on, `kernel.shell` and `kernel.debug_read`.
- **Harm**: with both on, each takes bytes the other needed. Only the image command line prevents it (`kernel/products/image/dev/BUILD.gn:71-75`).
- **Constraint**: the kernel shell must still work in images with no user-space console.
- verified.

### CORE-12 [D] [Medium] `IpiService::sync_exec` hands its work over as an untyped pointer
- **Requirement**: run a piece of work on some CPUs and return when all are done.
- **Current state**: `kernel/include/ours/ipi_service.hpp:20,54` takes a function pointer and a `void *`, both used only during the call (the request lives on the caller's stack, `kernel/kernel/task/ipi_service.cpp:25-37`). 11 production call sites in 6 files: `kernel/arch/x86/mm/arch_vm_aspace.cpp:447,471,492,602`, `io_bitmap.cpp:102`, `kernel/lib/sampler/src/session.cpp:339,368`, `kernel/lib/lockup_detector/src/checker.cpp:201,358`, `kernel/commands/crash.cpp:110`, `kernel/kernel/task/irq_rcu.cpp:52`.
- **Harm**: callers declare a struct only to pass two values and cast it back: `Range` and `FlushContext` (`arch_vm_aspace.cpp:460-471`, `576-602`), `ArmRequest` (`session.cpp:38-45`). A cast to the wrong type compiles, in interrupt context on another CPU. Four sites pass `nullptr` for a context they do not have.
- **Constraints**: the task runs in interrupt context, must not allocate, and the mailbox entry must have one fixed type.
- verified. The same shape: `ClockEventDevice::for_each_enrolled` (`kernel/include/ours/time/clock_event_device.hpp:245`; used at `tick_device.cpp:506`).

### CORE-13 [Bug] [Medium] `Counter::max_across_all_cpus()` and `min_across_all_cpus()` answer 0 or 1 (latent)
- **Where**: `kernel/lib/gktl/include/gktl/counter.hpp:61-67`, `:198-205`.
- **What**: they fold with `std::greater<isize>` and `std::less<isize>`, which compare and do not select. The return type is deduced as `bool`, then widened to `isize`.
- **Failing sequence**: two CPUs hold 500 and 900. The max fold computes `min() > 500` = 0, then `0 > 900` = 0, and answers 0.
- **Related**: a `Min` counter's storage starts at 0 (`:235-236`), so `min(value)` (`:184-195`) with a positive value never stores it.
- **Replacement**: `[](isize a, isize b) { return std::max(a, b); }`, `std::min` likewise, and `U` as the helper's return type. The starting value of a `Min` counter needs a separate decision.
- verified. No callers today. A `Max` counter exists (`kernel/kernel/task/scheduler.cpp:61`) but is read per CPU.

### CORE-14 [Bug] [Low] Two commands with one name register without a report (latent)
- **Where**: `kernel/lib/gktl/include/gktl/radix_tree.hpp:125-126`, `:281-285`; the assertion in `kernel/lib/gktl/src/command.cpp` around `:111`.
- **What**: the command code asserts on `insert()` and its comment expects false for a taken name. The tree keeps the first value and returns true.
- **Failing sequence**: a second `GKTL_COMMAND` named `log` links in. The assertion passes, the first record wins, and the second command never runs.
- verified. Names are unique today.
- **Replacement**: make `insert()` answer false when the node already holds a value. If CORE-17 is taken instead, keep an explicit duplicate check on first dispatch, since a plain search also takes the first match silently.

### CORE-15 [Bug] [Low] The `cpu` command cuts its argument to 32 bits
- **Where**: `kernel/commands/cpu.cpp`, `static_cast<CpuNum>(values.get<u64>("cpu"))`; `CpuNum` is `u32` (`system/public/ours/types.hpp:84`).
- **Failing sequence**: `cpu verb=offline cpu=4294967297` becomes CPU 1 and passes `is_possible()` (`kernel/kernel/task/cpu_hotplug.cpp:47-49`), so CPU 1 goes offline instead of the input being refused.
- **Replacement**: compare the `u64` with `MAX_CPU` before narrowing. One site.
- verified.

### CORE-16 [L] [Medium] Console options: the name is typed twice and its type is checked at run time
- **Where**: `kernel/lib/gktl/include/gktl/options.hpp:430-444`; also `:440,524,531,538,566,574` (kind assertions) and `:471-481`, `:717-729` (`kind_of` written twice).
- **What**: `get<T>("name")` returns `T{}` for a name never declared, so a typo reads as 0 or an empty string, silently. A wrong `T` is found by an ASSERT, only when that command runs. The typed handle `Arg::value<T>` exists and has no users.
- **Scope**: 9 commands, 8 `gktl::reject` sites with the same parse/reject/return block. No kernel mechanism is touched.
```cpp
// before
options.add<u64>("cpu").help("...");
auto const cpu = values.get<u64>("cpu");        // "cpus" would read as 0
// after: add<T>() returns Arg<T>
auto const cpu = options.add<u64>("cpu").help("...");
auto const value = values[cpu];                 // u64, a typo does not compile
```
`defaults_to(T)` and `choices()` (string arguments only) then also become compile-time checks, and the pointer-and-count `Choice` (`:154-167`) becomes a `std::span`.
- verified.

### CORE-17 [L] [Medium] Command lookup: a radix tree for one lookup per typed line
- **Where**: `kernel/lib/gktl/src/command.cpp`, `kernel/lib/gktl/include/gktl/radix_tree.hpp` (392 lines, no other user).
- **Access pattern**: 9 records already contiguous in a linker section, searched once per line a person types. `kernel/lib/syscall/src/command.cpp:12-21` already walks the same section directly.
- **Cost**: each node holds 66 child pointers, about 0.5 KB; about 58 nodes for the 9 names, so roughly 32 KB of heap kept for good (computed from the layout, not measured). It also needs a lazy "built" flag and its own character encoder, which is the source of CORE-14 and of the recorded underscore bug (`docs/repairs/260927/kernel-lib-gktl.md` #1).
```cpp
// after
auto const commands = std::span{COMMANDS_START, COMMANDS_END};
auto const it = std::ranges::find(commands, name, &Command::name);
```
- **Also**: `run_command(int, char **)` (`command.hpp:54`, one caller, `kernel/lib/kshell/src/shell.cpp:65`) wraps into `string_view`s the words `CommandWords` has just cut by writing NULs. Passing the `Invocation` removes both conversions. The handler's `int` result is discarded (`command.cpp:123`).
- verified.

### CORE-18 [L] [Medium] The lock policies are copied by hand, about 8 times
- **Where**: `MutexPolicy` (`kernel/include/ours/sync/mutex.hpp:164-181`), `RwLockPolicy` (`rwlock.hpp:126-143`) and `LocalLockPolicy` (`local_lock.hpp:25-42`) have the same bodies. `LocalLockIrqSavePolicy` (`local_lock.hpp:44-66`) repeats spin_lock's `IrqSavePolicy` (`spin_lock.hpp:175-197`). The four spin-lock policies (`spin_lock.hpp:152-253`) differ only in the CPU state they save.
- **Risk removed**: the order "preemption before interrupts" on restore is written in several places, and once more in kconcurrent's `StateSaver` specialisations (`chain_lock_transaction.hpp`).
```cpp
template <typename CpuState, typename Validation>
struct ScopedLockPolicy {
    struct State { [[no_unique_address]] CpuState cpu; [[no_unique_address]] Validation validation; };
    // one pre_validate / acquire / release for all
};
using MutexPolicy = ScopedLockPolicy<NoCpuState, lockdep::NullValidationGuard>;
```
Thread-safety annotations must survive the template; check with one policy first.
- verified (bodies compared); not compiled.

### CORE-19 [L] [Medium] Bounded text is written by hand in at least five places
- **Where**: `kernel/lib/lockup_detector/src/report.cpp:243-251,422-430`, `checker.cpp:294-318`; `gktl/options.hpp:225-255,297-305,323-328,347-369,788-800` (`append(char *, cap, &at)` through about 10 functions); the panic sink in `kernel/top/panic.cpp`; the same `reply()` template in `kernel/commands/log.cpp:18-26` and `cov.cpp:39-46`. `kernel/lib/ktest/include/ktest/format.hpp:40-100` is one more, outside this area.
- **Risk removed**: each site redoes the room arithmetic and its own rule for the last byte.
```cpp
// before
char line[128];
auto const result = ustl::fmt::format_to_n(line, sizeof(line) - 1, fmt, args...);
auto length = static_cast<usize>(result.out - line);
line[length++] = '\n';
// after
auto line = FixedText<128>{};
line.append(fmt, args...);
line.end_line();                 // always has room
logger.write(line.view());
```
The panic path may keep its own sink if it must stay free of shared code.
- verified.

### CORE-20 [Bug] [Low] Init hooks are `const` objects that are sorted in place
- **Where**: `kernel/lib/gktl/include/gktl/init_hook.hpp:12` defines each hook as `constexpr static gktl::InitHook const`; `kernel/lib/gktl/src/init_hook.cpp:8-9,19` declares the section non-const and runs `std::ranges::sort` on it.
- **What**: writing a const object is undefined behaviour. The compiler may assume the initial value, and a read-only mapping of the section would fault at boot. It works today because nothing uses either freedom.
- **Replacement**: `FORCE_USED constinit static gktl::InitHook GKTL_INIT_HOOK_##NAME = {...}`. One macro. The header's range comment ("exclusive" of the previous level) also disagrees with the `.cpp`'s `[level, level + delta)`.
- verified.

### CORE-21 [Bug] [Low] `ClockSource::enroll` changes the source before checking it (latent)
- **Where**: `kernel/kernel/time/clock_source.cpp:47-49` writes rating, frequency and ratio; the lock and the already-enrolled check come at `:53-58`.
- **Failing sequence**: a second `enroll()` of the source in use returns `BadState`, but its ratio has already changed under clock readers, and its new rating no longer matches its place in the list.
- **Replacement**: compute into locals, take the lock, check, then store.
- verified. Two callers, once each (`tsc.cpp:70`, `hpet.cpp:413` under `kernel/arch/x86`).

### CORE-22 [L] [Low] Small duplicates, one edit each
| Where | What | Replacement | Sites |
|---|---|---|---|
| `mutex.cpp:91,128,361,393,478` | `static_cast<State>(reinterpret_cast<usize>(thread))` | private `held_by(thread)`, as `rwlock.hpp:98-107` has | 5 |
| `mutex.cpp:47-56`, `rwlock.cpp:55-61` | the destructor's "wait until the queue lock is free, then fence" | one helper on the wait queue | 2 |
| `kernel/kernel/irq/mod.cpp:61,70,107,120,133,142,151,160` | guard + `domain_for` + null check, because `with_line` covers only Status and Result | `with_domain(id, fallback, op)` beside `with_line` | 8 |
| `clock_event_device.cpp:357-420`, `clock_source.hpp:89-123` | wrappers that null-check one vtable slot | `call<&Vtable::slot>(args...)` | about 14 |
| `clock_source.cpp:37-46`, `clock_event_device.cpp:172-189` | Hz to ratio; the second narrows to `u32` unchecked | one mtl helper returning `Option` | 2 |
| `tick_broadcast.cpp:134,181,188,197` | loops over `0..MAX_CPU` testing a mask | `CpuMask::for_each` | 4 |
| `lockup_detector/src/report.cpp:87-94`, sampler `kernel_unwinder.cpp` | the same bounded stack reader | one reader beside `StackWindow` | 2 |
| sampler `recorder.hpp:61-65`, `sink.hpp:71-75` | the same `Resources` struct, copied field by field | `using Resources = Sink::Resources` | 2 |

verified.

### CORE-23 [L] [Low] `Event` is missing the checks its siblings have
- **Where**: `kernel/include/ours/sync/event.hpp:71`, `kernel/kernel/sync/event.cpp`.
- **What**: `m_result` has no `TA_GUARDED(m_wq.get_lock())`, though `event.cpp:18-19` states the rule in prose; `Semaphore::m_count` and `RwLock::m_queued_writers` are annotated. `m_canary` is never verified in `event.cpp` (semaphore 2, mutex 2, rwlock 5).
- **Replacement**: `TA_GUARDED(m_wq.get_lock()) ustl::Option<Status> m_result;` and `m_canary.verify<Self>()` at each public entry. One file pair.
- verified. This header was listed as having others' uncommitted edits; `git status` was clean for it at the end of my run.

### CORE-24 [L] [Low] Integer literals wrap silently
- **Where**: `kernel/include/ours/prelude.hpp:19-36`.
- **What**: `300_u8` compiles and equals 44.
```cpp
// after: consteval, so a value out of range does not compile
consteval auto operator""_u8(unsigned long long const v) -> u8 {
    if (v > std::numeric_limits<u8>::max()) { literal_out_of_range(); } // not constexpr
    return static_cast<u8>(v);
}
```
- verified.

## Repeated patterns

| Pattern | Count | Example |
|---|---|---|
| Function pointer + `void *` used only during the call | 11 `sync_exec` + 1 production `for_each_enrolled` + `FdeIndex::build` sinks | CORE-12; `sampler/src/session.cpp:124-153` |
| `Thread::spawn(name, fn(void *), arg, prio)` then detach/resume | 10 sites, kernel-wide | `shell.cpp:139`, `lock_dep.cpp:49`, `lockup.cpp:89,142`, `dpc.cpp:60` |
| Enum used as an index or bit set, no unsigned base, `static_cast<usize>` | 5 enums: `ClockId`, Dpc level, `ClockSource::Flags`, `spinlock::Option`, `InitLevel` | `dpc.cpp:249,257,263` -> `std::to_underlying` |
| `static_cast<void>(...)` / `(void)` instead of `auto _ =` | 31 kernel-wide, 6 here | `anchor_page.cpp:94,98` |
| Three spellings of the result type | `ktl::Result<` 85, `ustl::Result<..., Status>` 43, `ours::Result<` 0 | `kernel/include/ours/result.hpp` declares the unused one |
| Status or bool plus an out-parameter | 5 | `Session::create/dump_size/read` (`session.cpp:201,386,395`), `DomainRegistry::claim_locked` (`domain_registry.cpp:24`), `find_knob` (`steal_budget.hpp:98`) |
| `typedef` for `Self` | 1 here | `timer.hpp:33` |

## Deliberate, keep

- `Mutex` and `RwLock` as separate types with their own transaction protocols; `Timer`'s cancel protocol.
- `ControllerOps` / `Callbacks` tables, the clock-event consteval vtable, `NOOP_DEVICE`, `EoiGuard`, `DeferredAction`.
- `Dpc`'s function pointer and argument: stored, fixed size, and the object may die inside its own callback.
- `std::optional` in `chain_spin_lock.hpp:137-138`: `ustl::Option` has no emplace and the saver cannot move.
- Per-CPU sample buffers with one cursor, the counter descriptor/storage split, the broadcast mask plus deadline array: the layout matches the access.
- The sampler's insertion sort (`session.cpp:158-169`): the input is nearly sorted.
- `BootOptions` against `task::Knob`, tied by `static_assert` (`steal_policy.cpp:24-43`); counter_export's ABI asserts.
- The append-only `ENROLLED` table, INIT_CODE macros, jiffies, the panic path's plain shapes.

**Already recorded, still in the code, not counted above**: `docs/repairs/260903/kernel-time.md` #2-#7; `261102/kernel-time.md` #1, #2; `261010/kernel-time.md` #4, #6; `261013/kernel-time.md` #1; `261004/kernel-sync.md` #1; `261007/kernel-irq.md` #1; `261004/kernel-panic.md` #1-#3; `260927/kernel-lib-gktl.md` #1; `261003/kernel-commands.md` #1; `261005/prof.md`; `261005/thread-sampler.md` #1; tickets T-0010, T-0011, T-0012, T-0018.

## Fair

Nothing in this area touches it; not reviewed.

## Questions about scaffolding

1. gktl `chain_buffer`, `batch.hpp`, `dyn.hpp`, `experiment.hpp`, `action.hpp`: nothing outside gktl includes them, and `chain_buffer` has functions with no return. Are they still planned?
2. `CriticalMutex` is empty, yet the timeslice-extension slow path is instantiated for it. Is it coming? (CORE-9 depends on it.)
3. `Dpc::State::Running` and `mark_running()`: is a visible Running state meant to exist? (CORE-2)
4. Declared but not defined: `TickDevice::update_jiffies_tick/_time` (`tick_device.hpp:154,156`), `current_mono_time` (`time/mod.hpp`).
5. Written but never read: `LAST_TICKS`, `NEXT_PERIOD` (`clock_source.cpp:129,131`), `ClockSource::Flags::Enrolled` (`:59`).
6. No production callers: clock event suspend/resume/broadcast, clock source suspend/resume/enable/disable, `ClockType`.
7. `ClockId::Boottime`'s offset is always 0. Is suspend accounting planned?
8. `spinlock::Option::Monitored/NoTrace`, both `LockNameStorage` specialisations, `priv/state_saver.hpp` and `Range::roundup` are empty.
9. `Domain::is_destroyed()` is read only by `kernel/tests/irq_registry_test.cpp:737`. Is it a test hook by intent?
