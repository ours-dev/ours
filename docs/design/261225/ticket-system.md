# ticket-system: numbered, claimable problem tickets shared by all worktrees

**Date**: 2026-12-25
**Status**: Implemented

## Problem

`docs/repairs/` records what is broken, but not who is on it, since when, in
which worktree, or by when it must be done. It is a file in the code tree, so
every branch has its own copy: an agent cannot see that another one has taken an
item. This repository had 36 worktrees on 2026-12-25, used by several agent
tools.

The user's requirement: every problem gets a number that only grows and is never
reused, a summary, a module, a severity, a deadline, an owner, the worktree and
branch of the fix, and the times it was taken and finished, so that a later
developer can read how far it got.

## Goals and non-goals

Goals:

- Numbers unique across all worktrees of this repository, with no upper limit.
- A claim visible to every worktree at once; two agents cannot both take a
  ticket.
- The history of each ticket readable without any tool.
- No server, no daemon, no new dependency.

Non-goals:

- Numbers unique across machines. Two clones that both open tickets will clash.
- Authentication. The owner field is what the agent says it is.
- Waking agents up. A deadline marks a ticket; it starts nothing.
- Syncing with GitHub Issues, or importing all of `docs/repairs/` at once.

## Design

### Where tickets live

A branch `tickets` that shares no history with the code. Nobody checks it out;
`./ours ticket` reads and writes it through git's object commands. All worktrees
share one `.git`, so a write is visible to all of them at once.

```text
tickets
├── BOARD.md     one row per ticket, rewritten on every change
├── NEXT         the next number to hand out
└── T/0001.md    one file per ticket, never deleted
```

### One ticket

```text
id: T-0001
title: nvme driver reads never-written blocks of a fresh disk as BadState
module: driver/nvme
severity: High
state: claimed
opened: 2026-12-25T14:00:00+08:00
due: 2026-12-28
owner: agents/claude/fadcc1d8
worktree: ~/ours/.worktrees/fix-nvme-dealloc
branch: fix/T-0001
claimed: 2026-12-25T14:02:00+08:00
closed: -
commit: -
source: docs/repairs/261107/nvme-deallocated-reads.md#1. The nvme driver reads a fresh image's deallocated blocks as BadState

## Detail

Symptom, Cause, Change, Reference, Acceptance, as in docs/repairs/TEMPLATE.md.

## Log

- 2026-12-25T14:00:00+08:00 agents/claude/fadcc1d8 opened
- 2026-12-25T14:02:00+08:00 agents/claude/fadcc1d8 claimed: fix/T-0001 in ~/ours/.worktrees/fix-nvme-dealloc
```

`severity` is High, Medium or Low, with the meanings in
`docs/repairs/TEMPLATE.md`. `owner` is `agents/<tool>/<session>`, given by
`--agent` or the `OURS_AGENT` variable. `worktree` and `branch` are read from
where the command runs; a detached HEAD cannot claim. `worktree` is written from
`~` when it is under the home directory, so a pushed `tickets` branch carries no
user name.

### States, as a caller sees them

```text
          claim                done
 open ───────────> claimed ───────────> done
  ^  <───────────    │                   │
  │      release     │ block             │
  │                  v                   │
  │     unblock    blocked               │
  ├──────────────────┘                   │
  └──────────────── reopen ──────────────┘
 open, claimed, blocked ── wontfix ──> wontfix ── reopen ──> open
```

| Command | open | claimed | blocked | done, wontfix |
|---|---|---|---|---|
| `claim` | takes it | refused, unless the claim has lapsed | refused | refused |
| `note` | refused | owner only; renews the claim | anyone | refused |
| `release` | refused | owner; anyone once lapsed | refused | refused |
| `block` | refused | owner; clears the owner | refused | refused |
| `unblock` | refused | refused | anyone; records the answer | refused |
| `done` | refused | owner only | refused | refused |
| `landed` | says so | a git hook, whoever holds it | unchanged | unchanged |
| `wontfix` | with a reason | with a reason | with a reason | refused |
| `reopen` | refused | refused | refused | new deadline, same number |

`failed-again` is a log line `./ours ticket nightly` writes on a ticket in any
state but `done` and `wontfix`; it needs no claim and renews none.

