# tiered-verify: what a commit has to run follows from what it changes

**Date**: 2026-12-24
**Status**: Accepted

## Problem
Every commit asked for the whole check: build, host tests, both boots and
every kernel test, about a minute. Over the eleven days to 2026-12-24 the
session logs show 335 such runs, about a quarter of them over content nothing
executable had changed in since the run before (nothing changed, or only
documents and comments). A fifth of the model's cost went to calls that did
only mechanical steps, one at a time.

## Goals and non-goals
One command does what a commit needs: the source checks, the tests the changes
call for and no others, and the commit. A pass already made over the same
content is not made again. When in doubt it runs more, never less.

It does not pick host tests by dependency (all of them take 6 s), does not
guess which kernel suite covers a changed source file (they are all linked
into one image), and does not change `./ours test` or CI.

## Design
`./ours commit [-m MSG] [PATH...]` (`tools/ours/commit.py`):

1. `./ours check`.
2. `tools/ours/test/plan.py` reads what differs from HEAD and gives each file
   what it needs; the plan is the union.

   | Changed file | Needs |
   |---|---|
   | documents (`*.md`, `docs/`, `.agents/`), editor and agent settings | `test_layout.py` alone, which reads documents (1 s) |
   | C or C++ whose tokens are unchanged (the compiler's raw lexer) | the same |
   | tools the boot does not go through (`check/`, `perf/`, ..., CI, hooks) | the tools' unit tests |
   | the rest of `tools/`, `ours`, `build/profiles.json` | unit tests and boot |
   | anything else, submodules and deletions included | boot |

3. "boot" is `./ours test` leaving out `slow_ktests` of `build/profiles.json`,
   except the suites a changed file defines. `--full` leaves nothing out and
   runs everything whatever changed; it is for merging into the baseline.
   The kernel shell takes a line of 127 characters and the eight names are
   373, so `--ktest-skip` types the tests that are left, over as many lines as
   they need, and requires the count that ran.
   A pass of the tools' unit tests is recorded the same way, over every file,
   documents included.
4. With `-m` or `-F`, the named paths are staged and the index committed,
   unless a file a boot depends on changed while the tests ran.

**The record of passes** (`tools/ours/test/ledger.py`). A whole `./ours test`
that passes writes what it left out under a key of: the content of every file
that is not a document, the build's `args.gn`, and the variables that shape the
machine. A request is covered by a record whose left-out set is inside its own.
Nothing is recorded if the content changed during the run, with `--no-build`,
`--only`, `--no-tests` or an attached disk. The record is machine-wide, so a
tree verified in one worktree is verified in another. `./ours test` itself
never skips.

A line per command costs a wait for the prompt. `./ours ktest` slept half a
second after each verdict; it now waits for the prompt, at most that long.

## Alternatives considered
- A skip rule in the verify skill only: a rule the agent has to apply each time
  is the cost being removed, and "did this change anything" is exact work.
- Choosing by `ninja -t deps`: exact for sources, blind to GN files, and the
  only gain over paths is skipping a boot for a host-test-only change.
- Skipping the kernel tests that took over a second last time: the set would
  differ between machines with no file saying so.
- Stripping comments with a pattern: a wrong answer skips a boot for a code
  change. The compiler's lexer cannot disagree with the compiler.
- Judging "unchanged" by git: blind inside the submodule directories that are
  not initialised.

## Decisions
| Decision | Options | Recommendation | User's prediction | Decided |
|---|---|---|---|---|
| Do tiers and the command | (a) both; (b) rules only | (a) | | (a), 2026-12-24 |

## Testing and verification
`tools/ours/tests/test_commit.py`. One real quick run, one full run and one
repeat that must skip.

Expected before measuring, default build: the eight listed tests are 21.6 s of
36.5 s of kernel test time (seven of them run there), so the `ktest` line goes
from about 44 s to 22 s, within 5 s. A miss by more means the list or the
timing is wrong.

## Open questions
- What is tested is the working tree, not the index. A commit of part of it is
  named as such and not prevented.
- A record knows nothing of QEMU: after upgrading it, `--force`.
- A change to a slow test's subsystem (not its file) is first caught at the
  `--full` run before merging. Accepted by the user on choosing this.
- Whether CI should take over the sanitizer profiles; CI has to be green first.
