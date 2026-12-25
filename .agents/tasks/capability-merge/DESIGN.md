# capability-merge: one capability system, the object layer's handle table

**Date**: 2026-12-22
**Status**: Proposed

## Problem
The kernel has two capability systems. `object::HandleTable` holds channels, VMOs, threads and the other kernel objects. `ecs_cap::CapTable`, inside `EventBroker`, holds rings, endpoints, frames and the interrupt, timer and signal tokens. They share `ours::Rights` and the `ours::Uandle` number space (low bits `0b11` and `0b01`) and nothing else. The second one was built by an experiment meant to replace the object layer's message path; on 2026-12-22 the user kept Channel, so both stay unless they are merged.

What it costs, read from the code:

- Each rule is written twice. `uandle_duplicate`, `uandle_close` and `process_start` branch on the tag bits (`kernel/lib/syscall/src/handle.cpp`, `process.cpp`), and `HandleTransfer` walks both tables.
- A frame capability cannot be mapped: only the handle table is consulted by the calls that map by handle.
- At most 64 processes can hold ring capabilities (`EventBroker::MAX_DOMAINS`). Handles have no such limit.
- Badges and revocation exist for ring objects only; a Channel can be neither badged nor revoked.
- `uandle_revoke` asks for no right: anyone holding a badged handle may revoke its badge.

Who depends on the second system today: interrupt delivery in `pc-ps2` and `virtio-blk`, the `kv_vault` demo and the tests. No driver or service mints a badge or revokes one, so the move is cheap now and grows with every user.

## Goals and non-goals
Goals:

- One table, one rights check, one revocation rule.
- Everything a ring works with is a kernel object named by a handle.
- A badge and its revocation work on any handle.
- The ring's memory layout and the system calls `ring_create`, `endpoint_create`, `ring_enter`, `uandle_mint` and `uandle_revoke` keep their signatures.
- The cost of `Send` is measured before and after.

Non-goals: a ring waiting on handles (`.agents/tasks/event-ring-channel-binding/`); replacing Channel; a lock-free handle table, unless the measurement calls for it; reply handles, which are the state of one call and stay in the broker.

## Design

### Objects

| Today | After |
|---|---|
| `CapTable` slot: kind, rights, entity, quota, badge | `object::Handle`: dispatcher, rights, badge |
| `DomainCapSpace` per process, sandbox token, teardown hook | The process's `HandleTable`; closing every handle at exit is the teardown |
| Ring entity | `EventRingDispatcher`, the receiving end |
| Endpoint entity | `EndpointDispatcher`, the only thing a `Send` names |
| Frame entity, `import_vmo`, `register_frame_vmo`, `resolve_frame_vmo` | The `VmoDispatcher` itself |
| Interrupt, timer and signal tokens | Kernel objects (D5) |
| `QuotaLedger`, which limits and revokes | Limits: `HandleAccount`, already 1024 per process. Revocation: the badge |
| Reply handle, tag `0b10` | Unchanged |

### Badge and revocation

```cpp
/// Shared by every handle that descends from one badged mint.
struct Badge: ustl::RefCounted<Badge, ustl::sync::ThreadSafePolicy> {
    u64 const value;
    std::atomic<bool> revoked;
    std::atomic<u32> pending_calls;
};

class Handle {
    ustl::Arc<Badge> m_badge; ///< Empty for an unbadged handle.
};
```

- A badge is stamped by a mint from an unbadged handle that holds `Rights::Mint`, and the result does not hold `Mint`. So a badged handle is never badged again, and revocation is one flag, not a tree. Today's quota tree cascades further only when a process dies, which closing its handles already covers.
- Duplicating and transferring a handle keep its badge.
- `uandle_revoke` requires `Rights::Destroy` on the handle it is given (D3), so whoever mints a badge keeps that right on its own copy and leaves it off the copy it hands out.
- A revoked handle answers `BadHandle` to every use and can still be closed. A call that consumes handles consumes it and refuses with `BadHandle`, as it does with any handle it was given.
- Revoking ends the waits made through the badge's handles, as closing them would (`Cancelled`; decided 2026-12-22).
- Revocation takes back handles, not what was made through them: a mapping, a child of a VMO or a frame a ring imported stays.
- A mint keeps the rights of the source that the mask also names; `SameRights`, alone, keeps all. A badge of zero needs `Duplicate` and keeps the source's badge.

