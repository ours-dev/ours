# scoped-verify: implementation plan

**Date**: 2026-12-24
**Status**: Implemented

## Request

Avoid running full `ktest` across all sessions: run only the tests relevant to what changed (module tests for kernel changes, zero ktest for userspace-only changes, fast core smoke for foundational changes), leaving full `ktest sel=all` to CI and explicit `--full` / `--all`.

## Decisions

| Decision | Options | Recommendation | User's prediction | Decided |
|---|---|---|---|---|
| D1. Foundational / merge fallback | (a) scoped + core smoke locally, full in CI / `--full`; (b) full locally | (a) | None | (a), 2026-12-24 |
| D2. Branch | (a) new branch `feat/scoped-verify` off `baseline/20260824` | (a) | None | (a), 2026-12-24 |

## Steps

1. **Declare `build/test_scopes.json` and `tools/ours/test/scopes.py` (test-first).**
   - Why now: establishes the single source of truth for module → suite mapping and the repo-wide coverage invariants.
   - Failing test first: `tools/ours/tests/test_scopes.py` checking scope resolution (userspace-only, module, test file, helper header, foundational fallback) and repo invariants (all 98 `kernel/tests/*.cpp` suites mapped, no unknown suites, all paths exist).
   - Verified by: `test_scopes.py` passing.

2. **Add artifact-hash caching to `ledger.py` and scoped ktest flags (`--all`, `--ktest`, `--no-ktest`) to `./ours test` (`run.py`, `kernel.py`).**
   - Why now: makes bare `./ours test` fast and safe for every session, skips unchanged `dbg`/`rel` boots and already-passed ktest suites by artifact hash, while preserving `--all` for CI and `ninja verify`.
   - Failing test first: unit tests in `tools/ours/tests/test_commit.py` and `tools/ours/tests/test_run.py` for artifact-hash boot/ktest skipping, incremental suite union in the ledger, `--all`, `--ktest`, `--no-ktest`, and default scoped mode.
   - Verified by: `test_run.py`, `test_commit.py`, `test_ci.py`, `test_verify_run.py` (update `ci.py` and `build/verify/run.py` to pass `--all`).

3. **Wire `./ours commit` (`commit.py`, `plan.py`) to `scopes.py` and update agent skills/docs.**
   - Why now: ensures every commit and branch merge across all sessions runs only the right module tests by default.
   - Failing test first: update `tools/ours/tests/test_commit.py` to expect `--no-ktest` for userspace changes, `--ktest` module suites for kernel module changes, `smoke` for foundational changes, and `--all` for `--full`.
   - Update `.agents/skills/verify/SKILL.md`, `.agents/skills/merge/SKILL.md`, and `.agents/TOOLS.md` so all sessions use the new workflow.
   - Verified by: full tool unit test suite (`test_*.py`), `./ours check`, and real end-to-end `./ours test` runs verifying scoped ktest + artifact-hash skip.

## Files

- `.agents/tasks/scoped-verify/DESIGN.md` (created)
- `.agents/tasks/scoped-verify/PLAN.md` (created)
- `build/test_scopes.json` (created)
- `tools/ours/test/scopes.py` (created)
- `tools/ours/test/ledger.py` (changed)
- `tools/ours/test/kernel.py` (changed)
- `tools/ours/test/run.py` (changed)
- `tools/ours/test/plan.py` (changed)
- `tools/ours/commit.py` (changed)
- `tools/ours/ci.py` (changed)
- `build/verify/run.py` (changed)
- `tools/ours/tests/test_scopes.py` (created)
- `tools/ours/tests/test_commit.py` (changed)
- `tools/ours/tests/test_run.py` (changed)
- `tools/ours/tests/test_ci.py` (changed)
- `tools/ours/tests/test_verify_run.py` (changed)
- `.agents/skills/verify/SKILL.md` (changed)
- `.agents/skills/merge/SKILL.md` (changed)
- `.agents/TOOLS.md` (changed)

## Test plan

- `python3 -m unittest discover -q -b -s tools/ours/tests -p 'test_*.py'` — all pass.
- `./ours check` — `format-cpp`, `format-gn`, `lint-docs`, `comments` all pass.
- Real verification in `.worktrees/feat-scoped-verify`:
  - `./ours test` (clean tree) runs `smoke` (9 suites) in ~8 s instead of 43 s.
  - Repeating `./ours test` skips `dbg`, `rel`, and `ktest` via artifact hash in < 1 s.
  - `./ours commit --plan` on a mock userspace edit shows `--no-ktest`; on a `kernel/object/` edit shows `object` suites.
