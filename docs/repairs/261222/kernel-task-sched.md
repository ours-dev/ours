# kernel-task-sched outstanding repairs

## 1. A thread whose hard affinity names no online CPU takes the kernel down

**Severity**
Medium: the machine panics. Only kernel code sets affinity today, no system call does.

**Symptom**
On a one-CPU boot, `ipc.bench all suite=extended` pinned a thread to CPU 1 and resumed it: the debug kernel fails `Assertion failed on target_cpu != INVALID_CPU_NUM`, the release kernel page-faults in `Scheduler::unpark_thread()` with interrupts off. The benchmark no longer does this.

**Cause**
`Thread::set_cpu_affinity_hard()` accepts a mask with no online CPU and returns nothing. `Scheduler::select_target_cpu()` then answers `INVALID_CPU_NUM`, which only a debug assertion looks at; `unpark_thread()` uses it as the index into the per-CPU offsets.

**Change**
Not decided. Candidates: refuse such a mask where it is set, which has to say what happens when a CPU goes offline later; or give `select_target_cpu()`'s caller a way to leave the thread blocked. A pin made before the secondaries are up (`task::init()`) has to stay legal.

**Reference**
None, this project's own design.

**Acceptance**
A kernel test pins a thread to a CPU that is not online and resumes it, and the kernel is still running.
