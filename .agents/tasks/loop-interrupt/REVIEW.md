# loop-interrupt: review of who owns what on the interrupt path

**Date**: 2026-12-23

## Scope and method

`loop::Loop`'s interrupt path (`system/lib/loop`), its one user (`system/driver/pc-ps2`), the kernel
object behind it (`kernel/object/interrupt_dispatcher.cpp`) and `server::ProtocolServer`, at commit
`e01d9cd92`. Authorities: `kernel-design`, `cpp-code-review`, `modern-cpp-development`. All findings
come from reading the code; H1's silent drop is also pinned by the test
`RunDropsAnInterruptNobodyWatches`. Nothing was run on a target for this review.

Zircon's `async::Irq` was checked only through search results (`Begin()` binds, the destructor
unbinds, asynchronous users ack explicitly); its source could not be fetched.

The earlier finding M5 (`.agents/tasks/keyboard-input/REVIEW.md`) and its fix `e01d9cd92` are the
reviewer's own. They read the problem as "a return value nobody reads" and removed the value. That
left H1 to H3 in place and added a rule, one handler per Loop, that only encodes H3.

## What is done well

- `system/lib/loop/include/loop/loop.hpp:65`: a Waiter answers what should happen next and the Loop
  does it. This rule is clear, and the fix below only extends it.
- `system/lib/loop/src/loop.cpp:67`: a key carries a generation, so a packet for a slot's earlier
  life reaches nobody.
- `system/driver/pc-ps2/keyboard_server.hpp`: the server never touches the hardware. Keys come in
  through `deliver()` alone.

## High severity

### H1. One fact is stated twice, joined by a key nothing checks

`system/driver/pc-ps2/pc_ps2.cpp:294` and `:313`. "This line's interrupts go to the keyboard" is
`interrupt_bind(line, port, KEYBOARD_KEY)` plus `watch_interrupts(KEYBOARD_KEY, ...)`. If the keys
differ, `Loop::run()` drops the packet (`loop.cpp:168`), nobody acks, and the keyboard is dead with
no message. Without the bind no packet comes at all. The caller also has to keep using the port it has given to the
Loop, which closes it. No single object owns the binding.

### H2. The Loop re-arms a wait, and the handler re-arms an interrupt

`system/driver/pc-ps2/pc_ps2.cpp:219`. For a channel, a Waiter never arms; it answers `Rearm` and
the Loop calls `object_wait_async`. For an interrupt, the handler calls `interrupt_ack` itself,
keeps the handle for nothing else (`:227`), and invents its own policy for failure. A forgotten ack
stops the device silently. One class, two opposite rules.

### H3. An interrupt is not something the Loop holds

`system/lib/loop/src/loop.cpp:114`. It has no `Key`, cannot be suspended or closed, nobody closes
its handle, and there is one per Loop. Phase P3 of `.agents/tasks/interrupt-system/DESIGN.md:267`
is for "a device that needs several vectors", which this cannot serve.

The fix for all three is in `DESIGN.md` beside this file: an interrupt becomes a slot, added with
`add_interrupt(handle, waiter)`.

## Medium severity

### M1. `main()` knows the device's bring-up order

`system/driver/pc-ps2/pc_ps2.cpp:286`-`:332`. Bind, watch, then drain the bytes that arrived before
anyone held the line. The order belongs to `Keyboard`; `read_keys()` is public only for that last
call. The design moves it into `Keyboard::start()`.

### M2. KeyboardServer keeps its own connection table

`system/driver/pc-ps2/keyboard_server.cpp`. Its `Client`, free marker, `connect()` and message pump
repeat `server::ProtocolServer` (`system/lib/server/include/server/server.hpp`). The base cannot be
used because it tells the derived server nothing when a client goes (`serve_client()` calls
`release()` alone), and the keyboard has to give up its holder then. Add that notification to the
base, then move the keyboard onto it. This is a change of its own, after H1 to H3.

## Minor and style

- A question for the user, not a finding: `take_line()` (`pc_ps2.cpp:157`) checks in the production
  driver that closing a holder's handle frees the line. The file comment says it is deliberate;
  `shell_tests.cpp` checks the same on another line.

## Teaching opportunities

### T1. Why the ack comes after the device is read

A level-triggered line is masked from delivery to ack (`<ours/interrupt.hpp>`, InterruptOptions).
Acking before the device is drained unmasks a line that is still asserted, and it fires again at
once. An edge line is not masked: an edge between the last read and the ack is remembered, and
`ack()` sends the next packet immediately (`interrupt_dispatcher.cpp:447`). The invariant is "every
byte is followed by a packet"; it holds because the kernel serialises the handler and `ack()` under
the object's spin lock.

## Suggested follow-up order

1. H1 to H3 with M1, as one change (`DESIGN.md`).
2. M2.
3. The `take_line()` question.
