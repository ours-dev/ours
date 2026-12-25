# pci changes

## Every access to PCI configuration space is one volatile access of the register's width (2026-12-23)

**Files**
- `system/lib/pci/include/pci/pci.hpp` — `Config` holds a `std::span<u8 volatile>`; its reads and writes go through one private `register_at<Register>()`
- `system/driver/nvme/nvme.cpp`, `system/driver/virtio-blk/virtio_blk.cpp` — the span over the mapped ECAM window is `u8 volatile`
- `system/lib/pci/test/pci_test.cpp`, `system/lib/nvme/test/nvme_test.cpp`, `system/lib/virtio/test/virtio_test.cpp` — the fake window is `alignas(u32)`, which `Config` asks of its window
- `docs/api/system/lib/pci/include/pci/pci.hpp.md` — generated, new
- `docs/repairs/261223/pci.md` — item 1 fixed and removed; items 2 and 3 found on the way
- `docs/repairs/261223/scripts.md` — `./ours emu add-disk` does not work, found while verifying

**Symptom**
Latent. Both drivers as built kept every access. In a probe where `Config` was a local, `size_bar()` answered 16 bytes for every memory BAR, whatever the device said, and wrote the command register not once.

**Cause**
The ECAM window is device registers, and `Config` went through it as `std::span<u8>`, ordinary memory. For memory the compiler may answer a load from the store before it, and drop a store that is overwritten with no load in between. `size_bar()` is made of exactly those: store all ones to a BAR, read back which bits stuck, restore the old value. The point of the load is that the answer differs from the store, and only a device does that.

The two mistakes fed each other. Once the load was answered by the store, nothing read the window between the two BAR writes or between the two command writes, so the write that turns decoding off was dead too. The one that restores the register then stored the value it already had, and went as well.

The drivers escaped by aliasing, not by design. A `u8` store may change any object, the `Config` behind the reference included, so the compiler loaded the window's pointer again after each byte and could not tell that it was the same window. Inlining `size_bar()` into a caller whose `Config` lives in registers takes that away.

**Change**

```cpp
// before
auto write32(usize index, usize offset, u32 value) -> void {
    for (auto i = usize{0}; i < 4; ++i) {
        m_bytes[index * FUNCTION_STRIDE + offset + i] =
            static_cast<u8>((value >> (8 * i)) & 0xFF);
    }
}
std::span<u8> m_bytes;
// after
auto write32(usize index, usize offset, u32 value) -> void {
    register_at<u32>(index, offset) = value;
}
template <std::unsigned_integral Register>
auto register_at(usize const index, usize const offset) const -> Register volatile & {
    static_assert(std::endian::native == std::endian::little);
    return *reinterpret_cast<Register volatile *>(&m_bytes[index * FUNCTION_STRIDE + offset]);
}
std::span<u8 volatile> m_bytes;
```

`volatile` sits on the span `Config` takes, not only on the accesses, so the property belongs to the window. A driver whose window is `u8 volatile` no longer compiles against a `Config` over plain bytes, which is what keeps the fix. Plain memory still converts, for the host tests.

The width was a separate decision: one access of the register's width, for `read16()`, `read32()` and `write32()`.
- `volatile` alone would have made things worse. The compiler used to merge the four byte loads into one; it may not merge volatile ones, so `size_bar()` in the probe becomes four single-byte accesses for each register access.
- A register written a byte at a time passes through three values nobody meant. `size_bar()` leaves I/O decoding on while it sizes an I/O BAR, and `program_bridge_memory()` writes the window of a bridge that may be forwarding already.
- A register read a byte at a time can be torn. For the vendor id the PCIe specification gives a rule: a device that is not ready answers 0001h only to a request for both bytes at once (Base Specification 2.3.2, from memory, not re-read). That needs RRS Software Visibility, which nothing here turns on.

The cost is a precondition that byte accesses did not have: the window starts on a 4-byte boundary and an offset is a multiple of the register's width. Every offset used is. The code also depends on the byte order now, hence the `static_assert`.

Rejected:
- Volatile accesses inside `Config` over a `std::span<u8>`: right today, but a driver could go on reading its window as plain memory.
- `volatile` bytes, assembled into a register: the reasons above.

