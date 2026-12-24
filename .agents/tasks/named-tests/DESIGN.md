# named-tests: run only the tests named

**Date**: 2026-12-24
**Status**: Accepted

## Problem
`./ours test` runs everything. One kernel test took `./ours build` and then a
`ktest sel=` line by hand; one host test took finding its executable.

## Goals and non-goals
`./ours test NAME...` builds, runs what the names mean and nothing else. Not a
replacement for the whole check before a commit.

## Design
`scripts/named_tests.py` says what a name means; `boot_check.py` builds and
runs it.

A name starting with `//` is a host program's GN label. Any other is
`Suite.Case`, matched against the kernel's tests and the gtest cases of the
host programs, with each parameterized value `Suite.Case/N`. `*` and `?` as in
ktest and gtest. A name that matches nothing fails the run before anything
runs.

The names come from the built tree, asked only as far as needed, so QEMU
starts only for a kernel test: GN for the programs and which link gtest,
`--gtest_list_tests` for their cases, and the test records' symbols in the dbg
kernel for its tests. The verdict requires ktest to run as many tests as the
symbols name, so the two cannot drift apart unnoticed. The `ktest sel=` lines
are split to the kernel shell's line length.

## Alternatives considered
- `ktest sel=list` for the kernel's names: a boot even for a host-only name.
- Reading the names from source: parameterized tests and macros defeat it.
- One boot for list and run: same cost as the first.

## Decisions
| Decision | Options | Recommendation | User's prediction | Decided |
|---|---|---|---|---|
| How a test is named | (a) `Suite.Case` on both sides, `//label` for a program; (b) a flag per side | (a) | | (a), 2026-12-24 |

## Testing and verification
`scripts/test_named_tests.py`; runs on the built tree; `./ours test`.

## Open questions
None
