# compile-time-dispatcher: Implementation plan for compile-time dispatcher registry and vtable removal

**Date**: 2026-12-25
**Status**: Implemented

## Request

Replace the per-dispatcher `static constexpr auto TYPE_TAG = type_tag(ObjectType::...);` and `ustl::RefCounted::rc_type_tag()` virtual downcast pattern with a compile-time `DispatcherRegistry` and eliminate vtables from `Dispatcher`, all concrete dispatchers (including `InterruptDispatcher`), and non-polymorphic `ustl::RefCounted` types.

Scope ends at `system/lib/ustl` (`rc.hpp`, tests, docs), the 7 `kernel/mm` headers adjusting `~T()` after `virtual ~RefCounted()` removal, `kernel/object` (registry, `Dispatcher`, `InterruptDispatcher`, all 19 dispatchers, `HandleTable`), and the kernel downcast call sites in `kernel/lib/syscall` and `kernel/lib/event_ring_k`. Polymorphic `kernel/mm` bases (`VmObject`, `VmAreaOrMapping`, `PageProvider`) keep their own `virtual ~T()`.

## Decisions

| Decision | Options | Recommendation | User's prediction | Decided |
|---|---|---|---|---|
| Type-tag & vtable strategy | Route A (compile-time registry + `m_type` + vtable removal) vs Route B (variant in Handle) vs keep vtable | Route A with full vtable removal | User requested all-in compile time and vtable removal | Route A + no vtable (2026-12-25) |

## Steps

1. **`ustl::Rc` lifecycle primitives and `reclaim()` offset fix**
   - **What**: Add `detail::HasRcDestroy<T>` to `RefCounted::destroy()`, add `Rc::from_raw(T *)` paired with `Rc::into_raw()`, and fix `RefCounted::reclaim()` to pass `static_cast<T *>(this)` instead of `this`.
   - **Why now**: `Dispatcher` needs `HasRcDestroy` to destroy concrete subclasses without a virtual destructor, `Dispatcher::downcast` needs `from_raw()` for zero-atomic rvalue transfers, and `reclaim()` must be fixed before `virtual ~RefCounted()` is removed so `JobDispatcher::DebugExceptionate` (multiple inheritance) never passes a shifted base pointer to `operator delete`.
   - **Test-first specification**: Add `test_from_raw`, `test_rc_destroy`, and `test_multiple_inheritance_reclaim` to `system/lib/ustl/test/rc_test.cpp` first and confirm they fail before editing `rc.hpp`.
   - **Verification**: Build and run host `ustl` tests (`rc_test`, `rc_race_test`, `rc_doc_examples_test`) under plain + sanitizer builds, plus `./ours check`.
   - **Commit**: Commit 1 (`ustl: add rc_destroy hook, Rc::from_raw, and fix reclaim base offset`).

2. **Compile-time `DispatcherRegistry`, `m_type`, checked casts, and removal of `TYPE_TAG` / `rc_type_tag`**
   - **What**:
     - Define `DispatcherEntry`, `DispatcherList`, `DispatcherRegistry`, and `RegisteredDispatcher` in `kernel/object/include/ours/object/types.hpp` with compile-time uniqueness and non-`None` checks.
     - Add `ObjectType const m_type` to `Dispatcher` (in the 4B padding after `m_canary`), populated automatically by `SoloDispatcher` / `PeeredDispatcher` from `DispatcherRegistry::type_of<Derived>()`.
     - Add `Dispatcher::type()`, `is<T>()`, `as<T>()`, `as_mut<T>()`, and lvalue/rvalue `Dispatcher::downcast<T>()`.
     - Remove `type_tag()` and all 19 `TYPE_TAG` declarations; migrate all call sites in `handle_table.{hpp,cpp}`, `event_broker.cpp`, and `syscall/{vmo,object,task,bti}.cpp` to `is<T>()` / `as_mut<T>()` / `Dispatcher::downcast<T>()`.
     - Remove `RcTypeTag`, `HasRcTypeTag`, `virtual rc_type_tag()`, `Rc::downcast`, and `ustl::downcast` from `rc.hpp`, `rc_test.cpp`, `rc_doc_examples_test.cpp`, and `system/lib/ustl/docs/rc.md`.
   - **Why now**: Eliminates every caller of `rc_type_tag()` across the repository in one atomic cutover so `ustl::RefCounted` can drop its remaining virtual function cleanly in Step 3.
   - **Test-first specification**: Add `kernel/tests/dispatcher_test.cpp` (registered in `kernel/tests/BUILD.gn`) testing `DispatcherRegistry` queries, `is<T>()`, `as<T>()`, `as_mut<T>()`, lvalue/rvalue `downcast<T>()` refcount invariants, and negative mismatches; confirm it fails before implementing the new API.
   - **Verification**: Host `ustl` tests, `./ours check`, and `./ours test` covering `Dispatcher` + `object` ktest suites and dual-image QEMU boots.
   - **Commit**: Commit 2 (`object: replace TYPE_TAG and rc_type_tag with compile-time DispatcherRegistry`).

