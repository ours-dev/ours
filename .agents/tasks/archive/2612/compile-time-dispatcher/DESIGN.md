# compile-time-dispatcher: Compile-time dispatcher registry and vtable removal

**Date**: 2026-12-25
**Status**: Accepted

## Problem

Every concrete kernel object dispatcher currently opts into checked downcasting by manually declaring `static constexpr auto TYPE_TAG = type_tag(ObjectType::X);` in its class body, which `SoloDispatcher` / `PeeredDispatcher` return through `ustl::RefCounted::rc_type_tag()` (a virtual function on the generic intrusive smart pointer base).

This creates four concrete defects:

1. **Wrong layer ownership**: `ustl::RefCounted` carries a generic virtual `rc_type_tag()` and `TYPE_TAG` protocol (`std::uintptr_t`) solely for `kernel/object`. All `kernel/mm` callers have already dropped it (`VmAreaOrMapping` removed it on 2026-11-28 to eliminate virtual calls in hot loops; `VmObject` uses `Type const m_type` + `as<Derived>()`).
2. **Boilerplate without uniqueness or exhaustiveness checks**: Every dispatcher repeats `TYPE_TAG = type_tag(ObjectType::...)` even though it already uses CRTP (`SoloDispatcher` / `PeeredDispatcher`). Copy-pasting a dispatcher with a duplicate `ObjectType` compiles cleanly and causes silent type confusion (UB) at runtime.
3. **Unnecessary runtime overhead**: Every `HandleTable::get_dispatcher<T>()` pays a virtual call to `rc_type_tag()`, and pure type-check call sites (`HandleTable::remove_as`, `syscall/vmo.cpp`, `syscall/task.cpp`, `event_broker.cpp`, `syscall/bti.cpp`) pay atomic `Arc` `retain + release` refcount churn just to check a type or borrow a concrete pointer.
4. **Preventable vtables across `RefCounted` and `Dispatcher`**:
   - `ustl::RefCounted` declares `virtual ~RefCounted()`, forcing an 8-byte `vptr` onto every non-polymorphic `RefCounted` type in the kernel (`HandleTable`, `PeerHolder`, `Badge`, `HandleAccount`, `MemCache`, `PageSource`, `VmCowPages`, `VmAspace`, `AllocPolicy`).
   - `Dispatcher` carries a vtable for only four hooks (`~Dispatcher`, `on_zero_handles`, `related_koid`, `mint_target`), while 18 of 19 dispatchers declare zero virtual functions of their own and the sole exception (`InterruptDispatcher`) already stores `Flags::Virtual` for its two subclasses (`InterruptEventDispatcher` and `VirtualInterruptDispatcher`).
   - Additionally, `RefCounted::reclaim()` passes `this` (`RefCounted<T> *`) instead of `static_cast<T *>(this)` to `m_deallocate`. For `JobDispatcher::DebugExceptionate` (multiple inheritance: `Exceptionate` first, `RefCounted` second), this only avoided heap corruption by Itanium ABI accident because `RefCounted` was polymorphic and promoted to primary base at offset 0.

## Goals and non-goals

**Goals**:
- Move all dispatcher type registration, uniqueness, non-`None`, exhaustiveness (`-Werror=switch`), hook-signature, and non-polymorphism checks strictly to compile time.
- Eliminate all `TYPE_TAG` boilerplate from concrete dispatchers and remove `rc_type_tag()` / `Rc::downcast` / `virtual ~RefCounted()` from `ustl::RefCounted`.
- Remove the vtable from `Dispatcher` and all 19 concrete dispatchers (including `InterruptDispatcher` and its two subclasses), reducing `sizeof(Dispatcher)` by 8 bytes by packing `ObjectType const m_type` into the existing 4-byte alignment hole between `m_canary` and `m_koid`.
- Eliminate unnecessary atomic refcount churn on type checks and non-owning casts via `is<T>()`, `as<T>()`, `as_mut<T>()`, and zero-atomic rvalue `Dispatcher::downcast<T>(ustl::Arc<Dispatcher> &&)`.
- Fix `RefCounted::reclaim()` to pass `static_cast<T *>(this)` so non-polymorphic multiple-inheritance `RefCounted` objects reclaim the complete object's address.

