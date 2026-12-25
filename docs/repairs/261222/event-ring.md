# event-ring outstanding repairs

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