**Reference**
Linux `pci_mmcfg_read()` and `pci_mmcfg_write()` (`arch/x86/pci/mmconfig_64.c`), through `mmio_config_readw()`, `mmio_config_readl()` and `mmio_config_writel()` (`arch/x86/include/asm/pci_x86.h`): one `asm volatile` access of the width. `size_bar()` is Linux's `pci_read_bases()` (`drivers/pci/probe.c`).

**Verification**
The probe builds `Config` as a local and returns `size_bar(config, 3, 0)`, compiled with the `user-x86` flags of `system/lib/nvme/src/nvme.cpp`. Function 3's command register is at `0x3004` and its BAR 0 at `0x3010`. The path of a 32-bit memory BAR:

| Before | After |
|---|---|
| `movl 0x3010(%rdi), %ecx` (old value) | `movl 0x3010(%rdi), %ecx` (old value) |
| | `movl 0x3004(%rdi), %esi` (command) |
| | `movl %eax, 0x3004(%rdi)` (decode off) |
| `movl $0xffffffff, 0x3010(%rdi)` | `movl $0xffffffff, 0x3010(%rdi)` |
| `movl $0xfffffff0, %eax` (no load) | `movl 0x3010(%rdi), %eax` (the answer) |
| `movl %ecx, 0x3010(%rdi)` (restore) | `movl %ecx, 0x3010(%rdi)` (restore) |
| | `movl %esi, 0x3004(%rdi)` (decode as it was) |

- `pci::size_bar` in the built `nvme` and `virtio-blk`, the same code in both: command read, command write, BAR write, BAR read, the same pair for the high half, both restores, command write. Each is one `movl`; before, each write was four `movb`. The function went from 1023 to 585 bytes.
- `./ours test --out out/pci.x86` on `4da916d58` with this change and the uncommitted HPET fix of `x86-clock.md`: dbg PASS (48 passed, 5 skipped), rel PASS (46 passed, 8 skipped, 8/8 required), host tests 206 passed, `ktest` 186 passed, 0 failed, 40 skipped. Among the host tests: pci 10, nvme 14, virtio 15.
- `./ours test --out out/pci.x86 --variant asan` (AddressSanitizer and UBSan, which checks alignment): host tests 206 passed.
- Hot-plug, on the rel image with two empty root ports: an NVMe disk and then a legacy virtio disk were added over QMP, each followed by `pci-rescan`. Both were claimed and published, as `block/000` and `block/001`. QEMU's `info pci` shows the NVMe BAR at `0xdc000000`, 16 KiB, and the virtio one at I/O `0xe000`, 128 ports, with both bridge windows open; the image from before the change shows the same.
- `./ours fmt cpp --check` is clean, and `clang-tidy` reports nothing on the changed lines beyond the test members' names, which were there.
- Not measured: anything on hardware.

**Deliberately not done**
- A host test of the accesses. Plain memory answers the same with and without them, and the type already refuses to go back. The disassembly is the evidence.
- Linux's rule that the access goes through `%eax`. It is for AMD family 10h only, which is older than the x86-64-v2 this tree is built for.
- A 16-bit write for the command register, and I/O decoding off while an I/O BAR is sized. Both are what Linux does, and both change what the device sees, not how it is written. Items 2 and 3 of `docs/repairs/261223/pci.md`.

**How it was found**
In the search for the HPET's mistake elsewhere (`x86-clock.md`, same day): every mapping of device memory reached through a type that is not volatile.

**The user's prediction**
None.

**Three questions you should be able to answer**
1. Why did the write that turns decoding off disappear together with the load of the BAR?
2. Why did the same function keep every access in the drivers, and which change to a caller would have ended that?
3. Why does `u8 volatile` without a register-wide access make a BAR write worse than the plain bytes did?

## Changing the command register leaves the status register alone (2026-12-23)

**Files**
- `system/lib/pci/include/pci/pci.hpp` — `Config::write16()`
- `system/lib/pci/include/pci/bar.hpp` — `read_command()` and `write_command()`, 16 bits each; `size_bar()` and `enable_function()` use them; the `COMMAND_*` bits are `u16`
- `system/lib/pci/include/pci/bridge.hpp` — `enable_bridge()` calls `enable_function()`, whose body it repeated
- `system/lib/pci/test/pci_test.cpp`, `system/lib/nvme/test/nvme_test.cpp`, `system/lib/virtio/test/virtio_test.cpp` — a new test, and the fake function starts with the command and status a reset leaves
- `docs/api/system/lib/pci/include/pci/` — generated
- `docs/repairs/261223/pci.md` — item 2 is fixed and removed

