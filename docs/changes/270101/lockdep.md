# lockdep changes

## Title: a Guard's option is a value, named the same as an argument and in the type (T-0091, first part) (2027-01-01)

**Files**
- `system/lib/lockdep/include/lockdep/state_saver.hpp`, `lock_policy.hpp`, `guard.hpp`: the options, and the templates that take them
- `system/lib/concurrent/include/concurrent/chain_lock_transaction.hpp`, `kernel/lib/kconcurrent/`: `StateSaver` takes an option
- `kernel/include/ours/sync/`: the policies each lock declares, and `NoIrqSave`
- `kernel/include/ours/task/scheduler.hpp`, `kernel/mm/include/ours/mm/cpu_local.hpp`: `RunQueueGuard` and `CpuLocal::Pinned`
- `.clang-tidy`: the five option names may be CamelCase

**Symptom**
`Guard<sync::ChainSpinLock, lockdep::IrqSaveAndPreemptDisable> guard{lock}` names the type of a lock the compiler can see. 232 kernel guards do. The short form existed and the kernel did not use it for a `Guard`.

**Cause**
`IrqSave` was a type, and a constructor argument is a value. So the short form needed a second name, `IRQ_SAVE`, for the same option, and which of the two was right depended on where it stood.

**Change**
One name, a value:

```cpp
// before
using IrqSave = SavedStateContainer<SavedStateOption::IrqSave>;
constexpr auto IRQ_SAVE = IrqSave{};
template <typename LockType, typename Option = NoOption> class Guard;

// after
inline constexpr SavedStateContainer<SavedStateOption::IrqSave> IrqSave{};
template <typename LockType, auto Option = NoOption> class Guard;
```

`Guard guard{lock, IrqSave}` and `Guard<SpinLock, IrqSave>` are one type, so the guards can move to the short form a file at a time. A policy is still found by overload, which needs the type: `OptionTag<IrqSave>`.

Each option keeps a tag type of its own, rather than being an enumerator of one enum. A lock can then add an option lockdep does not know (`NoIrqSave`), and an option the lock declares no policy for does not compile.

**Reference**
Zircon's `Guard<SpinLock, IrqSave>` takes the option as a type. `std::defer_lock` with `std::defer_lock_t` is the standard library's form of a value with a tag type of its own.

**Verification**
- `./ours test --all`: dbg 53 passed, rel 59, host tests 255, kernel tests 380, no failures. `./ours check` passes.
- lockdep's own tests (`test/run_tests.py`) pass under the host's and the tree's compiler at all three levels, and under the thread, address and undefined-behaviour sanitizers. GN does not build them, so `./ours test` does not run them.
- With the 17 spin lock and chain lock guards of `thread.cpp` written in the short form, a scratch copy compiles under `-Wthread-safety`. With the option left out, or with a tag no lock knows, it does not.
- Code size: not measured.

**Deliberately not done**
The 232 guards are not rewritten here. That is the second part of T-0091.

**How it was found**
None.

**The user's prediction**
None. The design is the user's.

**Three questions you should be able to answer**
1. Why can an alias `IrqSave` and a variable `IrqSave` not both exist, so that the change could be made in two steps?
2. Why does `lockdep_policy` take `OptionTag<IrqSave> *` and not the value?
3. What stops `Guard guard{lock}` on a spin lock, and what would happen at run time if nothing did?

## Title: the kernel's guards name neither the lock's type nor, twice, the option (T-0091, second part) (2027-01-01)

**Files**
- 62 files under `kernel/` and `benches/`: 274 `Guard`s
- `kernel/mm/include/ours/mm/cpu_local.hpp`: `CpuLocal::Pinned`, with its 10 uses
- `kernel/include/ours/task/scheduler.hpp`: `RunQueueGuard`, with the 5 uses that name an option

**Symptom**
A guard's type repeated what its arguments say.

**Cause**
See the first part: until then a guard with an option could not be written otherwise without a second name for the option.

**Change**

```cpp
// before
Guard<sync::ChainSpinLock, lockdep::IrqSaveAndPreemptDisable> guard{thread->get_pi_lock()};
CpuLocal::Pinned<CpuCache, IrqSave> pcpu{m_cpu_caches};
RunQueueGuard<sync::NoIrqSave> guard{self};

// after
Guard guard{thread->get_pi_lock(), IrqSaveAndPreemptDisable};
CpuLocal::Pinned pcpu{m_cpu_caches, IrqSave};
RunQueueGuard guard{self, sync::NoIrqSave};
```

The types are the ones they were, so nothing changes at run time. 237 of the 274 name an option; the rest are guards on a mutex or an rwlock, which need none.

