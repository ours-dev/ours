# early-cpu-topology: the CPUs are counted before their nodes, per-CPU objects are constructed in place, and boot memory leaves no mapping

**Date**: 2027-01-01

## Delivered

T-0077, T-0016 and T-0109, in the commit that carries this file. What changed and why: `docs/changes/270101/kernel-mm.md`.

## Verification

- `./ours check`: clean. `./ours test --all`: dbg 53 passed, rel 59, host tests 257, kernel tests 430, no failures.
- On one CPU: 308 passed, 142 skipped, no failures. The `numa` profile: kernel tests 446, no failures; with `--numa 2`: 447, no failures; with six CPUs in two sockets, whose APIC ids are 0, 1, 2, 4, 5 and 6: 421, no failures. The kernel under UBSan: 430, no failures.
- Built without CPU hotplug, `BootMappings` passes with nothing left mapped in the lower half.
- `ktest sel=all repeat=2`: only the two tests of T-0088 fail.
- On the code before, the four `BootMappings` tests fail: 3 pages writable and executable, 32 pages of `.init*` mapped after they were freed, 3 writable pages of trampoline code, and a handoff list outside the physmap.
- On the host, a SRAT in reverse order of a MADT with the ids 258 and 0x10004 puts every CPU on its own node.

## Deviations from the design

- The ticket has the trampoline unmapped. With CPU hotplug, which is the default, a CPU that comes back starts on it, so it stays mapped, its code apart from its data.

## Found along the way

- The debugger asks lldb for the address of a per-CPU variable, and lldb gives none for memory it cannot read. Once `.init*` was unmapped, `cpus`, `kthread` and `cl` found nothing. They take the address from the symbol table then.
- The walks over `MAX_CPU` in the counter pages and the sampler met CPUs with no unit, and panicked. They stop at the possible CPUs.
- T-0016: a woken thread went to an idle CPU of its node, and the test wanted one particular CPU of several.
- T-0109: a run of `repeat=2` panicked in a test of priority inheritance, which ran its chain-lock transactions with preemption on. Beside the thread it changes, the old locking panics every time; the test runs there always.

## Not done

- CPUs with an APIC id of 255 or more stay off. They need the x2APIC mode.
