# kernel-sync changes

## A Mutex that is handed over says which CPU its new owner is on, so a contender there does not spin in its way (2026-12-22)

**Files**
- `kernel/kernel/sync/mutex.cpp`, `kernel/include/ours/sync/mutex.hpp` — `release_slowpath()` records the CPU the new owner was put on (`record_handed_over_cpu()`)
- `kernel/kernel/task/scheduler.cpp`, `wait_queue_base.cpp`, `owned_wait_queue.cpp` and their headers — `unpark_thread()`, `unsleep()` and `wake_threads_locked()` answer that CPU
- `kernel/tests/mutex_handoff_test.cpp` — new, two tests
- `kernel/tests/mutex_test_access.hpp` — `MutexTestAccess`, out of `pi_chain_test.cpp`, for both files

**Symptom**
`waitkey.bench`, two threads of one CPU taking a `Mutex` in turn: a hand-off took 170 us beyond the section under round-robin and 110 under Fair. 150 of them were a spin with preemption off.

**Cause**
A contender spins on a bet: the owner runs on another CPU and lets go soon. The bet cannot be won when the owner is on the contender's own CPU, because the owner cannot run there until the spin is over. `m_cpunum` is what tells a contender so. It was written only by a thread that took a free mutex. A thread that was handed the mutex never takes it: the releaser writes its name into the state and wakes it. `release()` had just reset `m_cpunum`, so for that whole hold the mutex said "unknown", which a contender reads as "somewhere else".

A queue behind the new owner hid it: `Contended` is then set, and that stops a spin too. So the smallest contention, two threads, was the slowest.

**Change**
The wake is what picks the CPU, so it answers it, and the release writes it under the queue's lock:

```cpp
auto const woken_onto = m_waiters.wake_threads_locked(...);
record_handed_over_cpu(woken_onto);   // compare-exchange from INVALID_CPU_NUM
queue_lock.release();
```

It is a compare-exchange because the new owner may have run by then, let go by the fast path and left the mutex to a third thread, which wrote its own CPU. That one stands. A second hand-off cannot come between, since it needs the queue's lock.

| rejected | why |
|---|---|
| write it before the state is published, as the repair item said | the CPU is not picked yet; picking it twice costs a look at every CPU and may answer differently |
| the woken thread writes it when its park returns | the releaser can ask again before that thread has run |
| read it from the thread after the wake | the thread may have run and ended by then |

**Reference**
None: Zircon has the same gap. `Mutex::ReleaseContendedMutex()` hands over, and `RecordInitialAssignedCpu()` is called only where a thread takes the mutex itself (`zircon/kernel/kernel/mutex.cc`). `AcquireContendedMutex()` has the same test of the CPU in its spin.

**Verification**
- `MutexHandoff` tests, before: the mutex named no CPU, and 20 of 20 new holders waited out a whole spin under both disciplines. After: it names the right CPU, the releaser's or another, and 0 of 20 wait under round-robin, 0 or 1 of 20 under Fair. The one was in the first run after a boot in each of three boots and never in the eight later runs; why was not looked at.
- `boot_check` with tests: round-robin 143 ktests passed, 0 failed, 22 skipped, Fair 146 passed, 0 failed, 19 skipped; both 186 host tests passed, dbg and rel booted.
- `waitkey.bench` (`docs/perf/261222/mutex-handoff.md`): `typical-k0-c100us` 170 to 21 us under round-robin and 110 to 21 under Fair, `typical-k1-c100us` 85 to 29 under Fair. With the threads on different CPUs nothing moves beyond its spread. `inversion.bench` does not move under either.
- clang-tidy: no finding in the changed files.
- Not measured: hardware, more than one NUMA node, a new owner that another CPU steals before it runs. The CPU is then wrong until the next hold.

**Deliberately not done**
- **The length of the spin**, 150 us, which was chosen and not measured.
- **`RwLock`**, which was not looked at for the same gap.

**How it was found**
While the tail of `waitkey.bench` under Fair was traced, `hand-off` went from 173 to 113 us with a change that has nothing to do with the `Mutex`. The 60 us were spins that no longer happened because another thread ran first.

**The user's prediction**
None: the user has paused predictions.

**Three questions you should be able to answer**
- Why was a hand-off between two threads slower than one among three?
- Which two threads can write the CPU at the same time, and why does the compare-exchange always leave the right one?
- Why does the new owner writing its own CPU not fix the case where the releaser asks again at once?

