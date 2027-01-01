# counted-handles: steps for T-0075

**Date**: 2027-01-01
**Status**: Implemented

## Request

Ticket T-0075.

## Decisions

None beyond those of the design.

## Steps

One commit: the handle, the observer seam and the registry are one header set.

1. Shell checks that fail on the old code: the pager's port after a bad out-pointer, finite deadlines.
2. The registry's families, and the interrupt classes.
3. `KernelHandle`, `Handle`, and every caller.
4. The observer seam.
5. The pager, the thread's start, the deadlines.
6. Kernel tests of each.

## Files

`kernel/object/`, `kernel/lib/syscall/`, `kernel/lib/userabi/`, `kernel/lib/event_ring_k/`, `kernel/tests/`, `system/public/ours/syscalls/`, `system/app/shell/`.

## Test plan

`./ours check`; `./ours test --all`; one CPU; the NUMA profile; the kernel under UBSan; all kernel tests twice in one boot.