**Symptom**
Latent, not observed. A function's recorded errors (master abort, target abort, parity) were gone once its driver had sized its BAR or enabled it. Nothing here reads them yet.

**Cause**
The dword at offset 4 is two registers, command below and status above, and they do not take a write the same way. Command keeps what is stored. An error bit of status is cleared by storing 1 to it and left alone by storing 0. Reading the dword, changing one command bit and storing it back is right for command. For status it stores a 1 exactly where an error is recorded.

So "write back what was read" is not a way to leave a register unchanged. For a register whose bits are cleared by a 1, the write that changes nothing is one that does not reach it, or one of zeros.

Two tests had the damage written into them. The nvme and virtio probe tests expected `0x0000'0007` after enabling a function whose status half had held `0xFFFF`.

**Change**

```cpp
// before, in size_bar(), enable_function() and enable_bridge()
auto const command = config.read32(index, 4);
config.write32(index, 4, command | COMMAND_IO | COMMAND_MEMORY | COMMAND_MASTER);
// after
auto const command = read_command(config, index);
write_command(config, index,
              static_cast<u16>(command | COMMAND_IO | COMMAND_MEMORY | COMMAND_MASTER));
```

The width is said once, in `write_command()`, next to the reason.

Rejected: a 32-bit write with the upper half zero, `command & 0xFFFF`. It has the same effect, but it still writes a register it does not mean to, and every caller would have to remember the mask.

**Reference**
Linux `pci_read_bases()` (`drivers/pci/probe.c`) and `pci_enable_resources()` (`drivers/pci/setup-res.c`): `pci_read_config_word()` and `pci_write_config_word()` on `PCI_COMMAND`.

**Verification**
- `IoservicePciBar.CommandWritesLeaveTheStatusAlone` fails for all three functions before the change and passes after it. Plain memory does not clear a bit on a 1, so the test lets the 32-bit read of that dword answer something else than it holds: a store of what was read then shows in the status half.
- `pci::size_bar` in the built `nvme` and `virtio-blk`: the command register is read with `movzwl` and written with `movw`, before the first BAR write and after the last. In both `probe()` functions, enabling is one `orw $0x7` at offset 4. No 32-bit write at offset 4 is left.
- The probe of the entry above still has every access, in order.
- `./ours test --out out/pci.x86` on `c72c1938` with this change: dbg PASS (48 passed, 5 skipped), rel PASS (46 passed, 8 skipped, 8/8 required), host tests 206 passed, `ktest` 188 passed, 0 failed, 40 skipped. The host tests under `--variant asan`: 206 passed. Among them pci 11, nvme 14, virtio 15.
- Hot-plug on the rel image, through `./ours emu add-disk`: an NVMe and a virtio disk were claimed and published, and `info pci` shows the same BARs and bridge windows as before the change.
- `clang-tidy` reports nothing in the three headers.
- Not measured: an error bit that survives on a real function. QEMU was not made to record one.

**Deliberately not done**
- I/O decoding stays on while an I/O BAR is sized. Item 3 of `docs/repairs/261223/pci.md`.
- `program_bridge_io()` stores a dword whose upper half is the bridge's secondary status, with the same kind of bits. It stores zeros there, which clears nothing.

**How it was found**
While the width of `Config`'s accesses was compared with Linux's (the entry above): Linux writes the command register as a word, and this library wrote a dword.

**The user's prediction**
None.

**Three questions you should be able to answer**
1. Why does storing back the value just read change the status register?
2. Why can a fake of plain memory not show this by itself, and what does the test do about it?
3. Why does `program_bridge_io()`, which also writes a status register, do no harm?

## A function decodes nothing while one of its BARs is sized, an I/O BAR included (2026-12-23)

