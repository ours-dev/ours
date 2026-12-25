# scoped-verify: module-scoped ktest and artifact-hash skipping for every session

**Date**: 2026-12-24
**Status**: Accepted

## Problem

`tiered-verify` (`.agents/tasks/tiered-verify/DESIGN.md`) stopped running boots for document- and comment-only changes and dropped 8 `slow_ktests` on `./ours commit`. Even so, every session still wastes time and QEMU slots on unrelated kernel tests:

- Any code change — including userspace-only changes under `system/app/`, `system/driver/`, `system/service/`, or userspace-only `system/lib/` — still runs ~235/243 kernel tests (~22 s in QEMU) on `./ours commit`, even though `vmours.with-tests` did not change by a byte.
- Bare `./ours test` (the habit across sessions and docs) and `merge/SKILL.md` (`./ours commit --full`) run all 243 kernel tests (~43 s total, 36.8 s of ktest execution plus ~6 s boot).
- With 4 machine-wide QEMU slots (`tools/ours/common/host_gate.py`), concurrent sessions running full `ktest` queue behind each other.
- Conversely, skipping `slow_ktests` globally meant editing `kernel/mm/page_queues.cpp` skipped `PageQueues` until `--full`.

## Goals and non-goals

Goals:

- Every session automatically runs only the kernel tests its changes cover, without relying on prompts or manual test-name guessing.
- Userspace-only changes run zero kernel tests and skip boots whose OBI image + bootshim hash already passed.
- Kernel changes run only the affected module's `ktest` suites (including that module's slower tests); foundational or unmapped kernel changes run a fast core `smoke` set (~2 s of ktest, ~8 s with boot).
- Full `ktest sel=all` stays in CI (`./ours ci`), `ninja verify` (`build/verify/run.py`), and explicit `./ours test --all` / `./ours commit --full`.
- A structural invariant in the tool test suite guarantees no `kernel_test` or declared path silently goes unmapped or stale.

Non-goals:

- Splitting host tests by dependency graph (all ~209 host tests run in parallel in ~6 s without using QEMU slots).
- Automatic header-dep inference via `ninja -t deps` or `gn refs` for `kernel/tests/` (every `kernel_test` links `_HEADER_DEPS` into one ELF, so header edits collapse to everything while `.cpp`-only edits miss `.d` files).
- Changing CI or nightly coverage (`./ours ci` keeps full `ktest` via `--all`).

## Design

### Objects and ownership

1. **`build/test_scopes.json`** (single source of truth, separate from `build/profiles.json` so scope edits never trigger GN regen):
   - `smoke`: fast cross-cutting suite list (`Ktest`, `CpuLocal`, `Dpc`, `WaitQueue`, `Port`, `VmoZero`, `Timer`, `Interrupt`, `Preempt` — 9 suites, < 2 s of ktest execution).
   - `userspace_only_paths`: paths that never enter the kernel ELF (`system/app/`, `system/driver/`, `system/service/`, `examples/`, userspace-only `system/lib/*`, component build scripts).
   - `scopes`: named subsystem entries (`mm`, `sched`, `sync`, `irq`, `time`, `object`, `arch`, `core`, `ktest`), each declaring `paths` and `suites`.
2. **`tools/ours/test/scopes.py`**: loads and validates `build/test_scopes.json` and resolves a list of changed paths into a `KtestPlan(mode, suites, reasons)`:
   - `mode = "none"`: every boot-relevant changed path is in `userspace_only_paths` (zero ktests).
   - `mode = "suites"`: union of:
     - suites defined in any changed `kernel/tests/*.cpp` (or `kernel/tests/*.cpp` including a changed `kernel/tests/*.hpp` helper),
     - suites of every scope whose `paths` prefix-match a changed file,
     - `smoke` suites if any non-userspace, non-test changed file matches no scope (foundational/core/build files).
   - `mode = "all"`: only when explicitly requested (`--all` or `--full`).
3. **Artifact-hash ledger (`tools/ours/test/ledger.py`)**:
   - Extends the machine-wide ledger (`~/Library/Caches/ours-verified`) with artifact-level pass records keyed by `(sha256(artifact), sha256(bootshim), machine_env)` (never recorded when `DISK`/`NVME_DISK` is set):
     - `boot-<tag>` (`dbg` or `rel`): keyed by `kernel.dev.dbg_1.obi` / `kernel.dev.obi` + `bootshim` + machine env.
     - `ktest`: keyed by `vmours.with-tests` + `bootshim` + machine env; stores `{"all": true}` or `{"suites": [...]}` (the union of suites that have passed on this exact ELF + machine).
   - A `ktest` request for `suites` only runs `suites - already_passed_suites`; when empty, `ktest` is skipped (`SKIP  already passed on this kernel ELF`).
   - `--force`, `--repeat > 1`, `--all`, and positional named tests bypass artifact skipping and run fresh (while still recording passes when appropriate).
