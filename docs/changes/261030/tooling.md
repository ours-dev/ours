# tooling changes

## A generated NUMA machine can have memoryless nodes and a SLIT, so the memoryless-CPU fix has a machine to be tested on (2026-10-30)

**Files**
- `scripts/qemu_boot.py` — `MEMLESS=<k>` makes the last `k` nodes of a generated machine hold CPUs and no memory; `SLIT=1` gives a generated machine a distance table. Both are off by default, and every existing configuration's QEMU arguments are unchanged.
- `.agents/skills/ours-verify/SKILL.md` — says what the two switches are for, how to run them, and that a NUMA machine on the default build tests nothing.

**Symptom**
The fix for CPUs on a proximity domain with no memory (`docs/changes/261029/mm.md`) had no machine in the tree to be tested on. `pmnode.test` carries a verdict for it, "every CPU the firmware placed on a node with no memory runs from one that exists", but none of the machines `qemu_boot.py` builds places a CPU on a domain with no memory: the uniform machine has one node, the designed machine four nodes that all have memory, and a generated one gives every node a memory backend. The fix was checked with scripts kept in a session's scratch directory, which go when the session does. Anyone who later changed `NodePlacement::seed_from_firmware()` or `claim_unplaced_cpus()` would have had no boot to tell them they had brought the crash back.

**Cause**
The objects involved:

- The SRAT, which names memory by region, each region with a proximity domain, and CPUs by entry, each CPU with one. A domain can therefore appear in the CPU entries and in no memory region.
- The kernel's nodes. A node exists in mm only if it owns memory, so a domain named only by CPUs has no `PmNode` behind it.
- `numa_args()` in `qemu_boot.py`, which turns a node count into QEMU's `-numa` arguments. It made a memory backend for every node (`memory-backend-ram`, which is what gives the guest an SRAT memory entry), so no node it built could be one the SRAT names only by its CPUs.
- The SLIT, which QEMU builds only when told distances with `-numa dist`. A generated machine told none has an SRAT and no SLIT.

Why the machine needs both forms of firmware: the crash was reachable only with a SLIT until `c7b911cf`, because without one `acpi_init_numa()` returned before reading the CPU bindings, and the memoryless domain was never seen. After that commit it is reachable either way. A machine that has only one form would pass for the other.

**Change**
Before, `numa_args()` made a backend per node and wrote `memdev=m<n>` on every node line:

```python
for node in range(nodes):
    args += ["-object", f"memory-backend-ram,size={node_mem}M,id=m{node}"]
...
args += ["-numa", f"node,nodeid={node}{cpu_arg},memdev=m{node}"]
```

After, only the first `nodes - memless` nodes get a backend and a `memdev`, and with `memless` the CPUs go in blocks over all nodes, so the memoryless ones have some:

```python
memory_nodes = nodes - memless
for node in range(memory_nodes):
    args += ["-object", f"memory-backend-ram,size={node_mem}M,id=m{node}"]
...
memdev_arg = f",memdev=m{node}" if node < memory_nodes else ""
args += ["-numa", f"node,nodeid={node}{cpu_arg}{memdev_arg}"]
```

`NUMA=2 MEMLESS=1` is `-numa node,nodeid=0,cpus=0-3,memdev=m0 -numa node,nodeid=1,cpus=4-7`: four CPUs on a node with no memory. With `SLIT=1` every pair of nodes is given a distance of 20, one direction each, since QEMU mirrors it and refuses a matrix with a pair missing. The memory is divided between the nodes that have it, and the combinations that make no machine (`MEMLESS` or `SLIT` without `NUMA=<n>`, `n >= 2`; no node left with memory; fewer CPUs than nodes) stop with a message instead of reaching QEMU.

Rejected: a named layout in the table beside the designed one. It would fix the shape at four CPUs on one memoryless node, where a count lets a test ask for more of them, and it would not compose with `SLIT`.

Not rejected but left to the user, and not done: putting any of these machines into the standard check.

**Reference**
None, this project's own tooling. The firmware shapes are QEMU's `-numa node` (a node without `memdev` is memoryless) and `-numa dist`.

**Verification**
- The arguments of `NUMA=1`, `NUMA=2`, `NUMA=3`, `NUMA=33` and a five-node two-CPU machine, computed before and after the change, are identical.
- On the `mm_numa = true` build, both images, `pmnode.test` and `pmzone.test`, every configuration passes. The numbers are read from the logs:

| Machine | SRAT | SLIT | CPUs | `pmnode.test` | `pmzone.test` |
|---|---|---|---|---|---|
| `NUMA=0` | none | none | none | 21 checks | 3 checks |
| `NUMA=1` | 5 regions, 5 re-homed | 4 localities | 8 placed | 57 | 9 |
| `NUMA=33` | 34 regions, 33 re-homed, 1 truncated | none | 8 placed | 393 | 14 |
| `NUMA=33 SLIT=1` | as above | 33 localities, "using 32 of them" | 8 placed | 393 | 14 |
| `NUMA=2 MEMLESS=1` | 2 regions, 2 re-homed | none | "4 CPU(s) on a node with no memory; they run from node 0" | 21 | 5 |
| `NUMA=2 MEMLESS=1 SLIT=1` | as above | 2 localities | as above | 21 | 5 |

- That the memoryless machine catches the bug, by taking the fix out: with the condition in `NodePlacement::seed_from_firmware()` made always true (an uncommitted edit, restored afterwards), the plain machine still passes, while `NUMA=2 MEMLESS=1` and `NUMA=2 MEMLESS=1 SLIT=1` both fail on the dbg image with `Assertion failed on node with message: CPU 4 was claimed by node 1, which does not exist`. The rel image passes in both, as the comment on that function says it would: the assertion is compiled out, and the write through the missing node goes unnoticed. Removing the check outright does not compile (`nodes` becomes an unused capture), which is why the edit keeps the expression.
- `NUMA=33 SLIT=1` is the first machine to run the clamp in `srat.cpp`: the log says `the ACPI SLIT declares 33 localities` and `using 32 of them; this kernel holds 32 nodes`.
- The default machine, both images and the host tests, pass with the script as changed.

**Deliberately not done**
- No machine joins the standard check. Whether `NUMA=1`, `NUMA=33` and these belong in it is a decision about how long the check may take and what it must cover, and is the user's.
- The boot CPU is never on the memoryless node: the last nodes are the memoryless ones, and CPU 0 is on node 0. Firmware that puts the boot CPU on a domain with no memory is a different shape, and what `seed_from_firmware()` does for it is not tested here.
- `qemu_debug.py` is not changed. It forwards the environment, so both switches work under it.

**How it was found**
By asking what a later change would have to trip over. The scripts that reproduced the crash lived outside the tree. Writing the switches then produced a second finding: the first boots of the memoryless machine passed on the default build, and the log printed no `numa:` line at all, only `pmm: 1 node(s) own memory`. That build has `MAX_NODES` at 1 and does not compile the SRAT parse, so the machine was never read. The same applies to the `NUMA=1` and `NUMA=33` boots made earlier today on the default build while verifying the merge into the baseline: they booted and passed, and tested nothing about NUMA. They were repeated on `mm_numa = true` for the table above.

**The user's prediction**
None.

**Three questions you should be able to answer**
1. Why does a domain that only CPUs name have no node in mm, and what did the kernel do with such a CPU before the fix?
2. Why does only the dbg image fail when the fix is removed, and what does the rel image do instead?
3. Why does the machine need to exist with a SLIT and without, given that the crash is one bug?
