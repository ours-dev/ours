# kernel-cpp-design-review: OBJ: kernel/object, kernel/lib/{syscall,userabi,ecs_cap,event_ring_k,ktl}

All paths are relative to the repository root. `broker.cpp` is `kernel/lib/event_ring_k/src/event_broker.cpp`, `broker.hpp` is `kernel/lib/event_ring_k/include/event_ring_k/event_broker.hpp`. Everything here comes from reading. Nothing was built, run or measured (the brief forbids builds), so no bug below has been reproduced. `verified` means every step of the path was read in the code; `judgement` means it was not possible to settle by reading.

## Coverage

- **Read fully**: every `.hpp`/`.cpp` in `kernel/object`; `kernel/lib/event_ring_k` (broker, `cap_uandle.hpp`); `kernel/lib/ktl`; `kernel/lib/ecs_cap` pools, quota and capability table; `kernel/lib/userabi/src/userboot.cpp`; `kernel/lib/syscall/src` except the two tails below.
- **Skimmed**: ring-3 `userabi/userboot/userboot.cpp`, `vdso/clock.cpp`, `vdso_export.hpp`, `userabi/src/resource.cpp`.
- **Tails not read**: last ~10 lines of `syscall/src/task.cpp`, `syscall/src/exception.cpp` from ~160.
- **Not opened**: `syscall/test/fault_probe`, `vdso.S`, `gen_published_table.py`, `ecs_cap/entity_id` and its tests, `docs/architecture/object/handle-lookup.md`, `docs/repairs/*/ktl.md` and `userabi.md`.
- **Read outside the area for context**: `sync/event.cpp`, the mutex slow path, `time/timer.hpp`.

## Shape of the subsystem

- `Dispatcher` is a non-virtual, reference-counted base with a type tag, a signal word and an observer list under one `sync::Mutex`. `Handle` carries rights, badge and quota account; `HandleTable` is one intrusive list per process, checked through a global static `HandleArena`.
- `kernel/lib/syscall` resolves handles, copies user memory and calls one dispatcher method. It owns no state.
- `EventBroker` is a singleton with 64 fixed `RingRuntime` slots. It owns ring liveness, the submission cursor, the completion queue ledger, one-shot reply slots and each ring's receiver table. `EventRingDispatcher` holds only a packed ring id.
- `InterruptDispatcher` and `TimerDispatcher` deliver into a ring through a `RingSink` (two function pointers, a `void *` and an id), so `kernel/object` does not depend on the broker.
- `kernel/lib/userabi` starts the first process and hands it the startup handles.
- `kernel/lib/ecs_cap` (generational SoA pools, quota ledger, capability table) has no user in the kernel. Its users are the host-side `system/lib/event_ring/.../router.hpp`, tests and benches.

## Section C: where objects meet data-oriented layouts

| Data | Layout today | Access pattern found | Fits? |
|---|---|---|---|
| `HandleArena` (`kernel/object/handle.cpp:44-168`) | Live words in an array of their own, apart from 56-byte `Handle` slots | A lookup validates one value; nothing walks slots in bulk | Yes. Keep; lookup cost belongs to `handle-lockfree-lookup` |
| Reply slots in `RingRuntime` (`broker.hpp:232-234`) | One 64-bit used mask, 64 generations, 64 entries | Find-first-free, claim by index, sweep of set bits on revoke and teardown | Yes. The one real DOP piece in the kernel; its operations are written out by hand (OBJ-14) |
| `RingRuntime` as a whole (`broker.hpp:214-238`) | One struct, `alignas(64)` as a whole, fields in lock order | Three writers with different patterns | Mixed, see OBJ-10 |
| `HandleTable::m_handles` | Intrusive list | Only walked by `clean()`; lookups go through the arena | Yes |
| `EndpointDispatcher` workers | Fixed array of atomic ids | Scan of at most 8 per unbadged send | Yes |
| `ecs_cap` pools | SoA with bitmaps | No bulk access in the kernel, because no kernel user | Question below, recorded by `capability-merge` |

There is no place in this area where an array-of-structs is walked in bulk and would gain from being split. The convergence problem is the opposite one: the broker is data-oriented in storage but has no type for its three ledgers (completion slots, set-aside slots, reply slots), so their invariants are open-coded at every use. OBJ-1, OBJ-3 and OBJ-7 are what that has cost.

## Findings

### Bugs