**Non-goals**:
- Eliminating the single runtime integer comparison at the syscall handle-table trust boundary: user `Uandle` values arrive at runtime, so validating that a handle names the expected `ObjectType` is an unavoidable information-theoretic lower bound.
- Removing virtual destructors from genuinely polymorphic `kernel/mm` bases (`VmObject`, `VmAreaOrMapping`, `PageProvider`); they keep explicit `virtual ~T()`.
- Changing the ABI values of `ObjectType`, handle-lookup error ordering (`BadHandle` -> `BadType` -> `AccessDenied`), or interrupt/dispatcher locking contracts.

## Design

### 1. Requirements and callers

Callers of dispatcher typing and polymorphic lifecycle hooks:
- **`HandleTable`** (`kernel/object/include/ours/object/handle_table.hpp`, `handle_table.cpp`): resolves user `Uandle` to typed `Arc<T>` (`get_dispatcher`, `get_dispatcher_with_rights`), validates type before unlinking (`remove_as`), checks `PortDispatcher` (`attach_port_observer`), and calls `mint_target()` (`mint`).
- **`Handle` / `KernelHandle`** (`kernel/object/handle.cpp`, `handle.hpp`): calls `on_zero_handles()` when the last handle drops.
- **`syscall` and `event_ring_k`** (`kernel/lib/syscall/src/{object,task,vmo,bti}.cpp`, `kernel/lib/event_ring_k/src/event_broker.cpp`): queries `type()`, `related_koid()`, performs checked type predicates, non-owning concrete borrows, and owning casts from untyped `Arc<Dispatcher>`.
- **`ustl::RefCounted` / `ustl::Arc`** (`system/lib/ustl/include/ustl/rc.hpp`): destroys the concrete object when strong count reaches 0 (via `Dispatcher::rc_recycle` -> `rc_finish` -> `Dispatcher::rc_destroy`) and reclaims storage when weak count reaches 0.

### 2. Objects, ownership, and invariants

#### `ustl::RefCounted<T, Policy>` and `ustl::Rc<T, Policy>` (`system/lib/ustl/include/ustl/rc.hpp`)
- **Removes**: `detail::RcTypeTag`, `detail::HasRcTypeTag`, `virtual rc_type_tag()`, `Rc::downcast<U>()`, free `ustl::downcast<T>()`, and `virtual` on `~RefCounted()`.
- **Adds `detail::HasRcDestroy<T>`**:
  ```cpp
  template <typename T>
  concept HasRcDestroy = requires(T *object) {
      { T::rc_destroy(object) } noexcept;
  };
  ```
  `RefCounted::destroy()` calls `T::rc_destroy(static_cast<T *>(this))` when `HasRcDestroy<T>` holds, otherwise `static_cast<T *>(this)->~T()`. This mirrors the existing `HasRcRecycle<T>` customization point.
- **Fixes `RefCounted::reclaim()`**: calls `m_deallocate(static_cast<T *>(this))` instead of `m_deallocate(this)` so multiple-inheritance classes whose `RefCounted` base is not at offset 0 pass the complete object's address to `operator delete` / `Disposer`.
- **Adds `Rc::from_raw(T *pointer) noexcept -> Rc`**: wraps a non-owning raw pointer previously produced by `Rc::into_raw()` without modifying the strong reference count (exact Rust `Arc::from_raw` counterpart to `Rc::into_raw`). Returns an empty `Rc` if `pointer == nullptr`.
- **Polymorphic `kernel/mm` bases**: `VmObject`, `VmAreaOrMapping`, and `PageProvider` change `~T() override = default;` to `virtual ~T() = default;`. Non-polymorphic `final` classes (`MemCache`, `VmCowPages`, `VmAspace`, `PageSource`) drop `override` on their destructors and lose their 8-byte `vptr`.

