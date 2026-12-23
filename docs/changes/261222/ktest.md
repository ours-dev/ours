# ktest changes

## The ktest runner fails a test that returns holding a spin lock (2026-12-22)

**Files**
- `kernel/lib/ktest/include/ktest/session.hpp` — `AtomicContext`, and `Run::run_test()` compares it before and after each test.
- `kernel/lib/ktest/src/runner.cpp` — `KernelServices::atomic_context()`.
- `kernel/lib/ktest/test/session_test.cpp` — three host tests of the verdict.
- `kernel/lib/ktest/README.md` — states the rule.

**Symptom**
`ktest all` panicked on a soft fault with a spin lock held, long after the test that left it held.

**Cause**
`ASSERT_TRUE` returns from the test and unwinds nothing done by hand. A lock left held that way was reported only much later, by the next soft fault on that CPU.

**Change**
The runner reads the CPU's spin-lock count and the interrupt flag before and after each test; a difference is one more failed check, named after the test. A thread moved to another CPU in between is missed, and preemption's count is not compared.

Taken from `f730bf6cf` on `exp/refactor.channel-only` without its change to `pi_chain_test.cpp`: the baseline already takes those two locks with `take_both()` (`bf815f6b4`).

**Reference**
None, this project's own design.

**Verification**
`./ours test`: dbg and rel pass, 198 host tests, `ktest all` 173 passed, 0 failed, 41 skipped.

**Deliberately not done**
No check after suite hooks or environment stages. No per-thread lock count.

**How it was found**
See `f730bf6cf` on `exp/refactor.channel-only`.

**The user's prediction**
None.

**Three questions you should be able to answer**
None
