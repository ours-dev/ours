# refactor-object-and-services: staged implementation plan for ECS capabilities and ring services

**Date**: 2026-12-20
**Status**: Implemented

## Request

Build the zero-legacy `object` and `service` foundation on branch `exp/refactor.object_and_services` inside `.worktrees/exp-refactor.object_and_services` across four staged slices: ECS kernel object pools and badged quota capabilities, shared-memory `EventRing` routing, stackless C++20 coroutine service hosts with pointer-free `StateVault` hot-reattach, and end-to-end kernel syscalls verified under dual-image QEMU boot.

## Decisions

| Decision | Options | Recommendation | User's prediction | Decided |
|---|---|---|---|---|
| Coexistence during bring-up | 1. Build new primitives as standalone host-tested modules before cutting syscalls over; 2. Wipe legacy `kernel/object` immediately | Option 1 (keep tree buildable at every step) | | Option 1 (2026-12-20) |

## Steps

1. Land `//kernel/lib/ecs_cap` (`EntityId`, `QuotaLedger`, `SoaObjectPool`, `Capability`, and `CapTable`) with host unit tests wired into `//:default`, verifying generational ABA defense, one-way badge stamping, and $O(N)$ contiguous quota revocation.
2. Land `//system/lib/event_ring` (`EventRing` shared-memory submission/completion rings with local-copy TOCTOU protection, batch submission, and `BadgeRevoked` / IRQ completion delivery) with host unit tests.
3. Land `//system/lib/svc_coro` (compile-time NTTP `RpcMethod`, pointer-free `StateVault` crash-reattach store, and slab-allocated C++20 `SlabTask<T>` coroutine dispatcher over `EventRing`) with host unit tests demonstrating crash recovery without dropping client badges.
4. Wire kernel `EventRing` syscalls (`ring_create`, `cap_attenuate`, `cap_revoke`, `ring_enter`) backed by pinned 4 KiB `VmObject` shared pages, add in-kernel `ktest` (`EventRing.*`), and run an end-to-end Ring-3 coroutine/vault service check in `shell`, verified with dual-image QEMU boot.

## Files

- `.agents/tasks/refactor-object-and-services/DESIGN.md` — architectural blueprint for the zero-legacy object and service model.
- `.agents/tasks/refactor-object-and-services/PLAN.md` — staged execution and verification plan.
- `BUILD.gn` — wire host test targets for `ecs_cap`, `event_ring`, and `svc_coro` into `//:default`.
- `kernel/lib/ecs_cap/` — `EntityId<Tag>`, `QuotaLedger`, `SoaObjectPool`, `Capability`, `CapTable`, and host GTest suite.
- `system/lib/event_ring/` — `SubmissionEntry`, `CompletionEntry`, `SpscRingView`, `SharedRingPage`, `MappedRingEndpoint`, `RingRouter`, and host GTest suite.
- `system/lib/svc_coro/` — `Symbol`/`RpcMethod` NTTP contracts, `StateVault` crash-reattach store, `CoroSlabPool`/`SlabTask`/`CoroServiceHost`, and host GTest suite.
- `system/public/ours/event_ring.hpp` and `system/public/ours/syscalls/event_ring.gni` — public `CapToken`, `CapRights`, option enums, and vDSO syscall declarations (`ring_create`, `cap_attenuate`, `cap_revoke`, `ring_enter`).
- `system/public/ours/syscalls.gni`, `system/public/ours/vdso.hpp`, and `system/public/public_headers.gni` — export the `event_ring` syscall family and public header.
- `kernel/lib/event_ring_k/` — `KernelRingEngine` backing `EventRing` and `FrameObject` capabilities over pinned `VmObject` pages via `PhysMap`.
- `kernel/lib/syscall/include/syscall/handlers.hpp`, `kernel/lib/syscall/src/event_ring.cpp`, and `kernel/lib/syscall/BUILD.gn` — typed syscall handlers enforcing `design 4.1` rollback-safe publishing and `design 4.5` error precedence.
- `kernel/tests/event_ring_test.cpp` and `kernel/tests/BUILD.gn` — in-kernel `ktest` suite covering cross-domain badged RPC, zero-copy `FrameSlice` read-only borrowing, quota revocation sweeps, IRQ delivery, and corrupted ring defense.
- `system/app/shell/BUILD.gn` and `system/app/shell/shell_tests.cpp` — Ring-3 user-space verification of `EventRing` syscalls, `CoroServiceHost`, `StateVault` crash hot-reattach, and `BadgeRevoked` session teardown on both `dbg` and `rel` images.

## Test plan

- `python3 scripts/lint_docs.py .agents/tasks/refactor-object-and-services/DESIGN.md .agents/tasks/refactor-object-and-services/PLAN.md` reports zero violations.
- `python3 .agents/skills/verify/scripts/boot_check.py` passes all four gates:
  - `host-tests`: all host GTest binaries in `//:default` (including `ecs_cap`, `event_ring`, and `svc_coro`) pass.
  - `dbg` and `rel`: dual-image QEMU boots reach `--- end ---` with `"shell: event_ring service checks passed"` and zero `FAILED` or `[error]` lines.
  - `ktest`: `ktest all` passes all in-kernel suites including `EventRing.*`.
