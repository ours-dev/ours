# ours-layout: the repository's tools, laid out by responsibility

**Date**: 2026-12-24
**Status**: Accepted

## Problem
Sixty scripts sat flat in `scripts/`, `tools/` and a skill directory, named
by habit: `fetch_*`, `make_*_disk`, `lint_*` beside `verify_*`. Variants of one
job were separate files, and two files held four jobs each.

## Goals and non-goals
One package, `tools/ours/`, one directory per responsibility; what differs only
by a parameter is one program; old paths are deleted, with no shims. The
commands `./ours` takes stay, except `ktest-icount`, now `ktest --icount`.
Behaviour is unchanged. Scripts GN calls under `build/` stay where they are and
only lose their hyphens.

## Design

| Now in `tools/ours/` | Was |
|---|---|
| `cli.py`, `ci.py` | `tools/ours.py`, `scripts/ci.py` |
| `common/` `gitdiff`, `claude_hook`, `host_gate` | the same names in `scripts/` |
| `build/` `configure`, `debug_menu` | `tools/set.py`, `tools/gen_debug_menu.py` |
| `setup/fetch` | the CLI of the four `fetch_*` |
| `setup/` `prebuilt`, `llvm_coverage`, `llvm_runtimes`, `llvm_archive` | what `fetch` calls |
| `setup/` `artifacts`, `hooks`, `worktree` | `activate`, `install_hooks`, `new_worktree` |
| `check/run`, `check/docs`, `check/api_docs` | `check`, `lint_docs`, `gen_api_docs` |
| `check/format` | `format_cpp`, `format_gn`, `formatting` |
| `check/comments` | `lint_eyesight_comments`, `verify_production_comments`, `clean_external_comment_refs` |
| `test/` `run`, `boot`, `host`, `kernel` | the skill's `boot_check`, `host_tests` |
| `test/` `kshell`, `console`, `verdict` | `kshell_run`, `kshell_run_icount` |
| `test/` `selection`, `profiles`, `fuzz` | `named_tests`, `profiles`, `fuzz_host` |
| `emu/` `manage`, `instances`, `logdir` | `emu`, `emu_instances`, `boot_logdir` |
| `emu/` `qemu`, `debug`, `device`, `vmware`, `disk` | `qemu_*`, `vmware_boot`, `make_*_disk` |
| `emu/` `lldb_mcp`, `lldb_ours` | the same names |
| `perf/` `ab`, `stats`, `flamegraph`, `code_size`, `step_count` | `bench_ab`, `perf_stats`, the rest the same |
| `coverage/` `host`, `kernel` | `cov_host`, `cov_kernel` |
| `tests/` | every `scripts/test_*.py` |

- `./ours` is the one entry: `cli.py` runs a module in its own process, so
  signals and the exit status are the module's. No module is run by its path,
  except the two a debugger loads by path (`emu/lldb_*`).
- A module that starts another does so through `./ours`, so a path is written
  once, in the command table. `perf/ab` does the same in the other tree, so a
  tree older than this layout still works there.
- `ours.ROOT` is the only place the checkout's root is computed.

## Alternatives considered
- Shims at the old paths: every name would stay twice, and the user asked for
  the old ones gone.
- One `fetch.py` holding all four fetchers: 900 lines of three unrelated
  mechanisms; the CLI is one, the mechanisms are not.

## Decisions
| Decision | Options | Recommendation | User's prediction | Decided |
|---|---|---|---|---|
| Layout and merges | (a) by responsibility, old paths deleted; (b) rename in place | (a) | | (a), 2026-12-24 |
| Wait for `feat/riscv` | (a) after it lands; (b) now | (a) | | (b), 2026-12-24 |

## Testing and verification
`tests/test_layout.py` pins the layout: no `scripts/`, every program a command,
no file outside the records naming an old path. The moved unit tests, the disk
images byte for byte against the old scripts, `./ours check`, `./ours test`.

## Open questions
- `feat/riscv` changes `kshell_run.py`, `qemu_boot.py`, `cov_kernel.py` and
  adds `header_lists.py`, `scratch_dir.py`: merging it means carrying those
  into their new homes.
