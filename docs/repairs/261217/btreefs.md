# btreefs outstanding repairs

## 1. btreefs refuses an Open the moment no row is free, though rows whose clients have already closed are only waiting for the Loop

**Severity**
Medium: with 256 rows the refusal is far from any boot today, but it stays a refusal at a size taken from the handle limits, not from need, and the symptom returns with a smaller table, a heavier client or a slower CPU.

**Symptom**
With the table at 8 rows, `SMP=1 DISK=<plain GPT disk> python3 .agents/skills/verify/scripts/boot_check.py --only rel --no-tests` failed 3 of 3 with `/disk rmdir = NoResource`, `/disk unlink twice = NoResource` and the listing check after them (`docs/changes/261217/btreefs.md`, first entry). The live rows peaked at 9 on one CPU and at 8 on four.

**Cause**
The invariant is that a row is in use if and only if its client holds the channel. btreefs frees a row only when the Loop delivers the slot's PeerClosed packet, and that packet is queued when the slot is armed, which is after the callback returns, behind every packet already queued. On one CPU the client runs in between: it closes the channel and sends its next Open, which the Loop serves first. For that window the table counts a client that is gone as present, and `allocate()` takes "no free row" as final and answers `NoResource`, though one more turn of the Loop would have freed a row.

So the refusal says the table is full when it only means that closings are pending. A first probe that printed every row's state at a refusal showed that this is knowable: a poll of each row with a zero timeout (`object_wait_one` on PeerClosed) tells which clients are gone.

**Change**
Options, with the first recommended:
- Make "full" true. When `allocate()` finds no free row, poll the rows; if any client is gone, hold the Open instead of refusing it: answer `Action::Suspend` for the connection it came on, keep the one request, and resume the connection from `forget()` when a row is freed. Refuse only when every row's client is present. It costs one kept request and the resume plumbing, and an Open may wait one turn of the Loop.
- Let the Loop retire a slot on demand, so `allocate()` frees the closed rows itself. It changes the Loop's rule that a callback never closes another slot's handle.
- Take the per-operation connections out of the common path: `fsio::unlink_at` for callers that hold a directory with the right to modify it. It uses fewer rows and leaves the refusal in place for a client that does hold many.
Ruled out: a bigger table alone, which is the stop-gap of the second entry in `docs/changes/261217/btreefs.md`; a retry in the client; freeing the row from the callback that served its last request, which was tried and failed 3 of 3, because the client runs after the callback's last instruction and before the Loop arms the slot. Running the pending events from `allocate()` is impossible (a callback never calls `run()`); suspending is how the Loop already lets a connection wait.

**Reference**
None, this project's own design. The Loop's contract is in `system/lib/loop/include/loop/loop.hpp` (Suspend, `resume()`).

**Acceptance**
With `MAX_CONNECTIONS` set back to 8, `SMP=1 DISK=<plain GPT disk> python3 .agents/skills/verify/scripts/boot_check.py --out out/<dir> --no-tests --only rel` passes with 7/7 required, so that the table's size is no longer what lets it pass; and a test that holds the whole table, closes one connection and opens another is served, while one that holds every row with a live client is refused.
