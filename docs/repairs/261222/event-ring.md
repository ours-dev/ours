# event-ring outstanding repairs

## 4. A send through a handle looks it up again for every change of handle

**Severity**
Medium: about 11% on a call through an endpoint and 35% on the two-worker fan-in, emulated; step 2b puts every ring send on the same path.

**Symptom**
`ipc.bench`, `docs/perf/261222/endpoint-object.md`: `1-msg-channel-call` 2.83 to 3.15 us, `2-worker-mpmc-fan-in` 1.48 to 2.00 us.

**Cause**
`EventRingDispatcher::Entry::send_run` takes the handle table's mutex and two references for each change of handle. A run goes on across handles of one endpoint, and ends where the endpoint changes.

**Change**
Not decided. Candidates: keep the last few targets for a whole `event_ring_enter`; a lookup without the mutex (`docs/perf/261222/handle-lookup.md`). Measured in instructions: the lookup is about 250 a time (`docs/perf/261222/endpoint-object.md`).

**Reference**
None, this project's own design.

**Acceptance**
`ipc.bench` before and after on the two endpoint cases, and no change on the six others.
