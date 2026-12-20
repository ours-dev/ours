# refactor-object-and-services: zero-legacy ECS capability kernel and EventRing coroutine service stack

**Date**: 2026-12-20

## Delivered

- **Step 1 (`8f1c673dc`)**: Landed `//kernel/lib/ecs_cap` (`EntityId<Tag>`, hierarchical `QuotaLedger` with $O(N)$ cascading revocation and slot reclamation, Structure-of-Arrays `SoaObjectPool`, and 32-byte value `Capability` + flat `CapTable` with one-way `Mint`-stripped sender `badge` stamping) and host GTest specification tests (`4/4` passed).
- **Step 2 (`570733eda`)**: Landed `//system/lib/event_ring` (64-byte cache-aligned `SubmissionEntry` and `CompletionEntry`, `SpscRingView` with single-copy TOCTOU protection, `SharedRingPage`, `MappedRingEndpoint`, and `RingRouter` unifying badged multi-client RPC, one-shot `ReplyToken`s, zero-copy read-only `FrameSlice` borrowing, IRQ completions, and `BadgeRevoked` events) and host GTest specification tests (`4/4` passed).
- **Step 3 (`8ebcdf868`)**: Landed `//system/lib/svc_coro` (compile-time NTTP `Symbol` and `RpcMethod` contracts, pointer-free SoA `StateVault` crash-reattach store, and fixed-slab C++20 stackless `SlabTask<T>` + `CoroServiceHost` multiplexing RPCs, `co_await ctx.wait_for_irq(...)`, and automatic `BadgeRevoked` coroutine frame teardown) and host GTest specification tests (`3/3` passed).
- **Step 4 (this commit)**: Wired the public ABI and vDSO syscalls (`ring_create`, `cap_attenuate`, `cap_revoke`, `ring_enter` in `//system/public/ours/event_ring.hpp` and `//kernel/lib/syscall/src/event_ring.cpp`), implemented `KernelRingEngine` (`//kernel/lib/event_ring_k`) over pinned 4 KiB `VmObjectPaged` shared pages mapped via `PhysMap` in Ring 0 and `vma_map` in Ring 3, added in-kernel `ktest` (`//kernel/tests:event_ring`), and added Ring-3 user-space coroutine/vault hot-reattach and revocation checks in `//system/app/shell`.

## Verification

- **Document & Format Checks**: `scripts/lint_docs.py` (`0` violations across `DESIGN.md`, `PLAN.md`, `RESULT.md`), `scripts/format_cpp.py --check` (`clean`), and `scripts/format_gn.py --check` (`clean`).
- **Host Unit Tests (`out/bringup.x86`)**: `189/189` C++ host test binaries passed (`0` failed, `17.4s`), including `ecs_cap` (`4/4`), `event_ring` (`4/4`), and `svc_coro` (`3/3`).
- **Dual-Image QEMU Boot (`boot_check.py --no-build`)**:
  - `dbg` (`kernel.dev.dbg_1.obi`): `PASS` (`shell finished at 5.6s`, `49 passed, 5 skipped, 0 failed, 0 error lines`, printed `shell: event_ring service checks passed`).
  - `rel` (`kernel.dev.obi`): `PASS` (`shell finished at 5.0s`, `47 passed, 8 skipped, 0 failed, 7/7 required, 0 error lines`, printed `shell: event_ring service checks passed`).
- **In-Kernel Test Suite (`ktest all`)**: `PASS` (`144 passed, 0 failed, 17 skipped`, `62.1s`), including:
  - `EventRing.PinnedSharedVmoAndCrossDomainBadgedRpc` (`6071 us`)
  - `EventRing.ZeroCopyFrameSliceBorrowingAndSessionRevocation` (`3203 us`)
  - `EventRing.UnifiedIrqDeliveryAndCorruptedRingDefense` (`802 us`)
- **Microbenchmark Throughput**: Not measured yet.

## Deviations from the design

None

## Found along the way

- Ring-3 freestanding executables build without a `PT_TLS` runtime (`-ffreestanding -nostdlib++`), so `svc_coro::detail::ACTIVE_SLAB` uses `thread_local` on hosted toolchains and `constinit` `.bss` storage on freestanding Ring-3 targets.
- Public enum bitmask types under `namespace ours` must opt into `USTL_ENABLE_ENUM_BITMASK` rather than defining namespace-scoped `operator&` / `operator|` overloads that shadow global constrained bitmask operators in nested `ours::*` namespaces.

## Not done

- Migrating existing legacy services (`init`, `fshost`, `memfs`, `device-registry`, block drivers) off `ChannelDispatcher`/`PortDispatcher`/`ioservice` onto `EventRing` + `CoroServiceHost` + `StateVault` and retiring the legacy `Dispatcher` hierarchy are left for subsequent migration phases on `exp/refactor.object_and_services`.
