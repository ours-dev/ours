# early-cpu-topology: the CPUs are counted before their nodes, per-CPU objects are constructed in place, and boot memory leaves no mapping

**Date**: 2027-01-01
**Status**: Implemented

T-0077, with T-0016 and T-0109.

## Problem

- The SRAT reader gave CPU numbers out by itself, in the order of its entries, because the MADT was read much later. The MADT reader then numbered by its own order. Where the two differ, a CPU has another CPU's node.
- The per-CPU area is filled by copying bytes. A scheduler, a timer queue or a DPC runner links to itself or keeps its CPU's number, so each had an `init()` that made it a second time over the copy, and flags that said whether that had happened.
- An init hook is a constant, and the boot sorted the constants in place. Levels were `Level + 1` to `+ 5`, in files that did not know of each other.
- The handoff points at lists by physical address, good only while physboot's identity map stands.
- At the end of the boot the `.init*` frames went to the page allocator and stayed mapped, code included. The AP trampoline was mapped readable, writable and executable.

## Goals and non-goals

- One table says which hardware CPU each CPU number is, made before anything is placed by CPU.
- A type that bytes cannot copy does not compile as a `CPU_LOCAL`.
- No page of the kernel's address space is writable and executable, and the `.init*` sections are not mapped once the boot is over.
- Not a goal: x2APIC mode. A CPU whose id needs it is numbered and stays off.

## Design

**Order of the boot.** A hook at a level runs once that stage is up and before the next one starts.

| Level | What is true after it |
|---|---|
| Acpi | the firmware's tables are found |
| CpuTopology | every possible CPU has its number |
| EarlyMemory, Numa | memory and CPUs are known by node |
| Pmm | the page allocator owns memory |
| CpuLocal | every possible CPU has its unit, its objects constructed |
| CpuPlacement | every possible CPU is on a node |
| Heap, Vmm, and on | as before, each with a name |

**CpuTopology.** CPU number to hardware id, and back. The boot CPU is 0, found by CPUID. The MADT adds the others. The SRAT reader looks each id up and numbers none; an id it does not find is counted and said. The interrupt controller sends by the same table.

**Per-CPU storage.**

| | `CPU_LOCAL` | `CPU_LOCAL_OBJECT` |
|---|---|---|
| Type | trivially copyable | any |
| Each CPU's copy | made by copying the template | constructed in place, with the CPU's number at hand |
| Before `CpuLocal::init()` | the boot CPU's works | an assertion |
| After | works | works |

Only possible CPUs have a unit.

**Boot memory.**

| Memory | While booting | After |
|---|---|---|
| `.init*` | as linked, in the area `k:init` | unmapped on every CPU, then freed. The area keeps the addresses |
| trampoline, code page | read, execute | the same with CPU hotplug; else unmapped, then freed |
| trampoline, data page | read, write | the same |
| trampoline, page tables | no map of its own | |
| handoff | copied; its lists are re-based on the physmap | the same |

**A CPU that does not start** is put into INIT before the next one is tried, so that it cannot wake up later on the trampoline's pages.

## Alternatives considered

- Keep the SRAT's numbers and correct them when the MADT is read. Every table filled in between would have to be corrected too.
- Construct per-CPU objects on first use. Each access would ask, and a remote CPU would have to construct for another.
- Mark `.init*` not executable and leave it mapped. Freed memory would still be readable and writable through a second address.

## Decisions

- D1. Within a level the hooks run in the linker's order, and nobody may rely on it. A hook that follows another one gets a level between them.
- D2. The constructors run at the end of `CpuLocal::init()`, before the slab. They may not allocate, nor reach each other's objects.
- D3. `klockdep`'s held-lock lists stay a plain array: locks are taken before per-CPU objects exist.

## Testing and verification

Host tests of the topology with sparse ids in another order, and of the hooks' order. Kernel tests that walk the page tables, and that look at objects on every CPU. A boot with a gap in the APIC ids, one without CPU hotplug, and the full matrix.

## Open questions

None.
