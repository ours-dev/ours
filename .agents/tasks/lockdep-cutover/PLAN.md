# lockdep-cutover: reshape system/lib/lockdep and migrate kernel locks

**Date**: 2026-12-07
**Status**: Implemented

## Request

Execute the `lockdep` half of Option B (approved 2026-12-07) required before per-node `VmCowPages` locking: advance `system/lib/lockdep` onto the `refactor/zircon-interface` design (`system/lib/lockdep/docs/interface.md`) with pointer-sized `Guard`, strong non-zero `LockOrder`, and `Guard::take() -> Adoptable` / `AdoptLock`, then wire up kernel `ThreadLockState` runtime glue and `lockdep_policy` declarations for the kernel's synchronization primitives, migrate all kernel lock declarations to `lockdep::Lock<T>` (removing the transitional raw-lock `Guard` overload), and verify clean boot and kernel tests with `lockdep_enable=true`.

## Decisions

| Decision | Options | Recommendation | User's prediction | Decided |
|---|---|---|---|---|
| `VmCowPages` hierarchy locking and `lockdep` integration strategy | (A) Per-node `VmCowPages` mutex first, `lockdep` cutover later; (B) Full `system/lib/lockdep` cutover (`interface.md`, no raw-lock `Guard`) first, then Zircon-style per-node `VmCowPages` locking with `ValidationOptions::Nestable` and `lock_order_` | Option B | None | Option B (2026-12-07) |
| `Guard` state and `LockOrder` constructor ergonomics | Encapsulate `Policy::State` internally as default-constructed lifecycle storage, shrink unvalidated `Guard` to a single `LockType *`, use strong non-zero `LockOrder` (`+`/`-`/`<=>`) without tag boilerplate, and evolve directly on top of `system/lib/lockdep` branch `refactor/zircon-interface` (`117e1c1`) | Option 1 (`refactor/zircon-interface` base + `Guard` state & `Adoptable` extensions) | None | Approved (2026-12-08) |

## Steps

1. **Advance `system/lib/lockdep` onto `refactor/zircon-interface` and add `Guard` adoption & `LockOrder` arithmetic**:
   - Build directly on `system/lib/lockdep` `refactor/zircon-interface` (`117e1c1`: `FeatureLevel`, `ValidationOptions`, `LockPolicy` + `SaverPolicy` shim, `lock_class<Tag, Options>()`, `Lock<LockType>`, `ScopedGuard`, cross-state `check_irq_safety_across_states`, dual-state `assert_no_locks_held`).
   - Converge `Guard` state to a single `LockType *` (`sizeof(void *)` when validation is off and `Policy::State` is empty), upgrade `LockOrder` to a strong non-zero value type with `+`/`-`/`<=>`, require non-zero rising `LockOrder` on both held and new locks when nesting a `Nestable` class, and add `ThreadLockState::replace` + `Guard::take() -> Adoptable` / `Guard(AdoptLock, ...)` for trivially copyable policy states.
   - Update `kernel/include/ours/lockdep.hpp`, expand `system/lib/lockdep/test/smoke.cpp` across all three `FeatureLevel`s (`run_tests.py`), verify with `clang-format`, `clang-tidy`, and `boot_check.py`, and commit.
2. **Wire kernel `lockdep` runtime glue, migrate kernel lock declarations, and remove raw-lock `Guard`**:
   - Provide `lockdep_policy` / `lockdep_traits` (with `LockValidationGuard` where interrupts remain enabled) for `sync::SpinLock`, `sync::Mutex`, `sync::CriticalMutex`, `sync::RwLock`, and `sync::LocalLock`, embed per-CPU and per-`Thread` `ThreadLockState`, implement `system_get_thread_lock_state()`, violation reporters, and the loop-detection worker thread, migrate kernel lock declarations (~70 declarations across ~60 files, leaving `kernel/kernel/task/fair.cpp` and `kernel/include/ours/task/fair.hpp` untouched), and delete the transitional `Guard(LockType &)` / `SharedGuard(LockType &)` overloads.
   - Verify `boot_check.py` with both `lockdep_enable=false` and `lockdep_enable=true`, and commit.

## Files

- `.agents/tasks/lockdep-cutover/PLAN.md` — two-step `lockdep` cutover plan and test matrix
- `system/lib/lockdep/include/lockdep/*.hpp` — target `lockdep` interface implementation
- `system/lib/lockdep/docs/interface.md` — public `lockdep` interface specification
- `system/lib/lockdep/test/*` — host unit tests across `Disabled`, `MetadataOnly`, and `Validation`
- `kernel/include/ours/lockdep.hpp` — kernel `lockdep` re-exports and `SharedGuard`
- `kernel/include/ours/sync/*.hpp` — `lockdep` policy bindings and `Lock<T>` instrumentation
- `kernel/include/ours/task/thread.hpp` — per-thread `lockdep::ThreadLockState`
- `docs/changes/261207/lockdep.md` — change record for `system/lib/lockdep` advancement and `Guard` adoption
- `docs/changes/261207/kernel.md` — change record for kernel `lockdep` migration

## Test plan

- `python3 system/lib/lockdep/test/run_tests.py`: all `10/10` `Disabled`, `MetadataOnly`, `Validation`, TSan, and ASan/UBSan targets pass on both `host` and `tree` (`llvm-23`) compilers.
- `prebuilt/clang/llvm-23/bin/clang-tidy` on touched headers and sources: `0` diagnostics.
- `python3 .agents/skills/verify/scripts/boot_check.py --out out/mm-oop-review`: `dbg PASS`, `rel PASS`, `host-tests PASS` under `lockdep_enable=false` in Step 1 and under both `lockdep_enable=false` and `lockdep_enable=true` in Step 2.
