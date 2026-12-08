# kernel changes

## Wire klockdep runtime, migrate all kernel locks to lockdep::Lock, and remove raw-lock Guard (2026-12-08)

**Files**
- `kernel/lib/klockdep/BUILD.gn`, `kernel/lib/klockdep/src/lock_dep.cpp`, `kernel/top/BUILD.gn` — implement kernel `lockdep` runtime hooks (`system_get_thread_lock_state`, violation reporters, `loop_detector_thread`) and link `//kernel/lib/klockdep` into `//kernel/top:top`
- `kernel/include/ours/sync/{spin_lock,mutex,rwlock,local_lock,seqlock}.hpp`, `kernel/kernel/sync/spin_lock.cpp` — replace `LOCKDEP_STATE_SAVER` with `LOCK_DEP_TRAITS` and `lockdep_policy` policies using `::arch::AutoInterruptDisabler` as `ValidationGuard` for irq-unsafe locks
- `kernel/include/ours/lockdep.hpp`, `system/lib/lockdep/include/lockdep/lock_class.hpp`, `system/lib/lockdep/include/lockdep/guard.hpp`, `system/lib/lockdep/test/smoke.cpp`, `system/lib/lockdep/docs/interface.md` — add `Lock<T>::assert_held_shared()`, delete transitional raw-lock `Guard` and `SharedGuard` overloads, and update host tests and documentation
- `kernel/include/ours/**`, `kernel/kernel/**`, `kernel/mm/**`, `kernel/object/**`, `kernel/arch/x86/**`, `kernel/driver/**`, `kernel/lib/**`, `kernel/tests/**`, `benches/kernel/**` — migrate all 61 kernel and benchmark lock declarations (plus `Dispatcher` template class registration and `ScopedGuard` `.assert_held()` annotations in `dpc.cpp` and `timer_queue.cpp`) to `lockdep::Lock<T>`, leaving `fair.hpp`/`fair.cpp` untouched
- `kernel/tests/vmo_snapshot_test.cpp` — move `Thread::spawn()` outside `Guard guard{code->lock()}` so `VmAspaceLock` and child kernel-stack `VmCowPagesLock` are not acquired under `code->lock()`

**Symptom**
The kernel could not yet build or run with `lockdep_enable=true`: all locks used bare `SpinLock`/`Mutex`/`RwLock`/`LocalLock` members guarded via transitional raw-lock `Guard` overloads sharing `DefaultLockClass<LockType>`, and no translation unit implemented `lockdep::system_get_thread_lock_state()` or the runtime violation reporters. Once enabled during `ktest all`, `Idle.CountersMakeSenseOnAQuietMachine` initially failed due to a 200 ms polling interval on the detector thread, and `VmoSnapshot.WhatANodeUnderAnotherSees` tripped `Already Acquired`, `Out Of Order`, and a circular dependency involving `VmCowPagesLock -> VmAspaceLock`.

**Cause**
1. Without per-declaration `lockdep::Lock<T>` classes and `ValidationOptions::IrqSafe` routed to per-CPU `ThreadLockState`, every `SpinLock` in the kernel aliased one class id and raw-lock `Guard` could not detect lock inversions or interrupt-safety violations across real kernel locks.
2. Putting per-CPU `ThreadLockState` inside `CPU_LOCAL` (`mm::CpuLocal::init()`) would corrupt intrusive list sentinel self-pointers via raw template memcpy; keeping a cache-line-aligned static `std::array<CpuLockStateSlot, ours::MAX_CPU>` preserves constructor invariants across all CPUs.
3. Irq-unsafe locks (`Mutex`, `RwLock`, `LocalLock`, and `SpinLock` under `PreemptDisable`) mutate the current context's held list with interrupts potentially enabled; without `ValidationGuard = ::arch::AutoInterruptDisabler`, an interrupt taking an irq-safe lock could observe half-updated held-list pointers or corrupted state.
4. Polling `LOOP_DETECTION_DIRTY` every 200 ms woke an idle CPU 5 times per second, exceeding `Idle.CountersMakeSenseOnAQuietMachine`'s quiet interrupt budget (`MAX_QUIET_INTERRUPTS = 5`).
5. Holding `code->lock()` (`VmCowPagesLock`) while calling `Thread::spawn()` in `vmo_snapshot_test.cpp` allocated and mapped a new thread kernel stack while `VmCowPagesLock` was already held, inverting the normal `VmAspaceLock -> VmCowPagesLock` order and acquiring a second non-nestable `VmCowPagesLock`.

**Change**
Replace state savers with `LockPolicy` + `LOCK_DEP_TRAITS`, wire `//kernel/lib/klockdep`, migrate every lock declaration to `lockdep::Lock<T>`, and drop transitional bare-lock constructors:

```cpp
// Before:
sync::SpinLock m_lock;
Guard<sync::SpinLock, IrqSave> guard{m_lock};

// After:
lockdep::Lock<sync::SpinLock> m_lock{lockdep::lock_class<struct ThreadPiLock, lockdep::ValidationOptions::ActiveListDisabled>()};
Guard<sync::SpinLock, IrqSave> guard{m_lock};
```