### OBJ-1 [Bug] [High] A completion slot is set aside without checking that one is free, so answers, timers and interrupts are lost without a trace

- **Where**: `broker.cpp:98-105` (`reserve_async_slots`); loss at `broker.cpp:890-899`, `143-146`, `1600-1604`, `371-376`; interrupts at `kernel/object/interrupt_dispatcher.cpp:260-265`, `294-302`, `498-499`.
- **What**: the grant is limited only by `reserved < cap - 1`. Entries already in the queue and not yet drained (`kernel_cq_tail - head`) are not looked at, so `total_free >= reserved` does not hold.
- **Failing sequence** (client ring capacity 16):
  1. The client sends 15 calls. All are granted, reserved = 15.
  2. The server answers all 15. Used = 15, reserved = 0. The client does not drain.
  3. The client sends 15 more. All are granted, reserved = 15, although one slot is free.
  4. The server answers 15. Line 892 cuts `pushed` to 1; 14 answers are dropped after their calls were claimed, and `Delivered` is returned to the server.
  5. The client waits for those 14 calls for ever.
- **Variants**: one-way messages can fill the queue first. A timer completion is dropped with its set-aside slot given back. An interrupt that cannot be delivered moves to `NeedAck` with no completion, so the driver never acks and the line stays masked.
- **Evidence it is wrong, not a chosen limit**: it contradicts invariant 3 in `broker.hpp:46-51` and `docs/changes/261222/event-ring.md` ("A reply is never backpressured"). The comments at `broker.cpp:890` ("Short only if the caller moved its head backwards") and `141-142` are false in step 4. The test `CallsBeyondTheReplyRingsRoomStayQueued` (`kernel/tests/event_ring_test.cpp:1726`) starts from an empty queue, so it does not reach this.
- **Refutation tried**: a user library that drains its queue before every send never reaches step 3. The kernel's guarantee still fails, and a program can trigger it on itself.
- **Status**: verified by code path. Related record: `docs/changes/261222/event-ring.md` notes only the narrower case of an interrupt acked before its completion was drained. Collides with `event-ring-v2` (its "zero silent packet loss" claim).

### OBJ-2 [Bug] [High] An expiring timer raises signals from interrupt context through a Mutex

- **Where**: `kernel/object/timer_dispatcher.cpp:108-110` -> `kernel/object/dispatcher.cpp:151-154` (`Guard guard{get_lock()}`, a `sync::Mutex`). The handler "Runs in interrupt context": `kernel/include/ours/time/timer.hpp:176`, `:206`. `dispatcher.hpp:154-155` says `update_state()` is thread context only and that a timer is meant to defer.
- **Failing sequence**:
  1. A thread on CPU 0 holds the timer object's lock, for example in `attach_observer()` for `object_wait`, `detach_observer()`, or `cancel()` -> `update_state()`.
  2. The timer interrupt fires on CPU 0 and runs `on_timer_expired()`.
  3. Debug build: `kernel/kernel/sync/mutex.cpp:137` asserts, "a thread acquires a mutex it already holds". Release build: the interrupted thread queues behind itself and never runs again.
- **Variant**: if a thread on another CPU holds the lock, the interrupt handler spins and may then park the thread it interrupted. Observers called from there take `PortDispatcher::m_port_lock`, a Mutex as well.
- **Refutation tried**: with the lock free the fast path succeeds, which is why the existing timer tests pass.
- **Status**: verified by code path. No record found. `event-ring-v2/DESIGN.md:44` settled that the timer posts its completion from interrupt context; that part uses a spin lock and is not the problem.

### OBJ-3 [Bug] [High] Reusing a ring slot resets waiter counts that threads of the old ring still hold, so a wakeup is lost

- **Where**: `broker.cpp:488` and `:496` (reset in `activate_ring_runtime`); decrements with no generation check at `:1913-1918` and `:1869`; the counts decide whether to signal at `:336`, `:906`, `:1185` and `:1673`.
- **Failing sequence**:
  1. T1 waits in ring slot i, `cq_waiters` = 1.
  2. Another thread closes the last handle of the ring. Teardown signals and frees slot i. T1 is runnable but has not run.
  3. A new ring is created in slot i, `cq_waiters` = 0. T3 enters it and waits, `cq_waiters` = 1.
  4. T1 runs and decrements the count to 0.
  5. A completion arrives. `cq_waiters > 0` is false, so nobody is signalled. T3 sleeps with a completion ready.
