# monitor-tasks: what is being built and tested, on the monitor's page

**Date**: 2026-12-30
**Status**: Implemented

## Problem
Several sessions build and test at once, and share one build slot and four QEMU slots (`tools/ours/common/host_gate.py`). Nobody can see from outside how many commands wait for a slot, which kinds of tests a command is still going to run, or which it is running. `./ours emu list` shows the QEMUs and nothing else, and a build that waits says so only on its own terminal.

## Goals and non-goals
Goals:

- A tab 任务 on the page of `./ours monitor`: what waits, what runs, which stages of it are done, running and still to come, and the last 20 commands that ended.
- `./ours build`, `test`, `check` and `commit` say what they are doing, in every worktree that has this change.
- A command that is killed leaves nothing that looks alive.

Non-goals:

- Starting, stopping or reordering anything from the page. It is read-only.
- Percentages inside a stage, or logs on the page.
- The page without an emulator: `./ours monitor` still needs one to watch.

## Design

### A job is one command typed
`tools/ours/common/jobs.py`. Its file is `<gate>/jobs/<start>-<pid>.jsonl`, one JSON object a line, only ever appended to:

| Line | Fields beside `at` and `pid` | Says |
|---|---|---|
| first | `command`, `tree` | what was typed, and where |
| plan | `plan: [name...]` | these stages are to come |
| round | `round`, `of`, `plan` | `--repeat`: these stages start over |
| begin | `begin: name`, `id`, `note` | a stage runs |
| end | `end: id`, `ok`, `passed`, `failed` | it is over, and how many tests did which |
| skip | `skip: name`, `why` | it will not run, and why |
| exit | `exit: status` | the command is over |

- **Who writes.** `cli.py` opens the job; its first stage makes the file, so `--help`, a misspelt flag and commands without stages leave none. The file's path is in `OURS_JOB`, and a command run by another (`commit` runs `check` and `test`) appends to that file and makes none of its own. An append of one line is atomic, so nobody takes turns.
- **Who is alive.** The command holds its file locked (`flock`), as an emulator's record is held (`common/records.py`, taken out of `emu/instances.py`). A file nobody holds is over: with an `exit` line it passed or failed, without one it was cut short. Nothing has to be cleaned up.
- **What a commit does not own.** The tools' own unit tests run commands too. Their stage is sealed: what runs inside it is not told of the job.
- **How much is kept.** A new job removes all but the 20 newest that are over.
- A record that cannot be written never fails the command it is about.
- With the gate off (`OURS_GATE=0`, CI) there are no records.

### States of a stage
| From | plan | begin | end | skip | the command ends |
|---|---|---|---|---|---|
| none | pending | running | cannot happen: `end` names the `id` of a `begin` | skipped | - |
| pending | stays, matched by name | running | cannot happen | skipped | not reached |
| running | another one is added | another one is added | passed or failed | another one is added | cut short |
| passed, failed, skipped | another one is added | another one is added | cannot happen | another one is added | stays |

A plan names only what is missing: `commit` plans every stage of the `check` and `test` it is going to run, and their own plans then match those. That is how the page can say what is to come before `test` has started.

A stage begins once it has its slot, so its time is work and not waiting. Between two stages a job that waits is found in the queue by its process.

### The queue
Read from the gate, not from jobs, so commands of worktrees without this change are seen too:

- `host_gate.holders(pool)`: who holds each slot, by looking whether it is locked. A look takes a free slot's lock for a moment; a command that wanted it then gets it at its next try, 0.2 s later.
- A wait for the build slot leaves a locked record in `<gate>/waiting`; a wait for QEMU has one in `<gate>/instances` already. The gate does not serve in order of arrival, so the page gives no places in a line.

### The page
`monitor/tasks.py` puts these together for `GET /tasks` and gives each stage its name in the page's words; the page draws and derives nothing. It works while the emulator does not answer. A slot is matched to a command by the process that took it: a job's processes, or the `holder` an emulator's record names, since the launcher that took the slot has ended by then.

## Alternatives considered
- **One record rewritten at each step**: `commit`, `check` and `test` are three processes, so they would need a lock between them and a rule for whose version wins. Appending needs neither, and a killed writer cannot leave half a record.
- **A record for each process, joined by the reader**: the parts would be over at different times, so the reader would have to keep a dead child's part alive until its parent ends.
- **Reading `ps`**: finds commands of every worktree, but not their stages or what they wait for.
- **Percentages from ninja's output**: `test` captures that output whole, to print only what matters when a build fails.

## Decisions
| Decision | Options | Recommendation | User's prediction | Decided |
|---|---|---|---|---|
| Where to show it | a tab of the monitor / a command `./ours jobs` | a tab | | a read-only tab, 2026-12-30 |

## Testing and verification
`test_jobs.py` (the table above, killed commands, children, the bound on history), `test_host_gate.py`, `test_run.py`, `test_check.py`, `test_commit.py` and `test_cli.py` (which stages each command says), `test_monitor_tasks.py` (the view and `GET /tasks`), then the page beside a real `./ours check` and `./ours test`.

## Open questions
None
