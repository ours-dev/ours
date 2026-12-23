# keyboard-input: the PS/2 keyboard as an input a program can use

**Date**: 2026-12-22

**Status**: Accepted

## Problem

`pc-ps2` decoded keys and only logged them. No program could receive a key, and the shell read the
serial console alone.

The first version wrote events into a watcher's channel. A channel holds 64 messages and a write to
a full one fails, so a key was dropped without the watcher ever learning it, and the kernel raises
no signal when the queue has room again, so the driver cannot tell it later.

## Goals and non-goals

Goals: a driver developer can receive key events through a protocol; a reader that falls behind
learns that keys were lost; the driver never waits for a reader; the shell takes input from the
keyboard and from serial at once. Non-goals: key releases, a snapshot of the keys held, more than
one reader, screen output, USB, hot-plug, keyboard layouts, lock-key LEDs.

## Design

### Protocol

`ours.input.Keyboard` has one two-way method, `Read`, sent on the connection itself. The driver
replies when it has something to say, so the reader sets the pace (a hanging get).

```text
Read   request   header only, 16 bytes
Read   reply     u32 status@16, u32 lost@20, u32 length@24,
                 length / 2 events of {u8 key, u8 modifiers} from 28
```

A status other than Ok takes the 24-byte status form. `lost` is 0 or 1; 1 says keys were dropped
after the last event in this reply.

### Driver

The first `Read` on a connection takes the keyboard and is answered at once with no event, so the
reader knows from when a key is its own; closing the connection gives it up, and the buffer and
`lost` are cleared. The driver keeps up to 64 events not yet read. A reply carries all of
them. A key that does not fit is dropped (the newest, never one already buffered) and sets `lost`.
While nobody holds the keyboard, keys are logged; while somebody does, no key is, whether or not a
`Read` is waiting.

Invariant, owned by `KeyboardServer`: a `Read` waits only while the buffer is empty and `lost` is
clear, and the `Read` that takes the keyboard never waits.

| State of the connection | `Read` | Key pressed | Peer closed |
|---|---|---|---|
| nobody holds the keyboard | take it; reply with no event | log it | free the slot |
| holder, no `Read` waiting, nothing to say | wait | buffer it; if full, drop it and set `lost` | give up the keyboard |
| holder, no `Read` waiting, events or `lost` | reply with all, clear | same | give up the keyboard |
| holder, `Read` waiting | close the connection | reply with it | give up the keyboard |
| another connection holds it | reply `AlreadyBound` | (the holder's row) | free the slot |

A malformed message closes the connection. A reader that sends `Read` after `Read` without taking
the replies fills its channel; when a reply cannot be written, the driver gives the keyboard up and
closes the connection. A failed reply to a key press closes it at once, with `Loop::close()`, since
no callback of that connection is running to answer `Close`.

### Concurrency and failure

The driver is one thread on one `loop::Loop`, so interrupts, requests and closes are handled one at
a time and need no lock. Nothing in a row allocates or blocks. A reply that fails loses its events
together with the connection.

The driver's interrupt arrives on the Loop's port: the Loop calls, for each interrupt packet, the one
callback `Loop::watch_interrupts()` was given.

### Shell

The shell says the keyboard is ready when the first reply arrives, and reads serial meanwhile. It
keeps one `Read` outstanding and waits on one port for two channels: the keyboard's
replies, and the bytes a second thread reads with `debug_read`. That thread makes system calls and
nothing else, since the runtime is written for one thread. It reads only when asked, so input not
yet taken stays in the kernel's buffer. A reply's events become at most 64 bytes, within
`MAX_DEBUG_READ`. The shell ignores `lost`.

## Alternatives considered

| Question | Choice | Set aside, and why |
|---|---|---|
| Who sets the pace | the reader, one `Read` at a time | driver pushes, marking the next event after a loss: a loss with no later key is never reported; the same plus a timer to retry: polling; a kernel signal for room in a channel: changes `Writable` for every channel user |
| Other forms of reader pacing | hanging get | an acknowledgement per event: a round trip per key; credits: both ends count |
| How a reader learns it holds the keyboard | the first `Read` is answered at once | it waits for a key like the others: the reader cannot tell when keys become its own, and the first ones typed are logged instead; a method of its own to take the keyboard: one more method for the same exchange; a delay before saying ready: guesses the driver's speed |
| Where `Read` is sent | the connection | `Watch(channel)` kept, `Read` on the channel passed: a handle transfer and a second kind of object for nothing |
| A reply's size | everything buffered | one event: more round trips, and `lost` no longer marks a place |
| Which key to drop | the newest | the oldest: `lost` would mark a gap before the reply's events, and nothing here prefers late keys |
| How the driver waits for an interrupt and for clients | the Loop dispatches interrupt packets | an interrupt thread in the driver: a second thread and a channel to carry bytes between them |
| How the shell waits for serial and keyboard | a serial thread in the shell | a waitable or non-blocking `debug_read`: a kernel change to a debug facility; polling: burns a CPU |

## Decisions

| Decision | Options | Recommendation | User's prediction | Decided |
|---|---|---|---|---|
| Change `Loop::run()` for interrupts; a reader thread in the shell | these; an interrupt thread in the driver | these | None | these, 2026-12-22 |
| How a reader subscribes | `Read` on the connection; `Watch(channel)` then `Read` on it | `Read` on the connection | None | `Read` on the connection, 2026-12-22 |

## Testing and verification

Host tests for the decoder's control state, the protocol's bytes and the Loop's interrupt dispatch
(`system/lib/loop/test`, the fake kernel). For `Read`: the bytes of the request and both reply
forms, and every cell of the state table, including overflow setting `lost` once and it clearing
with the reply. On target: `boot_check.py` types with QEMU's `sendkey`, and a typed `stats` command
must run.

## Open questions

- Key releases, when added, make a loss able to leave a reader's state wrong. The reply will then
  need the keys held, or the reader a way to ask for them.
