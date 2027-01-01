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
