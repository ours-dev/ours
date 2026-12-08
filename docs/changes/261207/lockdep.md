# lockdep changes

## Advance system/lib/lockdep to refactor/zircon-interface with Guard adoption and strong LockOrder (2026-12-08)

**Files**
- `system/lib/lockdep` — advance submodule from `96643a4` to `refactor/zircon-interface` (`117e1c1`) plus `Guard::take() -> Adoptable`, `AdoptLock`, pointer-sized `Guard`, `LockOrder` arithmetic, and `ThreadLockState::replace`
- `system/lib/lockdep/include/lockdep/thread_lock_state.hpp` — add `ThreadLockState::replace()` for O(1) in-place held-list splicing across stack frames, and require both held and newly acquired locks of a `Nestable` class to carry non-zero rising orders
- `system/lib/lockdep/include/lockdep/guard.hpp` — replace `LockType &` + `bool m_held` with a single `LockType *` (`sizeof(void *)` when unvalidated), upgrade `LockOrder` to a strong non-zero value type with `+`/`-`/`<=>`, add `(Lock<T> &, LockOrder, Option)` deduction, and implement `Guard::take() -> Adoptable` and `Guard(AdoptLock, Lock<T> &, Adoptable &&)`
- `system/lib/lockdep/docs/interface.md` — document `Adoptable` / `AdoptLock`, pointer-sized `Guard`, `LockOrder` arithmetic, and `ThreadLockState::replace`
- `system/lib/lockdep/test/smoke.cpp` — verify pointer-sized disabled `Guard`, `LockOrder` arithmetic and bare-integer rejection, unordered-outer `InvalidNesting` on `Nestable` classes, `!CanTakeGuard` on `SaverPolicy`, and cross-function `Guard::take()` / `AdoptLock` handoff under `-Wthread-safety`
- `kernel/include/ours/lockdep.hpp` — re-export `lock_class`, `Lock`, `LockOrder`, `AdoptLock`, `ADOPT_LOCK`, `NullGuard`, `assert_no_locks_held`, and option tags, and update `SharedGuard` to use `system_get_thread_lock_state()` and `AcquiredLockEntry` instance addresses

**Symptom**
The outer repository still pinned `system/lib/lockdep` at `96643a4` (type-only lock classes, broken comma-expression `StateSaver`, singly-linked held list, linear 32-slot dependency array), while `refactor/zircon-interface` (`117e1c1`) still left `Guard::take() -> Adoptable` / `Guard(AdoptLock, ...)` unimplemented, carried `LockType &` plus `bool m_held` (`16` bytes when disabled), represented `LockOrder` as a plain aggregate without rank arithmetic or zero rejection, and permitted an unordered outer `Guard{parent}` (`order = 0`) on a `Nestable` class to be followed by an ordered inner `Guard{child, child->lock_order()}` (`order > 0`).

**Cause**
1. Per-node `VmCowPages` locking (`LockedPtr`, `LockedRefPtr`, `LockedParentWalker`) acquires a node's mutex in one helper frame and stores or returns ownership across frames; because `AcquiredLockEntry` resides inside `Guard` on the stack, moving a held lock requires splicing the intrusive list node in place (`ThreadLockState::replace`) without re-running validation or perturbing `ReportingDisabled` counts, and restricting adoption to trivially copyable `Policy::State` so RAII `SaverPolicy` savers cannot restore early.
2. Keeping `LockType &m_lock` alongside `bool m_held` doubled the unvalidated footprint of `Guard<Mutex>` to two words even though `nullptr` on `LockType *` already encodes the unheld/unlocked/taken state.
3. Allowing `held_entry.order() == 0` to satisfy `entry.order() > held_entry.order()` on a `Nestable` class would let an unordered `Guard{vmo->lock()}` silently nest any ordered `VmCowPages` acquisition underneath it, masking a `child -> parent` vs `parent -> child` deadlock without Zircon's `AssertOrderedAliasedLock` complexity.

**Change**
Advance `system/lib/lockdep` onto `refactor/zircon-interface` and complete `Guard` state, `LockOrder`, and `Adoptable`:

