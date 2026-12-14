# userboot changes

## userboot prints its ring-3 line before it starts the next program (2026-11-15)

**Files**
- `kernel/lib/userabi/userboot/userboot.cpp` — `main` prints `userboot: hello from ring 3` after it has read `userboot.next`, then starts that program or halts
- `scripts/vmware_boot.py` — builds the same EFI volume as `scripts/qemu_boot.py` and starts it with `vmrun`, or reports that `vmrun` is missing

**Symptom**
`scripts/qemu_boot.py` on `out/bringup.x86/kernel.dev.obi` reached ring 3 and printed `userboot: starting bin/init` and `userboot: started bin/init`. The log did not contain `userboot: hello from ring 3`. A check that treats that line as the proof userboot ran failed on a boot that had already run it.

**Cause**
`main` printed the line only inside `if (next.empty())`. The dev image's command line sets `userboot.next=bin/init`, so that branch never runs. By the time `option()` returns, the kernel has already built the process, mapped the ELF and the vDSO, and the runtime has read processargs: the program is in ring 3 either way. Tying the line to "no next program" made the image that actually ships hide the only marker a later boot check looks for, while still going on to start init. The empty-next halt is a different fact: there is nothing to start, so the process stays in ring 3. It is not what makes the line true.

**Change**
The line is printed for every entry, then the empty-next path still halts and the named path still starts the next program.

Before:

```cpp
auto const next = ort::process_args().option(NEXT_OPTION);
if (next.empty()) {
    auto _ = ort::debug_line("userboot: hello from ring 3");
    halt();
}
```

After:

```cpp
auto const next = ort::process_args().option(NEXT_OPTION);
{
    auto _ = ort::debug_line("userboot: hello from ring 3");
}
if (next.empty()) {
    halt();
}
```

Rejected: deleting `userboot.next=bin/init` from the dev image. That would print the line by taking the old branch, and it would also stop init. The shared boot is supposed to keep starting the next program.

`scripts/vmware_boot.py` calls `qemu_boot.build_esp` for the same FAT volume (GRUB `BOOTX64.EFI`, the phys bootshim, the image `.obi`), checks the copy's sha256 against the image, and runs `vmrun -T fusion start <guest.vmx> nogui` with COM1 pointed at a file. If `vmrun` is not on `PATH` and not in VMware Fusion's app bundle, it prints that command and exits 2. It does not start QEMU in its place.

**Reference**
Zircon `userboot` `run()` (`zircon/kernel/lib/userabi/userboot/main.rs`) reads `userboot.next` and launches that program. It has no equivalent one-line proof. The line is this tree's own marker for "userboot's `main` is running in ring 3".

**Verification**
`python3 scripts/format_cpp.py --check kernel/lib/userabi/userboot/userboot.cpp` was clean. `clang-tidy -p out/bringup.x86` on that file exited 0. It reported seven `readability-identifier-naming` warnings in `kernel/lib/obi/include/obi/container_view.hpp`, which this change does not touch.

`./prebuilt/ninja/ninja -C out/bringup.x86 kernel.dev.obi` exited 0. The image is `out/bringup.x86/kernel.dev.obi`, 1293496 bytes, sha256 `dcee00636fbad89b0ba975d4f6d016612247eb0c359b9ad9f67373b696a58aac`.

Two separate `scripts/qemu_boot.py` runs of that image each printed, in order, the GRUB line that begins `Booting`, the phys line `boot-shim:`, a `cpu0` kernel log line, and a line whose whole text is `userboot: hello from ring 3`. Neither log has `OURS KERNEL PANIC` before that line. Both name the same image path and the sha256 prefix `dcee00636fbad89b`.

`python3 scripts/vmware_boot.py` exited 2. The host is `arm64`. The command was `vmrun -T fusion start .../out/bringup.x86/vmware-boot/guest.vmx nogui`, and the output was `vmrun: command not found` after looking on `PATH` and in `/Applications/VMware Fusion.app`. The ESP copy's sha256 matched the image. No VMware serial log was produced, and the QEMU logs were not written over a VMware path.

**Deliberately not done**
No early probe of port `0xe9`, fw_cfg, virtio, or a QEMU CPUID stops this boot before userboot, so none of those was changed. `virtio-blk` already logs `NotFound` and waits, and that message is after userboot. Reserving the VGA window panics when the reservation fails; that window is a PC memory-map hole, and this boot reserved it. The one-byte COM1 write at `_start` is discarded if the UART has not been programmed; it does not panic. An ACPI MADT entry with an unknown trigger or polarity still panics in `kernel/platform/pc/interrupt.cpp`; this boot did not hit that, and those values are a real firmware table, not a QEMU device. VMware was not installed, and an x86_64 guest was not faked under QEMU.

**How it was found**
One `scripts/qemu_boot.py` capture of the image as it was built on 2026-11-13 showed `userabi: passing userboot.next=bin/init to userboot`, then `userboot: starting bin/init` and `userboot: started bin/init`, and no `userboot: hello from ring 3`. That matches `main`'s old branch. The same command after the edit produced the line, twice.

**The user's prediction**
None.

**Three questions you should be able to answer**
- Why does a dev image that sets `userboot.next` still reach ring 3 when the hello line is missing?
- What breaks if the hello line is obtained by removing `userboot.next` instead of printing it before the branch?
- Why is a QEMU log that contains the line not evidence that VMware started the same image?
