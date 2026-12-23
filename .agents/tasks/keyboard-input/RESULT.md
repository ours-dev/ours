# keyboard-input: the PS/2 keyboard feeds programs and the shell

**Date**: 2026-12-22

## Delivered

Not committed.

- `ours.input.Keyboard` (`system/lib/protocols/include/prot/input.hpp`): one two-way method, `Read`,
  answered with every key kept since the last one and whether any were lost. Client calls
  `prot::input::connect()`, `send_read()`, `take_reply()`.
- `pc-ps2` serves it (`keyboard_server.{hpp,cpp}`). The server no longer touches the hardware: the
  interrupt line, the controller and the decoder are `Keyboard` in `pc_ps2.cpp`. The decoder tracks
  Control.
- `loop::Loop::watch_interrupts()`.
- The shell takes keys and serial bytes (`shell_input.{hpp,cpp}`); dev's root routes the protocol.
- `boot_check.py` types `echo ps2  OK` on the emulated keyboard and requires its output.

## Verification

- `boot_check.py`: dbg 48 passed 5 skipped; rel 46 passed 8 skipped, 8/8 required; host tests 201
  passed; `ktest` 174 passed, 0 failed, 40 skipped.
- New host tests: every cell of the state table (`system/driver/pc-ps2/test`), the bytes of `Read`
  and both reply forms.
- clang-tidy: nothing on the changed sources; only the trailing-return-type note on `TEST` bodies.
- Not verified on target: keys lost to a busy shell, a second reader, a driver that dies while the
  shell reads, a real keyboard. The by-hand checks of the first version (`Watch`) were not repeated.

## Deviations from the design

A reply that fails on a key press closes the connection at its next message rather than at once; the
design now says so. No test fills a channel, since the fake kernel has no queue limit.

## Found along the way

A rel boot lost the first key typed: the shell said the keyboard was ready as soon as it had sent
its first `Read`, before the driver had taken it. The driver now answers that `Read` at once and the
shell waits for the answer.

`PiPropagate.TheOwnerRunningOnAnotherCpuIsPlacedAgain` and `Idle.CountersMakeSenseOnAQuietMachine`
failed in one `ktest all` run on the first version and passed since; not investigated.

## Not done

Key releases, Caps Lock, keypad digits, arrows in the shell, the shell saying keys were lost, more
than one reader, screen output, USB, hot-plug.
