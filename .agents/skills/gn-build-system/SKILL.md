---
name: gn-build-system
description: GN build graph, multi-toolchain wiring, host-testable `:core` seam extraction, fuzzer/test target registration, and `gn check` troubleshooting for ours. Use when adding or modifying BUILD.gn / .gni files, configuring toolchains or variants, wiring host unit tests or `ours_fuzzer()`, updating `build/test_scopes.json`, or fixing GN dependency/include errors ("GN 怎么配", "BUILD.gn 怎么写", "加个 host 测试目标", "gn check 报错", "配工具链/variant", "wire a BUILD.gn target").
---

# GN Build System (`ours`)

Keep the build graph **hermetic, explicit, and host-testable**: every header
declared in `sources`/`public`, every cross-target dependency explicit (`gn
check` clean), and pure logic split into `:core` targets that compile on both
host and kernel toolchains.

## Toolchain Overview

| Toolchain | Purpose | Where Used |
|---|---|---|
| `kernel_x86.dbg.1` / `dbg.0` | Kernel `dbg` (asserts + ktest) and `rel` images | `kernel/` |
| `kernel.phys_x86.phys.dbg_0` | Early boot physload & bootshim | `kernel/phys/`, `kernel/arch/*/phys/` |
| `user-x86` | Userspace services, drivers, libraries | `system/` |
| `host` | Host unit tests (`gtest`), tools, CLIs | `*/tests/`, `:core` libraries |
| `host-asan` / `host-tsan` / `host-lsan` | Sanitized host tests (`./ours test --profile asan,tsan`) | `build/verify/` |
| `fuzz-host` | libFuzzer targets (`ours_fuzzer()`, `./ours test fuzz`) | Parsers, codecs, state machines |

## Core Rules

1. **Declare every header in `sources` or `public`:** undeclared headers break
   `gn check` and incremental rebuilds. Keep public headers in `public = [...]`
   with `public_configs` exposing only the target's own `include/` directory.
1. **Split pure logic into a `:core` target:** when a kernel or service module
   has non-trivial algorithms, wire codecs, or state machines, put the
   platform-independent files into a `source_set("core")` (or `library`) with
   zero kernel/syscall dependencies so both `kernel` and `host` tests depend on
   it cleanly.
1. **Never rely on transitive include paths:** if target A `#include`s a header
   from target B, target A must list B in `deps` (or `public_deps` if B's
   types appear in A's public headers).
1. **Wire every new test and fuzzer into the build and scope table:**
   - Host tests: register in the module's `tests/BUILD.gn` and ensure the
     parent `group("tests")` reaches it.
   - Kernel tests (`KTEST`): add under `kernel/tests/` and register the suite
     in `build/test_scopes.json` (`scopes` and, when applicable, `modules`) so
     `./ours test` and `./ours commit` run it automatically.
   - Fuzzers: use `ours_fuzzer()` from `//build/testing/fuzzer.gni`.
1. **Format GN files with `./ours check fmt gn` (never raw `gn format`):**
   raw `gn format` reorders `sources` and `deps`, which can change link order
   and header-shadowing include order. `./ours check fmt gn` preserves list
   order automatically via `# NOSORT` verification.
1. **Use shared build cache automatically:** configure build directories via
   `./ours build config bringup.x86 [--out DIR] [--variant ...] [--args ...]`
   so `clang_tool_dir` and `compiler_launcher = "//prebuilt/ccache/ccache"`
   stay consistent across worktrees (`./ours build cache --check`).

## Quick Troubleshooting

- **Missing header in `gn check`:** add the owning target to `deps` (or
  `public_deps`) and list the header in that owning target's `public` or
  `sources`.
- **Target builds for kernel but fails on `host`:** guard hardware/kernel-only
  files with `if (is_kernel)` or move pure logic to `:core` with injected
  dependencies.
- **Wrong `compile_commands.json` flags in `clangd`/`clang-tidy`:** re-run
  `./ours build config bringup.x86` (regenerates `compile_commands.json` and
  `rust-project.json`).
- **Verify a GN edit:** run `./ours check fmt gn --check <file>`,
  `prebuilt/gn/gn check out/bringup.x86`, and `./ours build`.
