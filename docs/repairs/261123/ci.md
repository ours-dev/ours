# ci outstanding repairs

## 1. A new branch's first push is checked against origin/main, so a branch off the baseline is judged on thousands of files it did not change

**Severity**
Low: only the first push of a new branch is affected, and only `check` goes red; build, boot and host tests are unaffected. Every later push of that branch is checked correctly.

**Symptom**
Run 45034236775 (`ci/macos15-libcxx`, 2026-11-22) reported `check: 3124 file(s) changed since 1387a1a39ef9` for a branch two commits ahead of `baseline/20260824`, and failed format-cpp and lint-docs on files that branch never touched (`.agents/README.md`, `codebase-design/DEEPENING.md`, ...).

**Cause**
For a branch's first push GitHub sends an all-zero `before`, and `scripts/ci.py` (`merge_base`, `FIRST_PUSH_BASE = "origin/main"`) then diffs from the merge base with `origin/main`. Work branches here start from `baseline/20260824`, which has diverged from `main` for months, so that merge base is far back and the diff covers most of the tree, including documents that predate the layout standard.

**Change**
Diff a first push from the nearest candidate base instead of a fixed one: take the merge base with each of `origin/main` and `origin/baseline/*`, and keep the one with the fewest commits between it and HEAD (`git rev-list --count <base>..HEAD`). A branch off the baseline is then judged from the baseline. A one-line alternative is `FIRST_PUSH_BASE = "origin/baseline/20260824"`, simpler but wrong again when the baseline is renamed.

**Reference**
None, this project's own tooling.

**Acceptance**
A new test in `scripts/test_ci.py`: a branch made from a second line of history that has diverged from `main` gets, on an all-zero base, the merge base with that line, not with `main`. Pushing a new `ci/` branch two commits ahead of the baseline then reports `2 file(s)`-scale counts.
