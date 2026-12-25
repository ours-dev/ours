# object changes

## A handle can carry a badge that is revoked, a VMO's first (2026-12-22)

**Files**
- `kernel/object/include/ours/object/badge.hpp` — new: the badge every handle of one badged mint shares
- `kernel/object/include/ours/object/handle.hpp`, `handle.cpp` — a handle holds its badge; `mint` and `replace` join `clone`; 48 to 56 bytes
- `kernel/object/include/ours/object/handle_table.hpp`, `handle_table.cpp` — `mint`, `get_revocable`, `close`; lookups refuse a revoked handle
- `kernel/object/dispatcher.cpp` and its header, `observer.hpp` — waits remember the badge; `cancel_badged`
- `kernel/object/include/ours/object/vmo_dispatcher.hpp` — a VMO's first handle carries `Mint` and `Destroy`
- `kernel/lib/syscall/src/event_ring.cpp` — `uandle_mint` and `uandle_revoke` take object handles
- `kernel/lib/syscall/src/handle.cpp`, `vmo.cpp` — close takes a revoked handle; replacing a handle keeps its badge
- `kernel/lib/event_ring_k` — the `BadgeRevoked` notice is shared with the object path
- `system/public/ours/syscalls/event_ring.gni` — the two calls' documentation
- `kernel/tests/handle_revoke_test.cpp`, `system/app/shell/shell_tests.cpp` — the checks

**Symptom**
Only a ring capability could be badged and revoked. An object handle answered `BadType` or `AccessDenied` to `uandle_mint`, and a server that had given a client a VMO handle had no way to take it back.

**Cause**
Two capability systems. Badges were built into the EventRing capability table, so no object the handle table holds could have one. The merge design gives the badge to the handle instead, and this is its first step.

**Change**
A mint with a non-zero badge allocates a `Badge` and copies the handle under it, without `Mint`. Duplicate and transfer go through `Handle::clone` or move the handle itself, so the badge follows. Revoking sets one flag; the table's lookup refuses a handle whose flag is set:

```cpp
auto *const handle = lookup_any_locked(value);
if (handle == nullptr || handle->is_revoked()) {
    return nullptr;
}
```

Refusing in `lookup_locked` makes every existing caller and every future one safe without being told. The paths that only take a handle away (`close`, `remove`, `remove_for_transfer`) ask for it by name.

A revocation also ends the waits made through the badge (user decision). It does not take the table lock of each holder, which would mean finding the holders. So an attach can race it, and is closed like this: the revoker sets the flag, then walks the object's observers under the object's lock; the attacher links its observer under that lock, then reads the flag. Whichever takes the object's lock second sees what the other did: a revoker that walks after the link ends the wait itself, and an attacher that links after the walk sees the flag and cancels.

`vmo_replace_as_executable` built the new handle with `Handle::make` on the object, which would have handed a badged holder an unbadged handle that no revocation reaches. It uses `Handle::replace` now.

The broker's rollback of a delegated handle uses `close` and not `remove`, so a handle revoked while the message was in flight still goes back to its sender.

Rejected: a tree of descendants per handle, which is what re-badging would need; the first object being a Channel, whose handle carries no `Duplicate`, so a server could not keep one to revoke with and give one away.

**Reference**
Linux has no counterpart. Zircon has neither badges nor revocation; it cuts a client off with `zx_handle_close` on the server's channel end. The model is seL4, `seL4_CNode_Mint` and `seL4_CNode_Revoke`, without its derivation tree. The departure is recorded in the layering reference.

**Verification**
The kernel test was written first and did not compile. `boot_check.py`: dbg 51 passed, 5 skipped, 0 failed; rel 49 passed, 8 skipped, 0 failed, 7/7 required; host tests 189 passed; KTEST 161 passed, 0 failed, 17 skipped, the four `HandleRevoke` tests among them. The shell printed `object badge checks passed`. clang-tidy reports nothing on the changed lines. One earlier `ktest all` of the same code ended in a double fault already on record (`docs/repairs/261222/kernel-mm.md`); five more runs after it passed. The cost of the lookup's extra read of the badge pointer was not measured.

**Deliberately not done**
- What was made through a revoked handle stays: a mapping, a child VMO, a frame a ring imported. Taking those back means unmapping behind a process's back, which is a different feature.
- A Channel has no `Mint`, and `BadgeRevoked` for a pending `Send` under a badge arrives with step 2, when the endpoint becomes an object.
- EventRing capabilities are unchanged: their mint still needs no `Duplicate` and their revoke no right (`docs/repairs/261222/event-ring.md`).

**How it was found**
None.

**The user's prediction**
None.

**Three questions you should be able to answer**
1. Why does refusing a revoked handle in the lookup need no lock on the holder's table?
2. An attach and a revoke race on two CPUs. Which of the two ends the wait in each order, and which lock makes that true?
3. Why would `Handle::make` on the same object have undone a revocation?

## An endpoint is a kernel object, and revoking its badge cancels the calls (2026-12-22)