`new`, `list`, `show` and `due` (move a deadline, with a reason) complete the
command set. A refusal exits non-zero and says who holds the ticket and why.

### Deadline and lapse

The deadline is set when the ticket is opened: High 3 days, Medium 14, Low 60.

Two marks are computed when a ticket is read and are never stored:

- **overdue**: the deadline has passed and the state is not done or wontfix.
- **lapsed**: claimed, and either nothing has been logged by the owner for 48
  hours, or the deadline passed while this claim was held.

The second half of the lapse rule counts once. A claim taken after the deadline
lapses only by the 48 hours; otherwise an overdue ticket could be taken from its
new owner the moment they took it.

A lapsed claim changes nothing by itself. The owner can still `note` or `done`
until another agent claims the ticket.

### Writing: how two agents cannot collide

Every change is one commit on `tickets`, written like this:

1. Read the tip of `tickets`.
2. Apply the command to that tree, checking its preconditions there.
3. Commit the new tree, using a temporary index, so no worktree's index or files
   are touched.
4. `git update-ref refs/heads/tickets <new> <old>`, which succeeds only if the
   branch still points at `<old>`.
5. If it fails, start again from 1, preconditions included.

```text
agent A: read c1 ── build c2 ── update-ref c1→c2  ok
agent B: read c1 ── build c3 ──────── update-ref c1→c3  refused
                                      read c2, check again, build c3' ── ok
```

So two `claim`s of one ticket end with one success and one refusal, and two
`new`s get two numbers. Retries are bounded; when they run out the command fails
and names the lock file a killed process may have left. The command also refuses
to write while any worktree has `tickets` checked out, since that worktree would
fall behind and a commit there could undo tickets.

### Finishing, and whether the fix has landed

`done --commit <hash>` requires a commit whose message has the line
`Ticket: T-0001`. `list` shows whether the newest `baseline/*` branch has a
commit with that line. Searching for the line, not the hash, survives a rebase or
a cherry-pick. A reopened ticket counts only commits authored after its last
`reopen`, and `done` refuses an earlier one, so the first fix does not count
again.

### A landed fix closes its ticket

`./ours ticket landed` closes, as `agents/git/landed`, every claimed ticket whose
fix is on the newest local `baseline/*` branch. What counts as a fix is what
`list` counts. The ticket keeps its owner, worktree and branch, and its log
names the commit and the baseline. An open ticket with a fix there is only
printed; a blocked or closed one is not touched. Running it again changes
nothing.

Two git hooks run it when HEAD is a baseline branch:

| What happens on the baseline | Hook git runs |
|---|---|
| fast-forward merge, merge commit, `git pull` that merges | `post-merge` |
| conflicted merge finished by `git commit` or `git merge --continue` | `post-commit` |
| direct commit, amend, cherry-pick, revert | `post-commit` |
| `git pull --rebase`, `git rebase` | `post-commit`, with HEAD detached: not seen |
| `git update-ref`, `git branch -f`, a push or fetch into the branch | none |

The command reads the whole branch, not the commit the hook ran for, so the next
commit or merge on the baseline catches up on the last two rows, and on a write
that failed. A hook cannot fail the git command: it prints the error and
succeeds. It gives up on a locked `tickets` branch after 10 tries.

A worktree whose branch has no such hook is unaffected. Its merges into the
baseline are caught up like the last two rows.

The line `Ticket: T-NNNN` therefore says that the commit completes the fix. A
partial fix that carries it closes the ticket, and a ticket claimed for what is
left closes again at the next hook. `reopen` ends that: only a commit written
after it counts.

### Failures of the nightly CI run

`./ours ticket nightly` reads the failed scheduled runs with `gh` and records
each failing kernel test under its name: on the ticket that names it, or on a
new one. A `done` ticket is reopened only if the run's commit had its fix, and
a `wontfix` one is left alone. It runs on a developer's machine, from a
SessionStart hook, because the `tickets` branch is not on `origin`; so a
failure is recorded when somebody next starts a session, not when it happens.

### Relation to `docs/repairs/`

New problems are opened as tickets, and `docs/repairs/` only drains. An old item
becomes a ticket when someone takes it:
`new --from docs/repairs/<date>/<module>.md#<n>`. `<n>` is the item number, or
the start of its title when the number is missing or used twice. `source`
records the file and the whole heading. The command refuses an item that already
has a ticket, matching by file and title, so two agents cannot import one item
and renumbering a file does not matter. The commit that fixes it deletes the item
from `docs/repairs/`. About 53 of the 241 items state no severity; `--severity`
supplies it.

