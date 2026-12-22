# kernel-mm outstanding repairs

## 1. A double fault on a kernel stack during `ktest all`, seen twice

**Severity**
High: the kernel panics. Seen once, not yet reproduced.

**Symptom**
On 2026-12-22 one `ktest all` in the dbg image (QEMU, 4 CPUs) stopped in `PageSource.FaultsWaitForAProvider`, after the line `pagesource:   read(): Ok read 0x9a9e50c000000004`:

```text
Double fault: vector=8, error_code=0x0
  rip=+0x455f3  cs=0x10  rsp=0xffffff8804054e80
  rdi=0xffffff88402f0e78  rbp=0xffffff88040550f0
```

`+0x455f3` is the `pushfq` in `HpetClockSource::read()`. Ten seconds later the lockup detector reported cpu0, halted in `panic_exception`. The log had shortly before shown a kernel stack allocated at `[0xffffff8804051000, 0xffffff8804055000)` and the thread `pagesource-access` preparing to exit: `rsp` lies inside that range and `rbp` above it.

The build was that of the change "every Send the kernel takes is answered" (`docs/changes/261222/event-ring.md`) with one call in `revoke_handle` taken out, in which one earlier `EventRing` test had failed an assertion. Not seen in 30 runs of `ktest sel=PageSource.*` in one boot, nor in the two full runs of the build with that call.

Seen again the same day in another test, `Steal.IdleCpuTakesQueuedThreadsByNodeAndAffinity`, in the build of "A handle can carry a badge" (`docs/changes/261222/object.md`): `rip` on the same `pushfq`, `rsp=0xffffff8804054dd0`, `rbp=0xffffff8804055040`, the same stack range. The test had run for two seconds, and the lines before the fault are only frames being freed. Six more runs of `ktest all` in that build passed.

**Cause**
Unknown. A `pushfq` can only fault on its stack, so a CPU was running on a stack that was no longer mapped; how it got there has not been looked into. Whether it predates the change above has not been checked.

**Change**
Reproduce first: repeat `ktest all` with this build and with `4e1b4b48c`.

**Reference**
None, this project's own design.

**Acceptance**
`ktest all` passes repeatedly, and the fault is explained.