## The reschedule IPI's handler logs nothing, so a wake on a debug kernel no longer waits for the serial port (2026-12-22)

**Files**
- `kernel/arch/x86/kernel/mp.cpp` — `x86_handle_ipi_resched()` no longer writes a trace line, and a comment says why none may go there

**Symptom**
A debug kernel was slow to run a thread it woke on another CPU. Four threads taking one `Mutex` back to back showed it: a hand-off of the mutex took about 130 us (median), and one boot that ran `handlelookup.bench` wrote 157389 serial lines, 143111 of them this one. Every result was right.

**Cause**
A log line is not queued for later. `SerialLogger::write()` turns interrupts off, takes one lock for the whole machine and then writes the line to COM1 byte by byte, waiting for the port before each byte, and only then returns.

In this handler that wait sits in the middle of a wake. The woken thread's CPU is halted in its idle thread; the reschedule IPI ends the halt, the handler runs, and only after it returns does the idle thread see the pending preemption and switch. So the line's whole write is added to the time before the woken thread runs. The lock makes it worse than one CPU's cost: two CPUs woken at about the same time write one after the other, and behind anyone else who is logging.

A `Mutex` convoy turns every acquire into such a wake (`docs/repairs/261222/kernel-sync.md`), so the line was paid once or twice for each acquire. Only a debug kernel paid: `log::trace` is compiled out where `KERNEL_DEBUG_LEVEL` is 0.

**Change**
Before:

```cpp
auto x86_handle_ipi_resched() -> void {
    auto const this_cpu = Cpu::id();
    log::trace("IPI-Resched on CPU[{}]", this_cpu);

    task::Thread::Current::preemption_state().add_pending();
}
```

After:

```cpp
auto x86_handle_ipi_resched() -> void {
    task::Thread::Current::preemption_state().add_pending();
}
```

Rejected: raising the debug kernel's log level to info, which silences every trace line, the many that are on no hot path included. A count of reschedule IPIs, if wanted again, belongs in a counter read on demand and not in a line per interrupt.

**Reference**
Neither handler prints anything: Zircon `mp_mbx_reschedule_irq()` counts the interrupt and marks preemption pending, and Linux `sysvec_reschedule_ipi()` counts it and passes a tracepoint that costs nothing until it is turned on. Both from memory, not re-read.

**Verification**
`boot_check.py`: dbg 51 passed, 5 skipped, 0 failed; rel 49 passed, 8 skipped, 0 failed, 7/7 required; host tests 189 passed; KTEST 161 passed, 0 failed, 17 skipped. `format_cpp.py --check` is quiet and `clang-tidy` reports nothing on the changed lines.

12 alternated boots of each image for the rounds, and 8 of each with temporary counters for the hand-offs, on the emulator (`docs/perf/261222/mutex-convoy.md`):

| `handlelookup.bench` | before, `table-4t-own` / `table-4t-same` | after |
|---|---|---|
| us per hand-off, median | 127.3 / 137.6 | 49.5 / 54.3 |
| us per hand-off, p90 | 245.0 / 233.3 | 102.7 / 90.0 |
| ns per lookup, p90 | 326981 / 339443 | 86559 / 64806 |
| slow rounds per boot, median | 6.5 / 2.5 | 6 / 5 |

No boot of the new image wrote an `IPI-Resched` line; one boot of the old wrote from 6854 to 330661 of them. Not run on hardware.

**Deliberately not done**
- The convoy itself. Each acquire still parks a thread and wakes a CPU; only the price of the wake fell. The two ways left, a release that does not hand the mutex over, or keeping the hand-off and accepting its cost, are in the repair item for the user to choose.
- The other trace lines. None of them was on the path measured.

**How it was found**
While looking for why rounds of `handlelookup.bench` took up to 784 ms. A timeline of one hand-off showed the new owner's CPU running the IPI handler 12 us after the release and the halt returning at 22 us; booting again with `log verb=level level=info` brought one hand-off from 114 us to 32 us, so most of its cost was logging. Counting lines in the serial log then named the line.

**The user's prediction**
None.

**Three questions you should be able to answer**
1. A log line in this handler costs time to a thread that did not write it. Which thread, and at what point of its wake?
2. The line is gone and rounds are still slow now and then. Why was it not the cause?
3. Why did a release kernel never pay for the line, and what in its measurements still showed the convoy?
