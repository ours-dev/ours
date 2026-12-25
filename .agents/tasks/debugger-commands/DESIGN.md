# debugger-commands: kernel commands that fail loudly, then one command to use them

**Date**: 2026-12-24
**Status**: Accepted

## Problem
An agent should read kernel state with the repository's own tools, not by
reading logs or writing scripts. The tools did not allow it: `./ours debug`
only boots halted, and of the commands in `emu/lldb_ours.py`, `nodes` failed,
`cpus` printed `?`, and `kthread` showed a made-up `curr_cpu 0` with a false
alarm. Nothing ran them, so kernel renames broke them unnoticed.

## Goals and non-goals
1. Repair `cpus`, `kthread` and `nodes`, and have the test run fail when a
   command cannot read what it asks for.
2. Then one command: boot, attach, load the commands, stop at a breakpoint,
   run them, shut down.

Not: new kernel commands, or changes to the kernel.

## Design
- `test/debugger.py` boots the dbg image with the gdbstub open, waits for the
  boot's end, and has lldb run `test/debugger_probe.py`, which runs every
  command and writes their output as JSON. It runs in `./ours test` after the
  kernel tests.
- Judged: no command fails, no `?`, no `!!`; and each shows what the machine
  has: a whole `cpus` row per vCPU lldb sees, a zone with memory, each CPU's
  idle thread placed on it, `CURRENT_CPUNUM` equal to the CPU asked for.
- In the commands a field that cannot be read prints `?`, never zero.

Step 2, the one command: `./ours debug --break PLACE --run COMMAND`
(`--timeout`, default 60 s).
- `emu/gdb_session.py` boots held at the reset vector on a free port and
  `emu/lldb_probe.py` attaches and runs from stop to stop. The check above is
  the same session with two stops, one of them a breakpoint.
- It stops at the first breakpoint hit, or at the end of the boot when none is
  asked for; one not hit 10 s after the boot ends is reported as never hit,
  with every CPU's backtrace.
- Without the flags `./ours debug` is what it was: the VS Code task and the
  attach line depend on it.

Step 3, `--type LINE`: one line for the kernel shell, dbg only.
- The first stop is the end of the boot; the line's stop follows, so its
  breakpoints do not catch the boot.
- The process that owns QEMU's console types (`test/console.py`, as the kernel
  tests do). The probe asks for the line in a file once the breakpoints are in,
  and is told in another when the line has finished: a kernel test's summary, a
  prompt, or the end of a panic's report.

Step 4, the failure names the command (`test/hint.py`): under a failed kernel
test, a breakpoint at the failed check's line, or `vpanic` in the test that was
running; under a panicked boot, `vpanic`. Nothing under a hang: the lockup
report is its diagnosis. A rule to use the debugger would have to be
remembered; the line is in front of whoever reads the failure.

## Alternatives considered
- A unit test against recorded debugger output: it would keep passing after
  the rename it exists to catch.
- Reusing the dbg boot of the run: it is killed as soon as its verdict is in,
  and keeping it would put the debugger into the boot's state machine.

## Decisions
| Decision | Options | Recommendation | User's prediction | Decided |
|---|---|---|---|---|
| Order | (a) repair, then one command; (b) the command first | (a) | | (a), 2026-12-24 |

- A new command beside `debug`: two names for one thing to remember.
- Waiting on the debugger's events inside lldb: the batch driver takes them, so
  the script never sees them; `continue` itself is the wait.

## Testing and verification
The check itself, seen failing on the unrepaired commands; unit tests of the
judgement (`tests/test_debugger.py`) and of the flags
(`tests/test_debug_once.py`); every field of one thread and one run
queue compared with lldb's own `p`.

## Open questions
None
