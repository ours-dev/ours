# loop-interrupt: the Loop delivers from event sources

**Date**: 2026-12-23
**Status**: Accepted

## Problem

Delivery of an interrupt was split between the program and `loop::Loop` (`REVIEW.md`, H1 to H3): the
program bound and acked, the Loop only dispatched, and the two agreed through a key nothing checked.

## Goals and non-goals

Goals: one rule for who does what, the same for a channel and for an interrupt; a Loop that does not
ask which kind a source is; several interrupts per Loop; no base class for sources.

Non-goals: any change to the kernel ABI; MSI; handing a handler the interrupt's timestamp; pager
and user packets.

## Design

The rule: **the Loop owns delivery, the Waiter owns handling one event, and a source knows its own
system calls.**

`loop::Source` (`<loop/source.hpp>`) is what the Loop knows of a source, erased with `ustl::Dyn`:

| Method | Says | `WaitSource` | `InterruptSource` |
|---|---|---|---|
| `arm(port, key)` | send packets under this key | `object_wait_async` | `interrupt_bind` |
| `rearm(port, key)` | one was handled, send the next | the same | `interrupt_ack` |
| `accept(packet)` | what the Waiter is told | the observed signals | `Signals::None` |
| `disarm(port)` | let go | close | unbind, close |

A slot holds its source by value (`InlineSource`, 8 bytes, trivially destructible, not copyable), so
the static tables stay plain `constinit` arrays. `Loop::add(source, waiter)` is the general form;
`add(handle, signals, waiter)` is that with a `WaitSource`.

Slot states, the same for every source:

| State | A packet arrives | `resume(key)` | `close(key)` | `~Loop()` |
|---|---|---|---|---|
| armed | `accept`, then `on_signals()` | `BadState` | disarm, free | disarm |
| in `on_signals()` | cannot happen: one thread | `BadState` | disarm, free; the answer is not read | cannot happen |
| suspended | dropped | `rearm`; if refused, free and `on_rearm_failed()` | disarm, free | disarm |
| free, or a stale key | dropped | `NotFound` | `NotFound` | nothing |

The unbind in `disarm` matters: a binding belongs to the object, not to the handle.

## Alternatives considered

- A flag in the slot saying which way it arms, with `add_interrupt()`: the Loop asks which kind each
  time, and each new kind grows the flag and the branches.
- A `loop::Interrupt` registration object, the shape of Zircon's `async::Irq`: every handler still
  acks (H2), and the Loop keeps a second dispatch path.
- `ustl::Own` in the slot: it destroys what it holds, so every static table would need a destructor.
- A virtual base class for sources: the caller would have to keep each source alive beside its
  Waiter.

## Decisions

| Decision | Options | Recommendation | User's prediction | Decided |
|---|---|---|---|---|
| Shape | event sources; a flag in the slot | event sources, after the prototype (`STATUS.md`) | | event sources |

## Testing and verification

Host tests in `loop_test.cpp` against the fake kernel, which also answers `interrupt_bind` and
`interrupt_ack`. The boot check's `sendkey` on rel covers the real path. A level-triggered line
cannot be checked: the keyboard's is an edge line.

## Open questions

A pager's packet does not fit: its handler needs the offset and the length, which
`on_signals(Signals)` cannot carry, and it arrives with no rearm, so `Suspend` would drop it. To be
decided when a pager client exists.
