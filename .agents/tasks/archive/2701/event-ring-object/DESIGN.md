# event-ring-object: an event ring is one object, a handle is sent in two phases, and a badge knows its calls

**Date**: 2027-01-01
**Status**: Implemented

T-0076, and T-0052 with it.

## Problem

- The state of all event rings is in a table of 64 in `EventBroker`, a layer above `kernel/object`. The dispatcher a handle names is a number and a callback. A slot of the table is used again for the next ring, which five generation counters have to guard.
- A handle sent in a chain is put into the receiver's table while the chain is being prepared, and taken back if a later step fails. Until then the receiver can use it. Taking it back forgets the table a moved ring delivers to (T-0052), ends the sender's waits, and charges a narrowed handle twice.
- An interrupt and a timer each have a struct of C callbacks to reach a ring.
- The name of a reply is not a handle, and only some of the calls that take a handle know it. Any revocation looks at every pending call of every ring.
- An endpoint's list of workers is changed in place while senders read it without a lock, so a service with a worker at every moment refuses messages.

## Goals and non-goals

- A ring is one object, made once, with no limit of its own on how many there are, and closed with its last handle.
- Nobody but the sender sees anything of a chain until all of it goes through.
- What is owed a completion holds its slot, and cannot forget to give it back.
- Not a goal: the shared pages, the entries or the system calls. They stay as they are.

## Design

**What a caller sees.** A submission queue is taken in order. Each entry, or chain, has one outcome:

| Outcome | The entries | Handles in them | Who acts next |
|---|---|---|---|
| Delivered | taken | sent | the receiver |
| Rejected | taken, and each call among them is answered with the reason | stay, with the waits made through them | the caller |
| Backpressured | stay queued | stay | the receiver, by reading |
| NoCompletionSlot | stay queued | stay | the owner of the ring that lacks a slot |
| Again, inside the kernel only | looked at again at once, the chosen ring having closed | stay | nobody |

**States of a ring.** Open from `create()` until its last handle goes, then closed for good.

| Operation | Open | Closed |
|---|---|---|
| `enter()` | works | `BadHandle`; one that waits gets `Cancelled` |
| `post()`, a message | queued, or `ShouldWait` | `PeerClosed` |
| `reserve()` | slots, or none | none |
| a reservation's `post()` | queued | `PeerClosed`, the slot is gone |
| a pending call | answered once: by the server, by `uandle_close` or by a revocation | answered with `PeerClosed` as it closes |

**Reservations.** `EventRingReservation` holds slots of one ring and a reference to it. An interrupt, a timer, a pending call and each step of a chain hold one. Its destructor gives the slots back. An interrupt uses `post_and_keep()`: one slot serves it until it is unbound, because the next completion waits for the last to be read.

**Calls.** A call takes a place on the server's ring: a serial, the reservation on the caller's ring, and the badge. `ReplyName` is the ring's number and the serial, and is the value the server sees. The badge lists the places of its own calls, so `Badge::cancel_calls()` looks at no others.

**Two phases.** `prepare()` looks up, copies and reserves, and changes nothing another thread can see. `commit()` locks every table concerned in address order (`HandleTable::Exchange`), finds the handles to move again, and then delivers step by step: completion, then handles. A receiver that reads the completion first waits for the table. A narrowed move narrows the handle it moves.

**Endpoint.** `Weak` references to up to eight rings under a spin lock. A sender takes all the open ones in one hold of it, and asks under it whether they are open.

**Locks**, in order:

| Lock | Guards |
|---|---|
| a ring's `m_submit_lock`, a mutex | its submission queue |
| the handle tables', mutexes, in address order | handles |
| an interrupt's or a timer's, a spin lock | what it is bound to |
| a ring's `m_ring_lock`, a spin lock with interrupts off | its completion queue, its calls, its receiver. Never two at once |
| a badge's | its list of calls |

## Alternatives considered

- Put the receiver's table back on failure, and keep delivering early. The window stays in which the receiver uses a handle it was not sent.
- A dispatcher for each reply, in the handle table. It allocates for every call, and closes the reply through a path that cannot tell an answer from a refusal.
- A sequence lock for the endpoint's list. The reader has to take a reference to what it read, and a `Weak` that changes under it cannot be taken.
- One lock for each message's badge. Measured: 30 locks for 15 calls. Neighbours with one badge share one hold.

## Decisions

- D1. Ring numbers, 4,096 of them, exist for `uandle_close` of a reply alone. They bound how many rings live at once; 12 bits of number leave 18 of serial, so a stale name is good again after 262,144 calls.
- D2. A step that fails once the steps before it are delivered is dropped, and a call in it answered. Only a ring that closes or a badge revoked between the phases does that.
- D3. `ecs_cap`, which only user space and the host use, and the headers over it answer with `ustl::Result`, as the public header does.

## Testing and verification

Kernel tests of each acceptance item, run on the code before first: the refused chain, the held-back move, more than 64 rings, a service that replaces its workers under load, a thread that looks for the handle of refused chains. Then the full matrix, and `ipc.bench` on both trees.

## Open questions

None.