**Files**
- `system/lib/pci/include/pci/bar.hpp` — `AutoDecodeDisabler`, a scope with memory and I/O decoding off; `size_bar()` opens it before the first BAR write, on both paths
- `system/lib/pci/test/pci_test.cpp` — a new test: sizing leaves the command register and the BAR as they were
- `docs/api/system/lib/pci/include/pci/bar.hpp.md` — generated
- `docs/repairs/261223/pci.md` — item 3 is fixed, the last one, and the file is gone

**Symptom**
Latent, cannot be triggered today. It would be if an I/O BAR that is already decoding were sized. The virtio probe, the one caller for I/O, sizes only a BAR with no base.

**Cause**
For as long as a BAR holds all ones, that is its base as far as the device knows: a function that decodes answers at the top of the address space, where something else may live. The header of `bar.hpp` says the probe must be done with decoding off. `size_bar()` did so for a memory BAR only. Its I/O path came first and returned before the lines that turn decoding off, and those lines cleared the memory bit alone.

The rule was a pair of statements in the middle of one path, so the other path could miss it without a sign.

**Change**

```cpp
// before, on the memory path only, after the I/O path had returned
auto const command = read_command(config, index);
write_command(config, index, static_cast<u16>(command & ~COMMAND_MEMORY));
...
write_command(config, index, command);
// after, before the paths part
auto const no_decode = AutoDecodeDisabler{config, index};
```

The scope clears both bits, because a function's BARs may be of both kinds and the command register is the function's, not the BAR's. Its destructor puts the register back after the BAR has its base again, on every return.

Rejected: the same pair of writes on the I/O path. It is the smaller change, and it leaves two places to forget one half of the pair in.

**Reference**
Linux `pci_read_bases()` (`drivers/pci/probe.c`): `PCI_COMMAND_DECODE_ENABLE`, memory and I/O, is cleared once around the sizing of every BAR. Two differences: Linux skips the writes when neither bit is set, and here one BAR is sized at a time, so each has its own pair.

**Verification**
QEMU's own record of what reached the device (`-trace pci_cfg_write -trace pci_cfg_read`), for the hot-plugged virtio disk, from the first write to the last of the sizing:

| Before | After |
|---|---|
| | `write @0x4 <- 0x0` (decoding off) |
| | `read @0x10 -> 0x1` |
| `write @0x10 <- 0xffffffff` | `write @0x10 <- 0xffffffff` |
| `read @0x10 -> 0xffffff81` | `read @0x10 -> 0xffffff81` |
| `write @0x10 <- 0x1` | `write @0x10 <- 0x1` |
| | `write @0x4 <- 0x0` (as it was) |

- The NVMe disk's 64-bit BAR shows the same order, the command register before the first BAR write and after the last.
- `IoservicePciBar.SizingPutsTheRegistersBack` covers a memory and an I/O BAR, sized and refused. It passed before the change too, since the I/O path did not touch the register. A build whose destructor leaves I/O decoding off fails it.
- `./ours test --out out/pci.x86` on `d1b2493b` with this change: dbg PASS (48 passed, 5 skipped), rel PASS (46 passed, 8 skipped, 8/8 required), host tests 206 passed, `ktest` 188 passed, 0 failed, 40 skipped. The host tests under `--variant asan`: 206 passed. Among them pci 12, nvme 14, virtio 15.
- Hot-plug on the rel image, through `./ours emu add-disk`: an NVMe and a virtio disk were claimed and published, and `info pci` shows the same BARs and bridge windows as before the change.
- `clang-tidy` reports nothing in the three headers.
- Not measured: a BAR sized while it decodes, on QEMU or on hardware.

**Deliberately not done**
- A host test that sees decoding off during the probe. The fake is plain memory and shows only what is left at the end. The trace is the evidence.
- Skipping the writes when nothing decodes, as Linux does. They cost two accesses for each BAR of a hot-plugged disk.

**How it was found**
While the width of `Config`'s accesses was decided (the first entry of this day): whether a BAR may pass through a value nobody meant depends on whether it decodes meanwhile, and on the I/O path it did.

**The user's prediction**
None.

**Three questions you should be able to answer**
1. What does a device do with a BAR of all ones while its command register allows decoding?
2. Why does sizing a memory BAR turn I/O decoding off as well?
3. Why must the command register be written back after the BAR and not before?