- **Variants**: the old waiter's `fetch_sub` on `space_waiters` wraps 0 to 0xFFFFFFFF, and the next waiter's increment makes it 0, so line 1673 skips the signal. T1 can also be between line 1909 and its wait when `activate` calls `unsignal()` at `:497`, and then parks on the new ring's event.
- **Refutation tried**: the system call keeps the dispatcher alive by reference, but teardown runs on the last handle, not the last reference.
- **Status**: verified by code path. No record found.

### OBJ-4 [Bug] [Medium] A sender waiting for space can erase the wakeup meant for it

- **Where**: `broker.cpp:1849-1867` (sender), `:1671-1675` (ring owner; signals without `cq_lock`).
- **Failing sequence**:
  1. The sender adds itself to `space_waiters` and, under `cq_lock`, reads `head`: full.
  2. The owner advances `head` in user memory, enters the kernel, sees a waiter and signals `space_wake_event`.
  3. The sender reaches line 1861 and calls `unsignal()`, then waits.
  4. The owner finds its completion queue empty and waits too. If this sender was the only one feeding it, both sleep for ever.
- **Refutation tried**: any later entry by the owner signals again, so the hang needs the owner to handle its whole batch before one entry (a consumer of one-way messages does).
- **Status**: verified by code path. No record found.

### OBJ-5 [Bug] [Medium] A rolled-back transfer of a ring leaves the ring delivering handles into the other process

- **Where**: `broker.cpp:2122-2126` sets the ring's receiver table while the chain is only prepared; `rollback_delegated_payload` (`:1941-1961`) puts the handles back and never restores it. Only the owner's next entry repairs it (`:1668-1670`).
- **Failing sequence**:
  1. A submits a chain: move ring R to server S, then a send to an endpoint with no worker.
  2. The second step is refused. A has R again, but R's receiver table is S's.
  3. Before A enters R, a client sends R a `HandleTransfer` or a `FrameSlice`. Line 1573 resolves S's table, and the handles are installed there.
- **Result**: S holds capabilities nobody gave it, and A receives numbers that name nothing.
- **Status**: verified by code path. No record found. `capability-merge` decided that the ring stores its receiver table; this finding is about the failure path only.

### OBJ-6 [Bug] [Medium] With an even number of workers, an unbadged batch goes entirely to one of them

- **Where**: `broker.cpp:777-778` takes a turn for every entry; `:1036-1040` ends the run when the turn chose another worker, after that turn has been used.
- **Failing sequence** (two workers, unbadged handle): entry 0 takes turn 0 and goes to W0. Entry 1 takes turn 1, W1, which ends the run. The next run looks at entry 1 again, takes turn 2 and goes to W0. Entry 2 takes turn 3, ends the run, then takes turn 4: W0. W1 gets nothing until W0 is full.
- **Second effect**: every run has length 1, so the handle lookup and both completion-queue locks are paid per entry, which defeats the coalescing.
- **Refutation tried**: badged senders are spread by hash and are unaffected; the multi-worker test (`kernel/tests/event_ring_test.cpp:1082`) uses badged handles only.
- **Status**: verified by code path. Interacts with `docs/repairs/261222/event-ring.md` #4 (repeated lookups).

### Examined and refuted

- `enter_ring` returns `PeerClosed`, `Cancelled`, `BadState` and `BadHandle` without writing the delivered count (`broker.cpp:1692`, `:1854`, `:1885`, `:1890`, `:1896`), even after some entries were delivered. Not counted as a bug: `syscall/src/event_ring.cpp:231-233` copies counts out only for `Ok`, `TimeOut` and `ShouldWait`, and the program can read the progress from its submission queue's head.
- A credit leak when `arm_ring()` answers `Cancelled`: the caller releases it (`broker.cpp:1324-1327`).

### Recorded earlier and still in the code (not counted)

- The `WaitSend` spin when a server's 64 reply slots are used up while its queue has room (`broker.cpp:1157-1165` then `:1860`): `docs/changes/261222/event-ring.md:138` and `:204`. Worth raising again: with an infinite deadline the loop never reaches a wait, so killing the thread does not end it.
- `~Handle` notifies `on_zero_handles` before the refund (`handle.cpp:239-247`): `docs/repairs/260926/object.md` #1.
- `MessagePacket` zeroing, cookie and three allocations: `docs/repairs/261005/object.md` #1-3. The 64-slot array of taken handles: `docs/repairs/261005/syscall.md` #1.