As a caller sees it:

| Handle is | Use | Close | Revoke |
|---|---|---|---|
| Live, with `Destroy` | Works | `Ok` | `Ok`, becomes revoked |
| Live, without `Destroy` | Works | `Ok` | `AccessDenied` |
| Live, unbadged, with `Destroy` | Works | `Ok` | `InvArgs` (object handles) |
| Revoked | `BadHandle` | `Ok` | `BadHandle` |
| Closed | `BadHandle` | `BadHandle` | `BadHandle` |

### Worked example

A server S serves clients A and B on one ring.

1. S calls `ring_create` and holds `R`, the receiving end.
2. S calls `uandle_mint(R, Write | Duplicate | Transfer | Destroy, 0xA)` and gets `ka`, a handle to the ring's endpoint carrying badge `0xA`. It gives A a duplicate without `Destroy`. Likewise for B.
3. A sends. The broker resolves A's target in A's handle table, takes a reference, and records the pending call with the badge.
4. S calls `uandle_revoke(ka, R)`. The badge is marked revoked, A's pending call is answered `Cancelled`, and `R` receives `BadgeRevoked`.
5. A's next `Send` is refused with `BadHandle`. B is not affected.

### Revocation against a call being recorded
The invariant: once `uandle_revoke` returns, no call under the badge is pending and none can be recorded.

- The sender, holding the server ring's `cq_lock`: add one to `pending_calls`, then read `revoked`; if set, undo and refuse; else write the pending record.
- The revoker: set `revoked`, then read `pending_calls`; if not zero, scan the rings under their `cq_lock` and claim each call under the badge.

With both pairs sequentially consistent, either the sender sees the flag or the revoker sees the count; in the second case the scan cannot pass the server's lock before the record is written. Claiming already makes each call answered once. When nothing is pending the revoker takes no ring lock, which is the case `docs/perf/261222/event-ring-call-completion.md` measured as 23% slower; the gain is to be measured.

### Telling the receiver from the senders
A handle keeps its object alive whatever its rights. If clients held handles to the ring itself, a dead server would leave the ring alive and its callers asleep. So a ring handle is the receiving end only, and minting from it, with or without a badge, yields a handle to the ring's endpoint (D2). When the last ring handle closes, `on_zero_handles` detaches the ring from its endpoints and answers its pending calls `PeerClosed`; an endpoint with no ring left answers `PeerClosed` to a `Send`. The ring holds the endpoint; the endpoint names its rings by id, so there is no reference cycle.

A visible change: `uandle_duplicate` of a ring handle no longer makes a sending handle.

### Handles carried by a message
`HandleTransfer` uses what `channel_write` uses: `remove_for_transfer` from the sender's table and `add` to the receiver's, with the boxes held for the length of a chain so that a failure can put them back. The receiver's table is the one the ring's receiving handle was last added to (D4), which the ring records. Table mutexes are taken before any ring spin lock.

### The path of a `Send`
Resolving a target takes the process's `HandleTable` mutex, where today it reads a per-process table without a lock. `ring_enter` takes the mutex once for a run of entries, takes a reference per distinct target, and releases it before routing. Under the mutex (D6), the new costs are one mutex round trip per `ring_enter` and one reference count per target. The one that matters: threads of one process entering different rings now meet on one lock. The lookup is measured (`docs/perf/261222/handle-lookup.md`): a thread alone pays little for the mutex, threads that look up at the same time pay much.

The handle arena has 4096 slots for the whole system (`HANDLE_ARENA_SLOTS`), and ring objects will now draw from it.

### Looking a handle up without the table mutex
Not chosen (D6): kept for if the mutex is ever seen to cost in a program. A later proposal, which removes the references too, is `.agents/tasks/handle-lockfree-lookup/DESIGN.md`.

