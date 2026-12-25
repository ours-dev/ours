# emu-console: attach to an emulator that runs in the background

**Date**: 2026-12-24
**Status**: Accepted

## Problem
`./ours emu start` boots with stdin at `/dev/null` and the serial line into a
log, so nothing can be typed at it. `--console` is interactive, but it holds the
terminal and the emulator ends with it.

## Goals and non-goals
Attach and detach at will while the emulator keeps running, and see what it
printed before. Not: two clients at once, or attaching to an emulator of
`ktest`, `test`, `--debug` or `--console`.

## Design
- Input: `start` makes a named pipe beside the log and names it in
  `OURS_EMU_CONSOLE`. `emu/qemu.py` puts it on stdin just before it execs QEMU,
  so `-serial mon:stdio` reads it; the programs run before that (grub, mtools)
  still read `/dev/null`. Opened read-write, it has no end of file when a client
  leaves. The emulator's record carries the path as `console`.
- Output: unchanged, into the log. The client shows its last lines, then
  follows it.
- `emu console [NAME]` (`emu/attach.py`): the terminal gives up line editing,
  echo and signals, so Ctrl-C reaches the guest; Ctrl-] detaches. One client at
  a time, by a lock beside the pipe. It ends when the emulator does.

| The named emulator | `emu console` |
|---|---|
| does not exist | refuses |
| waits for a QEMU slot | refuses |
| runs without a console | refuses |
| runs, a client attached | refuses |
| runs, free | attaches |

## Alternatives considered
- Serial on a UNIX socket with QEMU's `logfile=`: other arguments for QEMU, a
  socket path that can pass macOS's 104 bytes under `$TMPDIR`, and logging with
  no client attached would rest on QEMU behaviour not checked. The pipe changes
  nothing QEMU is told.
- A relay process holding QEMU's standard streams: one more process whose death
  takes the console with it.

## Decisions
| Decision | Options | Recommendation | User's prediction | Decided |
|---|---|---|---|---|
| Reaching a background emulator | (a) a `console` command; (b) `--console` only | (a) | | (a), 2026-12-24 |

## Testing and verification
`tests/test_emu.py` against a stand-in that echoes what it reads; then a real
boot: attach, run a command at the shell, detach, stop.

## Open questions
None
