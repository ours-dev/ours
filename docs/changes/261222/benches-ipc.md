# benches-ipc changes

## Endpoint sends are measured in a real process and against a busy table (2026-12-22)

**Files**
- `benches/system/endpoint/endpoint_bench.cpp`, `benches/system/endpoint/BUILD.gn` — `endpoint-bench`, a program that sends to itself through endpoints
- `benches/BUILD.gn` — builds it with the other benchmarks
- `benches/kernel/ipc/ipc_bench.cpp` — the case `1-msg-call-busy-table`

**Symptom**
Latent: the two endpoint cases of `ipc.bench` send one message a lookup from a made-up domain with nobody else on its table, so a change to how a process looks its handles up could not be judged by them.

**Cause**
A kernel benchmark thread has no process. Its domain's table is found under the broker's lock, and it never borrows the way a process does or starts a second thread.

**Change**
The program times a call, a batch to one endpoint and a batch taking two, with one thread and again with two. The kernel case runs the existing call while another thread takes the same table's lock without pause; it only looks up, because a table that is borrowed from has one remover.

**Reference**
None, this project's own design.

**Verification**
Both built against `b7330284e` and its parent and run on each (`docs/perf/261222/handle-lookup.md`, stage 3). clang-tidy reports nothing on the changed lines. `boot_check.py`: dbg 51 passed, rel 49 passed with 7 of 7 required, host tests 189 passed, `ktest all` 168 passed and 17 skipped; a first run ended in the panic of `docs/repairs/261222/kernel-mm.md`, item 2.

**Deliberately not done**
The program is not in the default image; `ours.with` adds it. The busy thread does not copy what a passing process does to the table, which is to add to it and rarely.

**How it was found**
None.

**The user's prediction**
None.

**Three questions you should be able to answer**
1. Why can a kernel benchmark thread not measure the borrow a process gets?
2. Why may the busy thread look handles up but not remove them?
3. Why does a batch to one endpoint hardly show the cost of a lookup?
