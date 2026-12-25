# scoped-verify: module-scoped ktest and artifact-hash skipping delivered

**Date**: 2026-12-24

## Delivered

Implemented on branch `feat/scoped-verify` (pending commit and integration into `baseline/20260824`):

- `build/test_scopes.json` and `tools/ours/test/scopes.py`: single source of truth mapping 9 kernel subsystems (all 98 `kernel/tests/*.cpp` suites), 9 fast `smoke` suites, and `userspace_only_paths` to a `KtestPlan` (`none`, `suites`, `all`), plus test-file and helper-header resolution.
- `tools/ours/tests/test_scopes.py`: unit tests covering resolution rules and three repo-wide invariants (every `kernel/tests/*.cpp` suite mapped, no unknown suites, no stale paths).
- `tools/ours/test/ledger.py`: artifact-hash caching (`artifact_key`, `boot_passed`, `record_boot`, `ktest_missing`, `record_ktest`) across worktrees keyed by `(image/ELF sha256, bootshim sha256, machine env)` plus suite-aware tree-level `covered_plan` / `record_plan`.
- `tools/ours/test/selection.py`, `tools/ours/test/kernel.py`, `tools/ours/test/run.py`, `tools/ours/cli.py`: `--all`, `--ktest`, `--no-ktest`, `--force` flags; bare `./ours test` defaults to changed-scope ktest (or `smoke` when clean) and skips unchanged boots and already-passed suites by artifact hash.
- `tools/ours/commit.py`, `tools/ours/test/plan.py`: `./ours commit` uses `scopes.resolve()` instead of global `slow_ktests` skipping (`--full` passes `--all`).
- `tools/ours/ci.py`, `build/verify/run.py`: pass `--all` explicitly so CI and `ninja verify` continue running full `ktest`.
- `.agents/skills/verify/SKILL.md`, `.agents/skills/merge/SKILL.md`, `.agents/TOOLS.md`: updated workflows to scoped default and `./ours commit --base baseline/20260824` before merging.

## Verification

- Tool unit tests (`python3 -m unittest discover -q -b -s tools/ours/tests -p 'test_*.py'`): 478 tests, all PASS (after updating `tools/ours/cli.py` `TEST_FLAGS` for `test_cli.py`).
- `./ours check`: `format-cpp`, `format-gn`, `lint-docs`, `comments`, `tidy` all PASS.
- Real end-to-end `./ours test --out out/bringup.x86`:
  - Run 1 (`smoke`, 9 suites): `dbg` PASS (5.7 s, 48 passed), `rel` PASS (5.3 s, 46 passed, 8/8 required), `host-tests` PASS (206 passed, 14.1 s), `ktest` PASS (31 passed, 0 failed, 1 skipped · `scope: smoke (9 suite(s))` · **9.2 s** vs 43.1 s full).
  - Run 2 (repeat unchanged): `build` 0.3 s, `dbg` SKIP, `rel` SKIP, `ktest` SKIP (0 QEMU boots).
  - Run 3 (`--ktest Resource`): `dbg` SKIP, `rel` SKIP, `ktest` PASS (1 passed · `scope: --ktest (1 suite(s))` · **6.5 s**).
  - Run 4 (repeat `--ktest Resource`): `dbg` SKIP, `rel` SKIP, `ktest` SKIP (merged suite ledger).

## Deviations from the design

- Also updated `tools/ours/cli.py` (`TEST_FLAGS`) so `./ours test --help` lists `--all`, `--ktest`, `--no-ktest`, and `--force` (enforced by `test_cli.py`).

## Found along the way

- None.

## Not done

- Archiving `.agents/tasks/scoped-verify/` into `.agents/tasks/archive/2612/` once merged into `baseline/20260824`.
