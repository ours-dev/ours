# event-ring-channel-binding: Channel stays the only message object, and how an EventRing waits on it

**Date**: 2026-12-22
**Status**: Proposed

## Problem

Line numbers are from the `exp/refactor.object_and_services` worktree including its uncommitted work, kept on the branch `wip/event-ring-session-migration` (`6e67df1dd`).

The branch has two message objects with one contract. `ChannelDispatcher` and `PrimitiveKind::Session` both carry 4096 bytes and 64 handles, report peer closure and keep queued messages readable after it. On 2026-12-22 the user decided to keep Channel and delete Session. This replaces the part of the 2026-12-20 Q1 decision in `system-event-ring-migration/DESIGN.md` that moved service IPC to Session.

Session also has defects that Channel does not, read from the code and not run: a global pool of 1024 pairs that no process is charged for, a pair that is never freed when one end is queued on itself, and recursion when nested ends are closed (the dispatcher path avoids it with `Dispatcher::rc_recycle`).

Without Session an EventRing cannot wait on a message object. `SignalToken` cannot fill the gap:

- it accepts only Process, Thread and Job (`event_ring_bridge.cpp:30`);
- there are 128 in the whole system (`engine.hpp:78`);
- it watches the object, not the handle: `route_signal_op` attaches with its own address as the handle (`engine.cpp:2810`), so closing or transferring the source handle does not cancel the wait (`handle_table.cpp:82` cancels by handle). On a channel, the old holder would keep being told of traffic after giving the end away.

## Goals and non-goals

Goals:

1. One message object, Channel.
2. An EventRing can wait on any kernel handle that has `Rights::Wait`: level-triggered, one-shot, ended when the handle leaves the table. These are the semantics of `object_wait_async` on a port.
3. Rearming allocates nothing and needs no system call of its own.
4. A wait that fired is never lost, and the number of waits is not tied to the CQ capacity.
5. `loop::Loop` can move onto this without changing `Waiter`, `Action` or `Key`.

Non-goals:

- Retiring Port. Pager requests, exception delivery and `interrupt_bind` are unchanged.
- A one-syscall `channel_call`. `rpc::exchange()` stays write, wait, read.
- Capabilities (`0b01` handles) inside channel messages. They keep travelling in ring messages; no program in the tree needs them in a channel once Session ends are gone.
- The chained-submission self-deadlock and the Endpoint call that hangs when its reply is dropped. Neither depends on this design; both must be fixed before the branch merges.

## Design

### Order of work

| Step | Content | Depends on |
|---|---|---|
| 1 | Park the uncommitted migration | D4 |
| 2 | Delete Session | 1 |
| 3 | Ring waits (below) | D1 |
| 4 | Charge domains and rings per process instead of global arrays | separate design |
| 5 | Move `loop::Loop` onto the ring, delete `SignalToken` | 3, 4, D3 |

Step 2 removes `PrimitiveKind::Session` and its engine section, the `session_*` system calls, `SessionOp` and `SessionReady`, the Session branch in `object_wait_one`, and one KTEST case. The uncommitted work adds Session branches to handle operations and `process_start`, which go with it. No service, driver or library in the committed branch (`a5d51c00e`) calls it, so they stay on Channel and Port unchanged. The `CapToken`-to-`Uandle` change is taken from the side branch after Step 2, so it never carries Session code.

### Interface

| Operation | Form | Result |
|---|---|---|
| Make a wait | system call `ring_wait_arm(ring, slot, handle, signals, key)` | `Status`, at once; replaces what the slot held |
| Wait again | SQE `WaitRearm{slot}` | nothing on success; CQE `WaitFailed{key, status}` otherwise |
| Signals seen | CQE `WaitFired{key, observed}` | |
| End a wait | close the handle, or arm the slot again | no CQE |

`slot` is chosen by the caller, below 1024 (`PORT_MAX_OBSERVERS`). `Loop` uses its own slot index. The ring needs `Rights::Receive`, the handle `Rights::Wait`, checked on arm and again on rearm.

Zircon counterpart: `zx_object_wait_async`, `PortObserver::on_match` / `on_cancel`. Linux counterparts: `EPOLLONESHOT` rearmed by `EPOLL_CTL_MOD`, epoll's ready list, io_uring's CQ overflow list.

### States of a slot

| State | `ring_wait_arm` | `WaitRearm` | signals match | handle leaves the table |
|---|---|---|---|---|
| Empty | Armed | `WaitFailed(BadState)` | | |
| Armed | replaced | `WaitFailed(BadState)` | Ready, or Idle if the CQE fits | Idle, no CQE |
| Ready (fired, CQE not yet written) | old firing dropped, Armed | `WaitFailed(BadState)` | | stays Ready and is delivered, as a queued packet is |
| Idle (record kept) | replaced | Armed, or `WaitFailed` | | |

A slot records the handle value, the object's koid, the signals and the key. A rearm succeeds only if that value still names the object with that koid, so a reused handle value is never picked up. A rearm on a condition that already holds fires at once.

### Delivery

```text
fire (under cq_lock):   ready list empty and an unreserved CQ entry free
                            -> write the CQE, wake the consumer
                        otherwise -> append the slot to the ready list
ring_enter:             before looking at the CQ, move ready slots into free unreserved
                        entries, oldest first
senders:                free = capacity - used - reserved - ready
```

