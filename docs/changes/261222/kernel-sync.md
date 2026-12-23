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

## A release of a contended Mutex wakes the head waiter and leaves the Mutex free, so threads that take it back to back no longer fall into a convoy (2026-12-22)

**Files**
- `kernel/kernel/sync/mutex.cpp`, `kernel/include/ours/sync/mutex.hpp` — the protocol: the `Woken` bit, `Handoff` put to use, `take_or_park()` and `take_free_locked()`, a release that publishes the Mutex free
- `kernel/kernel/task/wait_queue_base.cpp`, `kernel/include/ours/task/wait_queue_base.hpp` — `WaiterState::Place`: a waiter that parks again stands where it stood
- `kernel/kernel/task/owned_wait_queue.cpp`, `kernel/include/ours/task/owned_wait_queue.hpp` — `assign_owner_locked()`, and the park takes a place
- `kernel/tests/mutex_handoff_test.cpp` — three `MutexWake` tests, the two `MutexHandoff` ones set up through a claim
- `kernel/tests/pi_chain_test.cpp`, `kernel/tests/mutex_test_access.hpp` — a `MutexPi` test for the weight a taker carries, `claimed()`

**Symptom**
Four threads on four CPUs taking one `Mutex` back to back: a round that takes 2 ms now and then took up to 0.7 s (`docs/perf/261222/mutex-convoy.md`).

**Cause**
The release gave the Mutex to the head of the queue before that thread ran. From the release until it was running, on a halted CPU that had to be woken, the Mutex was held by a thread that could not use it. The releaser asked again, found it held with a queue behind it, and parked. So the next release handed it to a sleeping thread too, and every acquire cost a park and a wake for as long as three threads kept at it. A fair lock that names its next holder is fair by stopping everybody while that holder gets up.

**Change**
The release publishes the Mutex free and wakes the head, which competes for it:

```cpp
// before: the woken thread is the owner before it runs
publish(new_owner | Contended);
wake(head, AssignOwner);
// after: nobody is
publish(Contended | Woken);
wake(head, None);
```

That alone would let a loop pass the woken thread over for ever, so it claims: finding the Mutex held, it sets `Handoff`, and the next release reserves the Mutex for it, or hands it to the head of the queue if it has parked again. `Woken` keeps a loop that releases thousands of times during one wake from waking the whole queue. The invariant that keeps waiters alive is that a free Mutex with `Contended` has `Woken`: somebody is coming.

