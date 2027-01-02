---
name: verify
description: Build the ours kernel and boot both dev images in QEMU to prove a change works, and debug a boot that fails (breakpoints and backtraces through the lldb MCP server). Use after any change to kernel, phys, userboot, init, shell or build files, before every commit (`./ours commit`), whenever the user says verify, build and boot, "验证一下", "跑一下", "启动看看", or asks whether something still boots, and when a boot panics, asserts or hangs ("panic 了", "卡住了", "看下调用栈"). A clean compile is not verification in this repo.
---

# Verify an ours change

A booted change is done when it builds, the host tests pass, **both** dev
images boot (`kernel.dev.dbg_1.obi` and `kernel.dev.obi`), the shell and
PS/2 input self-checks pass, and the scoped kernel tests pass. "It compiles"
is not verification, and neither is booting one image.

For C++ edits, run `cpp-write-and-verify` (`./ours check`) first; this skill
proves runtime behavior.

## Reference map

Load only what the current task needs:

| Need | Reference |
|------|-----------|
| Profiles, sanitizers, NUMA/SLIT/MEMLESS/SOCKETS/high-mem topologies, `--repeat`, coverage | [references/profiles-and-numa.md](references/profiles-and-numa.md) |
| Reading a lockup report and symbolising `+0x...` offsets | [references/lockup-and-debugging.md](references/lockup-and-debugging.md) |
| Live `lldb` MCP debugging, `./ours run debug`, `$current`/`$sched`/`$cpu` | [references/debugging.md](references/debugging.md) |
| Multi-session slot queue (`./ours run`), `ccache`, CI/nightly/release, host setup | [references/ci-and-env.md](references/ci-and-env.md) |

## What to run (two-tier verification)

| Tier / When | Command | What actually runs |
|-------------|---------|--------------------|
| Tight edit-test loop | `./ours test 'Steal.*'` or `./ours test //kernel/mm/tests:address-smoke` | Only that named suite or host target |
| Flaky / race hunting | `./ours test 'Steal.*' --repeat 50` | Builds once, repeats until first failure |
| **Task-level local check** (default) | `./ours test` or `./ours commit -m MSG PATH...` | Auto-scoped by changed files: host-only paths run only matching host tests (0 QEMU boots); internal kernel `.cpp` files matching `modules` in `build/test_scopes.json` boot `dbg` only + run only those 1–6 module `ktest` suites + matching host tests; public headers (`.hpp`/`.h`) or `BUILD.gn` automatically widen to subsystem scopes + both boots |
| **Batch integration gate** (before merging `batch/<name>` -> `develop` / `baseline/*`) | `./ours commit --base develop` (or `--base baseline/20260824`) | Full affected subsystem `scopes`, **both** `dbg` + `rel` boots, and **all** host tests |
| **Stable promotion** (`develop` -> `main`) | `./ours commit --full` (or `./ours test --all`) | Every host test, both boots, and every `ktest` suite |
| Specific `ktest` on `dbg` | `./ours test ktest --out out/<dir> 'ktest sel=Sched.*:-Sched.Slow'` | Runs selected kernel suites on already-built `dbg` |

`./ours commit` runs `./ours check` plus the exact tier from
`build/test_scopes.json` (and skips already-passed images/suites by artifact
hash across worktrees). Do not run `./ours test` or `./ours check` right before
`./ours commit`, and do not follow it with `git add`/`git commit`. Use
`--plan` to inspect the exact resolved scope (`host-only`, `dbg boot only`,
`mod:<name>`, or subsystem `scopes`) before running. Every new `kernel_test`
suite must be registered in `build/test_scopes.json` (`test_scopes.py`
enforces this).

## How `./ours test` works

`./ours test` builds `out/bringup.x86` with `prebuilt/ninja`, runs all host
tests under `//:default`, boots `dbg` and `rel` side by side (~25 s end to
end), sends `sendkey a` / `sendkey shift-a` to `rel`'s QEMU monitor once
`pc-ps2: ready` appears (verifying IRQ delivery to userspace), and then runs
the scoped `ktest` suites on `dbg` (alone, because timing tests depend on CPU
windows). Paste the summary lines as evidence.

