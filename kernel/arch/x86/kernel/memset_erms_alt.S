// SPDX-License-Identifier: MIT
// Copyright (c) 2026 ours Developers
//
// Hermetic ERMS alternative for x86_memset_large (`memset` for n >= 32).  On
// entry: %r8 = original dst, %rdi = dst, %al = fill byte, %rdx = n,
// RFLAGS.DF = 0.

#include <arch/asm.hpp>

.function memset_erms_alt, global
    movq %rdx, %rcx
    rep stosb
    movq %r8, %rax
    ret
.end_function

.section .note.GNU-stack, "", @progbits
