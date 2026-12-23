# mm changes

## An assertion no longer puts a line buffer in its caller's frame, and a kernel stack has an unmapped guard below it (2026-12-22)

**Files**
- `system/public/ours/assert.hpp` — `panic()` and both `panic_assertion()` are noinline and cold
- `kernel/mm/include/ours/mm/stack.hpp`, `kernel/mm/stack.cpp` — each stack is an area of its own with `GUARD_SIZE` unmapped bytes below it; `Stack::guards()`
- `kernel/arch/x86/kernel/faults.cpp` — a #PF or #DF whose `cr2` is in the running thread's guard is reported as a stack overflow
- `kernel/products/BUILD.gn` — `kernel_stack`: the stack size, the guard size and `-Wframe-larger-than`
- `kernel/arch/x86/kernel/start.S` — the boot stack takes its size from the build
- `kernel/commands/crash.cpp` — `crash how=stack-overflow`
- `kernel/tests/kernel_stack_test.cpp`, `kernel/tests/BUILD.gn` — the tests
- `scripts/kshell_run.py`, `scripts/test_kshell_run.py` — the script judges the new crash command

**Symptom**
A full `ktest sel=all` of the debug kernel ended in a double fault now and then, three times in one day in `Steal.IdleCpuTakesQueuedThreadsByNodeAndAffinity`. Where the memory below a stack belonged to somebody, it was written over without a sign.

**Cause**
Two things, and either alone would have been survivable.

`panic()` and `panic_assertion()` were `FORCE_INLINE`, and each renders into a `char buffer[512]`. An assertion is a call to one of them, so the buffer became part of the frame of every function that asserts. The path to a panic is never taken in a healthy kernel, but the frame is reserved in the prologue, on every call. About 25 frames of the deepest path were near 640 bytes: thread spawn, stack allocation, VMO commit, then a preemption with the scheduler, the timer queue and the clock on top. The repair item blamed the log lines' buffers; that was wrong, and was found wrong by reading frame sizes, not by reading the code.

`Stack::init()` mapped the stack straight into the kernel's root area with nothing reserved around it. What lay below was whatever was mapped next, often another stack. So an overrun was silent, and the machine faulted only when the neighbour had been freed, at an instruction that had nothing to do with the cause.

**Change**
Before:

```cpp
template <typename... Args>
FORCE_INLINE [[noreturn]]
auto panic(std::string_view fmt, Args &&...args) -> void {
```

After:

```cpp
template <typename... Args>
[[noreturn, gnu::noinline, gnu::cold]]
auto panic(std::string_view fmt, Args &&...args) -> void {
```

A stack is now a child area of `GUARD_SIZE + size` bytes with one mapping at the top of it, so nothing else can be placed in the guard. The guard is 8 KiB and not one page because frames over 4 KiB exist (the largest is 5120 bytes), and `-Wframe-larger-than=6144` makes a frame that could step over the guard a build error.

A push below the stack faults, the CPU cannot push the fault's frame, and the result is a #DF on its own stack with the address still in `cr2`. The report enters panic mode first, because the thread may have been inside a log line and holding the serial logger's lock.

The stack stays 16 KiB. Rejected: 32 KiB in the debug kernel, which keeps the frames and pins 16 KiB more for each thread; `-fstack-clash-protection` with a one-page guard, which costs code in every large prologue; a stack for interrupts, not needed for the margin now.

**Reference**
Zircon `kStackGuardRegionSize`, `zircon/kernel/vm/kstack.cc`. Linux `CONFIG_VMAP_STACK`, and its `handle_stack_overflow()` for the report.

**Verification**
- `KernelStack.*`: 5 of 6 failed before the change, 6 of 6 pass.
- `crash how=stack-overflow`: a bare `Double fault` before, `Kernel stack overflow: thread kshell ...` after.
- `ktest sel=all`: 10 of 10 runs on the default build and 10 of 10 on `ubsan-trap`, each 173 passed, 41 skipped.
- `ninja -C out/bringup.x86 verify`: passed. `verify_full` not run.
- Deepest stack in one `ktest sel=all`, with a per-function probe that was not committed (its own overhead included): debug 19360 → 8640 bytes, `ubsan-trap` 20352 → 8720. That leaves more than 7 KiB of 16 KiB.
- Debug kernel functions with frames of 512 bytes or more: 876 → 143.

**Deliberately not done**
- No guard below the boot stack.
- No stack for interrupts (`docs/repairs/261005/unwind.md` item 2 still adds its frames to the interrupted thread's).
- The shell's bench commands and `elfload` keep frames of 4 to 5 KiB.

**How it was found**
`rip` of the double faults was a `push` or `call`, with `rsp` just below a stack's base. Frame sizes read from `llvm-objdump` showed the same ~640 bytes all along the path, and a probe built with `-finstrument-functions-after-inlining` recorded the deepest backtrace.

**The user's prediction**
None.

**Three questions you should be able to answer**
1. Why does a panic buffer cost stack in a kernel that never panics?
2. Why does running off a guarded stack raise a double fault and not a page fault?
3. What would a one-page guard miss, and what keeps the 8 KiB one from missing it?
