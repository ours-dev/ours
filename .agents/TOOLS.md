# Repository Tools

Check this catalog before writing ad-hoc scripts or falling back to
manual scans. Run `./ours <cmd> --help` for flags, or `./ours --help
--all` for the full command list. `./ours check agents` refuses a commit
that adds or removes a command without updating this file.

Install a global `ours` shim once with `./ours setup link` so you can
type `ours <cmd>` from any subdirectory of any worktree.

## Code Intelligence & Prebuilt Toolchain

- **LSP / `clangd`**: `prebuilt/clang/llvm-23/bin/clangd` (wired via
  `.clangd`, root `compile_commands.json`, and Claude Code's
  `clangd-lsp` plugin). Prefer LSP symbol lookup, definitions,
  references, and call hierarchy over broad text search for C++ code.
- **LLVM binaries**: `prebuilt/clang/llvm-23/bin/` (`clang-format`,
  `clang-tidy`, `llvm-objdump`, `llvm-nm`).
- **Build & emulation binaries**: `prebuilt/gn`, `prebuilt/ninja`,
  `prebuilt/qemu`, `prebuilt/ccache`, `prebuilt/rust`.
- **Environment setup (`./ours setup`)**:
  - `./ours setup` — Verify `prebuilt/` and enable git hooks in the
    current worktree.
  - `./ours setup prebuilt` — Sync pinned `prebuilt/` toolchain.
  - `./ours setup ccache` — Fetch the shared compiler cache binary.
  - `./ours setup llvm-coverage` — Fetch host/kernel coverage runtimes.
  - `./ours setup llvm-runtimes` — Fetch host sanitizer and libFuzzer
    runtimes.
  - `./ours setup artifacts` — Download artifacts from a YAML manifest.
  - `./ours setup hooks` — Enable git hooks (current, named worktree,
    or `--all-worktrees`).
  - `./ours setup link` — Install `~/.local/bin/ours` so `ours <cmd>`
    works from any subdirectory of any worktree.

## Build & Workspace (`build`, `wt`)

- `./ours build` — Build the default images, configuring first if new.
- `./ours build config` — Configure a GN build directory (`out/<dir>`)
  with canonical `clang_tool_dir` and shared `ccache`.
- `./ours build out` — List or prune build directories across worktrees
  (`out rm DIR...`, `--older-than DAYS`, `--yes`).
- `./ours build package` — Make the runtime Docker image.
- `./ours build ide` — Regenerate VS Code's debug menu in
  `ours.code-workspace`.
- `./ours build cache` — Show shared `ccache` statistics, verify wiring
  (`--check`), reset counters (`--zero`), or clear (`--clear`).
- `./ours wt` — Manage worktrees under `.worktrees/` (`ls`, `new
  <branch> [start]`, `hooks`, `rm`), automatically linking `prebuilt/`,
  enabling `.githooks`, and configuring shared `ccache`.

## Testing, Coverage & CI (`test`)

- `./ours test` — Scoped verification: build, host tests, changed boots
  (`dbg` + `rel`), and scoped `ktest` suites (`--all`, `--integration`,
  `--ktest Suite`, `--no-ktest`, `--host-prefix`, `--no-boot`,
  `--force`, `--repeat N`, `--profile NAME`, `--smp`, `--mem`,
  `--numa`, `--disk`, or `NAME...`).
- `./ours test ktest` — Boot a dev image in QEMU and run kernel shell
  or `ktest` commands (`--icount` for deterministic execution).
- `./ours test fuzz` — Build and run host libFuzzer targets in
  `out/fuzz-host`.
- `./ours test cov` — Run the GN `coverage` build target.
- `./ours test cov host` / `./ours test cov kernel` — Run host or
  kernel tests with coverage instrumentation and report reached code.
- `./ours test ci` — Reproduce GitHub CI (`check`, `verify`,
  `artifacts`, `all`, `release`, `nightly`) locally.
- `ninja -C <out> verify` — Host tests (plain + sanitizers) and boot
  matrix as build steps (`build/verify/BUILD.gn`).

## Checks, Formatting & Docs (`check`)

- `./ours check` — Format, clang-tidy, API docs, Markdown docs, and
  comment checks on changed files (`--fix`, `--base REV`).
- `./ours check fmt` — Format changed C/C++ and GN files (or pass
  `cpp` / `gn` explicitly; `--check` reports without writing).
- `./ours check docs` — Check Markdown layout conventions for agent and
  design documents.
- `./ours check api` — Generate or verify `docs/api/` from C++ `///`
  header comments (`--check`, `--staged`).
- `./ours check comments` — Run comment rules (`production` default,
  `eyesight`, or `external-refs`).
- `./ours check agents` — Verify this catalog matches the CLI commands
  and `.agents/evals/skill_triggers.json` matches the skills.

## Commit, Merge & Tracking (`commit`, `merge`, `ticket`)

- `./ours commit` — Run `./ours check`, scoped tests, and optionally
  stage and commit (`-m MSG [PATH...]`, `--base REV`, `--full`,
  `--plan`).
- `./ours merge` — Read-only merge readiness and protected-trunk
  verification gate (`BRANCH`, `--into TARGET`, `--after BRANCH
  --dirty N`, `--pre-merge-hook`).
- `./ours ticket` — Shared worktree problem tickets (defaults to
  `list`; `new`, `claim`, `done`, `show`, `block`, `due`, `wontfix`).
- `./ours ticket sync` — Sync `refs/heads/tickets` with `origin/tickets`
  and mirror/import GitHub Issues (`--dry-run`, `--include-closed`,
  `--no-git`, `--no-github`, `--force-reopen`).
- `./ours ticket nightly` — Sync tickets from nightly CI failures.
- `./ours ticket landed` — Close claimed tickets whose fix landed on
  `develop` / `baseline/*` (run by git hooks).
- `./ours ticket tasks` — Index `.agents/tasks/` (`--all`,
  `--finished`).

## Running, Debugging & Profiling (`run`, `perf`)

- `./ours run` / `./ours run qemu` — Boot a kernel image in foreground
  QEMU through GRUB.
- `./ours run start` — Start a background emulator (`--console`,
  `--debug`, `--gui`, `--name`, `--image`).
- `./ours run console` — Attach to a running emulator's serial console
  (`Ctrl-]` detaches).
- `./ours run ls` — List running and queued emulators across worktrees.
- `./ours run show` — Show emulator details and QMP socket path.
- `./ours run stop` — Stop one or `--all` emulators.
- `./ours run add-disk` — Hot-plug a block device over QMP.
- `./ours run debug` — Boot under LLDB with kernel commands (`cpus`,
  `cpu`, `kthread`, `nodes`, `cl`; `--break`, `--run`, `--type`).
- `./ours run monitor` — Launch the web kernel counter, flamegraph, and
  task dashboard (`tools/ours/monitor/web/`).
- `./ours run vmware` — Boot an image under VMware.
- `./ours run disk` — Build raw `gpt` or `vg` (`volume-group`) test
  disk images.
- `tools/ours/emu/lldb_mcp.py` & `tools/ours/emu/lldb_ours.py` — Live
  LLDB MCP server (`.mcp.json`) and kernel LLDB commands.
- `./ours perf ab` — Collect paired A/B in-kernel benchmark samples.
- `./ours perf stats` — Compute summary statistics from benchmark
  samples.
- `./ours perf flamegraph` — Record, fold, and render kernel flame
  graphs.
- `./ours perf size` — Measure executed code bytes for an operation.
- `./ours perf steps` — Count guest instructions between two entries
  via single-stepping.
