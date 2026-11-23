# ci changes

## A new branch's first push is checked from the line of history it was cut from (2026-11-23)

**Files**
- `scripts/ci.py` — `first_push_base()`: of `origin/main` and every `origin/baseline/*`, the merge base HEAD is fewest commits past, never the pushed branch's own ref; replaces the fixed `FIRST_PUSH_BASE = "origin/main"`.
- `scripts/test_ci.py` — three tests replace one: a branch off main, a branch off a diverged baseline, and a new baseline branch that must not be its own base.
- `.github/workflows/ci.yaml` — the checkout comment says why every branch is fetched.
- `docs/repairs/261123/ci.md` — deleted; this was its only item.

**Symptom**
Run 45034236775 pushed a new branch two commits ahead of `baseline/20260824` and `check` reported `3124 file(s) changed since 1387a1a39ef9`, failing format-cpp and lint-docs on files the branch never touched.

**Cause**
`check` judges a push from the merge base of its "before" commit and HEAD. A branch's first push has no "before" (GitHub sends forty zeros), and `ci.py` then fell back to `origin/main`. That is right only for a branch cut from `main`. Work here is cut from `baseline/20260824`, which diverged from `main` months ago, so the merge base with `main` is far back and the "changes" are most of the tree, including documents older than the layout standard. Nothing in a push event says where a new branch came from, so the base has to be inferred from the history itself.

**Change**
Before:

```text
if not base or base == NO_COMMIT:
    base = FIRST_PUSH_BASE          # "origin/main"
return git("merge-base", base, "HEAD")
```

After: for each candidate ref (`origin/main`, `origin/baseline/*`), take its merge base with HEAD and count the commits from there to HEAD (`git rev-list --count <base>..HEAD`); the smallest count wins, since the line a branch was cut from is the one it has the fewest commits on top of. The pushed branch's own remote ref (`origin/$GITHUB_REF_NAME`) is left out: when a new `baseline/*` branch is pushed it is a candidate and equals HEAD, and choosing it would check nothing.

Rejected: `FIRST_PUSH_BASE = "origin/baseline/20260824"` (one line, but wrong again the day the baseline is renamed, and wrong for a branch off `main`); every remote branch as a candidate (a sibling work branch could win and hide the branch's own commits that are shared with it).

**Reference**
None, this project's own tooling.

**Verification**
- `python3 -m unittest scripts/test_ci.py`: 9 tests pass; all script tests: 240 pass.
- In this checkout, `first_push_base()` returns 4a766e27 (the published baseline tip) instead of 1387a1a3.
- `python3 scripts/ci.py check --base origin/baseline/20260824`: all four checks PASS.
- Not yet seen on GitHub: the next new branch pushed is the first real first push.

**Deliberately not done**
- Pull requests are unaffected: they always carry their base's sha.

**How it was found**
The `check:` line of run 45034236775 (`docs/changes/261122/ci.md`, second entry).

**The user's prediction**
None

**Three questions you should be able to answer**
- Why does a first push need a guessed base at all, and what does GitHub send in place of one?
- Why is "fewest commits from the merge base to HEAD" the right way to pick the line a branch was cut from?
- Why must the pushed branch's own ref be excluded, and which push would go wrong without that?
