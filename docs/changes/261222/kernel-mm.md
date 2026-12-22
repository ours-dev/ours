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