**Files**
- `kernel/object/endpoint_dispatcher.{hpp,cpp}` (new), `system/public/ours/types.hpp` (`ObjectType::Endpoint`)
- `kernel/object/include/ours/object/badge.hpp` (serial), `handle_table.{hpp,cpp}` (`get_untyped` gives the badge)
- `kernel/lib/event_ring_k` — a submission's object handle, `revoke_badge`, `bind_handle_table`; the endpoint pool and `create_endpoint` removed
- `kernel/lib/syscall/src/event_ring.cpp`, `benches/kernel/ipc/ipc_bench.cpp`, `kernel/tests/event_ring_test.cpp`, the layering reference

**Symptom**
An endpoint was a capability in the broker's own table, so the handle rules did not apply to it: it could not be passed to a new process or sent in a channel message, and revoking a badge on a send right did not cancel the calls waiting under it.

**Cause**
Two tables held rights. The endpoint lived only in the broker's.

**Change**
`endpoint_create` makes an object and a handle. A submission's target is decoded by its tag: a capability as before, or a handle in the submitter's table, looked up once for a run of entries through it. A send needs `Write`; attaching and detaching need `Read` and `Destroy`. The object holds the worker ids and nothing about rings: a dead worker is skipped on selection and pruned by the next attach, so a ring's teardown no longer walks every endpoint.

A call records the serial of its badge. `uandle_revoke` sets the flag and then passes every ring, answering the recorded calls `Cancelled`; recording a call, or delivering a one-way message, checks the flag under the same `cq_lock` first. So once it returns no call under the badge is pending and none can be recorded.

Rejected: a count of pending calls per badge, to skip the pass when there are none. It costs an atomic on every call for the rare operation, and nothing has been measured that asks for it. Rejected: removing a dead worker from the endpoints at teardown, which needs a list of endpoints in the broker again.

**Reference**
Linux has no counterpart. The model is seL4's endpoint object with a badged capability; Zircon has no endpoint apart from a channel's two ends.

**Verification**
The kernel tests were written first and did not compile. `ktest sel=EventRing.*:HandleRevoke.*`: 22 ran, 22 passed. `boot_check.py`: dbg 51 passed, 5 skipped, 0 failed; rel 49 passed, 8 skipped, 0 failed, 7/7 required; host tests 189 passed; KTEST 163 passed, 0 failed, 17 skipped. clang-tidy reports nothing on the changed lines. `ipc.bench`: the two cases that send through an endpoint cost 11% and 35% more, the six others are within noise (`docs/perf/261222/endpoint-object.md`).

**Deliberately not done**
- The ring is still a capability (step 2b), so a send to a ring handle, and the badges minted from one, work as before and their revocation does not reach pending calls by badge.
- A one-way message inside a chain checks its badge when the handle is looked up, not again where it is delivered.
- Entries of one run through two different handles are no longer delivered together: the run ends at the second.

**How it was found**
None.

**The user's prediction**
None.

**Three questions you should be able to answer**
1. A revoke and a call race on two CPUs. In each order, what answers the caller?
2. Why does the call record the badge's serial and not a pointer to the badge?
3. What holds the `EndpointDispatcher` alive while a run of sends is being delivered, if its last handle is closed meanwhile?

## A send borrows its endpoint from a table only one thread removes from (2026-12-22)

**Files**
- `kernel/object/include/ours/object/handle_table.hpp`, `kernel/object/handle_table.cpp` — `is_shared()`, `share()`, `may_borrow()`, `borrow()`
- `kernel/object/process_dispatcher.cpp` — a later thread, and a failed start that removes its argument, share the table first
- `kernel/include/ours/task/irq_rcu.hpp` — a read guard that is opened later, and can be closed
- `kernel/lib/arch/include/arch/auto_interrupt_disabler.hpp` — `disable()`
- `kernel/lib/event_ring_k/include/event_ring_k/event_broker.hpp`, `kernel/lib/event_ring_k/src/event_broker.cpp` — `borrow_or_resolve_endpoint()` on the send run
- `kernel/tests/handle_borrow_test.cpp`, `kernel/tests/BUILD.gn` — four tests

**Symptom**
A send through a handle takes the table's mutex and two references, about 250 instructions (`docs/perf/261222/endpoint-object.md`).

**Cause**
The lock and the references guard against a handle being taken out while it is being read. In a process of one thread, that thread is the only one that takes handles out of its table, and it cannot do so while it is inside a send. There is nothing to guard against, and nothing says so to the lookup.

**Change**
Before, every run looked its target up under the lock:

```cpp
if (resolve_endpoint(sender_space, sqe.target, &endpoint) != Status::Ok) {
```

After, the run borrows where it may and takes the lock otherwise:

```cpp
if (borrow_or_resolve_endpoint(sender_space, sqe.target, &endpoint) != Status::Ok) {
```

