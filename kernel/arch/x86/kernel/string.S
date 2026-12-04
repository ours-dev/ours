// SPDX-License-Identifier: MIT
// Copyright (c) 2026 ours Developers
//
// Strong x86-64 definitions of memcpy, memmove, and memset overriding the
// WEAK_LINK defaults in //system/lib/libc/src/string.cpp inside the kernel.
//
// Short buffers (< 32 bytes) use overlapping register loads and stores to
// avoid `rep` microcode startup latency.  Buffers of 32 bytes or more default
// to quadword `rep movsq` / `rep stosq` plus one overlapping 8-byte tail store
// (for CPUs without ERMS), and are patched in place at boot by physboot to
// `rep movsb` / `rep stosb` when CPUID advertises ERMS.
//
// RFLAGS.DF is clear on entry per the SysV ABI, SYSCALL's IA32_FMASK, and
// every interrupt/exception entry stub.

#include <ours/arch/asm.hpp>
#include <arch/x86/code_patches.hpp>
#include <lib/code_patching/asm.hpp>
#include "case_sizes.inc"

.section .text.x86_string, "ax", @progbits

// void *memcpy(void *dst /* %rdi */, void const *src /* %rsi */, size_t n /* %rdx */)
.function memcpy, global, align=16, nosection=nosection
    movq %rdi, %rax
    cmpq $32, %rdx
    jb .Lmemcpy_short

.code_patch_start x86_memcpy_large
    movq -8(%rsi, %rdx), %r8
    movq %rdx, %rcx
    shrq $3, %rcx
    rep movsq
    movq %r8, -8(%rax, %rdx)
    ret
.code_patch_end x86_memcpy_large, X86_MEMCPY_ERMS

.Lmemcpy_short:
    cmpq $16, %rdx
    jae .Lmemcpy_16_31
    cmpq $8, %rdx
    jae .Lmemcpy_8_15
    cmpq $4, %rdx
    jae .Lmemcpy_4_7
    testq %rdx, %rdx
    jz .Lmemcpy_done

    movzbl (%rsi), %ecx
    cmpq $1, %rdx
    je .Lmemcpy_1
    movzwl -2(%rsi, %rdx), %r8d
    movb %cl, (%rdi)
    movw %r8w, -2(%rdi, %rdx)
    ret

.Lmemcpy_1:
    movb %cl, (%rdi)
.Lmemcpy_done:
    ret

.Lmemcpy_4_7:
    movl (%rsi), %ecx
    movl -4(%rsi, %rdx), %r8d
    movl %ecx, (%rdi)
    movl %r8d, -4(%rdi, %rdx)
    ret

.Lmemcpy_8_15:
    movq (%rsi), %rcx
    movq -8(%rsi, %rdx), %r8
    movq %rcx, (%rdi)
    movq %r8, -8(%rdi, %rdx)
    ret

.Lmemcpy_16_31:
    movq (%rsi), %rcx
    movq 8(%rsi), %r8
    movq -16(%rsi, %rdx), %r9
    movq -8(%rsi, %rdx), %r10
    movq %rcx, (%rdi)
    movq %r8, 8(%rdi)
    movq %r9, -16(%rdi, %rdx)
    movq %r10, -8(%rdi, %rdx)
    ret
.end_function

// void *memmove(void *dst /* %rdi */, void const *src /* %rsi */, size_t n /* %rdx */)
.function memmove, global, align=16, nosection=nosection
    movq %rdi, %rax
    cmpq $32, %rdx
    jb .Lmemcpy_short
    je .Lmemmove_32

    // Unsigned (dst - src) >= n covers both dst <= src (when dst != src, wraps
    // above n) and dst >= src + n (non-overlapping), leaving only genuine
    // backward overlaps 0 < dst - src < n.
    movq %rdi, %rcx
    subq %rsi, %rcx
    jz .Lmemcpy_done
    cmpq %rdx, %rcx
    jae x86_memcpy_large

    leaq (%rdi, %rdx), %rdi
    leaq (%rsi, %rdx), %rsi
.Lmemmove_bwd32:
    movq -8(%rsi), %rcx
    movq -16(%rsi), %r8
    movq -24(%rsi), %r9
    movq -32(%rsi), %r10
    subq $32, %rsi
    movq %rcx, -8(%rdi)
    movq %r8, -16(%rdi)
    movq %r9, -24(%rdi)
    movq %r10, -32(%rdi)
    subq $32, %rdi
    subq $32, %rdx
    cmpq $32, %rdx
    jae .Lmemmove_bwd32

    // All bytes written above lie in [dst + rem, dst + n), strictly above
    // [src, src + rem) because dst > src.  .Lmemcpy_short loads the remaining
    // 0..31 head bytes into registers before writing any byte of dst.
    subq %rdx, %rsi
    movq %rax, %rdi
    jmp .Lmemcpy_short

.Lmemmove_32:
    movq (%rsi), %rcx
    movq 8(%rsi), %r8
    movq 16(%rsi), %r9
    movq 24(%rsi), %r10
    movq %rcx, (%rdi)
    movq %r8, 8(%rdi)
    movq %r9, 16(%rdi)
    movq %r10, 24(%rdi)
    ret
.end_function

// void *memset(void *dst /* %rdi */, int c /* %esi */, size_t n /* %rdx */)
.function memset, global, align=16, nosection=nosection
    movq %rdi, %r8
    movzbl %sil, %eax
    movabsq $0x0101010101010101, %rcx
    imulq %rcx, %rax
    cmpq $32, %rdx
    jb .Lmemset_short

.code_patch_start x86_memset_large
    movq %rdx, %rcx
    shrq $3, %rcx
    rep stosq
    movq %rax, -8(%r8, %rdx)
    movq %r8, %rax
    ret
.code_patch_end x86_memset_large, X86_MEMSET_ERMS

.Lmemset_short:
    cmpq $16, %rdx
    jae .Lmemset_16_31
    cmpq $8, %rdx
    jae .Lmemset_8_15
    cmpq $4, %rdx
    jae .Lmemset_4_7
    testq %rdx, %rdx
    jz .Lmemset_done

    movb %al, (%rdi)
    cmpq $1, %rdx
    je .Lmemset_done
    movw %ax, -2(%rdi, %rdx)
.Lmemset_done:
    movq %r8, %rax
    ret

.Lmemset_4_7:
    movl %eax, (%rdi)
    movl %eax, -4(%rdi, %rdx)
    movq %r8, %rax
    ret

.Lmemset_8_15:
    movq %rax, (%rdi)
    movq %rax, -8(%rdi, %rdx)
    movq %r8, %rax
    ret

.Lmemset_16_31:
    movq %rax, (%rdi)
    movq %rax, 8(%rdi)
    movq %rax, -16(%rdi, %rdx)
    movq %rax, -8(%rdi, %rdx)
    movq %r8, %rax
    ret
.end_function

.section .note.GNU-stack, "", @progbits