Proposed by the user on 2026-12-22. Each arena slot gets a state word: its generation, its state (`Free`, `Live` or `Closing`) and the number of readers in it. The arena is backed up front and never given back, so the word is always safe to read.

| State | Event | Next |
|---|---|---|
| `Free` | A handle is installed | `Live`, no readers |
| `Live` | A reader pins it, the generation matching | `Live`, one reader more |
| `Live` | A reader unpins it | `Live`, one reader fewer |
| `Live` | It is closed or transferred | `Closing` |
| `Closing` | A reader tries to pin it | Refused, `BadHandle` |
| `Closing`, no readers | The closer goes on | Destroyed; `Free`, next generation |

A reader pins, checks the table koid, takes the object reference, reads the rights and unpins, with preemption off so that a closer never waits for a reader that is not running. Installing, closing and transferring keep the table mutex; only lookup goes without it, for every system call that takes a handle. Threads on different handles share nothing, unless their slots share a cache line; threads on one handle contend on its word as they already do on the object's reference count.

A bare occupied bit is not enough: between seeing it and taking the reference, another thread may close the handle and free the object. `CapTable` gets away with reading and checking the generation again because its entry is plain numbers; a `Handle` holds a counted pointer, and checking afterwards is too late. The other way out is deferred reclamation, which the kernel has only inside the interrupt subsystem.

### Order of work

| Step | What | Verified by |
|---|---|---|
| 0 | Measure a lookup with 1 and 4 threads: `CapTable`, `HandleTable` under its mutex, a pinned slot | Done 2026-12-22: `docs/perf/261222/handle-lookup.md` |
| 1 | Badge on `Handle`; `uandle_mint` and `uandle_revoke` work on object handles, a VMO first | Done 2026-12-22: `HandleRevoke` kernel tests, shell checks |
| 2a | The endpoint becomes a dispatcher; its capability branches go | The `EventRing` kernel tests, shell checks, `ipc.bench` |
| 2b | The ring becomes a dispatcher (D2, D7, D8); its capability branches go | The same |
| 3 | `HandleTransfer` on the handle table; frame entities go | Kernel tests, `kv_vault` |
| 4 | Sources become objects (D5) | Both images boot with their drivers |
| 5 | Delete `CapTable`, `DomainCapSpace`, `QuotaLedger` and the sandbox hook | `verify` |

Each step moves one kind of object completely, so no kind is ever reachable both ways.

A VMO and not a Channel is first (decided 2026-12-22). A channel handle carries no `Duplicate`, so a server could not both keep a handle to revoke with and give one away, and it can already cut a client off by closing its own end. Only an object whose first handle carries `Mint` can be badged; today that is a VMO.

### Step 2a, as built (2026-12-22, `a6fa91103`)

- `object::EndpointDispatcher` in `kernel/object`, a new `ObjectType`, holds what `EndpointRuntime` holds: up to 8 opaque worker ids, a count and a round-robin cursor. It knows nothing of rings. `MAX_ENDPOINTS`, `EndpointMeta` and the broker's endpoint pool go.
- A dead worker is skipped on selection, as today, and pruned on attach, so a ring's teardown need not find the endpoints it is attached to.
- Default rights: `Basic | Read | Write | Mint | Destroy`. Attach and detach need `Read` and `Destroy`; a send needs `Write`; a minted handle needs `Transfer` to be given away.
- A submission's target is decoded by its tag: capability, or the current process's handle table (a kernel test binds a table to its made-up domain). One lookup is kept for a run of entries to the same target.
- A badge gets a serial number; a pending call records it. Revoking a badge scans the rings and fails the calls under its number, checked again under the server ring's `cq_lock` when a call is recorded. The `pending_calls` counter above is left out until measured.
- An endpoint with no worker stays `Backpressured`, as today; `PeerClosed` is for step 2b.

### Step 2b, as built (2026-12-25)

