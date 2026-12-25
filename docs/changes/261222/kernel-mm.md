# kernel-mm changes

## A kernel stack is 32 KiB and keeps an unmapped page below it (2026-12-22)

**Files**
- `kernel/mm/stack.cpp` — `Stack::init()` puts the stack in a sub-area one page longer than itself and maps it above that page.
- `kernel/mm/include/ours/mm/stack.hpp` — `DEFAULT_STACK_SIZE` is 32 KiB; the stack holds its area rather than its mapping.
- `kernel/tests/kernel_stack_test.cpp` — `KernelStack.KeepsAnUnmappedPageBelowIt`.
- `kernel/kernel/task/ipi_service.cpp` — a comment no longer states the stack size.

**Symptom**
`ktest all` in the dbg image stopped twice with a double fault, in two unrelated tests, `rip` on the `pushfq` of `HpetClockSource::read()`.

**Cause**
The kshell thread, which runs the `ktest` bodies, overflowed its 16 KiB stack. A stack was a mapping placed directly in the kernel root area, so the next stack began where the previous one ended, with nothing between. Running off the bottom therefore did not fault: it wrote into the neighbouring thread's stack. It faulted only when that neighbour had already been freed, and then as a double fault, because the CPU cannot push the page fault's frame on the same unmapped stack. So the two reports were the rare visible case, and a passing run could still have corrupted memory.

The frames prove it: `read()` makes a 0x270-byte frame, both reports had `rsp = rbp - 0x270`, with `rbp` at the bottom of kshell's stack and `rsp` below it. A high-water measurement over one `ktest all` (free stack painted before each test) gave a median of 9360 and a maximum of 14912 of 16384 bytes, with the two failing tests first and fourth. At the second fault the depth was 16944; the difference from the measured maximum is taken to be an interrupt at a deep point, and was not captured.

**Change**
Before:

```cpp
auto mapping = rvma->map_vmo(VirtAddr::Anywhere, size, 0, ...);
```

After:

```cpp
rvma->create_subvma(VirtAddr::Anywhere, size + PAGE_SIZE, ..., "k-stack", &area);
area->map_vmo(area->base() + PAGE_SIZE, size, 0, ...);
```

The area reserves the guard page: it is unmapped, and no other request can be placed in it. `DEFAULT_STACK_SIZE` went from 16 to 32 KiB, so every thread now commits 16 KiB more.

Rejected: enlarging only the stack of the thread that runs tests (other threads go through the same teardown and logging paths, with system calls under them); a larger stack without the guard (the next overflow would be silent again); a guard without the larger stack (the tests would double fault on every deep interrupt).

**Reference**
Zircon `KernelStack::Init()`, which places each kernel stack in a VMAR with guard pages around it. Linux `alloc_thread_stack_node()` with `CONFIG_VMAP_STACK`.

**Verification**
The test failed first, on "nothing is mapped below the stack". After the change: `boot_check.py` dbg 51 passed, 5 skipped, 0 failed; rel 49 passed, 8 skipped, 0 failed, 7/7 required; host tests 189 passed; KTEST 162 passed, 0 failed, 17 skipped. `clang-tidy` reports nothing on the changed files. The cost of the extra area per thread was not measured.

**Deliberately not done**
The boot stack and the interrupt stacks have no guard page (`docs/repairs/261222/kernel-mm.md`). Large frames were not reduced (`HpetClockSource::read()` has 584 bytes of locals). The double fault report does not say "stack overflow". No death test overflows a stack on purpose.

**How it was found**
The second report's `rbp - rsp` equalled the frame size in `llvm-objdump` of `read()`; the boot log named the stack at `rbp` as kshell's; a temporary paint-and-scan probe around each test measured the high-water mark.

**The user's prediction**
None

**Three questions you should be able to answer**
- Why did the overflow usually cause no fault at all?
- Why is it reported as a double fault rather than a page fault?
- What does the sub-area do for the guard page that leaving a hole would not?

## A test no longer returns holding a chain lock, and the ktest runner fails one that does (2026-12-22)

