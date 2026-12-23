# Repository Tools

Check this catalog before writing ad-hoc scripts or falling back to
manual scans. Run any Python script with `--help` for exact flags.

## Code Intelligence & Prebuilt Toolchain

- **LSP / `clangd`**: `prebuilt/clang/llvm-23/bin/clangd` (wired via
  `.clangd`, root `compile_commands.json`, and Claude Code's
  `clangd-lsp` plugin). Prefer LSP symbol lookup, definitions,
  references, and call hierarchy over broad text search for C++ code.
- **LLVM binaries**: `prebuilt/clang/llvm-23/bin/` (`clang-format`,
  `clang-tidy`, `llvm-objdump`, `llvm-nm`).
- **Build & emulation binaries**: `prebuilt/gn`, `prebuilt/ninja`,
  `prebuilt/qemu`, `prebuilt/ccache`, `prebuilt/rust`.
- **Toolchain setup**: `scripts/fetch_prebuilt.py` (sync pinned
  `prebuilt/`), `scripts/fetch_ccache.py`, `scripts/fetch_llvm_coverage.py`,
  `scripts/fetch_llvm_runtimes.py` (host sanitizer and libFuzzer runtimes).

## Build, Workspace & CI

- `tools/set.py` — Configure a GN build directory (`out/<dir>`) for a
  product and target CPU (also wires `ccache`).
- `scripts/new_worktree.py` — Create an isolated git worktree under
  `.worktrees/`, ready to build.
- `scripts/ci.py` — Reproduce the full CI check locally (formatting,
  lints, script unit tests, build, dual-image boot, and tests).
- `scripts/install_hooks.py` — Enable the repository's git hooks in the
  current worktree.

## Boot, Test & Debug

- `.agents/skills/verify/scripts/boot_check.py` — Standard verification:
  build, host tests, dual-image QEMU boot (`dbg` + `rel`), and `ktest all`.
- `ninja -C <out> verify` — Host tests, plain and under sanitizers, and
  the boot matrix as build steps (`build/verify/BUILD.gn`); `verify_full` adds
  large memory and NUMA. `ninja -C <out> coverage` reports coverage.
- `scripts/host_tests.py` — Run host-side unit tests for a build dir.
- `scripts/san_host.py` — Build and run host tests under ASan + UBSan in a
  dedicated build directory (`out/san-host`).
- `scripts/fuzz_host.py` — Build and run coverage-guided libFuzzer targets
  declared with `ours_fuzzer()` (`//build/testing/fuzzer.gni`) in
  `out/fuzz-host`.
- `scripts/verify_matrix.py` — Run `boot_check.py` across a matrix of kernel
  variants (`ubsan-trap`, `mm_numa=true`) and QEMU topologies (UP, low-mem,
  high-mem, NUMA).
- `scripts/kshell_run.py` — Boot a dev image in QEMU and run kernel
  shell or `ktest` commands; `scripts/kshell_run_icount.py` runs the
  same under deterministic `-icount`.
- `scripts/qemu_boot.py` / `scripts/vmware_boot.py` — Boot an image
  under QEMU or VMware.
- `scripts/qemu_debug.py` — Boot halted with gdbstub open for live
  debugging; `scripts/qemu_device.py` hot-adds a block device via QMP.
- `scripts/lldb_mcp.py` & `scripts/lldb_ours.py` — Live LLDB MCP server
  (configured in `.mcp.json`) and kernel-aware LLDB inspection commands.
- `scripts/make_gpt_disk.py` / `scripts/make_vg_disk.py` — Build raw
  GPT or volume-manager test disk images.

## Performance, Coverage & Code Size

- `scripts/bench_ab.py` — Collect paired A/B in-kernel benchmark samples
  across two trees.
- `scripts/perf_stats.py` — Compute summary statistics from benchmark
  samples.
- `scripts/flamegraph.py` — Record, fold, and render kernel flame graphs.
- `scripts/code_size.py` — Measure executed code bytes for an operation.
- `scripts/step_count.py` — Count guest instructions between two entries
  of a function via single-stepping.
- `scripts/cov_host.py` / `scripts/cov_kernel.py` — Run host or kernel
  tests with coverage instrumentation and report reached code.

## Formatting, Docs & Comment Hygiene

- `scripts/format_cpp.py` — Incrementally format changed C/C++ lines
  with the repo's `clang-format` (also wired as a PostToolUse hook).
- `scripts/format_gn.py` — Format GN files with the repo's `gn`.
- `scripts/lint_docs.py` — Check Markdown layout conventions for agent
  and design documents.
- `scripts/lint_eyesight_comments.py` — Flag or remove short comments
  that restate code and go stale easily.
- `scripts/verify_production_comments.py` — Verify comment rules across
  non-test C++ under `kernel/` and `system/`.
- `scripts/clean_external_comment_refs.py` — Report single-line comments
  referencing external OS or test frameworks.
