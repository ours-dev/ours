# Profiles, sanitizers, and machine topologies

`--profile NAME` selects a machine, GN build arguments, and test target from
`build/profiles.json`. Run `./ours test --list` to enumerate all profiles. Add
new machines or build configurations to `build/profiles.json`, never in ad-hoc
shell commands or CI YAML.

```bash
./ours test --profile up
./ours test --profile numa 'Steal.*' --repeat 20
./ours run start --profile numa
```

A profile's machine settings override `./ours run qemu` environment variables,
and explicit CLI flags (`--smp N`, `--mem MB`, `--numa [N]`, `--memless K`,
`--slit`, `--disk FILE`) override both. Profiles needing distinct GN args
build into a subdirectory inside `--out` (e.g. `out/bringup.x86/verify-numa`).

## Repeat and stress hunting

Use `--repeat N` instead of hand-written shell loops: it builds once, runs up
to `N` iterations, and stops at the first failure so logs reflect the failing
run.

```bash
./ours test 'Steal.*' --repeat 50
./ours test --smp 1 --repeat 20
```

## Full verify sets, sanitizers, and coverage

```bash
./ours test --profile verify       # or: prebuilt/ninja/ninja -C out/bringup.x86 verify
./ours test --profile full         # adds high-mem (3 GiB) and NUMA profiles
prebuilt/ninja/ninja -C out/bringup.x86 coverage
./ours test cov kernel
```

- **`verify` set:** plain host tests, ASan+UBSan, TSan, LSan host tests, plus
  boots with 4 CPUs, 1 CPU (`up`), 128 MiB (`low-mem`), and `kernel-ubsan`.
- **`full` (`verify_full`) set:** adds `high-mem` (3 GiB) and both NUMA
  profiles (`numa`, `numa-truncated`).
- **Host sanitizers:** `host-asan`, `host-tsan` (data races), `host-lsan`
  (leaks, which ASan skips on macOS), and `host-tysan` (strict aliasing;
  experimental — read its diagnostics rather than its exit code because it
  reports inside libc++/gtest). MemorySanitizer is unavailable on macOS.
  Install runtimes via `./ours setup llvm-runtimes --only asan --only ubsan
  --only tsan --only lsan --only tysan`.

## RAM above 4 GiB (`high-mem`)

The default 512 MiB machine never reaches physical memory above 4 GiB. On q35,
high RAM appears only past `MEM=2816` (above the 4 GiB PCI hole). Always boot
`--profile high-mem` (or `MEM=3072`) after changes to `phys`, memory map
parsing, or the AP trampoline.

## NUMA, SRAT, SLIT, and APIC ID topologies

NUMA testing requires **both** the `mm_numa = true` build (sets `MAX_NODES`
and compiles SRAT/SLIT parsing) **and** the QEMU firmware topology (`NUMA=...`
env var). Either alone tests a single node. Check `dbg.log` with `grep -a` for
`numa: the ACPI SRAT describes` to confirm a real NUMA boot.

`--profile numa` configures both; standalone `./ours test ktest` does not take
`--profile`, so pass the env vars and the profile's build directory explicitly:

```bash
./ours test --profile numa
NUMA=1 ./ours test ktest --out out/bringup.x86/verify-numa 'ktest sel=PmNode.*'
```

| Machine knobs | Topology produced | What it exercises |
|---------------|-------------------|-------------------|
| `NUMA=1` | 4-node machine with SRAT + SLIT | Zone/node fallback order, `Gaf::ThisNode`, per-node watermarks, `AllocPolicy` |
| `NUMA=33` | 33 generated nodes, SRAT only (no SLIT) | `srat.cpp` proximity-domain truncation past `MAX_NODES` and SRAT-without-SLIT path |
| `NUMA=33 SLIT=1` | 33 nodes with SRAT + distance table (20) | `srat.cpp` SLIT locality clamp past `MAX_NODES` |
| `NUMA=2 MEMLESS=1` (with and without `SLIT=1`) | Last node has CPUs and zero RAM | `CpuNodeMap::seed()` and `PmNode.MatchesTheMachineItRunsOn` (only `dbg` asserts catch failures) |
| `SMP=6 SOCKETS=2` | APIC IDs `0, 1, 2, 4, 5, 6` (sparse) | `CpuTopology`, MADT/SRAT parsing, IPI routing where CPU index != APIC ID |

## Kernel shell test commands

```bash
./ours test ktest --out out/<dir> 'ktest sel=list'
./ours test ktest --out out/<dir> 'ktest sel=all'
./ours test ktest --out out/<dir> 'ktest sel=Sched.*:-Sched.Slow'
```

- Logs go to `$TMPDIR/ours-kshell-<out>-<hash>/` (printed by the runner).
- `ktest sel=all` first runs `ktest sel=list` and asserts `ran=` matches the
  listed count so unlinked tests cannot silently pass.
- `crash`, `lockup nmi`, `lockup spin <cpu>`, and `lockup spin all` terminate
  the guest and must be the final command in a run; `--silence N` controls the
  NMI silence watchdog (default 15 s; `0` disables).