Still written out, because there is no argument to deduce from: a guard that is a member (`RunQueueGuard::m_guard`, `MemoryWatchdog`'s), `Guard<sync::Mutex>::Adoptable`, and the alias `ZoneGuard` in `pm_zone.cpp`.

**Reference**
`std::scoped_lock lock{mutex}`.

**Verification**
`./ours commit` ran the checks, the host tests, both boots and the kernel tests of the files changed. `-Wthread-safety -Werror` follows the short form.

**Deliberately not done**
Which of these guards are needed at all is a separate change (`kernel.md`).

**How it was found**
None.

**The user's prediction**
None.

**Three questions you should be able to answer**
1. Why do `Pinned`'s deduction guides stand inside `CpuLocal`, and `Guard`'s outside any class?
2. Both of `Pinned`'s guides match a `PerCpu<T>`. Which one is taken, and why?
3. Why can `RunQueueGuard::m_guard` not be written as `Guard m_guard`?

## Title: a lock that declares no policy is refused by a Guard (T-0094) (2027-01-01)

**Files**
- `system/lib/lockdep/include/lockdep/lock_policy.hpp`: the lookup, and the comments of `DefaultLockPolicy` and `OptionRequired`
- `system/lib/lockdep/test/smoke.cpp`: `UndeclaredLock`; the other fake locks declare `DefaultLockPolicy`
- `system/lib/lockdep/README.md`, `docs/interface.md`: no default any more

**Symptom**
None seen. A lock type added to the kernel without a policy compiled, and a Guard held it with `DefaultLockPolicy`.

**Cause**
The lookup fell back to `DefaultLockPolicy` for a lock that declares nothing. Its `ValidationGuard` is null, so the held-lock list would be written with interrupts on, where a handler that takes a lock reads it half written. The fallback dates from when the kernel's mutexes relied on it. They now declare policies of their own.

**Change**
The fallback is gone. A lock that wants `DefaultLockPolicy` names it:

```cpp
auto lockdep_policy(MyLock *, lockdep::OptionTag<lockdep::NoOption> *) -> lockdep::DefaultLockPolicy;
```

**Reference**
Zircon's `lock_policy.h` has the default off unless `LOCK_DEP_ENABLE_DEFAULT_LOCK_POLICY` is set, "to avoid mistakes in environments that require validation guards".

**Verification**
`UndeclaredLock` failed the test before the change. With the kernel's flags, a Guard on a lock that declares nothing is refused with "no lock policy for this lock and option". lockdep's tests pass with both compilers, and no kernel source had to change.

**Deliberately not done**
`CriticalMutex` has no policy. Its `acquire()` and `release()` are not public, so no Guard could hold it before either. What it has to do is still to be designed.

**How it was found**
By comparison with Zircon's policies, at the user's request.

**The user's prediction**
None was asked for.

**Three questions you should be able to answer**
1. What does a policy's `ValidationGuard` protect?
2. Why is a null one right for a spin lock held with `IrqSave`, and wrong for a mutex?
3. Why does a SpinLock still declare `lockdep_option_required()`, when it has no option-less policy anyway?

## Title: a lock's class is named by a value, not by a call (T-0095) (2027-01-01)

**Files**
- `system/lib/lockdep/include/lockdep/lock_class.hpp`: `lock_class`
- every declaration of a lock in `kernel/` and `benches/`
- `.clang-tidy`: `lock_class` may be in lower case

**Symptom**
A declaration called a function to name its class, next to options that are values.

**Cause**
`lock_class` was a function only to avoid the `UPPER_CASE` of a constexpr variable.

**Change**

```cpp
// before
lockdep::Lock<sync::SpinLock> m_rqlock{lockdep::lock_class<struct RunQueueLock>()};

// after
lockdep::Lock<sync::SpinLock> m_rqlock{lockdep::lock_class<struct RunQueueLock>};
```

**Reference**
None. Zircon names the class in the lock's type, through a macro.

**Verification**
lockdep's tests with both compilers, the host tests, both boots and the kernel tests of the modules changed.

**Deliberately not done**
`Lock<sync::SpinLock, struct RunQueueLock>`, the class in the type. A prototype compiled. It needs a base class, so that an accessor can return `Lock<sync::SpinLock> &` whatever the class, and the user decided against one.

**How it was found**
The user asked for a shorter declaration.

**The user's prediction**
None was asked for.

**Three questions you should be able to answer**
1. Why can the token not hold the id of the class?
2. Why does `Dispatcher` take its lock's class as a constructor's argument?
3. What would make two locks share a class by mistake?