### Code

| File | Holds |
|---|---|
| `tools/ours/ticket/store.py` | the branch and the compare-and-swap loop |
| `tools/ours/ticket/model.py` | the record, the transitions, the marks |
| `tools/ours/ticket/run.py` | arguments and printing |
| `tools/ours/ticket/repairs.py` | reading an item of `docs/repairs/` |
| `tools/ours/ticket/nightly.py` | the nightly runs' failures, as tickets |
| `tools/ours/ticket/landed.py` | closing the tickets whose fix has landed |
| `.githooks/post-commit`, `.githooks/post-merge` | run `./ours ticket landed` on a baseline |
| `tools/ours/cli.py` | forwards `./ours ticket` |
| `AGENTS.md` | run `./ours ticket list` before starting; open and close |

`store.py` knows nothing of tickets. `model.py` takes the current time as an
argument and runs no git.

## Alternatives considered

- **Files in the code tree** (`docs/tickets/`). Readable in place, but each
  branch hands out its own numbers and a claim is invisible until merged.
- **GitHub Issues.** Numbers and history come free. An assignee is a GitHub
  account, not an agent session; deadlines live in Projects or milestones; it
  needs the network and publishes the text.
- **A file in the shared `.git` directory under a lock.** Unique and simple, but
  it has no history and cannot be pushed or browsed.
- **A ref outside `refs/heads/`.** It cannot be checked out by accident, but it
  is not fetched, pushed or shown by default.
- **A stored overdue or lapsed state.** Something would have to run on a clock to
  write it.
- **The highest number plus one, with no `NEXT` file.** Deleting the last file by
  hand would hand its number out again.

## Decisions

| Decision | Options | Recommendation | User's prediction | Decided |
|---|---|---|---|---|
| D1 Where tickets live | `tickets` branch; code tree; GitHub Issues | `tickets` branch | - | `tickets` branch, 2026-12-25 |
| D2 Owner format | `agents/<name>`; `agents/<tool>/<session>` | tool and session | - | tool and session, 2026-12-25 |
| D3 Days to deadline, High/Medium/Low | 3/14/60; other | 3/14/60 | - | 3/14/60, 2026-12-25 |
| D4 When a claim lapses | 48 h idle or deadline once; idle only; never, only warn | 48 h idle or deadline once | - | 48 h idle or deadline once, 2026-12-25 |
| D5 A `blocked` state for waiting on the user | add it; leave it out | add it | - | add it, 2026-12-25 |
| D6 Deadline while blocked | keeps running; pauses | keeps running, listed apart as waiting on you | - | keeps running, 2026-12-25 |
| D7 The 241 old items | import when taken; import all | when taken | - | when taken, 2026-12-25 |
| D8 Where new problems go | tickets only; both | tickets only | - | tickets only, 2026-12-25 |
| D9 `wontfix` and `due` | the user's say only; any agent | the user's say only, by rule | - | the user's say only, 2026-12-25 |

## Testing and verification

Python tests in `tools/ours/tests/test_ticket.py`, written before the code:

- every cell of the state table, with an injected clock for overdue and lapsed;
- a record written and read back unchanged;
- in a temporary repository with two worktrees: concurrent `new`s get distinct
  numbers; concurrent `claim`s of one ticket give one success; concurrent
  imports of one source give one ticket; neither worktree's status changes.

`tools/ours/tests/test_landed.py` runs the real hooks under real git in a
temporary repository, one test for each way a commit reaches the baseline.

Then `./ours check`. Whether agents obey the rule in `AGENTS.md` cannot be
tested.

A throwaway prototype of steps 1 to 5 was run on 2026-12-25 with git 2.54.0:
60 allocations by 8 processes across two worktrees gave the numbers 1 to 60 with
no duplicate, after 392 lost races were retried, and both worktrees stayed clean.

## Open questions

- Whether each agent tool exposes a session id the command could read by itself.
  Not checked; until then the agent passes it.
- How two machines would share numbers. Out of scope here. Pushing `tickets` to
  `origin` publishes the ticket text and waits for the user's say.
