// SPDX-License-Identifier: MIT
// Copyright (c) 2026 ours Developers
//
// Hermetic ERMS alternative for x86_memcpy_large (`memcpy` / forward `memmove`
// for n >= 32).  On entry: %rax = original dst, %rdi = dst, %rsi = src,
// %rdx = n, RFLAGS.DF = 0.

#include <arch/asm.hpp>

.function memcpy_erms_alt, global
    movq %rdx, %rcx
    rep movsb
    ret
.end_function

.section .note.GNU-stack, "", @progbits