### Design findings (requirement, state, harm and constraints only)

### OBJ-7 [D] [High] Whether a ring is alive is recorded in five places

- **Requirement**: for any thread holding a ring id, one answer to "is this still my ring", also for threads that were asleep across a teardown.
- **Current state**: `RingSlot::occupied` and `generation` under `m_lock` (`broker.hpp:174-177`); `fast_generation`, atomic (`:216`); `live_generation` under `cq_lock` (`:225`); `sq_base == nullptr` under `sq_lock` (`:219`); `receiver_table` present or empty (`:221`). They change one after another in `destroy_ring` (`broker.cpp:444-472`), `teardown_ring_runtime` (`:502-537`) and `activate_ring_runtime` (`:474-500`). `receiver_table` is used only under `m_lock` but has no `TA_GUARDED`, and its id is mirrored in `receiver_table_koid`.
- **Harm**: OBJ-3 (counts and events belong to no generation) and OBJ-5 (the receiver table belongs to no committed owner). `destroy_ring` also clears `fast_generation` and `sq_base` (`:452-457`) before it checks that the id is the live one (`:461`); today only the once-only teardown in `EventRingDispatcher` makes that safe.
- **Constraints**: the order `sq_lock -> m_lock -> ... -> cq_lock`; delivery from interrupt context may take only `cq_lock`; the lock-free check at entry is on the hot path.
- **Collision**: `event-ring-v2` settled the per-ring leaf lock and fixed slots.

### OBJ-8 [D] [High] A set-aside completion slot is a bare count that no type owns

- **Requirement**: a slot set aside for an armed timer, an armed interrupt or a pending call is used or given back exactly once, and an imbalance is noticed.
- **Current state**: one `u32` (`broker.hpp:230`), raised at `broker.cpp:104` and lowered at `:117-121`, `:333-335` and `:901-905`, all of which clamp to 0. The obligation travels as a `RingSink` of two function pointers, a `void *`, an id and a key, copied by value and defined twice with different signatures (`interrupt_dispatcher.hpp:142-156`, `timer_dispatcher.hpp:51-70`). "Give back once" is done by copy-and-clear at `timer_dispatcher.cpp:36-46`, `:64-73`, `:84-92`, `:100-107` and `interrupt_dispatcher.cpp:336-369`, `:395-399`, `:507-525`. `push_cqe_to_ring(id, cqe, bool, bool)` allows "take a set-aside slot without using one".
- **Harm**: the clamps turn a double release into a silent theft of another call's slot. OBJ-1 is the same ledger with a wrong bound.
- **Constraints**: release and delivery run in interrupt context; `kernel/object` may not depend on the broker; a sink must not keep the ring alive.
- **Collision**: the sinks are built as `capability-merge` steps 4a and 4b recorded; the reserved count is `event-ring-v2`'s.

### OBJ-9 [D] [Medium] An interrupt's delivery target is one choice spread over four members

- **Requirement**: an interrupt goes to nobody, a waiter, a port or a ring, never two, and each state rule is stated once.
- **Current state**: `m_port`, `m_ring_sink`, `m_waiter` and `m_port_packet` beside `m_state`. `m_port || m_ring_sink.bound()` or its negation decides at `interrupt_dispatcher.cpp:84`, `:253-266`, `:347-365`, `:389-400`, `:419`, `:490`, `:542`, `:555`. `bind_ring` (`:477-502`) is a second copy of `bind` (`:404-441`), and the second copy has lost the reasons in the comments. The two members can both be set as far as the types go.
- **Harm**: the copies already differ. `unbind` returns an undelivered interrupt to `Triggered` (`:469-473`); `unbind_ring` (`:504-527`) leaves `NeedAck` whether or not the completion was ever queued, so the same history gives two states. No lost interrupt was shown from this alone: the recorded time stays, and a later wait can still find it.
- **Constraints**: lock levels L1 -> L2 -> L3; the last port reference may not be dropped under the spin lock; the embedded packet cannot be allocated.
- **Collision**: `capability-merge` step 4a.

### OBJ-10 [D] [Medium] `RingRuntime` keeps words read by every sender beside words its owner writes

