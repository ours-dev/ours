# compile-time-dispatcher: Compile-time dispatcher registry, vtable removal, and RefCounted optimization delivered

**Date**: 2026-12-25

## Delivered

Delivered in the working tree (uncommitted, awaiting user's commit preference):

1. **`ustl::Rc` / `RefCounted` cleanup, lifecycle hooks, and hot-path optimization** (`system/lib/ustl/include/ustl/rc.hpp`, `test/rc_test.cpp`, `test/rc_doc_examples_test.cpp`, `docs/rc.md`, `kernel/mm/include/ours/mm/object_cache.hpp`, `kernel/mm/object_cache.cpp`):
   - Added `detail::HasRcDestroy<T>` (`T::rc_destroy(T *) noexcept -> void`) to `RefCounted::destroy()`.
   - Added `Rc::from_raw(T *)` paired with `Rc::into_raw()`.
   - Fixed `RefCounted::reclaim()` to pass `static_cast<T *>(this)` instead of `this`, preventing misaligned deallocation under non-polymorphic multiple inheritance (`JobDispatcher::DebugExceptionate`).
   - Removed `detail::RcTypeTag`, `detail::HasRcTypeTag`, `virtual rc_type_tag()`, `Rc::downcast()`, `ustl::downcast()`, and `virtual` on `RefCounted::~RefCounted()`.
   - Switched strong owners to one collective implicit weak reference (acquired on `0 -> 1`, released in `rc_finish()`), halving atomic RMW instructions on every `Arc` retain and non-final release (`1 LOCK` instead of `2`).
   - Shrank `m_strong` / `m_weak` to `std::uint32_t` (with `MAX_REFCOUNT` overflow trap) and removed per-instance `m_deallocate` / `set_deallocate()` after migrating its sole kernel caller (`MemCache`) to static `MemCache::Disposer`. `sizeof(RefCounted<T, Policy>)` dropped from 24 B to 8 B.
   - Updated the 3 polymorphic `kernel/mm` bases (`VmObject`, `VmAreaOrMapping`, `PageProvider`) to declare `virtual ~T() = default;` and removed `override` from the 4 non-polymorphic `final` destructors (`MemCache`, `VmCowPages`, `VmAspace`, `PageSource`).
2. **Compile-time `DispatcherRegistry` and zero-boilerplate checked casts** (`kernel/object/include/ours/object/types.hpp`, `dispatcher.hpp`, `handle_table.{hpp,cpp}`, all 19 `*_dispatcher.hpp`, `event_broker.cpp`, `syscall/{vmo,object,task,bti}.cpp`, `benches/kernel/object/handle_lookup_bench.cpp`):
   - Added closed compile-time `DispatcherEntry` / `DispatcherList` / `DispatcherRegistry` / `RegisteredDispatcher` with compile-time non-`None`, unique `ObjectType`, and unique concrete-type assertions, plus dense `0..18` `u8` kind index (`kind_of<T>()`, `object_type_of(u8)`, `ConcreteAt<Index>` via C++26 pack indexing).
   - Stored `u8 const m_kind` at offset `0x0c` in `Dispatcher` (immediately after 8B `RefCounted` + 4B `m_canary`), populated automatically by `SoloDispatcher` / `PeeredDispatcher`.
   - Replaced all 19 `TYPE_TAG` declarations and `type_tag()` with `Dispatcher::kind()`, `type()`, `is<T>()`, `as<T>()`, `as_mut<T>()`, and lvalue / zero-atomic rvalue `Dispatcher::downcast<T>()`.
3. **Complete vtable removal and compact filtered static dispatch** (`kernel/object/dispatcher_dispatch.cpp`, `kernel/object/BUILD.gn`, `interrupt_dispatcher.{hpp,cpp}`, `interrupt_event_dispatcher.{hpp,cpp}`, `virtual_interrupt_dispatcher.{hpp,cpp}`, `kernel/tests/dispatcher_test.cpp`, `kernel/tests/interrupt_test.cpp`):
   - Removed all 4 `virtual` functions from `Dispatcher` and wired compile-time filtered dispatch over `u8 m_kind` (`dispatch_matching`) plus exhaustive `-Werror=switch` `is_object_type_registered()` check, `!std::is_polymorphic_v` assertions, and pointer-to-member hook signature assertions in `kernel/object/dispatcher_dispatch.cpp`.
   - Replaced `InterruptDispatcher`'s 4 pure virtuals with a non-polymorphic `constinit BackendOps const` pointer table.
   - Added `kernel/tests/dispatcher_test.cpp` (registered in `kernel/tests/BUILD.gn` and `build/test_scopes.json`) and regenerated all affected `docs/api/` markdown files.

## Verification

- **Layout, codegen, and symbol audit**:
  - `sizeof(RefCounted<T, Policy>)`: **24 B → 8 B (-16 B on every `RefCounted` object kernel-wide)**.
  - `sizeof(Dispatcher)` (via `dwarfdump` on `object.dispatcher.cpp.o`): **`0xe0` (224 B) → `0xd8` (216 B, vtable removed) → `0xc8` (200 B, -24 B total)**; all hot metadata (`m_strong`, `m_weak`, `m_canary`, `m_kind`, `m_koid`) fits in the first 24 bytes of cache line 0.
  - `llvm-nm vmours.with-tests`: **0 vtables** across all 19 `Dispatcher` classes and all non-polymorphic `RefCounted` types (`HandleTable`, `Badge`, `PeerHolder`, `HandleAccount`, `MemCache`, `VmAspace`, `VmCowPages`, `PageSource`, `AllocPolicy`).
  - `llvm-objdump` / `llvm-size` on `object.dispatcher_dispatch.cpp.o`:
    - `mint_target()`: 130 B text + 268 B rodata + indirect jump + 2 `LOCK` atomics → **74 B text + 0 B rodata + direct `cmpb $0x11` + 0 frame + 1 `LOCK XADDL`**.
    - `on_zero_handles()`: 268 B rodata → **87 B text + 76 B rodata, 0 frame** (pure tail-call jumps).
    - `related_koid()`: 115 B text + 268 B rodata → **66 B text + 72 B rodata, 0 frame**.
    - `rc_destroy()`: 621 B text + 268 B rodata → **135 B text (-78%) + 76 B rodata (-72%), 0 frame**.
    - Total dispatch `.rodata` jump tables: **1,072 B → 224 B (-79%)**; total `.text`: **1,056 B → 362 B (-66%)**.
- **Static checks (`./ours check`)**: `format-cpp`, `format-gn`, `lint-docs`, `comments`, and `tidy` (46 files) all PASS.
- **Host tests**:
  - `./ours test`: `host-tests` PASS (209 passed, 0 failed).
  - `host-asan/obj/system/lib/ustl/rc-test` (ASan): `all rc tests passed` (`sizeof == 8`, collective weak ref, `MultiNonPoly` at non-zero offset, `from_raw`, `rc_destroy`, `!std::is_polymorphic_v<Item>`).
  - `host-tsan/obj/system/lib/ustl/rc-race-test` (TSan): `ok=94036 fail=163`, zero data races.
- **Kernel boots & ktests**:
  - `dbg` QEMU boot PASS (6.3s, 51 passed, 5 skipped, 0 failed, 0 error lines).
  - `rel` QEMU boot PASS (5.5s, 49 passed, 8 skipped, 0 failed, 8/8 required, 0 error lines).
  - `ktest` PASS: 123 passed, 0 failed, 16 skipped across 40 suites (`smoke`, `event_ring`, `object`, `mm`, `Dispatcher`, `Interrupt`), plus `InterruptLine.*`, `PinLines.*`, `Bti.*`, `Timer.*`, `SamplerClaim.*` (9 passed, 0 failed, 0 skipped).
  - `debugger` PASS (10 commands read 4 CPUs).

## Deviations from the design

- **`InterruptDispatcher` backend dispatch**: Refined from `Flags::Virtual` branching to a non-polymorphic `constinit BackendOps const *` table so `interrupt_test.cpp`'s `RecordingInterrupt` subclass remains intact and `interrupt_dispatcher.cpp` avoids circular includes of concrete subclasses. Updated `DESIGN.md` to match.
- **Post-Step-3 optimization pass (#1–#3)**: Added collective implicit weak reference (`1 LOCK` per `Arc` copy/drop), 8-byte `RefCounted` (`u32` counts + static `MemCache::Disposer`), and dense `u8 m_kind` + compile-time filtered dispatch (`dispatch_matching`) after inspecting the compiled assembly and DWARF layouts.

## Found along the way

- **Latent multiple-inheritance bug in `ustl::RefCounted::reclaim()`**: `reclaim()` previously passed `this` (`RefCounted<T> *`) instead of `static_cast<T *>(this)` to `m_deallocate`, which would corrupt the heap for `JobDispatcher::DebugExceptionate` once `RefCounted` stopped being polymorphic. Fixed and guarded by `test_multiple_inheritance_reclaim` under ASan.
- **`benches/kernel/object/handle_lookup_bench.cpp`**: Direct caller of `rc_type_tag()` / `TYPE_TAG` and `slot.object.downcast<VmoDispatcher>()`; migrated to `is<VmoDispatcher>()` and `Dispatcher::downcast<VmoDispatcher>()`.
- **Pre-existing non-trivial `static inline` globals in headers** (`clock.hpp`, `resource_dispatcher.hpp`): emit duplicate `.init_array` stubs in every TU including them; noted for separate cleanup.

## Not done

None
