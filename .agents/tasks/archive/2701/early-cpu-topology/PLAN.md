# early-cpu-topology: steps for T-0077

**Date**: 2027-01-01
**Status**: Implemented

## Request

Tickets T-0077, T-0016 and T-0109.

## Decisions

None beyond those of the design.

## Steps

One commit: the levels, the topology and the per-CPU area depend on each other's order.

1. Tests: the topology and the hooks on the host, the page-table walk in the kernel, run on the old code.
2. Named levels, and the table of pointers the boot sorts.
3. `CpuTopology`, the MADT and SRAT readers over it, and the local APIC on it.
4. Units for possible CPUs alone, `CPU_LOCAL_OBJECT`, and every user of an `init()` moved to it.
5. The handoff's lists, the trampoline's two mappings, and the unmapping of `.init*`.
6. The debugger and the monitor, which read the per-CPU template.

## Files

`kernel/lib/cpu_topology/` (new), `kernel/lib/gktl/`, `kernel/mm/`, `kernel/kernel/`, `kernel/arch/x86/`, `kernel/platform/`, `kernel/top/`, `kernel/tests/`, `tools/ours/`.

## Test plan

`./ours check`; `./ours test --all`; one CPU; the NUMA profile, also with `--numa 2`; six CPUs in two sockets; no CPU hotplug; the kernel under UBSan; all kernel tests twice in one boot.
