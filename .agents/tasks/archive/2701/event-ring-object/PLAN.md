# event-ring-object: steps for T-0076

**Date**: 2027-01-01
**Status**: Implemented

## Request

Tickets T-0076 and T-0052.

## Decisions

None beyond those of the design.

## Steps

One commit: the ring, the reservation and the callers of both are one header set.

1. Tests of the acceptance, run on the old code.
2. The reservation, the pending call, the reply's name and the badge's list.
3. The ring, its entry path, the endpoint, and the exchange between handle tables.
4. Interrupts, timers and system calls on the reservation; `EventBroker` goes.
5. `ecs_cap` to `system/lib/`, and `ustl::Result` in the public header and over it.
6. `ipc.bench` on both trees, and what it asks for.

## Files

`kernel/object/`, `kernel/lib/event_ring_k/` (gone), `kernel/lib/syscall/`, `kernel/tests/`, `benches/`, `system/lib/ecs_cap/`, `system/lib/event_ring/`, `system/lib/svc_coro/`, `system/lib/ustl/`, `system/public/ours/`.

## Test plan

`./ours check`; `./ours test --all`; one CPU; the NUMA profile; the kernel under UBSan; all kernel tests twice in one boot.