3. **Remove vtables from `RefCounted`, `InterruptDispatcher`, and `Dispatcher`**
   - **What**:
     - Remove `virtual` from `RefCounted::~RefCounted()`; mark `VmObject`, `VmAreaOrMapping`, and `PageProvider` destructors `virtual ~T() = default;`; remove `override` from `~MemCache()`, `~VmCowPages()`, `~VmAspace()`, and `~PageSource()`.
     - Remove the four pure virtuals from `InterruptDispatcher`, dispatching `unmask_interrupt()`, `unregister_interrupt_handler()`, and `destroy_self()` via `Flags::Virtual` in `interrupt_dispatcher.cpp`.
     - Remove all four `virtual` functions from `Dispatcher` (`~Dispatcher`, `on_zero_handles`, `related_koid`, `mint_target`), add `Dispatcher::rc_destroy()`, implement exhaustive `-Werror=switch` static dispatch with `!std::is_polymorphic_v` and hook-signature `static_assert`s in `kernel/object/dispatcher_dispatch.cpp` (wired in `kernel/object/BUILD.gn`), and clean up `override`/`final`/`friend` across all 19 concrete dispatchers.
   - **Why now**: With `rc_type_tag()` gone from Step 2, removing `virtual ~RefCounted()`, `InterruptDispatcher` virtuals, and `Dispatcher` virtuals together preserves the Itanium ABI zero-offset invariant for every dispatcher at once.
   - **Test-first specification**: Add `static_assert(!std::is_polymorphic_v<Item>)` in `rc_test.cpp` and `static_assert(!std::is_polymorphic_v<Dispatcher>)` + static lifecycle hook tests (`on_zero_handles`, `related_koid`, `mint_target`, physical & virtual `InterruptDispatcher` teardown, `ChannelDispatcher` peer teardown) in `kernel/tests/dispatcher_test.cpp`; confirm failure before vtable removal.
   - **Verification**: Host `ustl` tests (plain + sanitizers), `./ours check`, and `./ours test` covering dual-image QEMU boots (`dbg` + `rel`) plus `Dispatcher`, `object`, `mm`, and `irq` ktest suites; record `sizeof(Dispatcher)` before/after in `RESULT.md`.
   - **Commit**: Commit 3 (`object,ustl: remove vtables from RefCounted, InterruptDispatcher, and Dispatcher`).

## Files

- Created:
  - `kernel/object/dispatcher_dispatch.cpp`
  - `kernel/tests/dispatcher_test.cpp`
  - `.agents/tasks/compile-time-dispatcher/DESIGN.md`
  - `.agents/tasks/compile-time-dispatcher/PLAN.md`
  - `.agents/tasks/compile-time-dispatcher/RESULT.md` (at closeout)
- Modified:
  - `system/lib/ustl/include/ustl/rc.hpp`
  - `system/lib/ustl/test/rc_test.cpp`
  - `system/lib/ustl/test/rc_doc_examples_test.cpp`
  - `system/lib/ustl/docs/rc.md`
  - `kernel/mm/include/ours/mm/vm_object.hpp`
  - `kernel/mm/include/ours/mm/vm_area_or_mapping.hpp`
  - `kernel/mm/include/ours/mm/page_request.hpp`
  - `kernel/mm/include/ours/mm/object_cache.hpp`
  - `kernel/mm/include/ours/mm/vm_cow_pages.hpp`
  - `kernel/mm/include/ours/mm/vm_aspace.hpp`
  - `kernel/object/BUILD.gn`
  - `kernel/object/include/ours/object/types.hpp`
  - `kernel/object/include/ours/object/dispatcher.hpp`
  - `kernel/object/include/ours/object/handle_table.hpp`
  - `kernel/object/handle_table.cpp`
  - `kernel/object/include/ours/object/*_dispatcher.hpp` (all 19 concrete dispatchers + `interrupt_event_dispatcher.hpp` + `virtual_interrupt_dispatcher.hpp`)
  - `kernel/object/interrupt_dispatcher.cpp`
  - `kernel/object/interrupt_event_dispatcher.cpp`
  - `kernel/object/virtual_interrupt_dispatcher.cpp`
  - `kernel/lib/event_ring_k/src/event_broker.cpp`
  - `kernel/lib/syscall/src/vmo.cpp`
  - `kernel/lib/syscall/src/object.cpp`
  - `kernel/lib/syscall/src/task.cpp`
  - `kernel/lib/syscall/src/bti.cpp`
  - `kernel/tests/BUILD.gn`
- Deleted:
  - None

## Test plan

1. **Host unit tests (`system/lib/ustl`)**:
   - `rc_test`: all existing cases plus `test_from_raw`, `test_rc_destroy`, `test_multiple_inheritance_reclaim`, and `static_assert(!std::is_polymorphic_v<Item>)` -> prints `all rc tests passed` (plain + ASan/UBSan).
   - `rc_race_test` & `rc_doc_examples_test`: exit 0.
2. **Static checks (`./ours check`)**:
   - `clang-format`, `clang-tidy`, doc/comment checks pass with zero warnings on all changed files.
3. **Kernel tests and QEMU boots (`./ours test`)**:
   - Both `kernel.dev.obi` (`rel`) and `kernel.dev.dbg_1.obi` (`dbg`) boot to shell cleanly.
   - `ktest` suites pass: `Dispatcher` (new), `HandleRevoke`, `EventRing`, `Interrupt`, `InterruptLine`, `PinLines`, `Port`, `Bti`, `Pager`, `Resource`, `Timer`, `SamplerClaim`, `ThreadJoin`, plus `mm` suites covering `VmObject` / `VmAspace` / `PageSource` destruction.
4. **Layout measurement**:
   - Confirm `sizeof(Dispatcher)` decreases by 8 bytes (vptr eliminated, `m_type` fills existing 4B padding after `m_canary`) and `std::is_polymorphic_v<Dispatcher> == false` for all 19 registered dispatchers and both `InterruptDispatcher` subclasses.
