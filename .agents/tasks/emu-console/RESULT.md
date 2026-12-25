# emu-console: `./ours emu console` types at a background emulator

**Date**: 2026-12-24

## Delivered
`./ours emu console [NAME]` (`tools/ours/emu/attach.py`): attach, type, detach
with Ctrl-], attach again, while the emulator runs. `emu start` gives every
background emulator a named pipe as its input and prints the command that
attaches.

## Verification
- `tests/test_emu.py`, 16 cases against a stand-in, three runs in a row. The
  new ones failed before the change.
- Real boots, driven through a pseudo-terminal: on rel the user shell answered
  `help` and `echo`, Ctrl-A c reached the QEMU monitor and back, a second
  attach after detaching worked, and Ctrl-A x ended both emulator and client;
  on dbg the kernel shell ran `ktest`. The terminal's settings were as before.
- Not tried: a person at a real terminal window.

## Deviations from the design
None

## Found along the way
None

## Not done
- Attaching to an emulator of `ktest`, `test`, `--debug` or `--console`.