**Files**
- `kernel/tests/pi_chain_test.cpp` — `take_pair()` takes the last queue's lock and the runner's PI lock, backing off when told to; both blocks of `PiPropagate.TheOwnerRunningOnAnotherCpuIsPlacedAgain` use it.
- `kernel/lib/ktest/include/ktest/session.hpp` — `AtomicContext`, and `Run::run_test()` compares it before and after each test.
- `kernel/lib/ktest/src/runner.cpp` — `KernelServices::atomic_context()`.
- `kernel/lib/ktest/test/session_test.cpp` — three host tests of the verdict.
- `kernel/lib/ktest/README.md` — states the rule.

**Symptom**
Twice, on a loaded host, `ktest all` panicked in `LargePage.LeavesSplitWithSetAsideTables` with `page fault at 0x8205000 resolved with 1 spin lock(s) held on this CPU`, after `PiPropagate.TheOwnerRunningOnAnotherCpuIsPlacedAgain` and `Idle.CountersMakeSenseOnAQuietMachine` had failed.

**Cause**
A chain lock's second acquisition under a token is not a plain wait. When the lock is held under an older token, `acquire_in_chain()` answers `Backoff`, and the caller must release every chain lock it holds and start again under the same token; that is how the walk avoids a deadlock without a fixed lock order. The test wrote the two acquisitions as `ASSERT_TRUE(take_first(...))`, as if the second lock could only be free. It is not the test's own lock: the runner is a running thread, and its CPU takes its PI lock at every reschedule.

`ASSERT_TRUE` returns from the function. It does not unwind what the function did by hand, so the queue's lock stayed held. The interrupt disabler is a scope object and did run, so the CPU went on with interrupts on and its spin-lock count one too high, which nothing checked until much later: the next soft fault on that CPU, some twenty tests on. The return also skipped `runner->stop`, so the runner spun on CPU 1 for the rest of the run, which is why the `Idle` test failed too. One failed check thus showed up as three reports, the loudest of them in the memory code.

**Change**
The test takes the pair as a walk does:

```cpp
// before
ASSERT_TRUE(take_first(queue_lock, token), "the last queue is free");
ASSERT_TRUE(take_first(owner_lock, token), "the runner's PI lock is free");

// after, in take_pair()
while (true) {
    queue.acquire_first_in_chain(token);
    if (owner.acquire_in_chain(token) == Result::Ok) {
        return;
    }
    queue.release();
    arch::spin_hint();
}
```

The token is kept across rounds, so it only grows older than the claims it meets and the loop ends.

The runner now reads the running CPU's spin-lock count and the interrupt flag before and after each test, and a difference is one more failed check, named after the test. It compares with the state the test started in, so an earlier test's leak is not charged to the ones after it. The count is per CPU: a thread moved to another CPU between the leak and the read is missed. Preemption's count is not compared.

Rejected: changing the assertion in `vm_aspace.cpp`, which reported a lock that was really held; having the runner release or repair what it finds, which would hide the state the failure is about.

**Reference**
None, this project's own design.

**Verification**
Two of the three host tests failed before the check was written (the third is the case that must not be reported); all three pass with it. Under lldb, `acquire_in_chain()` made to answer `Backoff` once in the fixed test: the second round took both locks and the test reported `OK`. Under lldb, one `note_lock_dropped()` skipped at the test's last release: `ktest: FAIL ... returned with 1 spin lock(s) held and interrupts on, having started with 0 and interrupts on`. `boot_check.py`: dbg and rel pass, 189 host tests pass, `ktest all` 168 passed, 0 failed, 17 skipped. clang-tidy reports nothing on the changed lines. Not measured: repeated `ktest all` under load.

**Deliberately not done**
No check after suite hooks or environment stages: only tests are compared. No per-thread lock count, which would close the migration gap but is a change to the spin lock itself.

**How it was found**
The serial log of one of the two panics had survived, and its first failure was not the panic: `take_first(owner_lock, token) is false` at `pi_chain_test.cpp:1094`. Reading the error lines from the top, not from the panic up, gave the lock. Forcing that one call to answer `Backoff` with `thread return (int)2` in lldb then produced the same three reports, at the same lines and address, on demand; the queue's lock word at the panic still held the walk's token with holder CPU 0.

**The user's prediction**
None.

**Three questions you should be able to answer**
- Why may the second lock of a walk be refused while the first never is?
- Why did a missing release in a scheduler test surface as a page-fault assertion?
- Why does the runner compare with the state before the test rather than with zero?
