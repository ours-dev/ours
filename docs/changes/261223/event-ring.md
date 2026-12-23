# event-ring changes

## The badge repair item is withdrawn (2026-12-23)

**Files**
`kernel/lib/event_ring_k/src/event_broker.cpp` (comment only), `docs/repairs/261222/event-ring.md`.

**Symptom**
Item 1 of the repair list, High: a run of sends through two handles reads the first handle's badge after its reference is dropped.

**Cause**
The item was wrong. `commit_fast_inline_run` ends a run at the first entry that names another handle, before it looks that handle up, so `EndpointTarget` is replaced only while no collected entry points into it. The commit that recorded the item, `b7330284e`, already had that `break`.

**Change**
The item is removed and the `break` carries a comment saying what depends on it.

**Reference**
None.

**Verification**
By reading the code: the one write to the run's `EndpointTarget` follows the `break`, and the chain path stores no pointer to a badge. `./ours test` after the comment.

**Deliberately not done**
No test. With one thread, removing the `break` changes nothing a test can see, so a test would not fail against the fault it names.

**How it was found**
Reading the function to fix the item.

**The user's prediction**
None.

**Three questions you should be able to answer**
None.
