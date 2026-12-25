# keyboard-input: review of the class design

**Date**: 2026-12-22

## Scope and method

The classes of commit `0e259b1c8`: `pc_ps2::KeyboardServer`, the `Keyboard` class in `pc_ps2.cpp`,
`shell::Input`, `prot::input`'s client calls and `loop::Loop::watch_interrupts()`, looked at for
class design. Authorities: `modern-cpp-development`, `kernel-design`. Every finding is judgement
from reading the code; only H1 was later reproduced. clang-tidy had already run on these sources with no
finding on the changed lines.

## What is done well

- `KeyboardServer` touches no hardware (`system/driver/pc-ps2/keyboard_server.hpp:27`), so its whole
  state table runs on the host.
- No class allocates: the clients and the kept keys are sized members.

## High severity

### H1. A failed `send_read` leaves the keyboard silently dead

`system/app/shell/shell_input.cpp:223`. The status is dropped on the assumption that a gone driver
shows as `PeerClosed` on the wait. Any other failure (`OutOfMem`) sends no `Read`, so no reply ever
makes the connection readable: no keys, and nothing says why. The invariant "one `Read` is out" is
broken and unchecked. Treat a failed send as a failed reply: close and fall back to serial.

Fixed after this review: `drop_keyboard()` says why, closes and falls back to serial, for a failed
send, a failed reply and a refusal alike. Reproduced and checked on rel with `send_read()` forced to
fail: before, "keyboard ready" and then nothing; after, `shell: keyboard lost: NoMemory`. This also
answers the silent refusal and the stale `m_held` named in M2.

## Medium severity

### M1. The one-outstanding-`Read` invariant has no owner

`system/lib/protocols/include/prot/input_client.hpp:30`. `connect()`, `send_read()` and
`take_reply()` are free functions over a raw handle, and "send no other `Read` before it" is a
comment. `shell::Input` keeps the invariant by the order of its statements, which is how H1 got in.
A client class that owns the connection, offers only "take the keys and ask again", and closes the
handle in its destructor would hold it in one place.

### M2. `shell::Input` does four jobs and encodes its mode in handle validity

`system/app/shell/shell_input.hpp:21`. It runs the serial reader thread, keeps the keyboard session,
waits on both and translates keys to terminal bytes. Which mode `read()` is in follows from
`m_port`, `m_keys` and `m_asked` together (`shell_input.cpp:168`). The keyboard is reported through
two booleans, `m_held` here and `awaiting_keyboard` in `shell.cpp`, for one event. `m_held` stays
true after the driver is gone, so `holds_keyboard()` can answer wrongly; and a refusal
(`AlreadyBound`) is dropped without a line, so the shell never says why keys do not arrive.

### M3. The holder's state is five loose fields

`system/driver/pc-ps2/keyboard_server.hpp:83`. `m_holder`, `m_waiting`, `m_events`, `m_count` and
`m_lost` must be reset together, which only `release()` and a comment enforce. A `KeyQueue` value
(push, drain, lost) would own the overflow rule and be testable without a `Loop`; a holder of
`{client, waiting txid, queue}` held as one optional value would make "nobody holds it, yet keys are
kept" unrepresentable.

### M4. `Client::failed` works around a gap in `Loop`

`keyboard_server.hpp:55`, `keyboard_server.cpp:47`. A slot can be closed only from its own callback,
so a reply that fails on a key press is handled one way and on a `Read` another. A client that then
sends nothing keeps one of the four slots until it closes. The structural fix is a way for a server
to close a slot; it changes `Loop`'s stated contract, so it needs a decision.

### M5. An interrupt is a `Waiter` whose answer is ignored

`system/lib/loop/include/loop/loop.hpp:318`. `watch_interrupts()` takes a `Waiter`, passes it no
signals and ignores the `Action` it returns, and a second call silently replaces the first. A type
that implements it is made to answer a question nobody asks (`Keyboard::on_signals` returns
`Rearm`). A separate interface returning nothing says what the Loop does; adding a base class needs
the user's agreement.

## Minor and style

- `KeyboardServer::read()` handles a client's `Read`: `on_read()` says so.
- `m_waiting` holds a txid: `m_pending_txid`.
- `m_held` and `holds_keyboard()`: `m_keyboard_ready`, `keyboard_ready()`.
- `Client::server` is a nullable pointer set at `connect()`, so a `Client` has a state in which
  calling it crashes; all entries could be bound at construction.

## Teaching opportunities

### T1. A precondition in a comment against one in a type

`send_read()` states "no `Read` is unanswered" under `Pre:`. Nothing stops a caller breaking it,
and the server answers by closing the connection (`keyboard_server.cpp:122`). A class whose only
call both takes a reply and sends the next one leaves no way to write the wrong order.

## Outcome

| Finding | Outcome |
|---|---|
| H1 | fixed |
| M1 | fixed: `prot::input::Keyboard` owns the connection and `take()` asks again. A `Read` that cannot be sent now loses the keys of the reply just read, with the keyboard |
| M2 | fixed: `shell::SerialReader` has the serial thread, `take_keyboard_ready()` replaces the two booleans. Waiting and translating stay in `Input` |
| M3 | fixed: `pc_ps2::KeyQueue`, and one optional `Holder` |
| M4 | fixed: `Loop::close(Key)`, and `Client::failed` is gone |
| M5 | fixed: `watch_interrupts()` takes a `ustl::function::Function<void()>`, so no base class, and a second call is `BadState` |
| Names | `on_read()` and `m_pending_txid`; `m_held` is gone |
| `Client::server` | not changed: `connect()` sets it before the only `Loop::add()`, so no call reaches it null |

The line numbers above are those of commit `0e259b1c8`.

## Suggested follow-up order

1. The names under "Minor and style".
2. H1.
3. M1 with M2, one change on the client side.
4. M3.
5. M4 and M5, after deciding whether `Loop` changes. Both are done.
