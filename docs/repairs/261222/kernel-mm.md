# kernel-mm outstanding repairs

## 1. The boot stack and the per-CPU interrupt stacks have no guard page

**Severity**
Low: no overflow of either has been seen; if one happens it corrupts the neighbouring data silently.

**Symptom**
Latent. Cannot be seen until code on one of these stacks uses more than 16 KiB.

**Cause**
Only a stack made by `mm::Stack::init()` keeps an unmapped page below it. The boot stack `init_first()` adopts (`KERNEL_STACK` in `start.S`, `.bss`) and the IST stacks (`InterruptStack` in `percpu.hpp`, arrays in per-CPU data) sit directly against other data.

**Change**
Not designed. Both live in statically laid out memory, so a guard needs the page below each unmapped after the fact, or the stacks moved into mappings of their own.

**Reference**
None, this project's own design.

**Acceptance**
A write below either stack faults.

## 2. `ktest all` panics now and then on a page fault resolved under a spin lock

**Severity**
High: a kernel panic, seen twice and not reproduced on demand.

**Symptom**
2026-12-22, `exp/refactor.channel-only` with the handle borrow not yet committed, a loaded host: `ktest all` stopped in `LargePage.LeavesSplitWithSetAsideTables` with `page fault at 0x8205000 resolved with 1 spin lock(s) held on this CPU`. The same run failed `PiPropagate.TheOwnerRunningOnAnotherCpuIsPlacedAgain` and `Idle.CountersMakeSenseOnAQuietMachine`, both of which count on timing. The test alone and three more runs of `ktest all` passed. Seen again the same day after the borrow was committed, with the same test, address and two companion failures, before a commit of benchmarks and documents; host load about 10.

**Cause**
Not known. The report has no backtrace, so the lock and the faulting code are not identified, and it is not established whether the change then uncommitted had a part.

**Change**
Run `ktest all` in a loop until it repeats, and stop at the assertion in `kernel/mm/vm_aspace.cpp` under the debugger for the backtrace.

**Reference**
None, this project's own design.

**Acceptance**
The faulting site is known and fixed, and twenty runs of `ktest all` in a row pass.