#### Compile-time `DispatcherRegistry` (`kernel/object/include/ours/object/types.hpp`)
- Forward-declares all 19 concrete dispatchers and defines a single closed compile-time list:
  ```cpp
  template <ObjectType Type, typename ConcreteType>
  struct DispatcherEntry {
      static constexpr auto TYPE = Type;
      using Concrete = ConcreteType;
  };
  ```
- `DispatcherList<Entries...>` enforces on **incomplete types** (at header inclusion time):
  - No entry uses `ObjectType::None`.
  - Every `ObjectType` in `Entries...` is unique (`all_unique_object_types`).
  - Every `Concrete` class in `Entries...` is unique (`all_unique_types`).
- Exposes:
  - `DispatcherRegistry::CONTAINS<T>` and `concept RegisteredDispatcher`.
  - `DispatcherRegistry::type_of<T>() -> ObjectType` (`consteval`).
  - `DispatcherRegistry::ConcreteOf<Type>` (reverse type lookup from `ObjectType` to concrete class).
  - `DispatcherRegistry::COUNT`.

#### `Dispatcher`, `SoloDispatcher`, `PeeredDispatcher` (`kernel/object/include/ours/object/dispatcher.hpp`)
- **Layout**: removes all four `virtual` functions (`~Dispatcher`, `on_zero_handles`, `mint_target`, `related_koid`). Stores `ObjectType const m_type;` immediately after `gktl::Canary m_canary;` (4B + 4B before 8-byte `KoId m_koid`), filling the existing 4-byte alignment hole. Net `sizeof(Dispatcher)` decreases by 8 bytes (removed `vptr`).
- **Invariants**:
  - `m_type` is `const`, initialized in `Dispatcher`'s constructor from `DispatcherRegistry::type_of<Derived>()` by `SoloDispatcher` / `PeeredDispatcher`, and never changes.
  - `!std::is_polymorphic_v<Dispatcher>` and `!std::is_polymorphic_v<T>` for every registered concrete dispatcher and every `InterruptDispatcher` subclass. Under single non-virtual inheritance with no vtable, `Dispatcher` is guaranteed at offset 0 of every concrete dispatcher, so `static_cast<void *>(static_cast<Dispatcher *>(p)) == static_cast<void *>(p)` holds for `reclaim()`.
- **Checked typing API on `Dispatcher`** (replaces `ustl::Rc::downcast`):
  - `type() const -> ObjectType` (`FORCE_INLINE`, reads `m_type`, zero indirection).
  - `is<T>() const -> bool` (constrained on `RegisteredDispatcher<T>`, compares `m_type == type_of<T>()`, zero atomic ops).
  - `as<T>() const -> T const *` / `as_mut<T>() -> T *` (checked non-owning cast, `nullptr` on mismatch, zero atomic ops).
  - `static downcast<T>(ustl::Arc<Dispatcher> &dispatcher) noexcept -> ustl::Arc<T>` (lvalue: retains once on match, empty on mismatch).
  - `static downcast<T>(ustl::Arc<Dispatcher> &&dispatcher) noexcept -> ustl::Arc<T>` (rvalue: transfers ownership via `into_raw()` + `from_raw()` with zero atomic ops on match; leaves `dispatcher` untouched and returns empty on mismatch).
- **Lifecycle & static dispatch**:
  - `on_zero_handles()`, `related_koid()`, `mint_target()`, and `static rc_destroy(Dispatcher *) noexcept` are non-virtual members implemented in a single TU: `kernel/object/dispatcher_dispatch.cpp`.
  - Concrete dispatchers declare `friend class Dispatcher;` where their destructor is private/protected, delete `TYPE_TAG`, and remove `override`/`final` from `~T()`, `on_zero_handles()`, `related_koid()`, and `mint_target()`.

#### Static dispatch TU (`kernel/object/dispatcher_dispatch.cpp`)
- Sole translation unit that includes all 19 concrete dispatcher headers (plus `interrupt_event_dispatcher.hpp` and `virtual_interrupt_dispatcher.hpp`).
- Enforces complete-type compile-time invariants via `static_assert`:
  - Every `Concrete` in `DispatcherRegistry` satisfies `std::is_base_of_v<Dispatcher, Concrete>` and `!std::is_polymorphic_v<Concrete>`.
  - `!std::is_polymorphic_v<InterruptEventDispatcher>` and `!std::is_polymorphic_v<VirtualInterruptDispatcher>`.
  - Exact hook signatures whenever a concrete dispatcher defines its own `on_zero_handles`, `related_koid`, or `mint_target`.