- **Requirement**: a send to a ring should not slow down because that ring's owner is submitting, and the reverse.
- **Access pattern**: every sender reads the destination's `fast_generation` for each entry (`ring_is_live`, `broker.cpp:771`, `:782`). The owner writes `sq_lock` on every entry to the kernel, and blocked senders write `space_waiters`. All of them sit in the first members (`broker.hpp:215-221`), and only the struct as a whole is aligned. With several workers, `ring_unreserved_free` (`broker.cpp:788`) takes the destination's `cq_lock` once to look and `:1119` takes it again to commit.
- **Harm**: `judgement`. The offsets were not computed and no counter was read. The double lock is `verified`; its cost was not measured.
- **Constraints**: 64 slots are static storage; `event-ring-v2` settled the lock split. The scan of all 64 rings on revoke is recorded in `docs/changes/261222/event-ring.md`.

### OBJ-11 [D] [Medium] Handle lookups answer with a Status and up to three out-parameters

- **Requirement**: a caller cannot use an object, its rights or its badge from a lookup that failed.
- **Current state**: `handle_table.hpp:101-184` in seven shapes: `get_dispatcher`, `get_dispatcher_with_rights`, `get_untyped` (badge optional by null pointer), `duplicate`, `mint`, `get_revocable`, `remove_as`, plus `remove_for_transfer(pointer, count, channel, out array)`. About 60 calls in `kernel/lib/syscall`, 6 in the broker, 20 in kernel tests, 11 in benches. Each needs a declared variable, a five-line `if` and an early return; `get_dispatcher` itself makes a dummy `Rights` to pass on.
- **Harm**: no wrong use found. The cost is repetition, and the pre-initialised `Rights::None` at every caller is a second place that states the failure value.
- **Why D**: whether a lookup returns an owned reference or a borrow is the open question of `handle-lockfree-lookup` (E1-E4), so the return type cannot be settled first. The known defect of `Result` returned through memory (`docs/repairs/261003/ustl.md`) applies on this hot path.

### OBJ-12 [D] [Medium] Delegated handles are live in the receiver's table before the message is

- **Requirement**: a message and its handles arrive together or not at all.
- **Current state**: `prepare_delegated_payload` installs into the destination table at `broker.cpp:1997` and `:2127`; the completions are pushed from `:1589`; a failure closes the handles again at `:1948`. System calls do it the other way round: the value goes out first, then the handle goes in (design 4.1).
- **Harm**: `judgement`. Between the two, another thread of the receiver can use, duplicate or close a handle by its value, and the rollback then closes or misses it: with a move at unchanged rights the original itself was installed (`:2089`), so if the receiver closed it first, neither side has it any more (`:1948-1954`). The receiver has to guess a value, so this is reachable but not by accident.
- **Constraints**: the completion must carry the final handle values; the table lock is a Mutex and may not be taken under `cq_lock`.
- **Collision**: chained transactions are `event-ring-v2`'s design.

### OBJ-13 [D] [Low] A pager proxy's cycle is a set of flags plus two implicit states

- **Requirement**: the Complete packet is sent once, and the reference cycle is cut exactly when neither side can still use the proxy.
- **Current state**: `PacketOut`, `CompletePending`, `SourceClosed`, `PortGone` and `PagerClosed` (`pager_proxy.hpp:132-145`), plus `m_active == &m_complete` and whether `m_complete` is queued. Transitions are in five functions, `pager_proxy.cpp:161-310`; `CompletePending` is cleared in three of them.
- **Harm**: `judgement`. No reachable invalid state was found. Combinations such as `m_active != nullptr` without `PacketOut` are representable and ruled out only by reading all five functions.
- **Constraints**: `m_lock` before the pager's list lock; `on_pager_close` must drop the lock around `source->close()`.

### Local findings

These change no semantics, state, lock or lifetime. OBJ-19, OBJ-21 and OBJ-22 change the spelling of in-kernel signatures only, not what they do.

### OBJ-14 [L] [Medium] The completion ledger and the reply slots are open-coded in the broker

- **Where**: free-space arithmetic at `broker.cpp:288-295`, `:309-327`, `:881-889`, `:1123-1135`, `:1856-1860`, `:1887-1897`, with four different sets of corruption checks (line 291 treats a corrupt queue as full, `:317` and `:886` as an error, `:1859` as full). Clearing a reply slot and bumping its generation: `:161-162`, `:188-189`, `:852-854`, and in `drop_replies_for_ring_locked` near `:2149`. Giving one out: `:1167-1176` and `:1546-1558`. Resetting odd generations: `:490-494` and `:517-521`.
- **Status**: verified.
- **Replacement**: two private value types over the same members, used under the same `cq_lock`:

