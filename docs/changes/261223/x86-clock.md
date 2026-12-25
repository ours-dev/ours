# x86-clock changes

## Both writes that start the HPET's periodic mode reach the device (2026-12-23)

**Files**
- `kernel/arch/x86/kernel/include/ours/arch/hpet_regs.hpp` — `HpetTimerRegs::comparator_value` is `volatile`, like the registers around it
- `docs/api/kernel/arch/x86/kernel/include/ours/arch/hpet_regs.hpp.md` — generated, new
- `docs/repairs/261223/x86-clock.md` — what the comparison with Linux left open

**Symptom**
Latent on QEMU, which keeps ticking after a single write. In the disassembly of both the dbg and the rel kernel, `HpetChannel::set_mode_periodic()` read the main counter, threw the value away and stored only the period. Hardware was not tried. The comment on that function says what one missing write does there: the tick fires once and stops, and the local APIC calibration hangs the boot.

**Cause**
The two writes go to one address and mean two things: with `Tn_VAL_SET_CNF` set, the first is the time of the first interrupt and the second is the period. That rule is the device's. To the compiler, `comparator_value` was a plain `u64` in memory, and of two stores to the same place with no load between them the first can be seen by nobody, so it is removed (dead store elimination). Nothing warns: for memory it is right.

`volatile` is what tells the compiler that an access is itself the effect. It must then make every one, once, and in the order written relative to other volatile accesses. The second half matters in `set_next_event_tick()`: it writes the comparator and reads the counter back to see whether the write was in time. With the comparator plain, the compiler was free to put the write after that read, and the answer would have been about a write not made yet. In the builds looked at it had not done so.

So the fix of 2026-09-03 (`4fbc03436`), which made one write into two, was right in the source and lost in the compiler. A boot could not tell, since QEMU accepts either.

**Change**

```cpp
// before
volatile ConfigAndCapRegs conf_caps;
u64 comparator_value;
volatile u64 fsb_int_route;
// after
volatile ConfigAndCapRegs conf_caps;
volatile u64 comparator_value;
volatile u64 fsb_int_route;
```

Rejected:
- `ktl::write_once()` at the three writes: it repairs the calls of today, and the next one written without it is wrong again. The property belongs to the register.
- Pointers to volatile in the driver (`HpetRegs volatile *`), which would cover a field someone forgets. This header marks each register, and it would then be said in two places.

**Reference**
Linux `hpet_clkevt_set_state_periodic()` (`arch/x86/kernel/hpet.c`) makes both writes through `hpet_writel()`, which is `writel()`, a volatile store. It does two more things that this driver does not: it stops the main counter around them, and waits 1 us between them. Neither was added, see below.

**Verification**
The accesses of `set_mode_periodic()`, from `llvm-objdump` of `vmours` (rel) and `vmours.with-tests` (dbg), the same in both:

| Before | After |
|---|---|
| `movq 0xf0(%rax), %rax` (counter) | `movq 0xf0(%rax), %rax` (counter) |
| | `addq %rdx, %rax` |
| | `movq %rax, 0x8(%rcx)` (first interrupt) |
| `movq %rdx, 0x8(%rcx)` (period) | `movq %rdx, 0x8(%rcx)` (period) |

- `set_next_event_tick()`: counter, comparator, counter, in both kernels, before and after.
- `./ours test --out out/hpet.x86` on `4da916d58` with this change: dbg PASS (48 passed, 5 skipped), rel PASS (46 passed, 8 skipped, 8/8 required), host tests 206 passed, `ktest` 186 passed, 0 failed, 40 skipped.
- The tick measured against the clock source at boot: 10.07 ms in dbg and 10.08 ms in rel, 10 ms expected.
- `./ours fmt cpp --check` is clean, and `clang-tidy` reports nothing on the changed line.
- Not measured: anything on hardware.

The same mistake elsewhere: a device register reached through a type that is not volatile. Searched: every `volatile`, every mapping of physical memory and every struct or class of registers in `kernel/`, `system/` with its submodules, `examples/` and `benches/`. Not searched: `vendor/`, other branches.

| Site | Verdict | Evidence |
|---|---|---|
| `hpet_regs.hpp`, the other registers | safe | each is `volatile`; `BitFields` has volatile overloads, and the config register's three updates are all in the disassembly |
| `system/lib/pci/include/pci/pci.hpp`, `Config` | same defect, latent | a `std::span<u8>` over PCI configuration space; right as compiled today, wrong in a probe that inlines `size_bar()`. Fixed the same day in a change of its own, `261223/pci.md` |
| `arch/x86/apic/ioapic.hpp`, `xapic.hpp` | safe | `volatile u32 *` for every access |
| `nvme.hpp` `Regs`, `Queues`; `virtio.hpp` queue memory | safe | each access through a volatile pointer; the legacy virtio registers are I/O ports |
| `kernel/lib/userabi/vdso/clock.cpp`, `sample_counter()` | safe | one relaxed atomic load of the HPET's counter, which the compiler neither folds nor repeats |
| `kernel/arch/x86/phys/vga_console.cpp` | safe | `volatile u8 *` |
| NVMe and virtio data pages, filled and read by `memcpy` | cannot tell | memory, not registers: no access is lost, but C++ does not order it against the volatile doorbell |

**Deliberately not done**
- Stopping the counter and the 1 us pause. Both are about hardware, which was not tried. Linux's own history says the pause without the stop hung a machine (`c23e253e67c9`), and the stop halts a clock that the kernel and user programs read. Repair item 1 of `261223/x86-clock.md`.
- `pci::Config`, in this change. It is another subsystem's interface, with two drivers and three test suites on it: see `261223/pci.md`.
- A test. On QEMU the kernel behaves the same with one write and with two, and a check that the field is `volatile` would only repeat the declaration. The disassembly is the evidence.

**How it was found**
While looking into `TickBroadcast.ServesTicksThroughAGroup` on a busy host, where it was not the cause: the HPET functions were read in `llvm-objdump` output, and one of the two stores in the source was missing.

**The user's prediction**
None.

**Three questions you should be able to answer**
1. Why may the compiler drop the first of two stores to a plain `u64`, and what does `volatile` forbid it?
2. In `set_next_event_tick()`, what would the read-back prove if the write could come after it?
3. Why does the pause between Linux's two writes not replace stopping the counter?
