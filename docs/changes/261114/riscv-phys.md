# riscv-phys changes

## S-mode entry ELF for the firmware to jump to (2026-11-14)

**Files**
- `kernel/arch/riscv/phys/start.S` — saves the boot hart and the device-tree address, then waits
- `kernel/arch/riscv/phys/entry.ld` — links the image at a fixed physical address
- `kernel/arch/riscv/phys/BUILD.gn` — builds that image in the riscv phys toolchain
- `BUILD.gn` — the default build depends on the image, so the toolchain stays exercised

**Symptom**
Latent, cannot be triggered today. There was no RISC-V image, so nothing could be handed to a machine whose firmware jumps into S mode.

**Cause**
The riscv phys directory was an empty source set. A firmware does not call a library. It transfers to one physical address, with the boot hart in `a0` and the device tree in `a1`. Without an ELF whose entry is that address, there is no next instruction for it to run, and the two values disappear with the registers.

**Change**
`_start` stores `a0` to `phys_hart_id` and `a1` to `phys_dtb`, then loops on `wfi`. The link address is `0x80200000`, two mebibytes above the machine's RAM base, past the firmware that occupies the first two. The image is `ET_EXEC`, not the phys toolchain's static PIE at address 0: that shape is for a boot shim that relocates its payload, and this image is the payload the firmware places itself.

Rejected: linking at 0 and expecting the firmware to relocate a PIE. The firmware used here jumps to the ELF entry and does not apply those relocations.

**Reference**
OpenSBI's `fw_jump` / `fw_dynamic` next-stage contract: S-mode entry, `a0` is the hart id, `a1` is the device-tree physical address. Zircon's riscv64 phys entry takes the same two registers.

**Verification**
`ninja -C out/bringup.x86 kernel/arch/riscv/phys:entry` exited 0. `llvm-readelf -h -l` on `out/bringup.x86/kernel-phys-riscv/obj/kernel/arch/riscv/phys/entry`: type EXEC, machine RISC-V, entry and the load segment both `0x80200000`. QEMU was not run: `qemu-system-riscv64` is not installed.

**Deliberately not done**
No device-tree walk, no console, no page tables. The two saved words have no reader yet. The image is not packaged into an OBI.

**How it was found**
None

**The user's prediction**
None

**Three questions you should be able to answer**
- Why is the image linked at `0x80200000` rather than at 0?
- Which two registers does the firmware pass in, and where does `_start` put them?
- Why is this image an `ET_EXEC` while the other phys images are static PIEs?
