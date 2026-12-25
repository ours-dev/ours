# handle-lockfree-lookup: a lookup takes no lock, and a closed handle is released after its readers

**Date**: 2026-12-22
**Status**: Proposed

## Problem

A send through a handle looks it up under the table's mutex and takes up to three references (the table, the object, the badge): about 250 instructions (`docs/perf/261222/endpoint-object.md`), and threads of one process that send at the same time meet on one lock (826 ns a lookup with four threads on a handle each, against 28 for the ring's capability table, `docs/perf/261222/handle-lookup.md`). The ring as an object (step 2b of `capability-merge`) adds two more lookups to the path.

The lock and the references do more than is needed. Readers do not conflict with each other, yet the mutex keeps them apart. A sender borrows the object for one run of entries, yet becomes its owner. The only thing that has to be ruled out is that a handle's slot is reused, or its object freed, while a reader is looking.

## Goals and non-goals

Goals:

- The lookup of a send writes nothing another CPU reads and takes no lock.
- What a program sees of `close` and transfer does not change.
- One rule for every object type, so that a new kind of object adds nothing to it.

Non-goals:

- Other system calls keep the locked lookup until one of them is measured to need this.
- A chain that carries handles keeps the locked lookup: it allocates and may sleep.
- Adding, removing and waiting on handles keep the table mutex.

## Design

### First step: borrowing from a table only one thread removes from

Built ahead of the rest, measured, and taken out again on 2026-12-22: it gained only for processes of one thread, and every ring send paid for deciding whether it applied (`docs/perf/261222/handle-lookup.md`, stages 2 to 4). What follows in this section describes what was built. It delays no release and needs no reclaimer, and it covers only processes that have never started a second thread.

| Object | What it is |
|---|---|
| Sole remover | The one thread of a process. Only it takes handles out of the process's table; others may add |
| Shared mark | A flag in the table that ends borrowing. Never goes back |
| Borrow | A handle read inside an `IrqRcuReadGuard`, with no lock and no reference |

1. The sender opens the guard, reads the mark, and if it is clear borrows. A run of entries borrows under one guard, to the delivery.
2. Whoever is about to become a second remover calls `share()` first: `attach_thread` for a later thread, and a failed `process_start` that takes its argument handle back.
3. `share()` sets the mark and waits one grace period, so every borrow begun before has ended when it returns.

The invariant: while a borrow is open, no thread but the borrower can take a handle out of that table. A run that has borrowed goes on borrowing even if the mark is set meanwhile, since `share()` cannot have returned.

The rest of this document is for tables of several threads, and is not decided.

### Objects

| Object | What it is |
|---|---|
| Handle slot | An entry of the handle arena, as today. The arena's memory is never given back |
| Reader | Code inside an `IrqRcuReadGuard`: interrupts off, no sleeping |
| Retired list | Handles that are closed but not yet released, linked through the hook that held them in their table |
| Reclaimer | One kernel thread that releases what is on the list |

### A handle's states

| State | Event | Next | What happens |
|---|---|---|---|
| Free | Installed | Live | The handle is constructed, then published |
| Live | Moved to a message or another table | Live | Only its table koid changes |
| Live | Its last owner drops it | Retired | On that thread, as today: unpublished, waits ended, handle count lowered (`on_zero_handles`), quota returned. Then put on the retired list |
| Retired | A grace period has passed | Free | The destructor runs: the references to the object and the badge are dropped, the slot goes back |

A retired handle cannot be found: its slot's live value is zero.

### The reader

```cpp
task::IrqRcuReadGuard const guard;
auto *const handle = lookup(value);  // Decoding, slot, table and revocation, as today.
if (handle == nullptr) {
    return Status::BadHandle;
}
if (!handle->has_rights(Rights::Write)) {
    return Status::AccessDenied;
}
auto *const object = handle->dispatcher().as_ptr();
// |object| and the badge are usable until the guard ends.
```

What it reads of a `Handle` is immutable after construction (object, badge, rights) or atomic (table koid, live value). Inside the guard it may take spin locks, and may not sleep, take a mutex or copy from user memory. To keep the object past the guard it adds a reference of its own, which a plain increment does correctly, because the slot's reference cannot be dropped while the guard is open. The table is the current process's and outlives the system call, so it is borrowed with no reference.

### A close against a lookup

| Step | Reader on CPU 0 | Closer on CPU 1 | Reclaimer |
|---|---|---|---|
| 1 | Enters the guard, finds the handle | | |
| 2 | | Unlinks and unpublishes it; `on_zero_handles` runs; retires it | |
| 3 | Delivers through the object | A new lookup answers `BadHandle` | Takes the list, calls `irq_rcu_synchronize()` |
| 4 | Leaves the guard | | |
| 5 | | | The call returns; the references are dropped, the slot is free |

The invariant: a slot is reused, and a reference a handle holds is dropped, only after a grace period that began after the handle was unpublished. A send that overlaps a `close` may still be delivered, as today, where the sender holds its own reference and goes on after `close` has returned.

### The send path

