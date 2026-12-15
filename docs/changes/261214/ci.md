# ci changes

## CI runs the kernel's tests (2026-12-14)

**Files**
- `.agents/skills/verify/scripts/boot_check.py` — `run_kernel_tests()`
- `.agents/skills/verify/SKILL.md`

**Symptom**
Latent: `ktest all`, 114 tests, ran only when someone typed it. `boot_check.py`, and so CI and the check before every commit, judged the boot's own self-checks and the host tests. `PmNode.LowZonesKeepAReserve` was recorded as failing on the default machine and nothing had stopped, and the concurrent COW test written the same day would never have run.

**Cause**
The kernel's tests are run through the kernel shell of a dbg boot, which `kshell_run.py` types into, and `boot_check.py` booted its images only to read their logs.

**Change**
After the boots and the host tests, `boot_check.py` runs `scripts/kshell_run.py "ktest all"` against the same build, prints a `ktest` line and keeps the boot's serial log as `ktest.log` beside the others, which `ci.py` already uploads. It runs once the other boots are over, not beside them, because some tests count what other CPUs do in a window of time. It is skipped when the dbg boot failed, and by `--only rel` and `--no-tests`. The command timeout is four times the boot timeout, so a CI runner gets 720 s where the local default is 240 s.

**Reference**
None.

**Verification**
`boot_check.py` on the default machine: dbg and rel pass, 186 host tests, `ktest` 97 passed, 0 failed, 17 skipped in 53 s. `ktest all` 20 runs in a row at 4 CPUs: all passed, 51 to 56 s each. With `SMP=2`, where two tests fail, the `ktest` line says FAIL, names the test and the exit code is 1. Not yet seen on a GitHub runner, which has fewer cores than this machine.

**Deliberately not done**
- No test is left out. `Steal.IdleCpuTakesQueuedThreadsByNodeAndAffinity` failed one run in six on 2026-11-14 (`docs/repairs/261114/kernel-task-sched.md`) and did not in 21 runs now, so a red run on it is that repair item and not a new fault.
- Only the dbg image, the only one with a kernel shell, and only the default machine. The lockdep build, the four-node machine, `ktest death` and the `*.test` commands are run by hand.

**How it was found**
Reading why `PmNode.LowZonesKeepAReserve` had been failing unnoticed.

**The user's prediction**
None.

**Three questions you should be able to answer**
- Why does the kernel's test run need a boot of its own and not the ones the check already makes?
- Why does it run after the other boots and not beside them?
- What does a red `ktest` line on CI not tell you, and what do you read next?

## A failed kernel test's own numbers are printed (2026-12-14)

**Files**
- `.agents/skills/verify/scripts/boot_check.py` — `test_output()`

**Symptom**
The first CI run with the kernel's tests failed two timer tests on `median < limit`, and the log said `expected <unprintable>, actual <unprintable>`: how far over the limit they were could not be read, and `ktest.log` is only in the run's artifact.

**Cause**
A check on a `Duration` has no printable form, and the test's own `log::info` line with the median was not in `boot_check`'s output.

**Change**
For each failed test the `ktest` line is followed by the info-level lines the test logged between its RUN and FAILED lines, 12 at most.

**Reference**
None.

**Verification**
`SMP=2` on the default build, where `Steal.IdleCpuTakesQueuedThreadsByNodeAndAffinity` fails: its `steal:` lines follow the FAIL line.

**Deliberately not done**
`Duration` is not made printable.

**How it was found**
Reading the first red CI run.

**The user's prediction**
None.

**Three questions you should be able to answer**
- Why is a test's own info line more useful than the failed check's message here?
- Why does the output stop at 12 lines?
- Where else does the full serial log of the run end up?