```cpp
// before, 4 sites
rt.reply_used_mask &= ~bit;
rt.reply_gens[slot] = (gen + 1u) & REPLY_GENERATION_MASK;

// after
class ReplySlots {
  public:
    auto put(LocalReplyEntry entry) -> ustl::Option<ReplyName>;           // slot and generation
    auto claim(ReplyName name) -> ustl::Option<LocalReplyEntry>;          // clears and bumps
    template <std::predicate<LocalReplyEntry const &> F>
    auto claim_first(F &&match) -> ustl::Option<LocalReplyEntry>;         // the revoke sweep
    auto retire_all() -> void;
};
// and one CqUsage snapshot (used, free, unreserved) that the six sites read
```

- **Sites**: 6 for the arithmetic, 8 for the slots. Do it before or with a fix of OBJ-1, which today would have to be made in several places.

### OBJ-15 [L] [High] Handing a new handle to a program is written out by hand in every creating system call

- **Where**: the sequence make -> `NoResource` -> copy the value out -> add. A helper exists twice, `kernel/lib/syscall/src/bti.cpp:34-49` and `pager.cpp:25-39`. `copy_to_user(table.value_of(...))` appears 26 times in 14 files: vmo 4, event_ring 5, channel 2, process 2, task 2, exception 2, bti 2, and one each in handle, interrupt, object, pager, port, sampler and vma.
- **Why it matters**: the order is a security rule (design 4.1), stated in comments and kept by copying. `process_create` and `event_ring_create` also have to roll back a pair.
- **Status**: verified. No copy with the wrong order was found.
- **Replacement**: one private header in `kernel/lib/syscall/src`:

```cpp
// before: 14 lines, e.g. vmo.cpp:34-44
// after
return publish(ustl::move(vmo), rights, out);

template <typename T>
auto publish(KernelHandle<T> object, Rights rights, UserOutPtr<Uandle> out) -> Status;
auto publish(ustl::Box<object::Handle> handle, UserOutPtr<Uandle> out) -> Status;   // duplicate, mint
```

  A two-handle form covers channel, process and event ring. `vma_allocate` keeps its own undo.

### OBJ-16 [L] [Medium] The startup handles are two parallel arrays with a literal size that is exactly full

- **Where**: `kernel/lib/userabi/src/userboot.cpp:488-635`, `handles[17]` and `infos[17]`, about 15 repeats of assign, test, `infos[count++]`. With every optional handle present the count is 17: root VMA, process, job, vmex, vDSO, clock page, debug, sampling, iommu, irq, ioport, mmio, acpi, counters, counter names, crash record, boot image. Ring-3 `kernel/lib/userabi/userboot/userboot.cpp:309-319` does the same with 16, of which it can use 16.
- **Harm**: nothing checks `count`. The next startup handle writes past both arrays, and only on a boot that has a crash record and debug reads enabled.
- **Status**: verified by counting. Not a bug today.
- **Replacement**: one class for both, with the pair kept together and the capacity checked:

```cpp
class StartupHandles {
  public:
    auto add(ustl::Box<object::Handle> handle, HandleType type, u16 arg = 0) -> Status;
  private:
    ustl::collections::StaticVec<ustl::Box<object::Handle>, MAX> m_handles;
    ustl::collections::StaticVec<u32, MAX> m_infos;
};
```

  The boot image's info goes in before its handle, so that slot needs a two-step form. Sites: 2 functions.

### OBJ-17 [L] [Medium] A handle's quota charge is undone by hand on each failure path

- **Where**: `kernel/object/handle.cpp:182-194` (`charge_current(bool *refused)`, an empty `Arc` meaning either "no charge needed" or "refused"), and the same ten lines of charge, reserve, refund at `:288-299`, `:311-322` and `:359-370`.
- **Status**: verified; all three refund today.
- **Replacement**: a move-only charge returned as `ustl::Option`, which refunds unless it is moved into the handle:

```cpp
auto charge = Charge::current();              // Option<Charge>; a kernel-made handle gets an empty one
if (!charge) return {};
auto const slot = reserve_slot();
if (!slot) return {};                         // ~Charge refunds
return emplace(*slot, move(dispatcher), rights, move(*charge), {});
```

- **Sites**: 3. Keep the order in `~Handle` as it is; that is `docs/repairs/260926/object.md` #1.

### OBJ-18 [L] [Low] Byte buffers with `reinterpret_cast` stand in for a fixed-capacity vector, and routing helpers return through several pointers

