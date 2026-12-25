# tiered-verify: `./ours commit` runs what a change calls for, once

**Date**: 2026-12-24

## Delivered
One commit on branch `feat/tiered-verify`, made with `./ours commit --full`.

- `./ours commit` (`tools/ours/commit.py`): check, the tests the changed files
  call for, then the commit.
- `tools/ours/test/plan.py`, which decides them, and `test/ledger.py`, which
  remembers passes.
- `slow_ktests` in `build/profiles.json`: eight kernel tests left out before a
  commit.
- The verify and merge skills, `.agents/TOOLS.md` and the git workflow skill
  say to use it.

## Verification
444 tool tests pass (408 before). Real runs on the 15-core laptop:

| Run | Wall | `ktest` line |
|---|---|---|
| quick, with a change to the tools | 86 s, 47 s of it unit tests | 22.8 s: 205 passed, 39 skipped, 8 left out |
| the same tree again | 1 s | not run |
| `--full`, unit tests already passed | 59 s | 44.1 s: 212 passed, 40 skipped |

The first quick run measured 31.0 s for `ktest` against an expected 22 s. The
tests took what was expected (the eight, 21.8 s); 7.8 s was spent between
commands, which is what led to the change to `./ours ktest` below.

Not measured: a change to kernel sources alone (by subtraction about 39 s), one
to documents or comments alone, and CI.

## Deviations from the design
Found while implementing, and now in DESIGN.md:

- Eight exclusions are 373 characters and the kernel shell takes 127, so
  `--ktest-skip` types the tests that are left. CI's one skip goes the same way.
- `./ours ktest` waits for the prompt after a verdict, no longer half a second.
- Unit test passes are recorded too, and a document change runs
  `test_layout.py`.

## Found along the way
`./ours worktree --help` ends in a traceback:
`docs/repairs/261224/ours-cli.md`.

## Not done
- A change to what a slow test covers, outside its file, is first caught by
  `--full`.
- The baseline has moved since the branch point and `tools/ours/cli.py` changed
  on both sides.
- Sanitizer profiles in CI (DESIGN.md, open questions).
