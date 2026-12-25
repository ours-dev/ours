# refactor-object-and-services: zero-legacy ECS capability kernel and ring-coroutine service model

**Date**: 2026-12-20
**Status**: Implemented

## Problem

The existing `kernel/object` and `system/service` layers inherit four structural bottlenecks from traditional pointer-centric microkernels:

- Kernel objects form a polymorphic `Dispatcher` class hierarchy (~25 types) with per-object heap allocations, reference counts, mutexes, and observer lists, causing pointer-chasing cache misses and cascading destruction hazards.
- Inter-process communication allocates kernel `MessagePacket` buffers per send and requires one `Channel` pair plus one `PortObserver` slot per client connection ($O(N)$ kernel objects for $N$ clients).
- Asynchronous notifications are fragmented across six separate mechanisms (`Channel`, `Port`, `Interrupt`, `Pager`, `Exceptionate`, object signals).
- User-space services discover peers via string paths (`/svc/...`), split sequential logic across manual `on_signals` callbacks, and store business state as private heap pointer graphs that cannot survive process crashes or hot binary swaps.

## Goals and non-goals

- Replace the polymorphic `Dispatcher` hierarchy with six orthogonal kernel primitives stored in Structure-of-Arrays (SoA) Entity-Component-System (ECS) pools (`QuotaPool`, `CapTable`, `FrameObject`/`AddressSpace`, `EventRing`, `Sandbox`/`ExecCtx`, `HwToken`).
- Multiplex arbitrary numbers of clients onto a single server `EventRing` using kernel-stamped, unforgeable 64-bit `Badge` capabilities (`1` server ring + $N$ badged send capabilities = $0$ per-connection kernel objects).
- Unify RPC requests/replies, hardware IRQs, timers, page faults, and capability revocation notifications into a single shared-memory submission/completion ring (`EventRing`) with zero-copy `FrameObject` slices.
- Build user-space services around compile-time typed contracts (no external IDL or `/svc` string lookup), arena-allocated C++20 stackless coroutines (`Task<T>`), and pointer-free SoA `StateVault` shared pages for sub-millisecond crash recovery and hot upgrade.
- Non-goal: binary or ABI compatibility with the legacy `Dispatcher` / `Channel` / `ioservice` stack on this experimental branch.

## Design

### Kernel object layer (`kernel/object`)

- **`EntityId<Tag>` and `SoaObjectPool<Tag, Capacity, Components...>`**: Every kernel resource is identified by a generational value handle (`u32 index`, `u32 odd_alive_generation`) rather than a `Dispatcher *`. Hot attributes live in contiguous cache-aligned columns separate from cold accounting columns.
- **`QuotaPool`**: Explicit kernel memory and slot budget capability (inspired by seL4 untyped memory). Kernel object creation charges an explicit `QuotaPool`; revoking a `QuotaPool` reclaims all derived slots in an $O(N)$ contiguous column scan without recursive destructor chains.
- **`CapTable` and `Capability` (`32` bytes)**: Flat per-sandbox array of `{PrimitiveKind, Rights, EntityId, DerivationNode, u64 badge}`. Attenuating a capability with `Rights::Mint` stamps a non-zero `badge` once and strips `Rights::Mint`, making sender identity unforgeable.
- **`EventRing`**: Paired shared-memory submission and completion rings (`64`-byte cache-aligned descriptors) backed by pinned `FrameObject` pages. Small payloads (`<= 40` bytes) travel inline; bulk payloads pass read-only sealed `FrameObject` slice capabilities; hardware interrupts and `BadgeRevoked` events are posted directly by the kernel as `RingCompletion` entries (counterpart of Linux `io_uring` CQE delivery combined with seL4 endpoint badges).

### User-space service layer (`system/service`)

- **Compile-time `RpcMethod<Symbol, Req, Resp>`**: Uses C++20 NTTP string literals (`consteval` FNV-1a 64-bit ordinals) and `std::is_trivially_copyable_v` constraints to verify wire safety at compile time without code generation.
- **Slab-backed `Task<T>` coroutine runtime**: Services write linear `co_await` handlers over `EventRing`. Outbound operations batch into the submission ring and flush in one `ring_enter` syscall; `BadgeRevoked` completion events destroy in-flight coroutine frames for that client, releasing RAII leases automatically.
- **`StateVault<Symbol, SoaState>`**: Stateful services keep pointer-free SoA tables inside a parent-supervised `FrameObject`. Across a service crash or binary replacement, the supervisor re-injects the existing server `EventRing` and `StateVault` pages so `StateVault::attach_or_init()` resumes in place without dropping client capabilities.

## Alternatives considered

- **Incremental refactoring of `Dispatcher` and `HandleTable`**: Rejected for this experimental branch because keeping per-connection `Channel` pairs and kernel-copied `MessagePacket` queues preserves the $O(N)$ connection state and control/data plane split.
- **Closed `std::variant` of all kernel objects**: Rejected because adding a primitive forces global recompilation; typed SoA pools indexed by `PrimitiveKind` keep domains decoupled.
- **POSIX / VFS-everything (`/svc` and text pseudo-files)**: Rejected as the core service substrate because string path parsing defers wiring errors to runtime and forces serialization overhead onto structured system services; VFS remains an optional leaf adapter for POSIX file clients only.

## Decisions

| Decision | Options | Recommendation | User's prediction | Decided |
|---|---|---|---|---|
| Cross-process payload transport in `EventRing` | 1. Inline 32B + `FrameObject` slice capability for large data; 2. Kernel copy between sender/receiver buffers | Option 1 (inline 32B + read-only attenuated `FrameObject` slice) | | Option 1 (2026-12-20) |
| Coroutine frame allocation in services | 1. Fixed per-service slab arena (`operator new` overload on `promise_type`); 2. General heap allocator | Option 1 (slab arena, deterministic zero-heap-fragmentation) | | Option 1 (2026-12-20) |

## Testing and verification

- Host unit tests (`ninja -C out/bringup.x86`) for `SoaObjectPool`, `Capability::attenuate` badge invariants, `EventRing` SPSC/MPMC descriptor batching and TOCTOU local-copy defense, `StateVault` crash-reattach simulation, and `Task<T>` coroutine cancellation on `BadgeRevoked`.
- Dual-image QEMU boot and `ktest` verification once the ring syscall seam is wired into the kernel image.

## Open questions

- Whether `EventRing` capability transfer slots should resolve eagerly during `ring_submit` or lazily when the receiver drains `RingCompletion`.
