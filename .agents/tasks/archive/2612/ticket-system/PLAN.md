# ticket-system: build `./ours ticket` in eight test-first steps

**Date**: 2026-12-25
**Status**: Implemented

## Request

A ticket system as `docs/design/261225/ticket-system.md` describes it: a number per problem that only
grows, a summary, module, severity, deadline, owner, worktree, branch, the times
taken and finished, and a readable record of progress.

In scope: the command, its tests, and the rules that tell agents to use it. Out
of scope: more than one machine, GitHub Issues, waking agents, and opening any
real ticket. A number is permanent, so the first real `new`, which creates the
`tickets` branch, waits for the user.

Tickets are visible to every worktree at once, but only a branch that contains
the command can write them. The other worktrees get it when they take the
baseline.

## Decisions

The nine design decisions are settled in the design. These four came up while
planning.

| Decision | Options | Recommendation | User's prediction | Decided |
|---|---|---|---|---|
| P1 Where the work happens | a `feat/ticket-system` worktree; on the baseline | own worktree | - | own worktree, 2026-12-25 |
| P2 How the `worktree` field is written | under `~`; absolute; directory name | under `~`, so a pushed branch carries no user name | - | under `~`, 2026-12-25 |
| P3 How `--from` names an item whose number is missing or used twice | by the start of its title; renumber the items first | by title; 1 of 241 items has no number and `260903/mm.md` has two items 10 | - | by title, 2026-12-25 |
| P4 Which commits show a reopened ticket as landed | those authored after the last reopen; only the recorded hash | after the last reopen, or the first fix would count again | - | after the last reopen, 2026-12-25 |

## Steps

The commands, for reference. Every command that writes takes
`--agent agents/<tool>/<session>` or reads `OURS_AGENT`.

```text
./ours ticket new --title T --module M --severity S [--detail FILE]
./ours ticket new --from docs/repairs/<date>/<module>.md#<n or title>
./ours ticket list [--all]
./ours ticket show T-0001
./ours ticket claim | release T-0001
./ours ticket note | block | unblock T-0001 "text"
./ours ticket done T-0001 --commit HASH
./ours ticket wontfix T-0001 --reason "text"
./ours ticket reopen T-0001 --reason "text"
./ours ticket due T-0001 2027-01-10 --reason "text"
```

1. **Land these documents.** Make the worktree (P1), move `DESIGN.md` and
   `PLAN.md` into it and commit them there: another session was committing in the
   shared baseline checkout.
   - Check: `./ours check`.
   - Commit: `docs(tasks): ticket system design and plan`.

2. **The record.** `model.py`: a ticket, parsed from and written to its file.
   First, because everything else passes it around.
   - Failing test: the example in the design reads and writes back unchanged; a
     missing field and an unknown severity are refused.
   - Commit: `feat(tools): ticket record format`.

3. **Transitions and marks.** `model.py`: apply a command to a ticket, or refuse
   with the reason; `overdue` and `lapsed` from an injected time.
   - Failing test: every command in every state, as owner and as another agent,
     live and lapsed. Boundaries: not overdue on the due day; lapsed at 48 hours;
     a claim taken after the deadline lapses only by the 48 hours. `due` works on
     open, claimed and blocked tickets.
   - Commit: `feat(tools): ticket transitions and deadlines`.

4. **The store.** `store.py`: read the `tickets` branch, apply a function to its
   files, commit, compare-and-swap, retry. Retries are bounded with a random
   pause.
   - Failing test, in a temporary repository with two worktrees: 60 concurrent
     writers get 60 numbers; neither worktree's status changes; a stale lock file
     ends in an error naming it; a checked-out `tickets` is refused.
   - Commit: `feat(tools): ticket branch store`.

5. **The command.** `new`, `list`, `show` and every change but `done`;
   `BOARD.md`; the `./ours` forward. `list` puts overdue tickets first and
   blocked ones under "waiting on you".
   - Failing test: the commands run end to end in a temporary repository; two
     processes claim one ticket and one is refused, naming the other. The
     existing test that help lists every command still passes.
   - Commit: `feat(tools): ./ours ticket`.

6. **Done and landed.** `done` requires a commit with `Ticket: T-NNNN`; `list`
   says whether the newest `baseline/*` has one (P4).
   - Failing test: a commit without the line is refused; a cherry-picked fix
     counts; a fix from before a reopen does not; `T-0001` does not match
     `T-00010`.
   - Commit: `feat(tools): record a ticket's fix and whether it landed`.

7. **Import.** `new --from` (P3). The command does not edit `docs/repairs/`.
   - Failing test: the same item twice is refused, also when concurrent; a
     doubled number asks for the title; an item with no severity needs
     `--severity`.
   - Commit: `feat(tools): open a ticket from a repair item`.

8. **The rules.** Last, so that no document names a command that is not there.
   `AGENTS.md` gets:

   ```text
   ## Tickets

   Before starting on a problem, run `./ours ticket list`, and claim it
   before changing code. A problem you find and do not fix gets
   `./ours ticket new`. The fixing commit carries `Ticket: T-NNNN`; then
   run `done`. Only the user decides `wontfix` or moves a deadline.
   ```

   `docs/repairs/` is marked as only draining, and the places that send new
   problems there send them to tickets.
   - Check: `./ours check`; `git grep docs/repairs` finds no instruction to add
     an item.
   - Commit: `docs(agents): problems are tracked as tickets`.

Closing the task then writes `RESULT.md`, moves the design to
`docs/design/261225/ticket-system.md` and archives this directory.

## Files

- `tools/ours/ticket/__init__.py` — new: the package.
- `tools/ours/ticket/run.py` — new: arguments and printing; a command module is a
  file, not a package, to the layout test.
- `tools/ours/ticket/model.py` — new: record, transitions, marks.
- `tools/ours/ticket/store.py` — new: the branch and compare-and-swap.
- `tools/ours/tests/test_ticket.py` — new.
- `tools/ours/cli.py` — forward `ticket`.
- `AGENTS.md`, `.agents/TOOLS.md` — the rule and the catalogue entry.
- `docs/repairs/README.md`, `docs/repairs/TEMPLATE.md` — draining only.
- `.agents/tasks/TEMPLATE.md` — "Found along the way" opens tickets.
- `.agents/skills/kernel-design/SKILL.md` and `references/boot.md`,
  `.agents/skills/language/cpp-code-review/SKILL.md`,
  `.agents/skills/variant-analysis/SKILL.md` — the same.

## Test plan

```bash
python3 -m unittest discover -s tools/ours/tests -p 'test_ticket.py'
```

Expected: `OK`. `./ours commit` runs every tool test for these files; no build or
boot is needed, as no built file changes. After step 5, `new`, `list` and `claim`
are run by hand in a scratch clone and their output shown.

Not testable: whether agents follow the rule in `AGENTS.md`.