- **Where**: `broker.cpp:818-820`, `:924-926`, `:1697-1699`: raw storage, a cast and a separate length. In the first two, objects are created by assignment into raw bytes (`run[run_len++] = CompletionEntry{...}`), and `PendingSend` has default member initialisers. Out-pointers: `commit_fast_inline_run` (outcome + 2), `commit_chain_transaction` (outcome + 2), `select_endpoint_worker_fast` (`std::expected` and an out-pointer), `claim_reply` (bool + 1), `unpack_reply_uandle` (bool + 3), `resolve_ring`, `resolve_endpoint`.
- **Status**: verified.
- **Replacement**: `ustl::collections::StaticVec<CompletionEntry, 16>` (it does not touch unused slots, which is what the raw buffer was for); `struct RunResult { RouteOutcome outcome; u32 committed; RingId blocked_on; }`; `ustl::Option<ReplyName>` for the unpack; an `enum class SlotUse { Unreserved, KeepReserved, ConsumeReserved }` instead of two bools in `push_cqe_to_ring`. Private to the broker: 3 buffers, 7 helpers.
- **Check**: `RunResult` is 16 bytes and comes back in registers; the wider ones should be looked at in the generated code, since this is the send path.

### OBJ-19 [L] [Medium] Object factories return a Status and fill a handle and rights through pointers in some files, references in others

- **Where**: about 20 factories in `kernel/object/include/ours/object`. References: `vmo_dispatcher.hpp:37-105` (6), `vma_dispatcher.hpp:77`, `bti_dispatcher.hpp:86`, `iommu_dispatcher.hpp:35`, `pager_dispatcher.hpp:47`, `process_dispatcher.hpp:44`, `:48`. Pointers: `port:201`, `timer:64`, `endpoint:39`, `sampler:52`, `event_ring:40`, `channel:44`, `interrupt_event:64`, `virtual_interrupt:37`. One of each in the same signature: `resource_dispatcher.hpp:57`.
- **Harm**: callers must declare both variables first; `userboot.cpp:335`, `:389`, `:420`, `:714`, `:984`, `:1055-1056`, `:1191` and `kernel/lib/kelfload/src/loader.cpp:130` declare `Rights` uninitialised, so reading it after a failed create is undefined. No such read was found.
- **Status**: verified.
- **Replacement**: `static auto create(...) -> ktl::Result<Created<Self>>` with `struct Created { KernelHandle<T> handle; Rights rights; }`. `VmaDispatcher::map` already returns a `Result`. About 45 call sites in the kernel and 80 in tests. Creation is a slow path, so the known `Result` defect does not matter. OBJ-15's `publish` can then take a `Created<T>`.

### OBJ-20 [L] [Low] Read, write and execute are translated between four flag types bit by bit

- **Where**: `kernel/object/vma_dispatcher.cpp:56-64`, `:209-217`, `:324-332`; `kernel/lib/syscall/src/vma.cpp:53-61`, `:168-176`. `KNOWN_VM_OPTIONS` at `vma.cpp:19` is `(1U << 15) - 1`, so a new option above bit 14 is refused until someone remembers this line.
- **Status**: verified.
- **Replacement**: one `constexpr` table of `{VmOptions, mm::VmaFlags, Rights}` rows and a `template <typename To, typename From> constexpr auto translate(From) -> To`; the known mask spelled as the union of the named options. 5 sites.

### OBJ-21 [L] [Low] A callback with a `void *` context where a template parameter does

- **Where**: `JobDispatcher::for_each_debugger(void *context, DebuggerVisitor)` (`job_dispatcher.hpp:75-84`, `job_dispatcher.cpp:137-155`), one caller, `thread_dispatcher.cpp:422-442`, which needs a local `Report` struct and a cast because the lambda may not capture.
- **Status**: verified.
- **Replacement**: `template <std::predicate<Exceptionate &> F> auto for_each_debugger(F &&visit)` over a private `snapshot_debuggers()`; the caller captures `this` and the exception. 1 site.

### OBJ-22 [L] [Low] `attach_observer` and `detach_observer` return a Status that is always Ok