- `object::EventRingDispatcher` in `kernel/object` (`ObjectType::EventRing = 65`), with default rights `Basic | Read | Write | Mint | Destroy`, owns the opaque packed ring id, a reference to its built-in `EndpointDispatcher`, a reference to its pinned backing `VmObject`, and an opaque teardown hook called in `on_zero_handles()`.
- `Dispatcher::mint_target()` redirects `HandleTable::mint()` on an `EventRingDispatcher` handle (with or without a badge) to its built-in `EndpointDispatcher`, while `HandleTable::duplicate()` keeps the receiving `EventRingDispatcher` handle (D2).
- `uandle_revoke` on an unbadged ring handle returns `Status::InvArgs` (D7); tearing down the ring happens when its last user handle closes via `on_zero_handles()`, which drains `sq_lock` before taking `m_lock` (`sq_lock -> m_lock -> cq_lock`), answers pending calls with `Status::PeerClosed`, unbinds bound actors, and releases the ring slot.
- `select_endpoint_worker_fast` distinguishes zero live workers (`Rejected` -> `Status::PeerClosed`) from all live workers full (`Backpressured`).
- `EventBroker` drops `m_rings`, `m_ring_vmos`, `RingMeta`, `find_ring_by_vmo_locked`, `validate_enter_cap`, and ring VMO import via `event_source_create` (D8). `kv_vault` now receives its duplicated `EventRingDispatcher` handle directly as `HandleType::User2`, and `EventBroker::enter_ring` lazily initializes `DomainCapSpace` on cold entry. `HandleTransfer` with `HANDLE_XFER_MINT_BADGE` now works on object handles via `HandleTable::mint()`.
- The `EventRing` and `HandleRevoke` kernel tests, `shell` checks (`dbg` and `rel`), and `ipc.bench` are updated; `ipc.bench` measurements can follow in a dedicated benchmark pass.

### Step 3, as built (2026-12-25)

- Removed `FrameObject` from `EventBroker` and `syscall::event_source_create`: deleted `MAX_FRAMES`, `FrameTag`, `FrameId`, `FrameMeta`, `m_frames`, `m_frame_vmos`, `precheck_import_vmo`, `import_vmo`, `register_frame_vmo`, `resolve_frame_vmo`, `FRAME_ECS_RIGHTS_MASK`, and `DoomedObjects::push_vmo`. Passing a VMO handle to `event_source_create` now returns `Status::BadType`.
- `PayloadMode::FrameSlice` now takes a real `VmoDispatcher` handle directly from the sender's `HandleTable` (requiring `Read | Duplicate`, plus `Transfer` across domains), validates slice bounds against `VmoDispatcher::size()`, and installs a duplicated read-only handle (`Rights::Read | (held & Rights::Map)`) in the receiver's `HandleTable`, making received slices directly mappable with `vma_map`.
- `PayloadMode::HandleTransfer` `Move` on object handles now uses `HandleTable::remove_for_transfer()` for atomic single-lock extraction with full rollback on failure (including multi-handle and `SQE_FLAG_CHAIN` rollbacks), supports `HANDLE_XFER_FRAME_SLICE` on `VmoDispatcher` handles, and requires `Rights::Transfer` for cross-domain `Duplicate`.

### Step 4a, as built (2026-12-25)

- Added opaque `InterruptDispatcher::RingSink` binding (`bind_ring` / `unbind_ring` / `deliver_ring_locked`) directly onto `object::InterruptDispatcher`, mutually exclusive with `PortDispatcher` and synchronous `wait()`, preserving `L1 -> L2 -> L3` lock ordering, oneshot unmask-on-ack semantics, and releasing the ring's reserved async completion credit exactly once on `unbind_ring()`, `destroy()`, or `line_revoked()`.
- Removed `HwToken` from `EventBroker` and `syscall::event_source_create`: deleted `MAX_HW_TOKENS`, `HwTokenTag`, `HwTokenId`, `HwTokenMeta`, `HwTokenRuntime`, `m_hw_tokens`, `m_hw_runtimes`, `SweepScratch::hw`, `create_virtual_hw_token`, `create_physical_hw_token`, `teardown_hw_token_runtime`, `route_hw_token_op`, `on_hw_interrupt`, `on_hw_line_revoked`, `EVENT_SOURCE_VIRTUAL_IRQ`, and `pack_irq_source_aux`. Passing an `RsrcKind::Irq` resource to `event_source_create` now returns `Status::BadType`.
- `commit_fast_inline_run` now routes `HwTokenOp::{Bind, Unbind, Ack, Trigger}` directly on `object::InterruptDispatcher` handles (`Rights::Read` for Bind/Unbind, `Rights::Write` for Ack, `Rights::Signal` for virtual Trigger), and `HandleTransfer` accepts `ObjectType::Interrupt` so servers can delegate interrupt handles with stripped rights (e.g. `Read | Write` without `Signal`).
- Switched `ddk::irq::take` (`virtio-blk`), `routing_checks`, `shell_tests` (`kv_vault`), `event_ring_test`, and `ipc_bench` to `ours::interrupt_create` / `InterruptDispatcher` handles directly.

