# event-ring changes

## The Session primitive is deleted; Channel is the only message object (2026-12-22)

**Files**
- `kernel/lib/event_ring_k/include/event_ring_k/engine.hpp`, `kernel/lib/event_ring_k/src/engine.cpp` — the Session pool, its structures and every function of it removed
- `kernel/lib/syscall/src/event_ring.cpp`, `object.cpp` — `session_create`, `session_write`, `session_read`, `session_call` and the Session branch of `object_wait_one` removed
- `system/public/ours/event_ring.hpp`, `syscalls/event_ring.gni` — the Session ABI removed
- `system/lib/event_ring/include/event_ring/descriptor.hpp` — `SessionOp`, its payloads and `CompletionKind::SessionReady` removed
- `kernel/lib/ecs_cap/include/ecs_cap/capability.hpp` — `PrimitiveKind::Session` removed
- `kernel/tests/event_ring_test.cpp`, `system/lib/event_ring/test/event_ring_test.cpp` — the Session cases removed; the `HwToken` claim case stays under its own name

**Symptom**
Latent. Nothing in the committed tree called Session. It would have shown as soon as a service used it.

**Cause**
Session repeated Channel's contract (4096 bytes, 64 handles, peer closure, queued messages readable after it) in a second object with its own system calls, so every program and library would have had to choose, and every fix to one would have been owed to the other. It also broke three things Channel gets right, read from the code and not run:

- The 1024 pairs were one global array that no process was charged for, so one process could take them all.
- A pair was never freed when an end was queued on itself: the end is out of every table, so nobody can close it, and the inbox that holds it belongs to it.
- Closing nested ends recursed. `dispose_session_envelopes` released a queued end with `release_extracted_cap`, which closed it with no worklist, which disposed of its inbox by calling back. The comment said the walk was iterative; only its outer loop was. `ChannelDispatcher` avoids this with `Dispatcher::rc_recycle`.

**Change**
The primitive is gone from the engine up to the ABI. Kept on purpose:

- `extract_cap_for_transfer`, `install_extracted_cap`, `release_extracted_cap`: `process_start` passes any capability with them, not only a Session end.
- `HandleTransfer`: it moves kernel handles in ring messages and does not depend on Session.
- `derive_session_quota_locked` and `SESSION_QUOTA_LIMIT`: here "session" is a badged client's quota node, an Endpoint concept.

Rejected: keeping Session and deleting Channel, which would have moved every service and driver onto an object with the defects above.

**Reference**
Zircon `ChannelDispatcher`, the object that stays; its nested close is bounded the way `Dispatcher::rc_recycle` does it here (Zircon `fbl::Recyclable`). Design: `.agents/tasks/event-ring-channel-binding/DESIGN.md`.

**Verification**
`boot_check.py` on the change: dbg 50 passed, 5 skipped, 0 failed; rel 48 passed, 8 skipped, 0 failed, 7/7 required; host tests 189 passed; KTEST 152 passed, 0 failed, 17 skipped. The same counts as `a5d51c00e` before it. `clang-tidy` reports nothing in the changed `.cpp` files. `git grep` finds no `session_*` system call or caller.

**Deliberately not done**
- An EventRing still cannot wait on a channel. How it would is in the design; the user chose to build it only when a program needs one wait over channels and ring sources.
- The chained-submission self-deadlock (`commit_chain_transaction` calls `rollback_steps` holding `cq_lock`, which takes it again) and the Endpoint call that hangs when its reply is dropped are still there. Neither depends on Session; both were read, not run.
- The service migration onto Session, never committed, is kept on `wip/event-ring-session-migration` (`6e67df1dd`). It was not built or tested.

**How it was found**
None.

**The user's prediction**
None.

**Three questions you should be able to answer**
1. Why does a second message object cost more than its own lines of code?
2. Why can a queued end that holds its own inbox never be freed by reference counting or by closing handles?
3. A loop that is iterative on its face still recursed. Through which call, and what does `rc_recycle` do instead?

## Userspace names everything by Uandle and Rights; CapToken leaves the ABI (2026-12-22)

**Files**
- `kernel/lib/event_ring_k/include/event_ring_k/cap_uandle.hpp` — new, kernel-private: the tag in a handle's low two bits and the mapping between handles and capability slots
- `kernel/lib/event_ring_k/`, `kernel/lib/syscall/src/{event_ring,event_ring_bridge,handle,process}.cpp`, `kernel/lib/ecs_cap/include/ecs_cap/capability.hpp` — every entry takes handles; `handle_close` and `handle_duplicate` route on the tag
- `system/public/ours/{event_ring,rights}.hpp`, `syscalls/event_ring.gni` — `CapToken`, `CapRights` and the packing functions removed; `Rights::Mint` added
- `system/lib/event_ring/`, `system/lib/svc_coro/`, `system/lib/ddk/`, `system/driver/{pc-ps2,virtio-blk}`, `system/service/kv_vault` — descriptors carry handles
- `kernel/tests`, `system/app/shell/shell_tests.cpp`, `routing_checks.cpp`, `benches/` — moved to the new names