```cpp
class LockOrder final {
  public:
    constexpr explicit LockOrder(usize value);
    constexpr auto operator+(usize delta) const -> LockOrder;
    constexpr auto operator-(usize delta) const -> LockOrder;
    ...
};

template <typename LockType, typename Option = NoOption>
class TA_SCOPED_CAPABILITY Guard {
  public:
    using Adoptable = priv::GuardAdoptable<LockType, Option>;

    explicit Guard(Lock<LockType> &lock) TA_ACQUIRE(lock);
    Guard(Lock<LockType> &lock, LockOrder order) TA_ACQUIRE(lock);
    Guard(AdoptLock, Lock<LockType> &lock, Adoptable &&adoptable) TA_ACQUIRE(lock)
        requires std::is_trivially_copyable_v<typename Policy::State>;

    TA_RELEASE() auto take() -> Adoptable
        requires std::is_trivially_copyable_v<typename Policy::State>;
    ...
  private:
    LockType *m_lock{nullptr};
    ...
};
```

- `Guard` uses `LockType *m_lock{nullptr}` as its sole live-ownership indicator (`sizeof(Guard<BareLock>) == sizeof(void *)` when validation is disabled).
- `LockOrder` rejects zero and overflow/underflow (`__builtin_trap()`), provides `+ delta`, `- delta`, `==`, and `<=>`, and deduction guides reject bare integral ranks (`!std::integral<Option>`).
- `ThreadLockState::check_same_class` requires `held_entry.order() != 0 && entry.order() > held_entry.order()` for ordered nesting, reporting `InvalidNesting` whenever an unordered (`order == 0`) `Nestable` acquisition is combined with a second lock of the same class.
- `Guard::take()` and `Guard(AdoptLock, ...)` transfer `(m_lock, m_state, m_entry, m_context)` across frames via `ThreadLockState::replace` under `Policy::ValidationGuard`, trapping if an active `Adoptable` is destroyed or overwritten un-adopted.

**Reference**
Zircon `src/lib/lockdep/include/lockdep/` (`guard.h`, `guard_multiple.h`, `lock_class.h`, `lock_class_state.h`, `lock_dependency_set.h`, `lock_policy.h`, `lock_traits.h`, `thread_lock_state.h`, `runtime_api.h`) and `zircon/kernel/vm/include/vm/vm_cow_pages.h` (`VmCowPages::LockedRefPtr`).

**Verification**
- `python3 system/lib/lockdep/test/run_tests.py`: all `10/10` targets pass (`host` and `tree` `llvm-23` across `smoke.{disabled,metadata-only,validation}` and `threaded.{plain,thread-sanitizer,address-undefined}`).
- `python3 scripts/format_cpp.py --check` and `prebuilt/clang/llvm-23/bin/clang-tidy` on all touched C++ headers and tests: `0` diagnostics.
- `python3 scripts/lint_docs.py --changed`: clean.
- `python3 .agents/skills/verify/scripts/boot_check.py --out out/mm-oop-review`: `dbg PASS`, `rel PASS`, `host-tests PASS`.

**Deliberately not done**
Wiring kernel runtime hooks (`system_get_thread_lock_state`, loop-detection worker), replacing `LOCKDEP_STATE_SAVER` with `lockdep_policy` + `LockValidationGuard` on kernel locks, migrating the ~70 kernel raw lock declarations to `lockdep::Lock<T>`, removing the transitional `Guard(LockType &)` / `SharedGuard(LockType &)` overloads, and booting with `lockdep_enable=true` are isolated in Step 2 of `.agents/tasks/lockdep-cutover/PLAN.md`.

**How it was found**
Prerequisite for per-node `VmCowPages` locking (`.agents/tasks/lockdep-cutover/PLAN.md`, user decisions on 2026-12-07 and 2026-12-08).

**The user's prediction**
None

**Three questions you should be able to answer**
1. Why must `Guard::take()` be constrained with `std::is_trivially_copyable_v<typename Policy::State>`, and what would go wrong if a `SaverPolicy` holding `std::optional<AutoInterruptDisabler>` were moved into an `Adoptable`?
2. Why does `ThreadLockState::replace(original, replacement)` splice `replacement` directly at `iterator_to(original)` instead of calling `release(original)` followed by `acquire(replacement)`?
3. Why does `ThreadLockState::check_same_class` allow a single `Nestable` lock to be acquired via unordered `Guard{lock}` (`order = 0`), yet report `InvalidNesting` when `Guard{parent}` (`order = 0`) is followed by `Guard{child, child->lock_order()}` (`order > 0`)?
