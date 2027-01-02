---
name: verify
description: Build the ours kernel and boot both dev images in QEMU to prove a change works, and debug a boot that fails (breakpoints and backtraces through the lldb MCP server). Use after any change to kernel, phys, userboot, init, shell or build files, before every commit (`./ours commit`), whenever the user says verify, build and boot, "验证一下", "跑一下", "启动看看", or asks whether something still boots, and when a boot panics, asserts or hangs ("panic 了", "卡住了", "看下调用栈"). A clean compile is not verification in this repo.
---

# Verify an ours change

A booted change is done when it builds, the host tests pass, **both** images
boot, the shell finishes its self-checks, and the kernel's tests pass. "It
compiles" is not done, and neither is booting one image. How much of that a
commit has to run follows from what it changes.

## What to run

| When | Command |
|---|---|
| while changing code | `./ours test 'Steal.*'`: the tests by name |
| to verify local changes | `./ours test`: scoped by changed files (or `smoke` when clean) |
| to commit | `./ours commit -m MSG PATH...` |
| before merging into the baseline | `./ours commit --base baseline/20260824` (full `ktest` runs in CI or with `--full`) |

`./ours commit` runs `./ours check`, then only what the changed files call for
(`build/test_scopes.json`): only the layout test for documents and comments,
the unit tests for tools, host tests + boots + zero ktest for userspace-only
changes, only the affected module's `ktest` suites for kernel module changes
(including that module's slower tests), and the fast core `smoke` set for
foundational or unmapped kernel changes. It repeats neither over content that
has passed, and `./ours test` also skips unchanged `dbg`/`rel` images and
already-passed ktest suites by artifact hash across worktrees. So do not run
`./ours test` or `./ours check` just before it, and do not add `git add` or
`git commit` after it. `--plan` says what it would run. Use `--full` (or
`./ours test --all`) only when you explicitly want every kernel test locally;
CI always runs `--all`. When adding a new `kernel_test`, add its suite to
`build/test_scopes.json` (`test_scopes.py` enforces this).

## The whole check

From the repo root:

```bash
./ours test
```

It builds `out/bringup.x86` with `prebuilt/ninja`, boots `kernel.dev.dbg_1.obi`
and `kernel.dev.obi` side by side, stops QEMU once each verdict is in (about
25 seconds end to end), and prints one line per image. Exit code 0 means both
passed. Paste those lines to the user as the evidence.

After the build and before the boots it runs the host tests and prints a
`host-tests` line: every executable `//:default` builds in the host toolchain
with `testonly = true`, except `//benches`, asked of GN on each run (`gn ls`,
`gn desc //:default deps --all`, `gn outputs`), so a new test runs as soon
as it is in `//:default`. Each runs from the build directory and passes when
it exits 0; one failing fails the check, with its last lines printed. All of
their output is in `host-tests.log` beside the boot logs.

Last, it boots the dbg image once more and runs the selected kernel tests
through `./ours ktest` — by default, only the suites covering your uncommitted
changes from `build/test_scopes.json` (zero ktests for userspace-only changes,
`smoke` on a clean tree), skipping suites that have already passed on the same
`vmours.with-tests` ELF + bootshim hash across worktrees. Pass `--all` for
`ktest sel=all` (what CI and `ninja verify` run), `--ktest Suite` to run
specific suites after boots, `--no-ktest` to skip ktest, or `--force` to
bypass artifact-hash skips. The serial log of that boot is `ktest.log` beside
the others. It runs after the other boots, not beside them, because some tests
count what other CPUs do in a window of time. It is skipped when the dbg boot
failed, and by `--only rel` and `--no-tests`.

On rel it also types keys: once the PS/2 keyboard driver logs `pc-ps2: ready`,
it sends `sendkey a` and `sendkey shift-a` to a QEMU monitor on a socket of
its own, not the one behind Ctrl-A c, whose echo would land inside the serial
log's lines, and requires `pc-ps2: key a` and `pc-ps2: key A`. That is the
one check of a device's interrupt reaching a user-space driver. What the
monitor answered is in `rel.monitor.log`, beside `rel.log`.

A boot that falls silent reports itself. Every image has such a monitor
(`dbg.monitor.log` too), and once the kernel has printed its first line, 15
seconds without a line before the end marker sends it `nmi`. The NMI reaches
cpu0 whatever its interrupt flag, the lockup detector prints every CPU's
state and panics, and the image's line says `console silent for 15s before
the end, so QEMU was sent nmi: lockup report, ...`, with the report printed
under it and kept in the log (see "Reading a lockup report" below). A boot
already quiet when its timeout comes is let run until it is NMI'd.

Names after the flags run only those tests, for the loop while a change is
being made; `./ours commit` decides what a commit needs.

```bash
./ours test 'Steal.*'                          # Suite.Case
./ours test //kernel/mm/tests:address-smoke    # a host program, by its label
```

A `Suite.Case` name is looked for among the kernel's tests and the gtest cases
of the host programs; a host program with its own `main` is named by label
only. Quote a name with `*` in it. It builds first, boots QEMU only when a name
means a kernel test (the dbg image alone, for `ktest`), and a name that matches
nothing fails the run before anything runs.

Flags: `--out out/<dir>` (configured automatically if new), `--no-build`,
`--only dbg|rel`, `--timeout N`, `--no-tests` (skip the host and kernel tests,
for a loop of boots only; a run with it is not remembered as a pass).

`--repeat N` runs the tests, named or all of them, up to N times after one
build and stops at the first run that fails, so the logs left are that run's.
Use it for a flaky test instead of a shell loop:

```bash
./ours test 'Steal.*' --repeat 50
./ours test --smp 1 --repeat 20
```

`--profile NAME` picks a profile of `build/profiles.json`: the machine, the
build and what is run there. `./ours test --list` names them; without it,
`default`. `up`, `low-mem`, `high-mem`, `kernel-ubsan`, `numa` and
`numa-truncated` boot, run directly and take the flags and names above; `asan`,
`tsan`, `lsan` and `tysan` are sanitized host tests; the sets `verify` and
`full` run several as ninja steps (below). Add a machine or a build there, not
in a command or a CI file.

```bash
./ours test --profile up
./ours test --profile numa 'Steal.*' --repeat 20
./ours emu start --profile numa
```

A profile's machine wins over environment variables of `./ours qemu`,
and a flag wins over both: `--smp N`, `--mem MB`, `--numa [N]`, `--memless K`,
`--slit`, `--disk FILE`. A profile or flag that needs other build arguments
builds in a directory of its own inside `--out`, such as
`out/bringup.x86/verify-numa`.

`NUMA=1` is what builds the four-node machine, and it decides the topology on
its own: it is read from the environment by `./ours qemu` and nothing
derives it from the out directory or from the build's own `mm_numa`. The two
are needed together and act at different times -- `mm_numa = true` is a GN
argument that sets `MAX_NODES` and compiles the SRAT parse, and changes no
byte of QEMU's command line; `NUMA=1` makes the firmware present the tables
that parse reads. Either one alone gives a single node, and so does forgetting
it on the second of two commands: it has to be on `./ours ktest` too, which
passes the environment through rather than inferring it.

The `numa` profile does both. `./ours ktest` takes no profile, so a command on
that machine needs the variable and the directory the profile built:

```bash
./ours test --profile numa
NUMA=1 ./ours ktest --out out/bringup.x86/verify-numa 'ktest sel=PmNode.*'
```

A four-node boot is the only way to exercise the fallback order, a node's hard
affinity, `Gaf::ThisNode` and the per-node watermarks at all: with
`MAX_NODES` at 1 every one of those passes by having nothing to distinguish.
It is not part of the standard check, so run it by hand after a change to any
of them.

`NUMA=<n>` for `n >= 2` builds `n` generated nodes instead, one CPU each while
the CPUs last and just under 1 GiB split between them. That machine is for the
limits rather than the ordering: `NUMA=33` is the smallest one whose firmware
names a proximity domain past `MAX_NODES`, so it is the only way to run the
truncation paths in `kernel/arch/x86/mm/srat.cpp`, and it declares no
distances, so its firmware carries an SRAT and no SLIT -- the shape most real
machines have, and one `NUMA=1` cannot produce. Neither machine covers the
other, so a change to the SRAT or SLIT parse wants both.

`SLIT=1` gives a generated machine a distance table (20 between any two
nodes), so its firmware carries a SLIT as well as an SRAT. `NUMA=33 SLIT=1`
is the smallest machine that declares more localities than `MAX_NODES`, so the
cheapest way to run the clamp in `srat.cpp`.

`MEMLESS=<k>` makes the last `k` generated nodes hold CPUs and no memory, with
the CPUs dealt out in blocks over every node. It is the only machine with a
CPU on a proximity domain that owns no memory, the case
`CpuNodeMap::seed()` in `kernel/mm/cpu_node_map.cpp` and the
`PmNode.MatchesTheMachineItRunsOn` verdict "every CPU the firmware placed on a
node with no memory runs from one that exists" are for:

```bash
NUMA=2 MEMLESS=1 ./ours ktest --out out/bringup.x86/verify-numa 'ktest sel=PmNode.*'
```

Run it with and without `SLIT=1`. With the existence check in
`CpuNodeMap::seed()` taken out, the dbg image panics (`CPU 4
is on node 1, which does not exist`) in both forms, while the rel
image boots without a symptom: its assertions are compiled out, so only the
dbg image can tell.

`SOCKETS=<k>` deals the CPUs out over `k` sockets. `SMP=6 SOCKETS=2` gives them
the APIC ids 0, 1, 2, 4, 5 and 6, the machine whose CPU numbers are not its
APIC ids: for a change to `CpuTopology`, the MADT or SRAT parse, or an IPI.

All of these need the `mm_numa = true` build of the `numa` profile. On the
default build they boot, pass and test nothing, because `MAX_NODES` is 1 and
the SRAT parse is not compiled in. A NUMA boot whose `dbg.log` has no
`numa: the ACPI SRAT describes` line was not one.

For C++ edits, `cpp-write-and-verify` (clang-format and clang-tidy) comes
first; this skill checks behaviour, that one checks the source. `./ours check`
runs those, the document and comment checks over everything you changed;
`--fix` rewrites layout, `--base REV` also takes your commits since REV.

## One machine, many sessions

Builds and boots of every worktree queue for slots, one build (`-j8` on 15
cores) and four QEMUs, so the desktop stays responsive
(`tools/ours/common/host_gate.py`). A command that has to wait prints
`gate: waiting for a ... slot` with who holds them; the wait does not count
against any boot timeout. It can be minutes, so **run `./ours test` and
`./ours ktest` in the background**. Build with `./ours build`, not by calling
ninja, which queues for nothing.

`./ours emu` manages the emulators, in the manner of `ffx emu`:

```bash
./ours emu start --name <lane>   # boots in the background, returns at the shell
./ours emu console <lane>        # type at it; Ctrl-] detaches and leaves it running
./ours emu list                  # every worktree's, running and queued
./ours emu show <lane>           # image, CPUs, memory, serial log
./ours emu stop <lane>
```

`console` is for a person at a terminal: it takes one client at a time, shows
the last lines printed, then what comes. `--image dbg` at `start` gives the
kernel shell, the default rel image the user shell.

A started emulator holds a slot until it is stopped, so stop what you start,
by name. `stop --all` and another session's names end other sessions' runs:
never use them. `OURS_GATE=0` skips the queue;
`OURS_QEMU_SLOTS` and `OURS_BUILD_JOBS` change the limits.

## Every variant from the build

```bash
prebuilt/ninja/ninja -C out/bringup.x86 verify
```

runs, as build steps, the profiles of the `verify` set: the host tests (plain,
under ASan with UBSan, under TSan and under LSan) and the boots with 4 CPUs,
1 CPU, 128 MiB and the kernel UBSan build. `./ours test --profile verify` is
the same command; `full` (`verify_full`) adds 3 GiB and the two NUMA machines.
A step that passed is not run again until what it reads changes.
`build/verify/BUILD.gn` makes a step of each profile that boots, chained in the
file's order, so a set's boots are the first of the file. It takes several
boots, so it is for the end of a change; `./ours test` above stays the quick
loop. `ninja -C <out>
coverage` prints the line coverage of the host tests and of the kernel's
tests. The sanitizer runtimes come from `./ours setup llvm-runtimes --only
asan --only ubsan --only tsan --only lsan --only tysan`.

The host toolchain also builds under ThreadSanitizer (data races),
LeakSanitizer (leaks, which ASan does not report on macOS) and TypeSanitizer
(strict aliasing), as `//build/toolchain/ours:host-tsan`, `host-lsan` and
`host-tysan`. `//build/verify:host_tests_tsan` and its two siblings run the
host tests under each. TySan is experimental and not part of `verify`: it
reports inside libc++ and gtest and crashes on some tests, so read its output
rather than its exit status. MemorySanitizer does not exist for macOS.

## Compiler cache

Every worktree's compiles share one ccache, so a source another worktree has
compiled at the same commit is copied out, not compiled again: a full build of
`out/bringup.x86` takes about 6 seconds from a warm cache against about 40
cold. `./ours configure` turns it on, writing
`compiler_launcher = "//prebuilt/ccache/ccache"` into `args.gn`, whenever
`prebuilt/ccache/ccache` exists, and `./ours worktree` and an
unconfigured `--out` both go through `./ours configure`. A build directory
configured before 2026-10-07 has no such line: re-run `./ours configure` on it.

- Fetch the binary, once per machine: `./ours setup ccache`.
- Hits and size, from the checkout root:
  `CCACHE_CONFIGPATH=build/ccache.conf prebuilt/ccache/ccache -s`. Without
  the variable ccache reads its default cache, not this one.
- Build without it: `./ours configure <product>.<arch> --args
  'compiler_launcher=""'`.
- Settings (cache directory, size limit, sloppiness): `build/ccache.conf`.

To rule the cache out of a failure, build the same commit into a fresh
`--out` configured with `compiler_launcher=""`: if that passes, suspect the
cache.

## CI

GitHub Actions runs `./ours ci all` on every push to `main` or
`baseline/**` and on every pull request into them
(`.github/workflows/ci.yaml`). That is this skill's `./ours test`, with a
180-second timeout and `--out out/ci.x86`, one job per target architecture
(`--arch`, `x86` alone so far), plus the pre-commit checks over
every file changed since the merge base, plus the scripts' unit tests. The
workflow only checks out, restores caches and calls the script, so a red run
reproduces locally with the same command:

```bash
./ours ci all --base origin/baseline/20260824
```

`--base` is the commit the push started from. The run's log prints the merge
base it judged from (`changed since <sha>`); passing that sha gives the same
check. `check`, `verify` and `artifacts` also run on their own. Every run
uploads the images, the boot shim and the logs as an artifact; a failed run
also uploads the unstripped ELFs.

`.github/workflows/nightly.yaml` runs `./ours ci nightly` once a day on the
default branch: the `high-mem` boot and the `numa` boot with its kernel tests,
leaving out what `ci` leaves out. `./ours ticket nightly` turns what failed
there into tickets; a Claude Code session runs it when it starts.

A new machine gets `prebuilt/` with `./ours setup prebuilt`: it
downloads exactly the versions pinned in `build/prebuilt.json`, checks their
sha256, and leaves alone a tool directory it did not install. `--check` only
compares what is there with the pins.

A tag `v*` publishes a GitHub Release (`.github/workflows/release.yaml`):
both images, their `.debug.json` lists, `bootshim` and `SHA256SUMS`, built
and booted by the same job. Booting one needs no build directory:

```bash
gh release download <tag> -R ours-dev/ours -D rel
(cd rel && shasum -a 256 -c SHA256SUMS)
SHIM=$PWD/rel/bootshim IMAGE=$PWD/rel/kernel.dev.obi \
  ./ours emu start --console
```

CI runs on x86_64 Linux (`ubuntu-24.04`); a developer's machine may be that or
macOS arm64, and `./ours setup prebuilt` installs the tools pinned for the one
it is on. On Linux, QEMU, the firmware and GRUB are the distribution's:
`apt-get install qemu-system-x86 ovmf grub-common grub-efi-amd64-bin mtools`.
Host executables link the compiler's own static libc++
(`//build/config/host:libcxx`), so `otool -L` on a macOS one lists no
`libc++.1.dylib`; one that does was built from a `prebuilt/` without
`lib/libc++.a`, which `./ours setup prebuilt --check` reports.

## Kernel tests

The kernel's tests (`KTEST`, `//kernel/lib/ktest`) do not run at boot. After
a change to what one covers, run it on the dbg image, after the build:

```bash
./ours ktest --out out/<dir> 'ktest sel=list'
./ours ktest --out out/<dir> 'ktest sel=all'
./ours ktest --out out/<dir> 'ktest sel=Sched.*:-Sched.Slow'
```

Only the dbg image has a kernel shell. Since the interactive user shell
(`ead5d12f`), the rel image's COM1 belongs to the user shell
(`kernel.shell=false`), which takes `ktest` for a program in `bin/` and
answers "no such program". dbg is also the image with the assertions a test
relies on.

It boots the image in `--out` without building it, types the commands once
the boot ends, and exits 0 if every one passed. A command fails on a FAILED or
error line, and the shell logs one for a name it does not know. Logs go to
`$TMPDIR/ours-kshell-<out>-<hash>/`, where the hash is of the build
directory's full path, so worktrees that all build into `out/bringup.x86` do
not share one; the run prints the path.

The script knows that grammar: a run ends at its `ktest: SUMMARY` line and
passes only if the summary is present, `failed=0` and at least one test ran;
for a run of everything it first types `ktest sel=list` and requires the
summary's `ran=` to equal the number of tests listed, so a test that stops
being linked in fails the run. A `ktest` command that hangs is NMI'd like
`lockup spin all` and the lockup report is the diagnosis.
`./ours coverage kernel` asks `ktest sel=list` too and runs each test by name.

It sends the same `nmi` after 15 seconds of silence (`--silence N`, 0 for
never): on dbg until the run ends, since its debug threads never stop
logging, and on rel only until the boot's end marker, since its shell waits
quietly. `crash`, `lockup nmi`, `lockup spin <cpu>` and `lockup spin all`
end the machine, so each can only be the last command; the script judges the
report they lead to instead of a prompt. `lockup spin all` is reported only
through the script's `nmi`, which is the test of that path.

## Reading a failure

A failed kernel test or a panicked boot prints a `look:` line under it: the
`./ours debug` command that stops at the failing check, or at the panic, on the
same machine and build. Run it before reading logs.

| Summary says | Meaning | Next step |
|---|---|---|
| `error-level line` | panic or failed ASSERT | read the printed context; `./ours debug --break vpanic`, with `--type 'ktest sel=…'` for a kernel test; to step through it, the `lldb` MCP tool: [references/debugging.md](references/debugging.md) |
| dbg FAIL, rel PASS | an assertion caught it; rel ran past it with assertions compiled out | fix the assertion's cause, not the assertion |
| both FAIL at the same point | nothing is masked by an assertion | debug the shared stage shown in `reached:` |
| `no "--- end ---" within Ns` | hang or livelock | `reached:` shows the last stage; rerun with `SMP=1` to test for an SMP race |
| `console silent for Ns before the end, so QEMU was sent nmi` | every CPU stopped, most likely each with interrupts off | read the report printed under it: [Reading a lockup report](#reading-a-lockup-report) |
| `lockup report, lockup: cpuN took no tick for 10 s` | cpuN stopped taking its tick, and another CPU found it | the same; cpuN's block is printed last |
| `no "<line>" within Ns` | the shell finished, but a line the image requires (`REQUIRED` in `./ours test`) never came: on rel, `routing_checks: passed`, from the root's test component, or a `pc-ps2:` line, from the keyboard driver | read the `init:` and `pc-ps2:` lines in `rel.log`: a component that did not start, or a use that routes nowhere or cannot be served, is logged there, and so is a driver that could not take its ports or line; for a missing `pc-ps2: key` line, `rel.monitor.log` shows whether QEMU took the keys |
| `"routing_checks: disk checks not run" with DISK attached` | the boot had `DISK=<file>` but routing_checks mounted no volume, so its pass is not a disked pass: the block stack between the disk and btreefs broke, or the manager served no disk | read the `volume-manager:`, `btreefs:` and `routing_checks:` lines in `rel.log` (with `grep -a`): which of them gave up, and why |
| `host-tests FAIL` | a host test exited non-zero, or GN could not list them | the failing test's last lines are printed; `host-tests.log` has all of its output. Run the binary from the build directory to reproduce: `cd out/<dir> && ./host/obj/<path>` |
| `QEMU exited` | reset or triple fault (`-no-reboot` turns a reset into an exit) | debug under the gdbstub |

## Reading a lockup report

The lockup detector (`//kernel/lib/lockup_detector`) prints one report per
boot, then panics. A header says why, then one block per CPU: its thread, pc,
whether interrupts were on, the spin locks it held and the ticks it had
taken, five register lines, and a backtrace. From `lockup spin all` on dbg:

```text
lockup: dump asked for by an NMI on cpu0; each CPU's state follows
lockup: cpu0 (reporting) thread lockup-spin at +0x86132, interrupts off, 0 spin locks held, 183 ticks taken
  rip=0xffffff8840086132 (+0x86132)  cs=0x10  rsp=0xffffff88040a8d50
  (rax to r15, four lines)
lockup: cpu0 backtrace +0x86132 +0x2753c
lockup: cpu1 thread lockup-spin at +0x86132, interrupts off, 0 spin locks held, 158 ticks taken
(cpu1 to cpu3 alike)
OURS KERNEL PANIC
lockup: dump asked for by an NMI on cpu0
```

- The header is `dump asked for by an NMI on cpu<N>` (the scripts' `nmi`,
  `lockup nmi`), or `cpu<N> took no tick for <T> s, found by cpu<M>` with a
  second line counting, per CPU, the checks in a row it went without a tick:
  the larger, the earlier it went quiet. The stuck CPU's block comes last.
- In a hang, a CPU spinning on or holding a spin lock has `interrupts off`,
  and `spin locks held` says whether it holds any. `ticks taken` far behind
  the others (about 100 a second) says it stopped earlier. A CPU caught in
  ordinary work can have interrupts off too, for a moment.
- `cpu<N> did not answer its NMI` or `was sent no NMI` replaces a block the
  report could not get.

Addresses are offsets from the start of the kernel image, which is linked at
0, so the offset is the address in the unstripped ELF: for dbg
`out/<dir>/kernel_x86.dbg.1/obj/kernel/products/bin/vmours.with-tests`, for rel
`out/<dir>/kernel_x86.dbg.0/obj/kernel/products/bin/vmours`. A
one-byte disassembly names the function around an offset (there is no
`llvm-symbolizer` in `prebuilt/`):

```bash
prebuilt/clang/llvm-23/bin/llvm-objdump -d -C --no-show-raw-insn \
  --start-address=0x86132 --stop-address=0x86133 \
  out/bringup.x86/kernel_x86.dbg.1/obj/kernel/products/bin/vmours.with-tests
```

```text
0000000000086100 <(anonymous namespace)::spin_routine(void*)>:
   86132:       testb   %r14b, %r14b
```

So `+0x86132` is `spin_routine+0x32`. A backtrace entry after the first is
a return address: the call is the instruction before it, so widen the range
backwards to see it. `llvm-nm -n -C` on the same ELF lists every symbol in
address order. The walk follows frame pointers within the running thread's
kernel stack, so it misses a leaf function's caller and stops at a stack it
cannot see.

To hunt an intermittent hang in a ktest or a host program, use `./ours test
NAME --repeat N`. For another kernel-shell command, loop `./ours ktest` over
it, capped, stopping at the first run that fails. A run that hangs is NMI'd
and leaves its report in the log; each run writes over the last one's log,
which is why both stop at the first failure.

## Gotchas

- Build and boot on the host with `prebuilt/` (and, on Linux, the
  distribution's QEMU and GRUB) only. Never use the `dev-common` container,
  never build the `ours-dev` image, never install into system directories. If
  a prebuilt tool is missing, say so and stop rather than substituting
  something close and calling it verified.
- `qemu-system-x86_64` is not on PATH (`./ours qemu` uses `prebuilt/qemu`),
  there is no `timeout` command, and the kernel never exits. Never run `./ours
  emu start --console` in the foreground; it hangs the session. Without
  `--console` the command returns and leaves the machine running.
- **The boot logs are not text files, and plain `grep` lies about them.** They
  are raw serial capture and carry a few NUL bytes, so BSD grep calls them
  binary and then reports **no matches at all** -- no output, exit status 1,
  not even a count from `-c`. `grep -c CPU dbg.log` prints nothing on a log
  holding thousands of `CPU` lines, which looks exactly like a log that does
  not hold any. Use `grep -a` (or read the file in Python with
  `errors="replace"`) for every search of a boot log. On 2026-10-29 this cost
  three wrong conclusions in a row and a repair item filed for a bug that did
  not exist: the four-node NUMA boot was working, and the log said so, and
  the grep said the log was silent. If a search of a 600 KB log finds
  nothing, check that it finds *something* before believing it.
- The dbg image logs at debug level, heavily while it boots, so search a dbg
  log for markers instead of tailing it.
- Expected noise, not failures: GRUB's `WARNING: no console will be available
  to OS` and `error: no suitable video mode found.`; in dbg, `fault_probe`
  terminated with FatalPageFault and `Exception[divide error] from user space`
  (deliberate fault tests); the host linker's `ignoring -lto_library` warning.
- The default 512M machine never runs the code for RAM above 4 GiB. On q35
  that RAM appears only past `MEM=2816`, where QEMU starts placing it above
  the 4 GiB PCI hole, so boot `MEM=3072` or more after a change to phys, the
  memory map or the AP trampoline. The boot shim, physload and the
  trampoline each had a bug the default machine never reached
  (`docs/changes/261029/phys.md`, `docs/changes/261029/x86-kernel.md`).
- Objects orphaned by a rename stay in `out/` and can satisfy a link, hiding
  breakage. If a build looks healthier than it should, rebuild into a fresh
  `--out`; a full build takes about 30 seconds.
- Other sessions often share this worktree. Two sessions must not build or
  boot from the same out dir; use `--out out/<your-lane>`.
- If the shell's closing output changes, update `END_MARKER` in the script.