**Symptom**
Latent. No wrong behaviour; a program that used EventRing had to hold two kinds of name and convert between them.

**Cause**
The capability table leaked through the ABI. A program got a 64-bit `CapToken` from the calls, turned it back into a slot number with `slot_from_token` to fill a submission entry, and turned it into a `Uandle` with `cap_to_uandle` to put it in a channel message or pass it to `process_start`. So userspace linked against the kernel's capability headers (`ecs_cap`), knew the table's index width, and had two rights sets (`Rights`, `CapRights`) for one question. Any change to the table's layout was an ABI change.

**Change**
One name. The kernel tags a handle's low two bits (`00` invalid, `01` capability, `10` one-shot reply, `11` object handle) and decides from the tag which table to look in; userspace never looks. Before and after, in a submission entry:

```cpp
ecs_cap::CapSlotId target_slot{};
ours::Uandle target = ours::Uandle::Invalid;
```

- `cap_attenuate`, `cap_revoke` and `cap_import` are `handle_mint`, `handle_revoke` and `event_source_create`.
- `CapTransferDesc` is folded into `HandleTransferDesc`, whose `mint_badged` form does what it did.
- The in-memory `RingRouter` is its own test-only target, `//system/lib/event_ring:router`, so the userspace headers no longer depend on `ecs_cap`.

The change was written together with the migration of services onto Session and taken from that snapshot without it. The snapshot had never been built: three engine errors, the driver's interrupt ack and two KTEST cases were fixed here, and the comments it had stripped were restored.

**Reference**
Zircon `zx_handle_t`: one handle type for every object, the handle table private to the kernel. `zx_handle_duplicate` and `zx_handle_close` are the model for the two calls that now accept either tag.

**Verification**
`boot_check.py`: dbg 50 passed, 5 skipped, 0 failed; rel 48 passed, 8 skipped, 0 failed, 7/7 required; host tests 189 passed; KTEST 152 passed, 0 failed, 17 skipped. `event-ring-ipc-bench check` passes on the host. `clang-tidy` reports nothing on the changed lines of the `.cpp` files. `ipc-bench`, the in-kernel benchmark, was built and not run.

**Deliberately not done**
- Duplicating a capability handle installs the copy before writing its value out, and closes it if the write faults. Object handles do it the other way round, so that a value is never usable before the program could learn it.
- `HandleTransfer` still refuses Channel, Port and Interrupt handles. The refusal dates from when Channel was on the way out; whether a ring message may carry a channel end is now an open decision.
- The engine's new paths were not reviewed line by line; what is known about them is what the tests exercise.

**How it was found**
None.

**The user's prediction**
None.

**Three questions you should be able to answer**
1. What did userspace have to know about the capability table while `CapToken` was public?
2. Why can the kernel tell a capability handle from an object handle without asking either table?
3. Why does the order "install, then copy out" matter for a handle other threads could guess?

## A failed chain no longer rolls back with a ring lock held (2026-12-22)

**Files**
- `kernel/lib/event_ring_k/src/engine.cpp` — `commit_chain_transaction` decides under `cq_lock` and rolls back after releasing it
- `kernel/tests/event_ring_test.cpp` — `FailedChainRollsBackItsReplyHandlesWithoutDeadlock` drives both sites

**Symptom**
`Assertion failed on !is_held()` and a panic, from two submissions any program with a ring could make. Without the assertion the CPU spins on its own lock with interrupts off.

**Cause**
`rollback_steps` returns each minted reply slot under the `cq_lock` of the ring it was minted on. It was called from inside two guarded blocks: the check of the reply slot a `Reply` consumes (the source ring's lock) and the minting of a slot for a `Send` (the destination's). When an earlier step of the chain had minted on that same ring, the rollback took the lock its caller held: a ring that sends to itself and then replies with a spent handle, or two sends to a server with one reply slot left. With two different rings it took one ring's lock inside another's, which two chains going opposite ways could deadlock on.

**Change**
No `cq_lock` is held when `rollback_steps` runs; the guarded block records what it found:

```cpp
if (/* the slot is stale */) { rollback_steps(prepared); return ...; }   // inside the Guard
```

```cpp
{ Guard guard{src_rt.cq_lock}; if (/* the slot is live */) { entry = ...; pending = true; } }
if (!pending || ...) { rollback_steps(prepared); return RouteOutcome::Rejected; }
```

So no path holds two ring locks at once.

**Reference**
None, this project's own engine.