The table carries a mark. `share()` sets it and then calls `irq_rcu_synchronize()`, so that a borrow begun before has ended when it returns. It is called wherever a second remover can appear: `attach_thread` for a thread that is not the first, before the thread can run, and `ProcessDispatcher::start`'s failure path, where the loser of two concurrent starts removes its argument from a process that is now running.

Two rules on the sender's side:

- Only the caller's own table is borrowed from. A kernel thread, which has no process, borrows from the table bound to its made-up domain.
- Once a run has borrowed, its later lookups borrow too, without reading the mark again: they may not take a lock with interrupts off, and `share()` cannot return while the guard is open.

Rejected: a deferred release after a grace period, which covers every table and needs a reclaimer (`.agents/tasks/handle-lockfree-lookup/DESIGN.md`); a cache of targets in each ring.

**Reference**
Linux `fdget()`, which borrows a file with no reference where the file table has one user (`files->count == 1`).

**Verification**
`boot_check.py`: dbg 51 passed, rel 49 passed and 7/7 required, 189 host tests, and `ktest all` 185 run, 168 passed, 17 skipped. One earlier run of it ended in a panic in `ktest all` that did not repeat in three more runs (`docs/repairs/261222/kernel-mm.md`, item 2). clang-tidy: nothing new on the changed lines.

No program at boot takes the borrow: the one that sends to an endpoint, the shell, has started threads. The path through a process's own table was run once with the mark ignored in a build that was not committed: the shell's two endpoint sends borrowed and its ring checks passed. The kernel tests cover the path through a bound table. `ipc.bench`, measured after the commit: about 25 instructions saved on a call through an endpoint, and 0 to 72 added on the cases that use none (`docs/perf/261222/handle-lookup.md`, stage 2). Stage 3 found more: a process of one thread saves about 80 instructions a lookup, one of several threads pays about 80 more a lookup (`docs/repairs/261222/event-ring.md`, item 5).

**Deliberately not done**
Processes of several threads still lock. A chain that carries handles still locks: it allocates. Other system calls are unchanged.

**How it was found**
None.

**The user's prediction**
None.

**Three questions you should be able to answer**
1. Why may a single-threaded process's sender use a handle with no reference, when the object's last handle can be closed by nobody else?
2. Why does `share()` wait for a grace period after setting the mark, and why must a second caller not skip that wait?
3. Why does a run that has borrowed keep borrowing after the mark is set?

## The send borrow is taken out again (2026-12-22)

**Files**
- `kernel/object/include/ours/object/handle_table.hpp`, `kernel/object/handle_table.cpp`, `kernel/object/process_dispatcher.cpp` — the shared mark, `share()` and `borrow()` are gone
- `kernel/include/ours/task/irq_rcu.hpp`, `kernel/lib/arch/include/arch/auto_interrupt_disabler.hpp` — the deferred read guard and `disable()` are gone
- `kernel/lib/event_ring_k/include/event_ring_k/event_broker.hpp`, `kernel/lib/event_ring_k/src/event_broker.cpp` — every send run takes the locked lookup again
- `kernel/tests/BUILD.gn` — the borrow's four tests are no longer built; `kernel/tests/handle_borrow_test.cpp` itself is not deleted by this change
- `benches/system/endpoint/endpoint_bench.cpp`, `benches/kernel/ipc/ipc_bench.cpp` — comments only

**Symptom**
Every process of several threads paid about 80 more instructions a lookup, ring sends that use no endpoint paid up to 96 more a `ring_enter`, and a run that borrowed kept interrupts off two to three times as long (`docs/perf/261222/handle-lookup.md`, stages 3 and 4).

**Cause**
Whether a run may borrow has to be decided before each send run, on the path every ring send takes. What the borrow saved went only to processes of one thread, and no program at boot is one that sends to an endpoint.

**Change**
The eight kernel files are as they were before `b7330284e`:

```cpp
if (resolve_endpoint(sender_space, sqe.target, &endpoint) != Status::Ok) {
```

Given up: about 65 instructions on a call through an endpoint and 10% on a batch that takes two endpoints in turn, both for a process of one thread; and, where another thread takes the table's lock without pause, a locked lookup whose median is about a third slower than the borrow (emulator clock, direction only). The second shape of the borrow is kept at `7f857dfdf` on `exp/handle-borrow-fix`. The benchmarks and the report stay.

**Reference**
None, this project's own design.

**Verification**
`boot_check.py`: dbg 51 passed, rel 49 passed and 7/7 required, 189 host tests, and `ktest all` 181 run, 164 passed, 17 skipped, which is the earlier count less the four borrow tests. The counts of `5ad3dbc90` in the report were not measured again on this tree.

**Deliberately not done**
The deferred release for every table (`.agents/tasks/handle-lockfree-lookup/DESIGN.md`) stays proposed.

**How it was found**
Measured case by case, after the first measurement covered too few cases to judge by.

**The user's prediction**
None.

**Three questions you should be able to answer**
1. Why did a ring send that looks up no handle pay for the borrow?
2. Why did a run that borrowed keep interrupts off longer than a locked run?
3. What would a program have to look like for the borrow to be worth having?