### Step 4b, as built (2026-12-25)

- Added `object::TimerDispatcher` in `kernel/object` (`ObjectType::Timer = 66`, default rights `Basic | Read | Write | Destroy`), wrapping `time::Timer` with an opaque `RingSink` delivery target, asserting `Signals::Signaled` on expiry, serializing arm/cancel/teardown on `m_op_lock` with `m_timer.cancel()` outside `m_state_lock`, and releasing any unconsumed ring credit in `cancel()` and `on_zero_handles()`.
- Removed `TimerToken` and `SignalToken` completely from `EventBroker` and `syscall::event_source_create`: deleted `MAX_TIMERS`, `MAX_SIGNALS`, `TimerRuntime`, `SignalRuntime`, `m_timers`, `m_signals`, `m_timer_runtimes`, `m_signal_runtimes`, `create_timer_token`, `create_signal_token`, `teardown_timer_runtime`, `teardown_signal_runtime`, `route_signal_op`, `deliver_signal_event`, `unbind_actors_for_ring_locked`, and `DoomedObjects::push_disp`.
- `event_source_create(Uandle::Invalid, EVENT_SOURCE_TIMER, ...)` now creates a `TimerDispatcher` handle directly in the process's `HandleTable` without touching `EventBroker`; passing any object handle returns `Status::BadType`.
- `commit_fast_inline_run` routes `TimerOp::{ArmAbsolute, Cancel}` directly on `object::TimerDispatcher` handles (`Rights::Read`), leaving zero `0b01` capability types in `EventBroker`. Updated `shell_tests` to wait for `gen1_proc` termination via `object_wait_one`, and updated `EventRing.TimerDispatcherAndAtomicSqeChain` to verify timer expiry, signal assertion, cancel, and credit release on `on_zero_handles()`.

### Step 5, as built (2026-12-25)

- Removed all remaining `CapTable`, `DomainCapSpace`, `QuotaLedger`, `MAX_DOMAINS = 64`, `is_cap_uandle` (`0b01`), and `ecs_cap` dependencies from `EventBroker`, `cap_uandle.hpp`, `kernel/lib/event_ring_k/BUILD.gn`, and `kernel/lib/syscall/src/{handle,process,event_ring}.cpp`.
- Removed `ProcessDispatcher::sandbox_token()`, `set_sandbox_teardown_hook()`, `m_sandbox_token`, and `start_with_raw_arg1()` from `kernel/object/process_dispatcher.{hpp,cpp}`; process exit now tears down all EventRing resources purely through `m_handle_table->clean()` and `EventRingDispatcher::on_zero_handles()`.
- `RingRuntime` now stores its receiving `ustl::Arc<object::HandleTable>` (with an atomic `receiver_table_koid` fast check) directly, eliminating the 64-process domain ceiling; `EventRingDispatcher::~EventRingDispatcher()` also guards `teardown_once()` so even failed creation before handle insertion releases its ring slot.
- Updated `event_ring_test.cpp` (adding `MoreThanSixtyFourTablesCanUseEventRings`) and `ipc_bench.cpp` to pass `HandleTable` directly without synthetic domains or `reclaim_domain`.

