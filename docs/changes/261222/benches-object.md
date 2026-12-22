# benches-object changes

## handlelookup.bench measures what finding an object by a handle costs under three schemes (2026-12-22)

**Files**
- `benches/kernel/object/handle_lookup_bench.cpp` — the `handlelookup.bench` console command: `table`, `pinned`, `cap` and a `private` control, each with one thread, four on a handle each and four on one handle
- `benches/kernel/object/pinned_slot.hpp` — a prototype of a handle slot read through a state word, the reader's side only
- `benches/kernel/object/handle_lookup_host_bench.cpp` — the same cases on the build machine's processors
- `benches/kernel/object/BUILD.gn`, `benches/kernel/BUILD.gn`, `benches/BUILD.gn` — the two targets; the command is linked through `//benches/kernel:commands`
- `docs/perf/261222/handle-lookup.md` — the report, with its samples beside it
- `docs/repairs/261222/kernel-sync.md` — the stall the benchmark ran into

**Symptom**
Latent, cannot be triggered today: merging a ring's capabilities into the handle table would make a ring take the table's mutex to resolve a target, and what that costs had not been measured.

**Cause**
`CapTable` resolves without a lock because its entry is plain numbers, read and then checked against a generation. A `Handle` holds a counted pointer, so the same check comes too late: the object can be freed between reading the pointer and taking a reference. A lookup without the table's mutex therefore has to announce itself before it touches the slot, which is what the state word's reader count does, and it pays two writes to the slot for it.

**Change**
The pinned slot's reader is one compare-exchange in and one subtraction out:

```cpp
if ((seen & (LIVE | CLOSING)) != LIVE || (seen >> GENERATION_SHIFT) != generation) {
    return false;
}
if (state.compare_exchange_weak(seen, seen + ONE_READER, std::memory_order_acquire, ...)) {
    return true;
}
```

The kernel lookup holds preemption off while pinned, so that a closer never waits for a reader that is not running. Slots and the host's objects are aligned to 128 bytes: at 64 two of them shared a line of the host's processors, and four threads on four handles measured 46 ns a lookup where unshared lines give 5.

Rejected: comparing `pinned` with `cap` alone, since `cap` takes no reference and so does less. The `private` control is there to show the emulator's CPUs run in parallel.

**Reference**
None, this project's own benchmark.

**Verification**
`boot_check.py`: both images boot, 189 host tests and 157 kernel tests pass. clang-tidy clean on the changed lines. The numbers are in `docs/perf/261222/handle-lookup.md`; those from the kernel are emulated, not hardware.

**Deliberately not done**
The closer's side of the state word: nothing is measured by a closer no lookup races with, and it is code to write only if D6 picks the state word. No change to `HandleTable`.

**How it was found**
None

**The user's prediction**
None

**Three questions you should be able to answer**
1. Why can `CapTable` read an entry first and check afterwards, and a handle slot cannot?
2. Why is the state word slower than a mutex when four CPUs look up the same handle?
3. Why did two slots 64 bytes apart measure nine times slower than two 128 bytes apart on the host?

## `handlelookup.bench` measures a reader that takes no lock (2026-12-22)

**Files**
- `benches/kernel/object/handle_lookup_bench.cpp`, `benches/kernel/object/BUILD.gn`
- `docs/perf/261222/handle-lookup.md` and its `stage-1-*.csv`

**Symptom**
A send through a handle costs about 250 instructions to look the handle up (`docs/perf/261222/endpoint-object.md`).

**Cause**
The lookup takes the table's mutex, which keeps readers off each other though they do not conflict, and references, which make an owner of a sender that only borrows the object for a few microseconds. All that has to be ruled out is a release while the reader is looking.

**Change**
Three cases: `rcu`, the checks on the live `Handle` under an `IrqRcuReadGuard`; `bare`, the same checks with no guard; `grace`, one `irq_rcu_synchronize()`. The kernel is unchanged.

**Reference**
Linux, `fdget` and `files_lookup_fd_raw`: a file table read under RCU with no lock. `IrqRcu` here is this project's grace period for the interrupt controllers' directory.

**Verification**
`handlelookup.bench all csv samples=30` in the release kernel, three boots and one with `-icount shift=0`; clang-tidy reports nothing on the changed lines.

**Deliberately not done**
The other side: nothing defers a slot's reuse or an object's release, so no kernel path may read this way yet.

**How it was found**
None.

**The user's prediction**
None.

**Three questions you should be able to answer**
1. Why may a reader inside the guard use a raw pointer to the object, and what must the closer do for that to hold?
2. Which of the checks would be wrong if the closer reused the slot at once?
3. Why can one guard cover a whole run of sends but not an attach?
