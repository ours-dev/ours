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
