# event-ring outstanding repairs

## 1. A send run reads a badge it no longer holds a reference to

**Severity**
High: a read of freed memory that a program can reach, though it takes two threads and the last handle of a badge.

**Symptom**
Latent, not seen. A process with several threads sends two entries through two handles in one `ring_enter` while another thread closes the first: the first message may be dropped or kept by what the freed badge's memory holds.

**Cause**
`EndpointTarget` holds one reference to a badge. `commit_fast_inline_run` stores a raw pointer to it in each entry it collects (`sends[].badge`) and reads it at delivery (`item.badge->is_revoked()`). Looking up the next target replaces the reference. Only the locked lookup has this: a borrowed run is covered by its `IrqRcuReadGuard`, since nothing can take a handle out meanwhile.

**Change**
Not decided. Candidates: end a locked run where the target changes, which costs nothing per entry and loses batching across targets; keep a reference in each entry, which adds two atomic operations to each.

**Reference**
None, this project's own design.

**Acceptance**
A kernel test whose table is shared, with two targets in one run, shows the first badge still referenced at delivery.

## 2. `uandle_mint` copies a handle that lacks `Rights::Duplicate`

**Severity**
Low: the copy gains no right and keeps the badge, so it is revoked with its source.

**Symptom**
Read from the code, no test written. `uandle_mint(h, Rights::SameRights, 0)` yields a second handle with the rights of `h`, whether or not `h` holds `Duplicate`; `uandle_duplicate(h)` refuses the same with `AccessDenied`.

**Cause**
`EventBroker::grant_cap`, which `mint_handle` calls with one domain for source and destination, requires no right of the source within a domain, and `Capability::attenuate` asks for `Mint` only when the badge is not zero.

**Change**
Require `Rights::Duplicate` for a mint within a process. `.agents/tasks/capability-merge/DESIGN.md` moves mint to the object layer and has to keep this rule.

**Reference**
None, this project's own design.

**Acceptance**
A kernel test: a mint from a handle without `Duplicate` answers `AccessDenied`.

## 3. `uandle_revoke` asks for no right

**Severity**
Low: the holder of a badged handle can end its own badge's session, including the copy the server kept.

**Symptom**
Read from the code, no test written. Any holder of a badged handle may revoke the badge.

**Cause**
`EventBroker::revoke_handle` resolves a badged target with `Rights::None`.

**Change**
Require `Rights::Destroy` on the handle passed to `uandle_revoke`, as decided on 2026-12-22 (D3 of `.agents/tasks/capability-merge/DESIGN.md`).

**Reference**
None, this project's own design.

**Acceptance**
A kernel test: a revoke through a handle without `Destroy` answers `AccessDenied`.

## 4. A send through a handle looks it up again for every change of handle

**Severity**
Medium: about 11% on a call through an endpoint and 35% on the two-worker fan-in, emulated; step 2b puts every ring send on the same path.

**Symptom**
`ipc.bench`, `docs/perf/261222/endpoint-object.md`: `1-msg-channel-call` 2.83 to 3.15 us, `2-worker-mpmc-fan-in` 1.48 to 2.00 us.

**Cause**
`EventBroker::resolve_endpoint` takes the handle table's mutex and two references for each run of entries through one handle, and `commit_fast_inline_run` ends a run where the handle changes. For a domain that is no process it takes `m_lock` as well.

**Change**
Not decided. Candidates: find a process's table without `m_lock` or a reference; keep the last few targets for a whole `ring_enter`, so that a run need not end at a new handle; a lookup without the mutex (`docs/perf/261222/handle-lookup.md`). Measured in instructions: the lookup is about 250 a time, cutting runs 135 a call on the fan-in, the benchmark's extra lock 49 (`docs/perf/261222/endpoint-object.md`).

**Reference**
None, this project's own design.

**Acceptance**
`ipc.bench` before and after on the two endpoint cases, and no change on the six others.

## 5. A send from a table of several threads costs more since the borrow

**Severity**
Medium: 2% to 9% on the endpoint sends of every process of several threads, and 13 to 72 instructions on ring sends that use no endpoint.

**Symptom**
`endpoint-bench` after `b7330284e`: with two threads, a call takes 3783 instructions against 3696, and sixteen messages taking two endpoints in turn 16883 against 15539 (`docs/perf/261222/handle-lookup.md`, stage 3).

**Cause**
`borrow_or_resolve_endpoint()` finds the process and compares the domain before asking `resolve_endpoint()`, which does both again: about 55 instructions a lookup. About 29 more remain with it bypassed, and ring sends with no lookup at all pay too; `EndpointTarget` now holding a read guard is the suspect, not isolated.

**Change**
Not decided. Deciding once a run whether it may borrow was tried (`7f857dfdf`, branch `exp/handle-borrow-fix`, stage 4): with two threads 31 to 80 instructions an operation remain, and the ring cases are no better, up to 96 over `5ad3dbc90`. What is left to choose is merging that, or taking the borrow out.

**Reference**
None, this project's own design.

**Acceptance**
`endpoint-bench` with two threads and `ipc.bench`'s ring cases within 10 instructions an operation of `5ad3dbc90`, and the one-thread gain kept.