4. **CLI contract (`./ours test` and `./ours commit`)**:
   - `./ours test` (no positional names, no `--all`, no `--ktest`/`--no-ktest`): resolves `KtestPlan` from uncommitted changes (or `smoke` when clean), uses artifact-hash skipping for unchanged `dbg`/`rel`/`ktest`, and prints which scopes ran (`scope: mm` / `smoke; pass --all for full suite`).
   - `./ours test --all`: runs full `ktest sel=all` (respecting `--ktest-skip`), bypassing artifact skips.
   - `./ours test --ktest SUITE...` / `--no-ktest`: runs host + boots + only those ktest suites (or skips ktest), used by `./ours commit`.
   - `./ours commit [-m MSG] [PATH...] [--base REV]`: resolves `KtestPlan` for `changed_files(root, base)`. Passes `--no-ktest`, `--ktest ...`, or (with `--full`) `--all` to `./ours test`. Replaces `slow_ktests` filtering: touching a module runs all of that module's suites.
   - `./ours ci` (`tools/ours/ci.py`) and `ninja verify` (`build/verify/run.py`): pass `--all` explicitly so CI and the full verification matrix always run full `ktest`.
5. **Skill & workflow updates**:
   - `.agents/skills/merge/SKILL.md`: verify before merging with `./ours commit --base baseline/20260824` (union of all modules changed on the branch), leaving full `ktest sel=all` to CI or explicit `--full`.
   - `.agents/skills/verify/SKILL.md` and `.agents/TOOLS.md`: document scoped default, `--all`, `--ktest`, `--no-ktest`, and `build/test_scopes.json`.

### Structural invariants (enforced by unit tests)

- Every `KTEST*` suite defined under `kernel/tests/*.cpp` appears in at least one scope in `build/test_scopes.json`.
- Every suite named in `build/test_scopes.json` (`smoke` and `scopes[*].suites`) is defined in `kernel/tests/*.cpp`.
- Every path in `build/test_scopes.json` (`userspace_only_paths` and `scopes[*].paths`) exists in the repository (file, directory, or prefix matching at least one tracked file).

## Alternatives considered

- **Prompt/skill-only guidance**: agents forget or fall back to `./ours test` / `./ours commit`, keeping full `ktest` as the common path.
- **Keep `slow_ktests` global exclusion**: still runs ~235/243 tests (~22 s) on unrelated changes and silently skips slow tests of the very module that was edited.
- **Static GN / `.d` dependency tracing for `kernel/tests/`**: shared `_HEADER_DEPS` collapse header changes to nearly all tests, while `.cpp`-only edits do not appear in test `.d` files.
- **Upgrade to full `ktest` locally for foundational changes or merges**: rejected by user (2026-12-24); local runs stay scoped (module suites + fast core `smoke`), while full `ktest sel=all` belongs to CI and explicit `--full` / `--all`.

## Decisions

| Decision | Options | Recommendation | User's prediction | Decided |
|---|---|---|---|---|
| D1. Fallback for foundational kernel changes and merges | (a) local stays scoped (module + fast core smoke), full `ktest` in CI / explicit `--full`; (b) upgrade to full `ktest` locally | (a) | None | (a), 2026-12-24 |
| D2. Where to implement | (a) new branch off `baseline/20260824` (`feat/scoped-verify`); (b) inside `exp/refactor.channel-only` | (a) | None | (a), 2026-12-24 |

## Testing and verification

- Unit tests (`tools/ours/tests/test_scopes.py`, updated `test_commit.py`, `test_ci.py`, `test_verify_run.py`, `test_layout.py`):
  - Scope mapping for every file class: userspace-only, single kernel module, multi-module, changed test file, changed test helper header, foundational/unmapped file, comment-only change.
  - Repo-wide invariants: 100% suite coverage, no stale suite names, no stale paths.
  - Artifact-hash ledger: unchanged `dbg`/`rel` skipped, unchanged `vmours.with-tests` skips already-passed suites and runs only uncovered suites, `--all` and `--force` run fresh.
  - `ci.py` and `build/verify/run.py` pass `--all` to `./ours test`.
- Real runs on this worktree:
  - `./ours commit --plan` on userspace edit, kernel `object` edit, and foundational edit.
  - Real `./ours test` (smoke, ~8 s) and `./ours test --ktest 'Port.*'` + repeat showing artifact-hash skip.
  - Full tool unit test suite (`python3 -m unittest discover -s tools/ours/tests -p 'test_*.py'`).

## Open questions

None.
