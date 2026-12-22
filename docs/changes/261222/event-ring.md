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