**Verification**
The new test panicked before the change and passes after it. `boot_check.py`: dbg 50 passed, 5 skipped, 0 failed; rel 48 passed, 8 skipped, 0 failed, 7/7 required; host tests 189 passed; KTEST 153 passed, 0 failed, 17 skipped. `clang-tidy` reports nothing on the changed lines.

**Deliberately not done**
- A chain that fails for want of a reply slot reports the destination ring as blocking, and `WaitSend` sleeps on that ring's CQ space, which is not what ran out: with room in the CQ it submits again at once and spins until a slot frees or the deadline passes. Read, not run.

**How it was found**
Read from the code while assessing the engine, then reproduced by the new test through `kshell_run.py`, whose log showed the assertion.

**The user's prediction**
None.

**Three questions you should be able to answer**
1. Why did the deadlock need an earlier step of the same chain?
2. What does a rule that no two ring locks are ever held together buy, beyond this bug?
3. Why is a lambda that takes locks harder to call safely than it looks at the call site?

## Every Send the kernel takes is answered (2026-12-22)

**Files**
- `kernel/lib/event_ring_k/src/engine.cpp` — a Send sets aside a completion slot on its reply ring; every path that dropped a pending reply now completes the call; refused Sends are answered
- `kernel/lib/event_ring_k/include/event_ring_k/engine.hpp` — `RouteOutcome::NoReplyCredit` and the helpers that answer a call
- `system/lib/event_ring/include/event_ring/descriptor.hpp` — `CompletionEntry::status` defined; the `read_*` accessors return `RingErr::CallFailed`
- `system/lib/event_ring/include/event_ring/ring_client.hpp` — `call` returns the completion's status
- `kernel/tests/event_ring_test.cpp`, `system/lib/event_ring/test/event_ring_test.cpp` — four new kernel tests, three changed, one host test extended

**Symptom**
A caller asleep for good. It sends, the server's ring is destroyed (or its reply handle closed, or its badge revoked), and nothing is ever written to the caller's completion queue. A refused Send did the same: the entry was consumed and that was all.

**Cause**
A call was a record on the server's ring and nothing on the caller's. Five places cleared that record (`teardown_ring_runtime`, `cancel_reply_handle`, `sweep_all_locked`, the revoked-quota branch of the reply path, and every refusal before the record existed), and none of them could tell the caller: its completion queue might be full, and the kernel cannot wait for room from inside a teardown. So the drop was not an oversight at five sites but one missing reservation: a promise to answer needs its space set aside when the promise is made, not when it is kept. The engine already did exactly this for interrupts, timers and signals (`reserved_async_slots`), and calls were left out of it.

**Change**
A Send takes one reserved slot on its reply ring before the server can see the request, and gives it up to exactly one `RpcResponse`. The rule for "exactly one": whoever clears a reply slot's used bit owes the call its completion.

```cpp
if ((src_rt.reply_used_mask & bit) != 0u && ...) { entry = ...; }   // before: look, push, clear later
push(...);                                                          // could find the queue full
src_rt.reply_used_mask &= ~bit;
```

```cpp
src_rt.reply_used_mask &= ~bit;   // now: claim first, under the server's lock
...                               // then push into the reserved slot, under the caller's
```

Consequences a user of a ring can see:

- A ring has at most capacity − 1 calls in flight (15 on the default ring), fewer while timers or interrupts are armed on it. A further Send stays queued; `ring_enter` returns with a short `submitted` instead of sleeping, because only the caller's own draining frees a slot.
- A reply is never backpressured.
- A refused Send is answered on its reply ring (on the submitting ring if the reply ring is unusable): `BadHandle`, `AccessDenied`, `PeerClosed`, `BadType`, `InvArgs`, or `Cancelled` for a sound entry of a refused chain.
- Revoking a badge answers its pending calls with `Cancelled` at once.

`post_irq`, which sets no slot aside, no longer pushes into slots set aside by others.

Rejected: dropping the completion when the queue is full (a hang stays possible, only rarer), and a per-ring failure list delivered at the next `ring_enter` (no limit on calls in flight, but kernel memory per failed call and a second delivery path to keep in order).

**Reference**
Zircon `ChannelDispatcher::CancelMessageWaitersLocked(ZX_ERR_PEER_CLOSED)`, which wakes `zx_channel_call` waiters when the peer goes; Linux binder `binder_send_failed_reply()`, which gives a caller `BR_DEAD_REPLY`. Neither needs a reservation, because each has a waiting thread to write into; a completion queue has only its slots.

