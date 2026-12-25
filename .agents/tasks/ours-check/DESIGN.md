# ours-check: one command checks the files you changed

**Date**: 2026-12-24
**Status**: Accepted

## Problem
Checking a change before a commit took four tools called by path, and
clang-tidy had no command at all: nothing ran it, so its findings piled up.

## Goals and non-goals
`./ours check` runs every source check over what you changed, on your lines
only, and `--fix` applies what is safe to apply. It does not build, boot or
test for behaviour (`./ours test`), and does not change CI.

## Design
`scripts/check.py`. The changed files are those that differ from HEAD (or the
merge base with `--base`), and the new ones. format-cpp, format-gn and
lint-docs come from `ci.CHECKS`, so CI and this command run one list. comments
is what CI and the hook run over touched files.

tidy brings the build in `--out` up to date, then gives clang-tidy a line
filter of the changed lines. A header has no compile command of its own, so it
is checked inside a source that includes it, as `ninja -t deps` records, with
as few sources as cover the changed headers. A file the build does not compile
is named in the verdict. The runs take the build slot (`host_gate`).

## Alternatives considered
- clang-tidy on each header by itself: it guesses the flags, and 20 of 24
  findings over recent changes were "file not found" and the like.
- `--fix` for clang-tidy: a rename reaches files you did not touch.
- Calling `ci.py check`: it judges commits, not the working tree.

## Decisions
| Decision | Options | Recommendation | User's prediction | Decided |
|---|---|---|---|---|
| First of the three | (a) `check`; (b) repeated test runs | (a) | | (a), 2026-12-24 |

## Testing and verification
`scripts/test_check.py`; planted violations; the last 25 commits.

## Open questions
- Whether CI should run tidy: it would fail on what it reports today.