- **Where**: `kernel/object/dispatcher.cpp:74-95` and `:124-138`. `detach_observer` also fills an optional `Signals *`, which two callers declare only to ignore (`wait.cpp:70`, `port_dispatcher.cpp:283`). `HandleTable::attach_observer` checks the constant (`handle_table.cpp:293-300`).
- **Status**: verified. `attach_port_observer` can fail and keeps its Status.
- **Replacement**: `attach_observer(...) -> void` and `detach_observer(SignalObserver &) -> Signals`. 2 attach calls and 4 detach calls, one of each in tests.

## Repeated patterns worth one sweep

| Pattern | Count | Example |
|---|---|---|
| Publish a new handle by hand | 26 copies of the value in 14 files | `syscall/src/vmo.cpp:34-44` (OBJ-15) |
| Declare an `Arc`, look up, return on error | ~60 in `kernel/lib/syscall` | `syscall/src/vmo.cpp:88-93` (waits for OBJ-11) |
| Factory with `KernelHandle` and `Rights` outs | ~20 declarations, ~45 kernel calls | `vmo_dispatcher.hpp:37` (OBJ-19) |
| `process == nullptr` in a system call, where a caller always has a process | 6 in `syscall/src/event_ring.cpp`, none in most other files | `event_ring.cpp:43`, `:73`, `:105`, `:149`, `:170`, `:205` |
| Set-bit loops with `countr_zero` | 5 in the broker, more in `ecs_cap` | `broker.cpp:184`; `ustl::BitSet::for_each` exists (`bitset.hpp:205`) but has no early exit |
| Near-identical makers and callbacks for interrupt and timer | 2 pairs | `broker.cpp:36-66`, `:357-384` |
| Same option check in two layers | 1 pair | `broker.cpp:20-26`, `syscall/src/event_ring.cpp:25-31` |
| Out-references for a parsed record | 2 | `userabi/src/userboot.cpp:806`, `:851` |
| `typedef` | 13 | `ktl/allocator.hpp`, `ktl/xarray.hpp` |

Comments that no longer match: `handle_table.cpp:168-185` describes `duplicate()` but stands above `get_untyped()`; the ring-3 `userboot.cpp:291` and `:355` name `make_bootstrap()`, which is now `write_bootstrap()`.

## Deliberate, keep

- `Dispatcher` without virtual functions, dispatched on its type; `InterruptDispatcher::BackendOps` as a constant table.
- `HandleArena`: static, live words apart, slot found from the address. One global mutex is `handle-lockfree-lookup`'s subject.
- `SignalObserver`, `PortObserver` and `PortPacketOwner` virtuals: open sets of receivers, one call per delivery.
- Packets embedded in their owners: a sender may hold locks under which nothing may be allocated.
- The two-pass count-then-fill walks in `object_get_info`; the BTI quarantine that leaks pins on purpose.
- `EndpointDispatcher`'s lock-free worker list. `m_turn` is written per unbadged send, but so is the endpoint's reference count.
- `extern "C"` system-call table, generated shims, clamping of the call number, `UserTextWriter`.
- `channel_write` taking all handles before it checks any; `process_start` resolving before consuming.
- The vDSO's assembler macros and `__atomic` builtins: a binary format shared with user space.
- The atomic orders in the broker, apart from the races above.

## Questions about scaffolding

None of these is a proposal to delete.

- `ProcessDispatcher`: `create_shared`, `m_parent`, `m_siblings`, `m_children`, `m_created_hook`. What are they for?
- `ThreadDispatcher`: `Flags::Active` is set by `mark_active()` (`thread_dispatcher.hpp:187`) and nothing in `kernel/object` reads it; `ParkedReason` is empty.
- `PagerDispatcher::operate_range` and `Operation`; `ResourceDispatcher::Storage`; `SignalObserver::match_key` (declared, no caller).
- `HandleTable`: `m_random` is always 0; `m_count` is kept up to date and never read.
- `ktl::XArray`: the `.tcc` names members (`index_`, `kMaxSlots`) that the header spells differently, and `TimedLoop::is_exceeded()` returns nothing, so neither can be instantiated.
- Broker: `post_irq` and `create_ring`'s `page_out` appear to serve tests and benches only.
- `ecs_cap` under `kernel/lib`: `capability-merge` left open whether the host router is rewritten. Until then a kernel library has only host users.

## Fair

Not in this area.

## Notes for the coordinator

- The bugs have no ticket: the brief is read-only, so `./ours ticket new` was not run. OBJ-1 to OBJ-6 need one each.
- OBJ-1, OBJ-3 and OBJ-4 are lost-wakeup or lost-message protocols. Each has a short failing sequence that a kernel test can drive.