- Uses a `switch (self.type())` **without `default:`** paired with `DispatcherRegistry::ConcreteOf<ObjectType::X>` and a `static_assert` on the case count against `DispatcherRegistry::COUNT`:
  - Adding an `ObjectType` enumerator without registering it fails `-Werror=switch`.
  - Adding a `switch` case without registering it fails `ConcreteOf<Type>`.
  - Adding a `DispatcherRegistry` entry without a `switch` case fails the count `static_assert`.
- Detects subclass hooks via pointer-to-member identity (`!std::is_same_v<decltype(&Concrete::on_zero_handles), decltype(&Dispatcher::on_zero_handles)>`), preventing accidental infinite recursion back into `Dispatcher::on_zero_handles()` while still letting `PeeredDispatcher` provide shared hooks for peered dispatchers.

#### `InterruptDispatcher` vtable removal (`interrupt_dispatcher.{hpp,cpp}`, `interrupt_event_dispatcher.{hpp,cpp}`, `virtual_interrupt_dispatcher.{hpp,cpp}`)
- Removes the four pure virtual methods (`mask_interrupt`, `unmask_interrupt`, `deactivate_interrupt`, `unregister_interrupt_handler`) and `~InterruptDispatcher() override`.
- `mask_interrupt()` and `deactivate_interrupt()` were empty `{}` on both subclasses and are removed (retaining the explanatory comment on why `destroy()` relies on `irq::detach()` masking under L1).
- `unmask_interrupt()`, `unregister_interrupt_handler()`, and `destroy_self()` become non-virtual methods on `InterruptDispatcher` forwarding through a non-null `BackendOps const *const m_ops` table supplied at construction (`static BackendOps const OPS` in `.rodata` for `InterruptEventDispatcher`, `VirtualInterruptDispatcher`, and `interrupt_test.cpp`'s `RecordingInterrupt`):
  - Virtual: `unmask` calls `sync_signals()`; `unregister` is `nullptr`; `destroy` runs `~VirtualInterruptDispatcher()`.
  - Physical: `unmask` delegates to `InterruptEventDispatcher::unmask_line()`; `unregister` delegates to `InterruptEventDispatcher::unregister_line()`; `destroy` runs `~InterruptEventDispatcher()`.
  - Test double (`RecordingInterrupt`): supplies its own `unregister` counter/detach and `~RecordingInterrupt()` with no circular dependency from `InterruptDispatcher` to concrete subclasses.
- Preserves `InterruptEventDispatcher::create()` and `VirtualInterruptDispatcher::create()` signatures and keeps `!std::is_polymorphic_v` across `InterruptDispatcher` and every subclass so `Dispatcher` stays at offset 0.

### 3. States × operations

| Object / pointer state | `is<T>()` | `as<T>()` / `as_mut<T>()` | `downcast<T>(Arc &)` | `downcast<T>(Arc &&)` | `on_zero_handles()` / `related_koid()` / `mint_target()` | `rc_destroy()` |
|---|---|---|---|---|---|---|
| Empty `Arc<Dispatcher>` | N/A (member on `Dispatcher`) | N/A | Returns empty `Arc<T>`, 0 atomics | Returns empty `Arc<T>`, 0 atomics | N/A | Cannot happen (only invoked on strong 1->0) |
| Live `Dispatcher` matching `T` | `true` (1 load + cmp) | Non-null `T const *` / `T *`, 0 atomics | Returns `Arc<T>` (+1 retain) | Moves to `Arc<T>` (source nulled, 0 atomics) | Static `switch(m_type)` invokes `T`'s hook (or default no-op / `0` / empty) | Runs `~T()` (for `Interrupt`: virtual vs physical by `Flags::Virtual`) |
| Live `Dispatcher` not matching `T` | `false` (1 load + cmp) | `nullptr`, 0 atomics | Returns empty `Arc<T>`, 0 atomics | Returns empty `Arc<T>`, source untouched, 0 atomics | Dispatches to actual dynamic `m_type` | Runs actual concrete destructor |
| `m_type == ObjectType::None` | Cannot happen (rejected by `static_assert` in `DispatcherRegistry`) | Cannot happen | Cannot happen | Cannot happen | `unreachable()` | `unreachable()` |
| Unregistered type `U` | Compile error (`RegisteredDispatcher<U>`) | Compile error | Compile error | Compile error | N/A | N/A |
| Polymorphic `Dispatcher` subclass | Compile error (`!std::is_polymorphic_v`) | Compile error | Compile error | Compile error | Compile error | Compile error |

Zircon counterpart: Zircon uses virtual `Dispatcher::get_type()` + `DownCastDispatcher<T>()` (`kernel/object/include/object/dispatcher.h`) and virtual `on_zero_handles()` / `get_related_koid()`. This design departs deliberately by replacing virtual dispatch with a closed compile-time registry and immutable `m_type`, eliminating vtables and per-class `TYPE_TAG` boilerplate.

### 4. Concurrency

- `Dispatcher::m_type` and `InterruptDispatcher::m_flags` are `const`, initialized before the object is published to any handle or thread, so all type checks, casts, and static dispatches are lock-free and race-free with zero synchronization overhead.
- Lock acquisition and lock order inside `HandleTable` (`HandleTable::m_lock` -> `Dispatcher::m_lock`), `InterruptDispatcher` (`L1 -> L2 -> {LI, L3}`, `unmask_interrupt()` and `unregister_interrupt_handler()` called with `m_spinlock` released), and `Dispatcher::rc_recycle()` (thread-local `PendingDeletions` loop) are unchanged.
- In `HandleTable::get_dispatcher_with_rights<T>()`, checking `is<T>()` and `has_rights(required)` before retaining `Arc<T>` keeps both checks under `m_lock` in the exact same error order (`BadHandle` -> `BadType` -> `AccessDenied`) while avoiding a wasted atomic retain/release on `AccessDenied`.

### 5. Failure and undo

- Every type-registration mistake (duplicate `ObjectType`, duplicate class, `ObjectType::None`, missing `ObjectType` case, unregistered `T`, polymorphic subclass, mismatched hook signature) fails at compile time — no runtime failure state exists.
- Failed runtime casts (`as<T>()`, `downcast<T>()`) return `nullptr` / empty `Arc<T>` with no side effects and no refcount change.
- `InterruptEventDispatcher::create()` early failure (before returning `KernelHandle`) drops `Arc<InterruptEventDispatcher>` -> `RefCounted<Dispatcher>::release()` -> `Dispatcher::rc_recycle()` -> `Dispatcher::rc_destroy()` -> `InterruptDispatcher::destroy_self()` -> `~InterruptEventDispatcher()` -> `reclaim()` (`kfree` at offset 0). No leaks, no misaligned free.

## Alternatives considered

1. **Keep `ustl::RefCounted::rc_type_tag()`, move `ObjectType` into `SoloDispatcher` template parameter**:
   - Removes per-subclass `TYPE_TAG` line, but leaves RTTI coupled into `ustl::RefCounted`, keeps virtual calls on every syscall handle lookup, does not catch duplicate `ObjectType` at compile time, and retains all `vptr`s. Rejected as cosmetic.
2. **Compile-time `DispatcherRegistry` + `m_type`, but keep `Dispatcher`'s vtable for `on_zero_handles` / `related_koid` / `mint_target` / `~Dispatcher`**:
   - Simpler (no `dispatcher_dispatch.cpp`, no `InterruptDispatcher` change), but leaves an 8-byte `vptr` on every `Dispatcher`, keeps indirect calls on lifecycle hooks, and does not fulfill the goal of eliminating vtables. Rejected per user choice.
3. **Store `std::variant<Arc<D1>, ..., Arc<D19>>` directly in `Handle`**:
   - Doubles `Handle::m_dispatcher` from 8 bytes to 16 bytes, complicates non-virtual shared `Dispatcher` operations (`attach_observer`, `PortObserver::m_object`, `wait_one`) that operate uniformly on `Dispatcher`, and still requires `Dispatcher` base state. Rejected as heavier than keeping `Arc<Dispatcher>` with immutable `m_type`.
4. **LLVM-style `classof` (`isa<T>` / `dyn_cast<T>`)**:
   - Designed for deep multi-level hierarchies where intermediate abstract classes also downcast by enum range. `Dispatcher` is flat (one level below `Dispatcher`, with `InterruptDispatcher`'s two kinds internal), so range conventions add ceremony without benefit. Rejected.

## Decisions

| Decision | Options | Recommendation | User's prediction | Decided |
|---|---|---|---|---|
| Type-tag & downcast mechanism | (A) Compile-time `DispatcherRegistry` + `m_type` + vtable removal; (B) Keep `Dispatcher` vtable; (C) Keep `ustl::Rc::rc_type_tag` | A | User asked for all-in compile time and vtable removal | A (2026-12-25) |
| `ustl::RefCounted` destructor & `rc_type_tag` | Remove `virtual ~RefCounted()` and `rc_type_tag()`, add `HasRcDestroy` + `Rc::from_raw`, fix `reclaim()` offset | Remove both and fix `reclaim()` | Needed to eliminate `vptr` on `Dispatcher` and non-polymorphic `RefCounted` types | Accepted with A (2026-12-25) |
| `InterruptDispatcher` vtable | Remove 4 pure virtuals and dispatch on `Flags::Virtual` vs keep vtable | Remove virtuals and dispatch on `Flags::Virtual` | Required by Itanium ABI so `Dispatcher` stays at offset 0 for `reclaim()` | Accepted with A (2026-12-25) |

## Testing and verification

- **Host tests (`system/lib/ustl/test/rc_test.cpp`, `rc_doc_examples_test.cpp`)**:
  - `static_assert(!std::is_polymorphic_v<Item>)` verifying zero vtable on non-polymorphic `RefCounted`.
  - `test_from_raw` verifying `into_raw()` -> `from_raw()` preserves exact strong count with zero extra retain/release.
  - `test_rc_destroy` verifying custom `HasRcDestroy` destroys concrete derived object without any vtable.
  - `test_multiple_inheritance_reclaim` verifying a non-polymorphic first base + `RefCounted` second base reclaims the complete object address cleanly under ASan/UBSan.
  - Existing `test_polymorphic` verifying polymorphic `RefCounted` subclasses that declare their own `virtual ~Base()` still destruct derived types correctly.
- **Kernel unit tests (`kernel/tests/`)**:
  - Add `dispatcher_test.cpp` (or extend `handle_revoke_test.cpp`) covering:
    - `static_assert(!std::is_polymorphic_v<Dispatcher>)` and non-polymorphism of concrete dispatchers.
    - `is<T>()`, `as<T>()`, `as_mut<T>()` (match and mismatch, zero refcount change).
    - `Dispatcher::downcast<T>()` lvalue (+1 refcount on match, 0 on mismatch) and rvalue (0 refcount change on match with source nulled; source preserved on mismatch).
    - Static dispatch of `on_zero_handles()`, `related_koid()`, `mint_target()`, and `rc_destroy()` across solo, peered (`ChannelDispatcher`), `EventRingDispatcher`, and both `InterruptDispatcher` kinds (`VirtualInterruptDispatcher` and `InterruptEventDispatcher`).
- **Full verification (`./ours check`, `./ours test`)**:
  - `clang-format`, `clang-tidy`, comment/doc checks.
  - Host test matrix (plain + sanitizers).
  - Both dev images (`dbg` + `rel`) boot in QEMU + `object`, `mm`, and `irq` `ktest` suites (including `Interrupt`, `InterruptLine`, `PinLines`, `EventRing`, `HandleRevoke`, `Port`, `Bti`, `Pager`, `Timer`, `SamplerClaim`, `ThreadJoin`).

## Open questions

None