One guard covers a run: at most 16 entries (`MAX_SEND_RUN`), from the lookup to the delivery under the receiver's `cq_lock`. A run is under `sq_lock` today and takes only spin locks from there on. An entry that is not a send (attach, detach, a token operation) ends the guard first. `ring_enter`'s own ring handle, which step 2b adds, is looked up in a guard and referenced, because the call may block.

### When a release happens

A grace period interrupts every CPU, about 5200 instructions in all with four, and holds the CPU hotplug lock meanwhile, so closes share them.

- The first handle retired into an empty list wakes the reclaimer, which waits 1 ms and releases everything on the list.
- A thread that retires a handle while 256 are waiting releases the batch itself. This bounds the slots held back, so a program that opens and closes in a loop cannot exhaust the 4096.
- Process death releases before it raises `TERMINATED`, whose waiters count on the process's memory being back.
- `handle_reclaim_flush()` releases now, for tests that count destructions.

A destructor run by the reclaimer runs on another thread than the closer. No dispatcher's own destructor reads the current process or thread; what they call has not been audited.

### What a program can see

Memory and other resources an object holds come back up to about 1 ms after its last handle closes, not inside `close`. `PEER_CLOSED`, ended waits, refused lookups and the handle quota are immediate.

### Change in `ustl`

`Box::reset()` runs `~T()` before the disposer, so dropping a handle cannot yet mean retiring it. `Box` needs an opt-in by which a type takes over its own destruction.

### Counterparts

Linux reads the file table under RCU with no lock (`files_lookup_fd_raw()`) and frees a replaced table after a grace period (`call_rcu()`); its files are type-stable, so `__fget_files_rcu()` takes a reference and rechecks the slot, which is alternative (b) below. Zircon's `HandleTable::GetDispatcherWithRights()` takes a reader-writer lock and a reference; this design departs from it.

## Alternatives considered

- **The table mutex** (D6 (a) of `capability-merge`, today). Nothing to build. Keeps the lock, the references and the contention.
- **A reader-writer lock on the table.** Readers no longer exclude each other, but each still writes the lock's word and the object's count.
- **A cache of looked-up targets in each ring.** Lays a second structure and its invalidation over a cost that can be removed. Rejected by the user.
- **A state word with a reader count in each slot** (D6 (b)). No grace period and nothing delayed, but a reader writes twice: with four CPUs on one handle it was the slowest of the three measured.
- **Type-stable objects with a generation, as the capability table.** No grace period, no delay, no reclaimer. But every type read this way must live in a static pool, its badge too, and recheck the generation under its own lock at each use; the endpoint would go back from a heap object to a pool.
- **A reader count per CPU.** No interrupts to other CPUs, and a reader may sleep, so chains could use it. Two writes a section, and a second grace mechanism to build.
- **Delaying only the types read without a lock.** A VMO would still be freed inside `close`. It needs the object type in the slot (`Handle` grows from 56 to 64 bytes, 32 KiB in all) and leaves two release rules.

## Decisions

| Decision | Options | Recommendation | User's prediction | Decided |
|---|---|---|---|---|
| E0. What comes first | (a) borrow where one thread removes, delaying no release; (b) the deferred release for every table | (a) | Not asked | (a), 2026-12-22 |
| E1. How a release waits for readers | (a) an `IrqRcu` grace period and a deferred release; (b) type-stable pools with a generation; (c) a reader count per CPU | (a): one rule for any object, and the grace period exists | Not asked | |
| E2. What is delayed | (a) every handle's references; (b) only those of types read without a lock | (a) | Not asked | |
| E3. Who releases | (a) a reclaimer after 1 ms, and the retiring thread when 256 wait; (b) each `close` waits its own grace period | (a): (b) adds an interrupt round to every `close` | Not asked | |
| E4. Process death | (a) releases before `TERMINATED`; (b) `TERMINATED` may come first | (a): keeps a promise programs can rely on | Not asked | |

Accepting E1 (a) replaces D6 (a) of `capability-merge` with D6 (c).

## Testing and verification

Kernel tests, written first:

- A handle closed while a reader on another CPU is inside its guard: the object is not destroyed until the reader leaves, and is destroyed after a flush.
- A lookup after `close` answers `BadHandle`, and the peer sees `PEER_CLOSED`, both before any flush.
- When a process's `TERMINATED` is raised, the objects only it held are destroyed.
- Opening and closing ten times the arena's slots in a loop never answers `NoResource`.

Measurements: `handlelookup.bench` and `ipc.bench` before and after, as stage 2 of `docs/perf/261222/handle-lookup.md`. From stage 1, a lookup inside a shared guard is about 41 instructions; the send path's saving is an estimate until then.

Not verifiable here: the cost of the interrupts and the longer span with interrupts off on real processors. An emulator will not show a mistake in memory ordering, so that rests on the invariant above.

## Open questions

- The 1 ms delay and the bound of 256 are guesses to be measured.
- A program that closes a large VMO and allocates at once may be refused within that 1 ms: the allocator does not ask the reclaimer to hurry.
- Whether every place that drops a handle may call `irq_rcu_synchronize()` (thread context, interrupts on, no spin lock, not in a Dpc), which the release by the retiring thread needs.
- What the destructors' callees assume about the thread they run on.