**Verification**
The four new tests and the two changed expectations failed against the unchanged engine (6 of 16 `EventRing.*`). `boot_check.py`: dbg 50 passed, 5 skipped, 0 failed; rel 48 passed, 8 skipped, 0 failed, 7/7 required; host tests 189 passed; KTEST 157 passed, 0 failed, 17 skipped. `clang-tidy` reports nothing on the changed lines. Cost, on an emulator: five benchmark cases within noise, `32-session-lifecycle` 23.4% slower (`docs/perf/261222/event-ring-call-completion.md`). One full run of a build without the revocation scan also stopped in `PageSource.FaultsWaitForAProvider` with a double fault, not reproduced since (`docs/repairs/261222/kernel-mm.md`).

**Deliberately not done**
- A server that receives a request and neither replies nor closes the handle still leaves the caller waiting until its ring dies. `CoroServiceHost` does this when it has no handler for an ordinal, cannot decode the request, runs out of coroutine slots, or destroys a coroutine.
- Revocation looks for pending calls by taking each live ring's lock, which makes the session benchmark 23% slower (`docs/perf/261222/event-ring-call-completion.md`). Passing over rings with no pending reply without locking them is the candidate, left for a decision.
- A refused `Reply` or `OneWay` stays silent; after a refused Reply the call is still pending and can be replied to again.
- In a malformed chain longer than `MAX_CHAIN_LENGTH`, Sends past that length are consumed unanswered.
- An interrupt acknowledged before its previous completion was drained can put a second completion into a slot set aside for a call, on a ring that is both an interrupt's and a reply ring and is otherwise full; the answer is then lost. Refusing the second push instead would leave the interrupt undelivered.
- `router.hpp`, the host-side simulation, reserves no slot per call and answers no refused Send.
- The `WaitSend` spin when the server's 64 reply slots are exhausted (previous entry) is unchanged.

**How it was found**
Read from the code while assessing the engine; the four new tests failed against the unchanged engine (no completion at all, and 16 of 16 Sends accepted on a 16-slot ring).

**The user's prediction**
None.

**Three questions you should be able to answer**
1. Why must the slot be set aside when the call is sent and not when it fails?
2. Why can a caller out of slots not be put to sleep the way a sender into a full queue is?
3. What would go wrong if a reply path pushed first and cleared the pending record afterwards?

## The ring engine is named `EventBroker` (2026-12-22)

**Files**
- `kernel/lib/event_ring_k/include/event_ring_k/engine.hpp`, `src/engine.cpp` — `KernelRingEngine` is `EventBroker`; `GLOBAL_ENGINE`, the init hook and the `engine` members follow
- `kernel/lib/syscall/src/event_ring.cpp`, `event_ring_bridge.cpp`, `handle.cpp`, `process.cpp`, `benches/kernel/ipc`, `kernel/tests/event_ring_test.cpp` — the same

**Symptom**
None.

**Cause**
The old name said that it ran something, not what it was for. It is the party that both keeps the capabilities and delivers between their holders, and there is one of it. The user chose the name on 2026-12-22.

**Change**
A rename; no behaviour changes. `Dispatcher` was not used: here it means a kernel object that a handle names. A test scenario whose own service ring was called `broker` calls it `listener`. The directory, the file names and the namespace `event_ring_k` are unchanged.

**Reference**
None, this project's own name.

**Verification**
`boot_check.py`: dbg 50 passed, 5 skipped, 0 failed; rel 48 passed, 8 skipped, 0 failed, 7/7 required; host tests 189 passed; KTEST 157 passed, 0 failed, 17 skipped. `clang-tidy` reports nothing on the changed lines.

**Deliberately not done**
- `engine.hpp` and `engine.cpp` keep their names.
- Earlier records, performance reports and task notes keep the old name.

**How it was found**
The user asked for another name.

**The user's prediction**
None.

**Three questions you should be able to answer**
None.

## The files of `EventBroker` carry its name (2026-12-22)

**Files**
- `kernel/lib/event_ring_k/include/event_ring_k/engine.hpp` is `event_broker.hpp`, `src/engine.cpp` is `src/event_broker.cpp`
- `kernel/lib/event_ring_k/BUILD.gn`, `kernel/lib/syscall/src`, `kernel/tests/event_ring_test.cpp`, `benches/kernel/ipc/ipc_bench.cpp` — the includes and sources follow

**Symptom**
None.

**Cause**
The class was renamed and its files kept the old word, which the previous entry left open. The user asked for the files too.

**Change**
The two files and the include guard are renamed; no behaviour changes. The directory and the namespace `event_ring_k` are unchanged. Earlier entries and reports keep the old paths.

**Reference**
None, this project's own name.

**Verification**
`boot_check.py`: dbg 50 passed, 5 skipped, 0 failed; rel 48 passed, 8 skipped, 0 failed, 7/7 required; host tests 189 passed; KTEST 157 passed, 0 failed, 17 skipped.

**Deliberately not done**
None.

**How it was found**
The user asked for it.

**The user's prediction**
None.

**Three questions you should be able to answer**
None.
