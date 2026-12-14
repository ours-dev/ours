// SPDX-License-Identifier: MIT
// Copyright (c) 2026 ours Developers
//
// S-mode entry. The firmware has already left machine mode. It passes the
// boot hart in a0 and the device tree's physical address in a1, then jumps
// here. This image does nothing with either value yet: it records them
// where a debugger can read them and waits.

.section .boot.text, "ax", @progbits
.global _start
_start:
    la t0, phys_hart_id
    sd a0, 0(t0)
    la t0, phys_dtb
    sd a1, 0(t0)
1:
    wfi
    j 1b

.section .data, "aw", @progbits
.balign 8
.global phys_hart_id
phys_hart_id:
    .dword 0
.global phys_dtb
phys_dtb:
    .dword 0