A thread that takes a free Mutex with waiters does it under the queue's lock and becomes the queue's owner, so the queued weight reaches whoever holds it, as before (the user's choice). A waiter that lost parks at its old place. The woken waiter's claim is the one write made with no lock while a release is under way, so the release publishes with a compare-exchange it repeats, where it used to panic on a changed state.

| rejected | why |
|---|---|
| keep the hand-off and let spinners go on | they cannot take a Mutex that is handed to a queued thread, so the wake per hand-off stays |
| claim only after 1 ms | more throughput for a hot loop, a longer worst wait, and a clock (the user's choice) |
| wake without `Woken` | every release with waiters wakes another |
| the queue has no owner until the next park | cheaper by one lock round, but the queued weight reaches nobody meanwhile |

**Reference**
Linux `__mutex_unlock_slowpath()`, `__mutex_lock_common()` with `MUTEX_FLAG_HANDOFF`, and `__mutex_handoff()` with `MUTEX_FLAG_PICKUP`; Go `internal/sync.Mutex`'s `mutexWoken`. The hand-off it replaces followed Zircon's `Mutex::ReleaseContendedMutex()`.

**Verification**
- `.agents/tasks/mutex-convoy/model.py`: every interleaving of up to four threads keeps the invariants, and no thread can be kept out for ever, given that the queue's lock is eventually granted to a thread that keeps asking.
- On the old release the five new tests fail; on this one `ktest sel=Mutex*.*` is 9 of 9.
- `boot_check.py`: dbg and rel pass, host tests 186 of 186, ktest 147 passed, 0 failed, 26 skipped. `clang-tidy`: nothing on changed lines.
- `handlelookup.bench`, ten boots in turns with the same tree without this change: rounds over 20 ms from some in every boot (median 7 and 10) to none in nine boots of ten, the contended p90 from about 100 us a lookup to about 2.5. Not wholly gone: other boots while the host's load rose still had some, with few parks (`docs/repairs/261222/kernel-sync.md`).
- `waitkey.bench`: a turn of two or three threads of one CPU costs 3 to 4.5 us more at the median (21.5 to 24.5, 22 to 26.5 us); the order of the queue is unchanged.
- All of it in stage 2 of `docs/perf/261222/mutex-convoy.md`. Nothing on hardware.

**Deliberately not done**
No queue for spinners and no adaptive spin time: with four CPUs the one cache line they retry on is not measured to matter. `CriticalMutex` and `RwLock` are as they were. The worst single wait of a thread has no benchmark yet. Nothing was run on hardware.

**How it was found**
`docs/perf/261222/mutex-convoy.md`: temporary counters showed a slow round making progress at one wake per acquire. In writing this, the model found two starvations the design text had not: a claim made only in the spin is never made by a waiter that always loses between its look and the queue's lock.

**The user's prediction**
None.

**Three questions you should be able to answer**
- Why does a release that names the next holder make the other threads slower, although nobody is doing less work?
- What would starve without `Handoff`, and what would wake needlessly without `Woken`?
- Why must the thread that takes a free Mutex with waiters take the queue's lock?

---

## The first lock of a walk waits for any holder, in the library too (2026-12-22)

**Files**
- `system/lib/concurrent/include/concurrent/chain_lock.hpp` — `acquire_first_in_chain()` waits on `Retry` and `Backoff`, traps on `Cycle`
- `system/lib/concurrent/test/chain_lock_test.cpp` — takes a first lock held under an older token
- `kernel/kernel/sync/chain_spin_lock.cpp` — `acquire()` and `acquire_first_in_chain()` call it
- `docs/repairs/261215/kernel-sync.md` — item 1 removed

**Symptom**
Latent: the kernel did not call it. Any other caller trapped, in release builds too, the first time the first lock of its walk was held, because the token it had just drawn was younger than the holder's.

**Cause**
"Nothing is held, so this cannot back off" was read as "the answer cannot be `Backoff`". The answer compares ages and says nothing about what the caller holds. What is impossible is the unwinding, since there is nothing to release; so the caller waits.

**Change**
Before, `detail::require(result == Result::Retry)`. After, `detail::require(result != Result::Cycle)`, then a wait on a load until the word is free. The load was in the kernel's two copies of this loop, and moved with them into the one that is left.

**Reference**
Zircon `ChainLock::AcquireFirstInChain()`, `zircon/system/ulib/concurrent/include/lib/concurrent/chainlock.h`.

**Verification**
The new host test traps before the change (exit 133) and passes after. `boot_check.py`: dbg and rel pass, host tests 198 of 198, ktest 173 passed, 0 failed, 41 skipped, as before the change. `clang-tidy`: nothing on changed lines.

**Deliberately not done**
`acquire_or_backoff()` still retries on the exchange rather than on a load; no caller in the kernel uses it.

**How it was found**
By reading, when `ChainSpinLock` could not use the function (2026-12-15).

**The user's prediction**
None.

**Three questions you should be able to answer**
- Why can the first lock of a walk wait for an older holder without risking a deadlock?
- Why is a fresh token the youngest?
- Why is a cycle still an error here?

---

## The library has a chain lock transaction and a guard (2026-12-22)

**Files**
- `system/lib/concurrent/include/concurrent/chain_lock_transaction.hpp` — new: `ChainLockTransaction<Derived>` with `until_done()`, `finalize()`, `restart()` and the count of locks held
- `system/lib/concurrent/include/concurrent/chain_lock_guard.hpp` — new: `ChainLockGuard<Transaction, Lock>`
- `system/lib/concurrent/include/concurrent/chain_lock.hpp` — tokens 1 to 4096 are reserved; drawn tokens start above
- `system/lib/concurrent/test/chain_lock_transaction_test.cpp` — new: the transaction on a fake environment
- `system/lib/concurrent/BUILD.gn`, `BUILD.gn` — the new headers and test

**Symptom**
None. Nothing in the kernel uses it yet.

**Cause**
The retry loop, the token and the state restored between attempts are written out at every site that takes more than one chain lock (`.agents/tasks/chain-lock-transaction/DESIGN.md`). The kernel's `kconcurrent` class had no retry and no caller.

**Change**
An environment derives from the transaction and supplies the CPU's slot, the state saver and the spin hint, so the protocol runs in a host test. A site writes one attempt; `until_done()` runs it again under the same token when it returns `Action::Backoff`, restoring the saved state in between. Its misuse traps in every build: a second transaction on a CPU, an acquisition after `finalize()`, a lock kept across a back-off or past the end.

**Reference**
Zircon `concurrent::ChainLockTransaction::UntilDone()` and `concurrent::ChainLockGuard`, `zircon/system/ulib/concurrent/include/lib/concurrent/chainlock_transaction.h` and `chainlock_guard.h`. Not taken: the `Restart` action, contention tracing, conflict notification.

**Verification**
The new test, 12 cases, 5 of them that a misuse traps, failed to compile before the headers and passes after. `boot_check.py`: dbg and rel pass, host tests 199 of 199, ktest 173 passed, 0 failed, 41 skipped. `clang-tidy`: nothing on changed lines. The thread-safety annotations of the guard are not exercised: no kernel code instantiates it.

**Deliberately not done**
The lock still takes its token as an argument. Saving a transaction across a context switch comes with the first park inside one.

**How it was found**
None.

**The user's prediction**
None.

**Three questions you should be able to answer**
- Why does a back-off keep the token?
- Why is the transaction not the CPU's active one between two attempts?
- Why is every drawn token younger than every reserved one?

---

## The kernel's chain lock transaction runs the retry (2026-12-22)

**Files**
- `kernel/lib/kconcurrent/include/kconcurrent/chain_lock_transaction.hpp`, `src/chain_lock_transaction.cpp` — rewritten on the library's transaction: the CPU's slot and three state savers
- `kernel/tests/chain_lock_transaction_test.cpp`, `kernel/tests/BUILD.gn` — new
- `docs/repairs/261103/kernel-task-sched.md` — item 31 removed

**Symptom**
None. The old class had no caller, and nothing uses the new one yet.

**Cause**
The old class drew a token and kept interrupts off, but left the retry to its caller, saved nothing else, and locked only a bare `concurrent::ChainLock`. It could not replace any of the hand-written loops.

**Change**
Before, a scope object with `acquire_first()`, `acquire()`, `release()` and `begin_mutation()`, and a `for (;;)` at the caller. After, `ChainLockTransaction::until_done(tag, attempt)`: the tag is the one a Guard would be written with (`IrqSave`, `IrqSaveAndPreemptDisable`, `sync::NoIrqSave` for a caller with interrupts off already), and the locks are held through `kconcurrent::ChainLockGuard`. `current()` is now `active()` and states that its caller cannot migrate, which closes item 31: its callers are the transaction's own, inside a saver.

**Reference**
Zircon `::ChainLockTransaction` and its `StateSaver`s, `zircon/kernel/lib/kconcurrent/`.

**Verification**
The three new tests, one per saver, did not compile before the rewrite and pass after. `boot_check.py`: dbg and rel pass, host tests 199 of 199, ktest 176 passed, 0 failed, 41 skipped. `clang-tidy`: nothing on changed lines.

**Deliberately not done**
`sync::ChainSpinLock` does not yet have what `ChainLockGuard` asks of a lock; that comes with the first site converted. Reserved tokens are given out from the context switch step on.

**How it was found**
None.

**The user's prediction**
None.

**Three questions you should be able to answer**
- Why is preemption enabled before interrupts are restored?
- Why can no interrupt handler run during an attempt?
- Why is the CPU's slot read without a lock?
