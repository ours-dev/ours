# scripts changes

## Three tools for comparing two trees on an in-kernel benchmark (2026-12-15)

**Files**
- `scripts/bench_ab.py` — boots both trees' images in turns and collects the CSV rows a benchmark prints
- `scripts/kshell_run_icount.py` — `kshell_run.py` with QEMU's clock replaced by an instruction counter
- `scripts/step_count.py` — the guest instructions between two entries of a function, counted by single-stepping

**Symptom**
None; the tools did not exist. A change that adds or removes a few instructions from a path (the schedule reference held by `SchedulerState`, `docs/perf/261215/schedule-ref.md`) cannot be seen on QEMU's clock: two boots of the same image differ by more than the change, and one image's code layout can differ from the other's by several percent. The first trial of that measurement gave 9% for a change that removes about 6 instructions of 2288.

**Cause**
`kshell_run.py` runs one command on one image. A comparison needs both trees, many boots of each, taken in turns so that a drift of the host's load falls on both, and a number that does not depend on the host at all. Nothing in the tree gave either.

**Change**
- `bench_ab.py` takes two trees (the second a worktree of the first with a change reverted, `scripts/new_worktree.py`), the images to run on both, and a command that prints `<name>: csv: case,metric,unit,value` rows. It runs each tree's own `kshell_run.py` in that tree, alternates the order of the images between rounds, and appends the rows to `before.csv` and `after.csv`, the format `perf_stats.py` reads.
- `kshell_run_icount.py` adds `-icount shift=0,sleep=off` to the QEMU command `kshell_run.py` starts, by wrapping `subprocess.Popen` for the one call that runs `qemu_boot.py`. Under it a guest nanosecond is one guest instruction, whichever CPU ran it. It needs `SMP=2` or more: with one CPU the kernel's APIC timer calibration never ends.
- `step_count.py` boots an image with QEMU's gdb stub, runs a kshell command, stops the machine, puts a breakpoint on a function, and steps the CPU that hit it with `vCont;s` until the function is entered again; the steps are one sample. QEMU delivers no interrupt and runs no timer to a CPU that is being stepped, so the count is the path's own and is the same on every run. It speaks the remote protocol directly (a `$...#xx` packet, `Z0`, `z0`, `vCont`, `Hg`, `p10` for rip) and needs no debugger.

**Reference**
None, this project's own tools. `-icount` is QEMU's deterministic-execution option; the gdb remote protocol is documented with GDB.

**Verification**
- `step_count.py` on the same image twice gave the same median in three runs (2282 instructions per yield); on the two trees it gave 2288 and 2282, which fits the removed function being a five-instruction leaf in the round-robin image (`llvm-objdump`).
- `bench_ab.py` collected 2000 samples per image per tree on the wall clock and 300 under `-icount` without a failed boot; the two `-icount` and `insns` results agree to within 0.5 percentage points of each other.
- Not covered by a test: they drive QEMU.

**Deliberately not done**
- A test of the packet parsing in `step_count.py`: it is a reader of one reply shape from one emulator.
- Stepping more than one CPU, or following a function across a CPU change: the one that hit the breakpoint is the one stepped, so the command must make the function run on one CPU.
- `-icount` for `SMP=1`: the kernel does not boot there.

**How it was found**
The user asked for the gain of a change that touches every call on a thread's schedule. The wall clock gave 9% for it on a first trial, which a reading of the removed code did not support, so a count that does not depend on the host was needed.

**The user's prediction**
None; the user has paused predictions.

**Three questions you should be able to answer**
- Why is a count of instructions between two entries of a function the same on every run, when a time is not?
- Why does the instruction-counter clock not equal the stepped count?
- Why must the benchmark run on one CPU for `step_count.py`?
