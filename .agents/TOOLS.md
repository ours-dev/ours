# Repository Tools

Check this catalog before writing ad-hoc scripts or falling back to
manual scans. Run any Python script with `--help` for exact flags.
`./ours check agents` refuses a commit that adds or removes a command
without changing this file.

## Code Intelligence & Prebuilt Toolchain

- **LSP / `clangd`**: `prebuilt/clang/llvm-23/bin/clangd` (wired via
  `.clangd`, root `compile_commands.json`, and Claude Code's
  `clangd-lsp` plugin). Prefer LSP symbol lookup, definitions,
  references, and call hierarchy over broad text search for C++ code.
- **LLVM binaries**: `prebuilt/clang/llvm-23/bin/` (`clang-format`,
  `clang-tidy`, `llvm-objdump`, `llvm-nm`).
- **Build & emulation binaries**: `prebuilt/gn`, `prebuilt/ninja`,
  `prebuilt/qemu`, `prebuilt/ccache`, `prebuilt/rust`.
- **Toolchain setup**: `./ours setup prebuilt` (sync pinned
  `prebuilt/`), `./ours setup ccache`, `./ours setup llvm-coverage`,
  `./ours setup llvm-runtimes` (host sanitizer and libFuzzer runtimes).

## Build, Workspace & CI

- `./ours build` — Build the images, configuring the build directory first
  if it is new.
- `./ours package` — Make the Docker image that boots the system.
- `./ours tasks [WORD]` — The index of `.agents/tasks/`: date, status, topic
  and title of each task, read from its documents. `--all` adds the archive;
  `--finished` says which tasks could be archived and what holds the
  others back, and moves nothing.
- `./ours configure` — Configure a GN build directory (`out/<dir>`) for a
  product and target CPU (also wires `ccache`).
- `./ours worktree` — Create an isolated git worktree under
  `.worktrees/`, ready to build.
- `./ours ticket` — Numbered problem tickets every worktree shares: who
  is on what, in which worktree and branch, and by when. `list`, `new`,
  `claim`, `done`; `--help` for the rest.
- `./ours ticket nightly` — Open or update a ticket for each failure of the
  nightly CI runs; a hook runs it when a Claude Code session starts.
- `./ours ticket landed` — Close the claimed tickets whose fix is on the
  newest baseline branch; git hooks run it after a commit or merge there.
  `--dry-run` only says what it would close.
- `./ours ci` — Reproduce the full CI check locally (formatting,
  lints, script unit tests, build, dual-image boot, and tests).
- `./ours setup artifacts` — Download the prebuilt artifacts a YAML
  manifest declares.
- `./ours debug-menu` — Regenerate VS Code's debug menu in
  `ours.code-workspace` from the tree; `./ours configure` runs it.
- `./ours setup hooks` — Enable the repository's git hooks in the
  current worktree.

## Boot, Test & Debug

- `./ours` — The one command line: `build`, `test` (`--profile NAME` for a
  machine, build or set of `build/profiles.json`, `--list` for their names),
  `coverage`, `package`, and the commands that run one script, listed by
  `./ours --help`. A new script gets a command there.
- `./ours commit [-m MSG] [PATH...]` — What a commit needs: `check`, then
  the module-scoped tests the changed files call for (`build/test_scopes.json`),
  then the commit. `--base baseline/20260824` before merging; `--full` for
  every kernel test locally.
- `./ours merge-check BRANCH` — Read-only: whether BRANCH can be merged into the
  newest baseline now, which dirty files of that checkout are in the way, or why
  to stop. `--after BRANCH [--dirty N]` checks the merge that was made. The
  skill `merge` says what to do with the answers.
- `./ours test` — Scoped verification: build, host tests, changed boots
  (`dbg` + `rel`), and the `ktest` suites covering your changes (or `smoke`
  when clean), skipping unchanged images and already-passed suites by artifact
  hash. `--all` runs full `ktest all`; `--ktest Suite` / `--no-ktest` override
  kernel tests; `--force` bypasses artifact skips. `./ours test NAME...` runs
  only the tests named (`Suite.Case` or a host program's `//label`). `--repeat N`
  stops at the first failing run; `--profile NAME` picks a machine and build of
  `build/profiles.json`, and `--smp`, `--mem`, `--numa`, `--disk` override the
  machine.
- `./ours check [--fix] [--base REV]` — Format, clang-tidy, document and
  comment checks of the files you changed.
- `ninja -C <out> verify` — Host tests, plain and under sanitizers, and
  the boot matrix as build steps (`build/verify/BUILD.gn`); `verify_full` adds
  large memory and NUMA. `ninja -C <out> coverage` reports coverage.
- `tools/ours/test/host.py` — Run host-side unit tests for a build dir.
- `./ours fuzz` — Build and run coverage-guided libFuzzer targets
  declared with `ours_fuzzer()` (`//build/testing/fuzzer.gni`) in
  `out/fuzz-host`.
- `./ours ktest` — Boot a dev image in QEMU and run kernel
  shell or `ktest` commands; `--icount` runs the same under
  deterministic `-icount`.
- `./ours emu` — The emulators, like Fuchsia's `ffx emu`: `start` (in the
  background; `--console` for the serial line, `--debug` for a halted boot
  with the gdbstub open, `--gui` for a window to type in), `console` to type at
  one in the background and leave it running (Ctrl-] detaches), `list`, `show`,
  `stop`, and `add-disk` to hot-plug a block device over QMP. Every worktree's
  builds and boots queue for machine-wide slots (`tools/ours/common/host_gate.py`).
