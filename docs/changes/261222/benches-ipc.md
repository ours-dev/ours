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

## The busy-table case is skipped on a one-CPU machine (2026-12-22)

**Files**
- `benches/kernel/ipc/ipc_bench.cpp` — a scenario says how many CPUs it needs, and one that needs more than are online is dropped

**Symptom**
`ipc.bench all suite=extended` on a one-CPU boot panicked the kernel. Instruction counts are taken on one CPU, so no count of the extended suite could be made.

**Cause**
`BusyTable::start()` pinned its thread to CPU 0 or 1, whichever it was not on, without asking how many there were.

**Change**
`ScenarioDef` has `cpus`, 1 unless said otherwise, and `1-msg-call-busy-table` says 2. The scenarios that cannot run are dropped before anything is measured, each with a line `ipc.bench: skip  <name>: needs >= <n> online CPUs`.

**Reference**
None, this project's own design.

**Verification**
`SMP=1 python3 scripts/kshell_run.py --out out/bringup.x86 'ipc.bench all mode=event-ring suite=extended samples=1'` failed on the assertion before the change and answers `ok` after it.

**Deliberately not done**
The scheduler still takes the kernel down for such a pin (`docs/repairs/261222/kernel-task-sched.md`).

**How it was found**
An instruction count of the extended suite, which the case had not been through since it was added.

**The user's prediction**
None.

**Three questions you should be able to answer**
1. Why did the wall-clock runs of this case pass?
2. Why is the scenario dropped before the loop and not inside it?
3. Where does the release kernel fault, and why not at the pin itself?
