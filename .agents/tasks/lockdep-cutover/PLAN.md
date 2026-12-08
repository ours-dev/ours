# lockdep-cutover: reshape system/lib/lockdep and migrate kernel locks

**Date**: 2026-12-07
**Status**: Accepted

## Request

Execute the `lockdep` half of Option B (approved 2026-12-07) required before per-node `VmCowPages` locking: implement the full target `system/lib/lockdep` library specified in `system/lib/lockdep/docs/interface.md` (with no transitional raw-lock `Guard` overload), wire up kernel `ThreadLockState` runtime glue and `lockdep_policy` traits for the kernel's synchronization primitives, migrate all kernel lock declarations to `lockdep::Lock<T>`, and verify clean boot and kernel tests with `lockdep_enable=true`.

## Decisions

| Decision | Options | Recommendation | User's prediction | Decided |
|---|---|---|---|---|
| `VmCowPages` hierarchy locking and `lockdep` integration strategy | (A) Per-node `VmCowPages` mutex first, `lockdep` cutover later; (B) Full `system/lib/lockdep` cutover (`interface.md`, no raw-lock `Guard`) first, then Zircon-style per-node `VmCowPages` locking with `ValidationOptions::Nestable` and `lock_order_` | Option B | None | Option B (2026-12-07) |

## Steps

1. **Reshape `system/lib/lockdep` headers and host tests (`Disabled`, `MetadataOnly`, `Validation`)**:
   - Align `system/lib/lockdep/include/lockdep/*.hpp` with `system/lib/lockdep/docs/interface.md` and Zircon's `src/lib/lockdep`: `FeatureLevel`, `ValidationOptions` (`Nestable`, `MultiAcquire`, `Leaf`, `IrqSafe`, `ReAcquireFatal`), `LockPolicy` (`pre_validate`, `acquire`, `release`, `ValidationGuard`), tag-based `class_id<Tag, Options>()`, `Lock<LockType>`, `SingletonLock`, `Guard` (`order` constructor + `take() -> Adoptable` + `AdoptLock`), `GuardMultiple`, `ThreadLockState`, and `runtime_api.hpp`.
   - Expand `system/lib/lockdep/test/` host tests across all three `FeatureLevel`s (`run_tests.py`), verify with `clang-format`, `clang-tidy`, and `boot_check.py`, and commit.
2. **Wire kernel `lockdep` runtime glue and migrate kernel lock declarations**:
   - Provide `lockdep_policy` / `lockdep_traits` for `sync::SpinLock`, `sync::Mutex`, `sync::CriticalMutex`, `sync::RwLock`, and `sync::LocalLock`, adapt `SharedGuard`, embed `ThreadLockState` in `task::Thread` and per-CPU interrupt context, implement `current_lock_context()` and `report_violation()`, and migrate kernel lock declarations (~70 declarations across ~60 files, leaving `kernel/kernel/task/fair.cpp` and `kernel/include/ours/task/fair.hpp` untouched).
   - Verify `boot_check.py` with both `lockdep_enable=false` and `lockdep_enable=true`, and commit.

## Files

- `.agents/tasks/lockdep-cutover/PLAN.md` — two-step `lockdep` cutover plan and test matrix
- `system/lib/lockdep/include/lockdep/*.hpp` — target `lockdep` interface implementation
- `system/lib/lockdep/test/*` — host unit tests across `Disabled`, `MetadataOnly`, and `Validation`
- `kernel/include/ours/lockdep.hpp` — kernel `lockdep` re-exports and runtime declarations
- `kernel/include/ours/sync/*.hpp` — `lockdep` policy bindings and `Lock<T>` instrumentation
- `kernel/include/ours/task/thread.hpp` — per-thread `lockdep::ThreadLockState`
- `docs/changes/261207/lockdep.md` — change record for `system/lib/lockdep` cutover
- `docs/changes/261207/kernel.md` — change record for kernel `lockdep` migration

## Test plan

- `python3 system/lib/lockdep/test/run_tests.py`: all `Disabled`, `MetadataOnly`, and `Validation` host tests pass.
- `prebuilt/clang/llvm-23/bin/clang-tidy` on touched headers and sources: `0` diagnostics.
- `python3 .agents/skills/verify/scripts/boot_check.py --out out/mm-oop-review`: `dbg PASS`, `rel PASS`, `host-tests PASS` under both `lockdep_enable=false` and `lockdep_enable=true`.