- `./ours qemu` — Boot one kernel image under QEMU through GRUB, in the
  foreground.
- `./ours monitor [NAME]` — A web page of a running emulator's kernel counters,
  a line a CPU, per second of host time. It reads guest memory through the QMP
  socket `./ours emu start` opens; the guest runs no code for it. Its tab 程序
  lists the programs of the image that can be run by hand, and runs one, or runs
  it while sampling and says which functions took the time; the tab 火焰图 draws
  the whole flame graph. Both type at the guest's shell. A new program needs a
  line in `tools/ours/monitor/programs.py` to be listed.
  Its tab 任务 shows what this machine builds and tests: who holds the slots, who
  waits, the stages of each running `./ours build`, `test`, `check` and `commit`,
  and the last 20 that ended. The commands say so through
  `tools/ours/common/jobs.py`; a new kind of stage is added there and in
  `tools/ours/monitor/tasks.py`.
  It is React, in `tools/ours/monitor/web/`; the monitor serves the build checked
  in under `dist/`, so running it needs no Node. After a change there, rebuild with
  `npm ci && npm run build` in that directory; `test_monitor_page.py` fails while
  `dist/` is older than the sources. `npm run dev` serves it live beside a monitor
  on port 8771 (`OURS_MONITOR=http://127.0.0.1:PORT` for another).
- `./ours out` — The build directories of every worktree with their size and
  age. `out rm DIR...` or `out rm --older-than DAYS` says what it would delete;
  `--yes` deletes. Directories in use are kept, and nothing that is not a build
  directory is removed.
- `./ours debug --break PLACE --run COMMAND --type LINE` — Boot under the
  debugger with the kernel commands (`cpus`, `cpu`, `kthread`, `nodes`, `cl`)
  and `$current`, `$sched`, `$cpu` loaded,
  type LINE into the kernel shell if given, stop, print, shut down. Without any
  of the three it boots halted for a debugger to attach.
- `./ours run vmware` — Boot an image under VMware.
- `tools/ours/emu/lldb_mcp.py` & `tools/ours/emu/lldb_ours.py` — Live LLDB MCP server
  (configured in `.mcp.json`) and kernel-aware LLDB inspection commands.
- `./ours disk gpt` / `./ours disk volume-group` — Build raw
  GPT or volume-manager test disk images.

## Performance, Coverage & Code Size

- `./ours perf ab` — Collect paired A/B in-kernel benchmark samples
  across two trees.
- `./ours perf stats` — Compute summary statistics from benchmark
  samples.
- `./ours perf flamegraph` — Record, fold, and render kernel flame graphs.
- `./ours perf code-size` — Measure executed code bytes for an operation.
- `./ours perf step-count` — Count guest instructions between two entries
  of a function via single-stepping.
- `./ours coverage` — Everything the tests reach, as build steps.
- `./ours coverage host` / `./ours coverage kernel` — Run host or kernel
  tests with coverage instrumentation and report reached code.

## Formatting, Docs & Comment Hygiene

- `./ours fmt cpp` — Incrementally format changed C/C++ lines
  with the repo's `clang-format` (also wired as a PostToolUse hook).
- `./ours fmt gn` — Format GN files with the repo's `gn`.
- `./ours check agents` — Hold this catalogue to the commands there are, and
  the trigger cases to the skills; the pre-commit hook runs it.
- `./ours check docs` — Check Markdown layout conventions for agent
  and design documents.
- `./ours docs` — Generate `docs/api/` from the `///` comments of
  C++ headers, and check changed function comments against their slots.
  `--check` writes nothing and reports the documents your changes left out of
  date; the pre-commit hook, `./ours check` and CI run it.
- `./ours check eyesight` — Flag or remove short comments
  that restate code and go stale easily.
- `./ours check comments` — Verify comment rules across
  non-test C++ under `kernel/` and `system/`.
- `./ours check external-refs` — Report single-line comments
  referencing external OS or test frameworks.
