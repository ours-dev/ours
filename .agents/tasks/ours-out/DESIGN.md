# ours-out: see and delete the build directories of every worktree

**Date**: 2026-12-24
**Status**: Accepted

## Problem
32 worktrees hold 169 build directories, 111 GB, on a disk 80% full, and
nothing shows or removes them.

## Goals and non-goals
List them with size and age, and delete chosen ones, safely while other
sessions work. Not: automatic cleaning, ccache, or anything under `out/` that is
not a build directory.

## Design
`./ours out` (`build/outdirs.py`).
- A build directory is a directory directly under the `out/` of a worktree of
  this repository (`git worktree list`) that holds `args.gn`. Everything else
  under `out/` (logs, disk images, measurements) is listed apart and never
  removed.
- Age is the time since GN or ninja last wrote in it.
- In use: a process of this user has its working directory inside (ninja and
  the host tests do), or a running emulator boots an image inside.
- `rm DIR...` or `rm --older-than DAYS` says what it would delete and deletes
  only with `--yes`. A name that is not a build directory fails the whole
  command before anything is deleted; one in use is refused.

## Alternatives considered
- Delete by age automatically: a directory another session will need again
  goes without anyone deciding it.
- Ask y/N at the terminal: an agent or a script cannot answer, and `--yes`
  says the same in the command's history.

## Decisions
| Decision | Options | Recommendation | User's prediction | Decided |
|---|---|---|---|---|
| What to build first | (a) the cleaning command; (b) the help fix | (b) | | (a), 2026-12-24 |

## Testing and verification
`tests/test_outdirs.py` on throwaway trees; then the listing and a dry run on
this machine. Nothing real is deleted by the tests.

## Open questions
None