- Useful flags: `--out out/<dir>`, `--no-build`, `--only dbg|rel`,
  `--no-boot`, `--host-prefix //pkg/`, `--integration`, `--timeout N`,
  `--no-tests`, `--all` (`ktest sel=all`), `--ktest Suite`, `--no-ktest`,
  `--force` (ignore artifact-hash skips), `--profile NAME`.
- Only `dbg` has the kernel shell (`ktest`) and `DEBUG_ASSERT`s; `rel` hands
  COM1 to the user shell.
- After the first console line, 15 s of silence before the end marker sends
  QEMU an `nmi`, triggering the lockup detector's per-CPU dump and panic.
- Builds and QEMU boots queue on the shared host gate (`host_gate.py`); wait
  time can be minutes, so **run `./ours test` and `./ours test ktest` in the
  background**. Always build via `./ours build`, never raw `ninja`.

## Reading a failure

A failed kernel test or panicked boot prints a `look:` line with the exact
`./ours run debug` command to reproduce and stop at the failure. Run it before
trawling logs.

| Summary says | Meaning | Next step |
|--------------|---------|-----------|
| `error-level line` | Panic or failed `ASSERT` | Run the printed `look:` command (`./ours run debug --break vpanic ...`); for stepping, see [references/debugging.md](references/debugging.md) |
| `dbg` FAIL, `rel` PASS | `DEBUG_ASSERT` caught a bug `rel` silently ran past | Fix the assertion's root cause, never relax the assertion |
| Both FAIL at same stage | Real fault unmasked by assertions | Inspect `reached:` stage and backtrace |
| `no "--- end ---" within Ns` | Hang or livelock | Check `reached:`; rerun with `--smp 1` to separate SMP races |
| `console silent for Ns ... sent nmi` | All CPUs stalled (usually IRQs off) | Read lockup report: [references/lockup-and-debugging.md](references/lockup-and-debugging.md) |
| `lockup: cpuN took no tick for 10 s` | Soft/hard lockup on `cpuN` | Read lockup report (`cpuN` block is last) |
| `no "<line>" within Ns` | Missing `routing_checks: passed` or `pc-ps2: key` on `rel` | Search `rel.log` with `grep -a` for `init:`/`pc-ps2:`; check `rel.monitor.log` |
| `routing_checks: disk checks not run` with `DISK` | Block stack or volume mount broke | Check `volume-manager:`, `btreefs:`, `routing_checks:` in `rel.log` (`grep -a`) |
| `host-tests FAIL` | Host test exited non-zero | Inspect `host-tests.log`; rerun `cd out/<dir> && ./host/obj/<path>` |
| `QEMU exited` | Reset or triple fault (`-no-reboot`) | Attach gdbstub via `./ours run debug` |

## Daily gotchas

- **Host prebuilts only:** never use the `dev-common` container, never build
  `ours-dev`, never install into system directories. If a prebuilt tool is
  missing, report it and stop.
- **Boot logs contain NUL bytes:** plain BSD `grep` treats them as binary and
  silently prints zero matches (exit 1). Always use `grep -a` (or Python
  `errors="replace"`).
- **Never run `./ours run start --console` in the foreground:** QEMU never
  exits and hangs the agent session.
- **Isolate shared worktrees:** never share `--out` with another active
  session; use `--out out/<your-lane>`. If a rename leaves stale objects
  hiding breakage, build into a fresh `--out`.
- **Expected log noise (not failures):** GRUB's `WARNING: no console...` /
  `no suitable video mode`, `dbg`'s deliberate `fault_probe` / divide-error
  fault tests, and macOS host linker's `ignoring -lto_library`.
- **Topology blind spots:** default 512 MiB / `MAX_NODES=1` never exercises
  RAM above 4 GiB (`MEM=3072`) or NUMA/SRAT/SLIT (`--profile numa`); see
  [references/profiles-and-numa.md](references/profiles-and-numa.md).
