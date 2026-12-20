# refactor-object-and-services: staged implementation plan for ECS capabilities and ring services

**Date**: 2026-12-20
**Status**: Proposed

## Request

Build the zero-legacy `object` and `service` foundation on branch `exp/refactor.object_and_services` inside `.worktrees/exp-refactor.object_and_services`, starting with Step 1: pure-memory ECS kernel object pools, unforgeable badged capabilities, and explicit quota pools with contiguous $O(N)$ revocation, verified on the host toolchain.

## Decisions

| Decision | Options | Recommendation | User's prediction | Decided |
|---|---|---|---|---|
| Coexistence during bring-up | 1. Build new primitives as standalone host-tested modules before cutting syscalls over; 2. Wipe legacy `kernel/object` immediately | Option 1 (keep tree buildable at every step) | | Option 1 (2026-12-20) |

## Steps

1. Land `//kernel/lib/ecs_cap` (`EntityId`, `QuotaLedger`, `SoaObjectPool`, `Capability`, and `CapTable`) with host unit tests wired into `//:default`, verifying generational ABA defense, one-way badge stamping, and $O(N)$ contiguous quota revocation.
2. Land `//system/lib/event_ring` (`EventRing` shared-memory submission/completion rings with local-copy TOCTOU protection, batch submission, and `BadgeRevoked` / IRQ completion delivery) with host unit tests.
3. Land `//system/lib/svc_coro` (compile-time NTTP `RpcMethod`, pointer-free `StateVault` crash-reattach store, and slab-allocated C++20 `Task<T>` coroutine dispatcher over `EventRing`) with host unit tests demonstrating crash recovery without dropping client badges.
4. Wire kernel ring syscalls and cut a first end-to-end user-space service over to the new stack, verified with dual-image QEMU boot.

## Files

- `.agents/tasks/refactor-object-and-services/DESIGN.md` — architectural blueprint for the zero-legacy object and service model.
- `.agents/tasks/refactor-object-and-services/PLAN.md` — staged execution and verification plan.
- `BUILD.gn` — wire `//kernel/lib/ecs_cap:tests($host_toolchain)` into `//:default`.
- `kernel/lib/ecs_cap/BUILD.gn` — GN interface and host test targets for `ecs_cap`.
- `kernel/lib/ecs_cap/include/ecs_cap/entity_id.hpp` — strongly typed generational `EntityId<Tag>` and error codes.
- `kernel/lib/ecs_cap/include/ecs_cap/quota_pool.hpp` — hierarchical `QuotaLedger` with cascading revocation bitmask.
- `kernel/lib/ecs_cap/include/ecs_cap/soa_pool.hpp` — cache-aligned Structure-of-Arrays `SoaObjectPool` with $O(N)$ quota sweep.
- `kernel/lib/ecs_cap/include/ecs_cap/capability.hpp` — `32`-byte `Capability` with one-way `Badge` stamping and flat `CapTable`.
- `kernel/lib/ecs_cap/test/BUILD.gn` — GTest executable target for `ecs_cap`.
- `kernel/lib/ecs_cap/test/ecs_cap_test.cpp` — specification tests for generational IDs, SoA pools, badged capabilities, and quota revocation.

## Test plan

- `python3 scripts/lint_docs.py .agents/tasks/refactor-object-and-services/DESIGN.md .agents/tasks/refactor-object-and-services/PLAN.md` reports zero violations.
- `./prebuilt/ninja/ninja -C out/bringup.x86 host/obj/kernel/lib/ecs_cap/test/ecs_cap` compiles cleanly with zero warnings.
- `./out/bringup.x86/host/obj/kernel/lib/ecs_cap/test/ecs_cap` passes all specification tests.
