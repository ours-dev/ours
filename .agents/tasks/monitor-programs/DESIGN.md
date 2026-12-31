# monitor-programs: the guest's programs, to run and to sample from the page

**Date**: 2026-12-31
**Status**: Implemented

## Problem
The overview had a panel that ran one of three made-up loads for 5, 10 or 30 seconds. It said nothing of what a program printed, could not take arguments, and did not lead to where the time went. The user found it ugly and asked for a list of the programs there are, each with a profile to run.

## Goals and non-goals
Goals:

- A tab 程序: every program of the image that a person can type at the shell, a row each, with what it does and the arguments it will be given.
- Each row runs the program once, or runs it while the guest's profiler samples, and then says how it went.
- A program that reads a file has one to read.

Non-goals:

- Drivers and services. Started by hand they have no capabilities and end at once.
- A console on the page. What may be typed is a listed program and plain words after it.
- Stopping a program. The shell has no way to end the one in front.

## Design

### The list
`tools/ours/monitor/programs.py`. A `Program` is a binary's name, its default arguments, a sentence on what it does and a group. The page offers those whose ELF is in the image's list (`carried_by`), so a program added to the image needs a line here, and one left out of it goes away by itself.

### A line at the shell
`console.py` owns the conversation: `Console.run(line, patience)` types the line and returns what was said until the shell asks for the next one. Both the runner and the profiler go through it.

- It refuses a line the shell would not take: more than 127 characters or 16 words, which is what `system/app/shell` reads.
- A program that outlasts |patience| is left running, and the console remembers that. Until its prompt has come, the next line is refused, since that prompt would be taken for the answer to it.

### States of the console, for a line typed by the page
| State | run | sample | the program ends | patience is over |
|---|---|---|---|---|
| free | runs | runs under `profile --exec` | - | - |
| ours | refused: the last one is not over | refused, the same | free, with the result | overdue, and the result says so |
| overdue | refused until the prompt comes | refused, the same | free | stays |
| someone else's (`emu console`) | refused: says who else types | refused, the same | - | - |

One line at a time is held by the lock `./ours emu console` takes, as before.

### Something to read
Default arguments name `/vfs/tmp/data`. Before a line with that name, except for the `dd` that writes it, the page looks whether the file is there with `dd in=/vfs/tmp/data out=null bs=1 count=1`, and makes 8 MiB of lines if not. It asks the guest each time and remembers nothing, so it is right after a restart, and a file made larger by hand is kept.

### What comes back
`GET /run`: `{now, can_run, programs, runs}`. `runs` has the last run of each program: when, how long, whether it passed, and the last lines it printed.

`POST /run` with `{program, arguments}` runs. Sampling is `POST /profile/capture` with the line, as on the tab 火焰图. The history of `/profile` says of each capture its `program` and `line`, what the program printed, and its hottest functions with their share of the samples that found something running, so that a row needs no flame graph to show them, and the row links to the whole one.

### Samples enough and none lost
The guest keeps 512 samples a CPU and drops what comes later, so a sampled run with losses shows how the program began. Each `Program` has a period that fits its default arguments. When a line with other arguments loses more than 5%, the program is run once more with the samples as far apart as the loss calls for; the page says so if the second run loses some too, and when fewer than 100 samples found something running.

## Alternatives considered
- **Cards, as before, only more of them**: ten cards of text side by side have to be read one by one; a table is scanned.
- **Running for a number of seconds**: needed when the loads were too short to be seen on a curve. The new ones take their size as an argument.
- **Reading the list from the guest** (`ls /boot/bin`): gives drivers and services too, with no word on what any of them does.

## Decisions
| Decision | Options | Recommendation | User's prediction | Decided |
|---|---|---|---|---|
| Where | a tab of its own / in place of the old panel | a tab | | a tab, and the overview loses the panel, 2026-12-31 |
| The six tools | take `feat/userland-workloads` in / wait for it | take it in | | taken in, 2026-12-31 |

## Testing and verification
`test_monitor_page.py` and `test_monitor.py`: every cell of the table above, the file made and not made, arguments refused. Then each program, run and sampled, on a machine of the built image, with the page beside it.

## Open questions
None