- The list node is inside the slot's record, so firing allocates nothing.
- A consumer sleeps only on an empty CQ, and an empty CQ takes at least one ready slot at the flush, so nothing is ready while a consumer sleeps.
- Senders count ready slots as used, so an RPC flood cannot keep a fired wait out.
- One FIFO keeps `Loop`'s turn-taking: a slot that fires again at once goes behind those already waiting.

### Ownership and locking

The ring owns the records; a record is the `SignalObserver` linked on the watched object. Lock order: `ring.wait_lock` (mutex: arm, rearm, ring teardown) → handle table → object → `ring.cq_lock` (spin lock: slot state and ready list).

`on_match` and `on_cancel` run under the object's lock and take only `cq_lock`. Their last touch of the record is under it.

Ring teardown follows `PortDispatcher::on_zero_handles` (`port_dispatcher.cpp:232`): claim each armed slot and take a reference to its object under `cq_lock`, drop the lock, detach under the object's lock, which waits out a callback in flight, then free. A record holds no reference to its object while armed: the handle does.

### Worked example

A server with one channel:

```text
ring_wait_arm(ring, 3, ch, Readable|PeerClosed, {gen 1, 3})     system call
ring_enter(Wait)                  -> WaitFired{{gen 1, 3}, Readable}
channel_read, channel_write
push WaitRearm{3}
ring_enter(submit 1, Wait)        rearm and next wait in one trap
handle_close(ch)                  slot 3 goes Idle, no CQE
```

Per message a server makes `ring_enter`, `channel_read`, `channel_write`, against `port_wait`, `channel_read`, `channel_write`, `object_wait_async` today, and allocates one observer fewer. Both are counted from the code, not measured.

### Cost of moving a process from Port

- A pinned 36 KiB ring (256 entries) and about 36 KiB of capability table, from the constants; not measured.
- A wait table of up to 1024 pointers (8 KiB) plus one record per slot used, allocated on first use.
- Step 4 is a precondition: 64 domains and 64 rings exist in the whole system (`engine.hpp:70`, `:72`), a reply handle has 6 bits for the ring index (`cap_uandle.hpp`), and Port has no system-wide limit.

## Alternatives considered

- **Keep Session.** Two message objects with one contract; rejected by the user.
- **`object_wait_async` accepts a ring.** The smallest ABI change, but each rearm stays one system call and one allocation, so `Loop` gains nothing over Port.
- **Widen `SignalToken` to Channel.** Watches the object, not the handle; 128 in the system; a capability object per wait.
- **Multishot waits.** They avoid the rearm but are edge-triggered, which breaks `Loop`'s one message per turn.
- **One reserved CQ entry per armed wait**, as `HwToken` and `TimerToken` do. No ready list, but waits are capped below the CQ capacity (255), where a port allows 1024.
- **Make the ring waitable and let a port wait on it.** `Loop` stays on Port and needs no new wait mechanism and no step 4. It needs the ring to be a kernel object with signals; today it is a capability-table entry.
- **Capabilities in `MessagePacket`.** Needs the object layer to release entries of the engine's tables; no user.

## Decisions

| Decision | Options | Recommendation | User's prediction | Decided |
|---|---|---|---|---|
| D1. What to build now | (a) steps 1 and 2 only; `Loop` stays on Port until a program needs one wait over channels and ring sources, or a prototype shows a gain. (b) steps 1 to 5 | (a). (b) buys one wait point, finite deadlines (a port takes only 0 or infinite, `port_dispatcher.cpp:125`, which could also be fixed there) and one system call per message; it costs a new wait mechanism, the limits rework and about 72 KiB a process. No program needs the combined wait today: virtio-blk waits for its interrupt synchronously, apart from its `Loop` | — | (a), 2026-12-22 |
| D2. How a wait is armed | (a) `ring_wait_arm` plus batched `WaitRearm`. (b) `object_wait_async` accepts a ring | (a) | — | |
| D3. `SignalToken` once ring waits exist | (a) delete, a process is waited on by handle. (b) keep | (a): two ways to wait on a process, and the token's outlives the handle | — | |
| D4. The uncommitted migration (105 entries) | (a) commit it whole on a side branch, then take the `CapToken`-to-`Uandle` change from there. (b) discard | (a): the two are mixed in the same files | — | (a), 2026-12-22 |

## Testing and verification

Step 2: host tests and KTEST pass, both dev images boot (`verify`), `git grep -i session_` finds no system call or caller.

Steps 3 and 5, KTEST first:

- arming a readable channel fires at once, once;
- closing the handle while armed gives no CQE;
- transferring the channel away while armed gives no CQE to the old holder;
- with the CQ full a fired wait arrives after the drain, and senders cannot get in ahead of it;
- rearm after the handle was closed, or its value reused, gives `WaitFailed`;
- ring closed with waits armed and firing on another CPU leaves no observer on any object.

`loop_test` runs against a ring-backed `fake_kernel`. A user-space echo benchmark compares Port and ring round trips; the existing `ipc.bench` calls kernel methods directly and counts no trap.

## Open questions

- `HandleTransfer` was added so kernel handles could travel without Session. Its users are all in the uncommitted work. Keep it or drop it?
- Should `rpc::exchange()` get a one-syscall call, as `ChannelDispatcher::Call` in Zircon?
- A program that only polls the CQ sees ready slots after its next `ring_enter`. Does the CQ need an overflow flag, as io_uring's `IORING_SQ_CQ_OVERFLOW`?
- The size of a wait record and the memory a moved process really costs are not measured.