In `SpinLock::PreemptDisablePolicy` (`ValidationOptions::IrqSafe`), `ValidationGuard = ::arch::AutoInterruptDisabler` brackets held-list updates, while `SpinLock::IrqSavePolicy`, `SpinLock::IrqSaveAndPreemptDisablePolicy`, and `SpinLock::NoIrqSavePolicy` use `lockdep::NullValidationGuard` because interrupts are already disabled across `record()` and `unregister()`.

In `vmo_snapshot_test.cpp`, `Thread::spawn("vmosnapshot-widen", ...)` and `thread->set_aspace(...)` now run before `Guard guard{code->lock()};` because `spawn()` leaves the thread suspended until `thread->resume()` runs inside the critical section.

Two rejected alternatives: placing `CpuLockStateSlot` in `CPU_LOCAL` (rejected due to intrusive list self-pointer corruption under raw template memcpy), and keeping the transitional `Guard(LockType &)` overload during this cutover (rejected so compile time proves every kernel lock acquisition carries an explicit class).

**Reference**
`Zircon kernel/lib/lockdep/lock_dep.cc` (`SystemGetThreadLockState`, `LockDepThread` 2 s loop detection interval, `SystemLockValidationError`, `SystemLockValidationFatal`, `SystemCircularLockDependencyDetected`), `Zircon kernel/include/kernel/lock_validation_guard.h` (`LockValidationGuard`), `Zircon kernel/include/kernel/spinlock.h` (`NoIrqSave`, `IrqSave`), and `Zircon system/ulib/lockdep/include/lockdep/lock_class.h` (`AssertHeld`).

**Verification**
- `python3 system/lib/lockdep/test/run_tests.py`: `10/10` host and in-tree targets (including TSan and ASan+UBSan) `PASS`.
- `python3 .agents/skills/verify/scripts/boot_check.py --out out/mm-oop-review` (`lockdep_enable=false`): `build ok`, `dbg PASS` (`46 passed, 5 skipped, 0 failed`, 0 error lines), `rel PASS` (`44 passed, 8 skipped, 0 failed`, 7/7 required, 0 error lines), `host-tests PASS` (`186 passed, 0 failed`).
- `python3 .agents/skills/verify/scripts/boot_check.py --out out/mm-lockdep` (`lockdep_enable=true`): `build ok`, `dbg PASS` (`46 passed, 5 skipped, 0 failed`, 0 error lines), `rel PASS` (`44 passed, 8 skipped, 0 failed`, 7/7 required, 0 error lines), `host-tests PASS` (`186 passed, 0 failed`), zero `lockdep:` errors in boot logs.
- `python3 scripts/kshell_run.py --out out/mm-lockdep 'ktest all'`: `ok, 110 ran, 93 passed, 17 skipped`, 0 failed, zero `lockdep:` error/circular-dependency lines in `dbg.log`.
- `clang-tidy -p out/mm-lockdep` on `kernel/lib/klockdep/src/lock_dep.cpp`, `kernel/kernel/sync/spin_lock.cpp`, and `kernel/tests/vmo_snapshot_test.cpp`: `0` diagnostics in touched files.

**Deliberately not done**
Per-node `VmCowPages` locking (`HierarchyState` removal + `ValidationOptions::Nestable` + `LockOrder` rank traversal) is deferred to the next step so the lockdep cutover and hierarchy-lock refactor stay independently bisect-able. `kernel/include/ours/task/fair.hpp` and `kernel/kernel/task/fair.cpp` were left untouched per scope.

**How it was found**
1. Running `python3 scripts/kshell_run.py --out out/mm-lockdep 'ktest all'` caught `Idle.CountersMakeSenseOnAQuietMachine` failing at `kernel/tests/idle_test.cpp:216` when polling at 200 ms (`>= 5` timer interrupts/sec); increasing the detector period to 2 s resolved it.
2. The same `ktest all` run under `lockdep_enable=true` emitted `Already Acquired`, `Out Of Order` (`VmAspaceLock` under `VmCowPagesLock`), and circular dependency edges in `VmoSnapshot.WhatANodeUnderAnotherSees`; inspecting `check_widen` around line 560 of `kernel/tests/vmo_snapshot_test.cpp` revealed `Thread::spawn()` being invoked under `code->lock()`.

**The user's prediction**
None

**Three questions you should be able to answer**
1. Why must `CPU_LOCK_STATES` be stored as a statically initialized array rather than inside `CPU_LOCAL`?
2. Why does `PreemptDisablePolicy` need `ValidationGuard = ::arch::AutoInterruptDisabler` when `IrqSavePolicy` uses `NullValidationGuard`?
3. Why was `VmoSnapshot.WhatANodeUnderAnotherSees` triggering both `Already Acquired` on `VmCowPagesLock` and `Out Of Order` (`VmAspaceLock` under `VmCowPagesLock`), and why is moving `Thread::spawn()` before `Guard guard{code->lock()};` safe with respect to the widen race it tests?
