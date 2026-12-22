# kernel-sync outstanding repairs

## 1. A Mutex that was handed over does not say which CPU its owner is on, so a contender on that CPU spins for nothing

**Severity**
Medium: a time cost, not a wrong result. A contender that shares a CPU with the owner spins for the whole 150 us with preemption off, and the owner cannot run meanwhile.

**Symptom**
`waitkey.bench` under Fair, `typical-k0-c100us` (two threads on one CPU take one `Mutex` in turn): a hand-off takes 173 us beyond the section, 150 of them this spin. In a scratch build where the releaser records the CPU it takes 24. With three threads (`typical-k1-c100us`) the figure depends on how often a contender finds nobody queued: 24 us before the change of 2026-12-22 to Fair's placement and 84 after it, and 24 in both once the CPU is recorded.

**Cause**
`Mutex::acquire_slowpath()` does not spin when `m_cpunum` is the CPU it runs on: the owner is then behind it on the same CPU and cannot let go while it spins. `Mutex::release()` clears `m_cpunum`, and only an acquire that takes a free mutex sets it (`record_initial_assigned_cpu()`). `Mutex::release_slowpath()` hands the mutex to the thread it wakes and leaves `m_cpunum` invalid. A contender that also finds `Contended` clear, because the new owner was the last in the queue, has no reason left not to spin.

**Change**
Record the new owner's CPU in `release_slowpath()`, before the new state is published: the CPU the wake puts it on, which is a guess as good as the one an acquire leaves (a thread may move after either). Recording it in the woken thread, once its park returns, is not enough: the releaser can ask again before the new owner has run, and that is the usual order when both are on one CPU. Measured with a scratch build of each. The scratch build recorded the releaser's own CPU, which is right only for the bench, where every thread is on one.

**Reference**
Zircon has the same gap, from reading: `Mutex::ReleaseContendedMutex()` (`zircon/kernel/kernel/mutex.cc`) hands the mutex over, and `RecordInitialAssignedCpu()` is called only where a thread takes a free mutex, or takes it as the only waiter.

**Acceptance**
`waitkey.bench csv rounds=11` under both disciplines: `hand-off` of `typical-k0-c100us` is under 50 us. A contender on another CPU than the new owner still spins.
