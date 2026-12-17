# condense-comments: cut every non-test C++ comment down to a short description of the thing it sits on

**Date**: 2026-12-17
**Status**: Proposed

## Request

Shrink the comments in all non-test C++ (`kernel/`, `system/`, `benches/`, `examples/`, `tools/`; `vendor/` and `prebuilt/` are third-party and stay as they are). Keep what describes the commented object: what it is, what it does, where its contract ends. Remove what an agent reads for nothing: narration of the next statement, how another system does it, history of how the code got here, and wording that talks an agent out of a direction ("very hard", "almost impossible", "not worth"). The goal is a smaller input for agents and no comment that steers them away from work that can be done. Comments are shortened, not blanket-deleted. SPDX, `NOLINT*`, `clang-format` directives and `TODO`/`FIXME` stay as written.

## Decisions

| Decision | Options | Recommendation | User's prediction | Decided |
|---|---|---|---|---|
| Granularity | One line per declaration; one per file; keep only what describes the object | Describe the object: what it is plus its contract, usually one to three lines | None | 2026-12-17: not a mass delete; shorten, keep the useful description of the object |
| Execution | In this session, module by module; parallel workflow | In this session | None | 2026-12-17: in this session, one commit per module |
| Files with uncommitted edits from other sessions | Skip; edit and leave uncommitted | Skip, list them in STATUS.md | None | 2026-12-17: skip |

## Steps

1. Pilot on `kernel/commands` and `kernel/top`; stop for the user to judge the style.
2. One module per step after that, each its own commit: `kernel/include`, `kernel/kernel`, `kernel/mm`, `kernel/object`, `kernel/arch`, `kernel/phys`, `kernel/platform`, `kernel/driver`, `kernel/lib`, `system/public`, `system/lib`, `system/service`, `system/driver`, `system/app`, `benches`, `examples`, `tools`.
3. Come back to the files that were skipped for uncommitted edits once their owners have committed.

Each step is verified by a token-level check that the code is unchanged (comments stripped, whitespace collapsed, before against after), then the formatter hook and the pre-commit hook.

## Files

Every non-test C/C++ file under the trees above; the list of those skipped is in STATUS.md.

## Test plan

- The token-level check passes for every changed file: nothing but comments differs.
- `scripts/verify_production_comments.py` stays clean.
- `verify` (build, both images boot) at module checkpoints; a comment-only change cannot change what boots, so the token check is the proof and the boot is the confirmation.