### Counterparts
A badge on a shared receiving end is seL4's `seL4_CNode_Mint`, and revoking it is `seL4_CNode_Revoke`. Zircon has neither: a server holds one channel per client and closes it. This is a departure from Zircon, to be recorded in the layering reference if accepted.

## Alternatives considered
- **`CapTable` as the only table.** Keeps the lock-free lookup. Every system call that takes a handle is rewritten, and waits, handle counts and `on_zero_handles`, which are built on `Handle`, have to be rebuilt.
- **Keep both.** No work now; the costs under Problem stay and grow with each user.
- **No badges: one ring or channel per client.** No new mechanism, but a server can no longer serve many clients on one queue and tell them apart, which is what an endpoint is for.

## Decisions

| Decision | Options | Recommendation | User's prediction | Decided |
|---|---|---|---|---|
| D1. Which table survives | (a) the object layer's `HandleTable`; (b) `CapTable`; (c) both | (a) | None | (a), 2026-12-22: the user asked for this design |
| D2. How a ring's receiver is told from its senders | (a) senders hold the endpoint object, ring handles only receive; (b) one object that counts handles holding `Read` | (a): a sender keeping a dead receiver alive cannot be expressed | None | (a), 2026-12-22 |
| D3. Revocation | (a) keep, and require `Rights::Destroy` on the handle passed to `uandle_revoke`; (b) keep, no right, as today; (c) drop until a program needs it | (a) | None | (a), 2026-12-22 |
| D4. Where handles sent to a ring go | (a) added at send time to the table the receiving handle was last added to, as today; (b) held in the ring and added at `ring_enter` | (a) | None | (a), 2026-12-22 |
| D5. Interrupt, timer and signal tokens | (a) interrupt objects bind to a ring, timers become an object, the signal token goes once a ring waits on handles; (b) wrap each token in a dispatcher unchanged | (a): (b) keeps a second interrupt object | None | (a), 2026-12-22 |
| D6. Lookup of a handle | (a) the table mutex, once per run of entries; (b) a state word with a reader count in each slot; (c) deferred reclamation | (b) if step 0 shows the mutex costing; (c) needs a mechanism the kernel does not have | None | (a), 2026-12-22 |
| D7. `uandle_revoke` on an unbadged ring or endpoint handle | (a) `InvArgs`, as for every object; the object goes when its last handle does; (b) destroy it at once, as today | (a): one rule; a ring handle that was passed on cannot be torn down by force | None | (a), 2026-12-22 |
| D8. How another process becomes a ring's receiver | (a) it is given the ring handle; importing a ring from its memory goes; (b) keep the import, returning a handle to the same ring | (a): mapping a ring's memory is then not receiving on it | None | (a), 2026-12-22 |

Read from the code while preparing step 2 (2026-12-22):

- D4 says handles go to the table the receiving handle was last added to, "as today". Today it is the process that last entered the ring, or was last given a receiving capability; the last `ring_enter` is what is kept.
- `kv_vault` is given its ring as a memory handle and exchanges it with `event_source_create`. That is the import D8 removes.
## Testing and verification
Kernel tests for mint and revoke on a VMO: badge kept by duplicate and transfer, `Mint` stripped, a revoked handle refused and closable, a wait ended; from step 2, a pending call answered `Cancelled`. The existing `EventRing` tests move from made-up domain numbers to handle tables and keep their expectations, apart from the changes named above. `ipc.bench` before and after each of steps 2 to 4, on an emulator; hardware numbers cannot be had yet.

## Open questions
- `system/lib/event_ring/include/event_ring/router.hpp`, the host-side simulation, is built on `ecs_cap`: rewrite it on plain containers, or keep the library for tests only.
- Whether 4096 handle slots are enough, or the arena needs its commit path first.
- The unbuilt steps of `event-ring-channel-binding` assume a ring is not a kernel object; they are to be revised after D2.
- Whether a ring message may carry a Channel, a Port or an interrupt handle, which `HandleTransfer` refuses today.
- While a ring's receiving handle is in no table, travelling in a message, a send that carries a handle has nowhere to put it.
- The limit of 128 capabilities per badge goes with the quota ledger: whether a per-client limit is wanted.
