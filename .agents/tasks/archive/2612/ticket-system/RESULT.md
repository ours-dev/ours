# ticket-system: `./ours ticket` is on the baseline

**Date**: 2026-12-25

## Delivered

Built on `feat/ticket-system` from `6da6fe1d1`, and merged into
`baseline/20260824` as `68973e7ed`. The design is
`docs/design/261225/ticket-system.md`.

| Commit | What |
|---|---|
| `f10f7987d` | design and plan |
| `2289d3c22` | record format |
| `0577942e6` | transitions and deadlines |
| `3f680d357` | the `tickets` branch store |
| `5450b4f8d` | `./ours ticket` |
| `1eef6e6b8` | `done`, and whether the fix has landed |
| `40364c7d5` | `new --from` a repair item |
| `b1c48d48a` | the rules for agents |
| `f47989986` | two faults found on review |
| `ba7219742` | a ticket change needs no boot |

## Verification

- `test_ticket.py`, 53 tests: every command in every state, the 48 hour and
  deadline boundaries, 40 concurrent writers in two worktrees, two processes
  claiming one ticket and two importing one item.
- All tool tests: 554, OK, 2 skipped. At the last commit the host tests passed
  (211) and both images booted.
- By hand in a scratch repository: `new`, `claim`, a refused `block`, `list`,
  `show` and `BOARD.md`.
- All 241 items of `docs/repairs/` can be named by number or title; 53 state no
  severity and need `--severity`.
- Before merging back, `baseline/20260824` at `3865bae80` was merged into the
  branch without conflicts and the result verified: 554 tool tests, 213 host
  tests and both boots passed. `68973e7ed` has that tree unchanged.

Not verified: whether agents follow the rule in `AGENTS.md`; the tests on the CI
runner.

## Deviations from the design

- The worktree was made before the first commit: another session had
  uncommitted changes in the shared checkout.
- Arguments and printing are in `run.py`, not `__init__.py`, because the layout
  test names a command module by its file. Reading repair items has its own
  file, `repairs.py`.
- An imported item is recognised by file and title, not the whole heading, so
  renumbering a file cannot get one item two tickets.
- `done` also refuses a commit written before the last `reopen`; P4 spoke only
  of `list`.
- Also refused: a title or module of `-`, a `NEXT` that points at a ticket
  already there, and any command outside a repository.
- The concurrency test uses 40 writers, not the plan's 60.
- The section in `AGENTS.md` says two things the plan's text did not: how an
  agent is named, and that an old item becomes a ticket when taken.
- The plan expected no boots. `./ours commit` booted for the code commits,
  until `ba7219742` listed `tools/ours/ticket/` as tools only.

## Found along the way

`.agents/tasks/TEMPLATE.md` lists other `**Status**` values for DESIGN and PLAN
than `tools/ours/check/docs.py` accepts: the lint refused `In Progress`. Not
fixed, and no ticket yet, since the first one waits for the user.

## Not done

- No ticket has been opened in this repository. The first `new` creates the
  `tickets` branch and a number is permanent, so it waits for the user.
- Other worktrees get the command and the rule when they take the baseline.
- `tickets` is not pushed to `origin`.
- Numbers are unique in one clone only.
