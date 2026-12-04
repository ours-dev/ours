/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
///
/// The generic mem* and strlen: portable word-at-a-time routines with byte
/// prologues and tails, correct everywhere without SSE or arch assembly.
/// string.cpp exports them under their C names as WEAK_LINK defaults.
///
/// This file must be compiled with -fno-builtin (BUILD.gn gives it that in
/// every toolchain). Without it LLVM's loop-idiom pass turns the fill loop
/// below into a call to memset and the counting loop into a call to strlen
/// (the copy loops it leaves alone, only because their source and
/// destination may overlap). It skips a function that is itself *named*
/// memset or strlen, but not ours::libc::memset. In a target build the call
/// would go out through the C name in string.cpp and straight back into this
/// loop, forever; in the host test build it would reach the host's libc, and
/// the tests would be checking the host's memset instead of this one. The
/// C-named bodies these loops used to be were safe for a different reason:
/// every toolchain that builds them is -ffreestanding, which implies
/// -fno-builtin.
#include "string_impl.hpp"

namespace ours::libc {
namespace {
    using Word [[gnu::may_alias]] = u64;

    struct [[gnu::may_alias, gnu::packed]] UnalignedWord final {
        u64 value;
    };

    constexpr usize WORD_BYTES = sizeof(Word);
    constexpr usize WORD_MASK = WORD_BYTES - 1;

    auto copy_forward(u8 *d, u8 const *s, usize n) -> void {
        while (n > 0 && (reinterpret_cast<usize>(d) & WORD_MASK) != 0) {
            *d = *s;
            ++d;
            ++s;
            --n;
        }

        if ((reinterpret_cast<usize>(s) & WORD_MASK) == 0) {
            while (n >= 4 * WORD_BYTES) {
                auto *const dw = reinterpret_cast<Word *>(d);
                auto const *const sw = reinterpret_cast<Word const *>(s);
                auto const w0 = sw[0];
                auto const w1 = sw[1];
                auto const w2 = sw[2];
                auto const w3 = sw[3];
                dw[0] = w0;
                dw[1] = w1;
                dw[2] = w2;
                dw[3] = w3;
                d += 4 * WORD_BYTES;
                s += 4 * WORD_BYTES;
                n -= 4 * WORD_BYTES;
            }
            while (n >= WORD_BYTES) {
                *reinterpret_cast<Word *>(d) = *reinterpret_cast<Word const *>(s);
                d += WORD_BYTES;
                s += WORD_BYTES;
                n -= WORD_BYTES;
            }
        } else {
            while (n >= 4 * WORD_BYTES) {
                auto *const dw = reinterpret_cast<Word *>(d);
                auto const *const sw = reinterpret_cast<UnalignedWord const *>(s);
                auto const w0 = sw[0].value;
                auto const w1 = sw[1].value;
                auto const w2 = sw[2].value;
                auto const w3 = sw[3].value;
                dw[0] = w0;
                dw[1] = w1;
                dw[2] = w2;
                dw[3] = w3;
                d += 4 * WORD_BYTES;
                s += 4 * WORD_BYTES;
                n -= 4 * WORD_BYTES;
            }
            while (n >= WORD_BYTES) {
                *reinterpret_cast<Word *>(d) = reinterpret_cast<UnalignedWord const *>(s)->value;
                d += WORD_BYTES;
                s += WORD_BYTES;
                n -= WORD_BYTES;
            }
        }

        while (n > 0) {
            *d = *s;
            ++d;
            ++s;
            --n;
        }
    }

    auto copy_backward(u8 *const dst, u8 const *const src, usize n) -> void {
        auto *d = dst + n;
        auto const *s = src + n;

        while (n > 0 && (reinterpret_cast<usize>(d) & WORD_MASK) != 0) {
            --d;
            --s;
            *d = *s;
            --n;
        }

        while (n >= 4 * WORD_BYTES) {
            d -= 4 * WORD_BYTES;
            s -= 4 * WORD_BYTES;
            auto *const dw = reinterpret_cast<Word *>(d);
            auto const *const sw = reinterpret_cast<UnalignedWord const *>(s);
            auto const w3 = sw[3].value;
            auto const w2 = sw[2].value;
            auto const w1 = sw[1].value;
            auto const w0 = sw[0].value;
            dw[3] = w3;
            dw[2] = w2;
            dw[1] = w1;
            dw[0] = w0;
            n -= 4 * WORD_BYTES;
        }
        while (n >= WORD_BYTES) {
            d -= WORD_BYTES;
            s -= WORD_BYTES;
            *reinterpret_cast<Word *>(d) = reinterpret_cast<UnalignedWord const *>(s)->value;
            n -= WORD_BYTES;
        }

        while (n > 0) {
            --d;
            --s;
            *d = *s;
            --n;
        }
    }
} // namespace

auto memcpy(void *const dst, void const *const src, usize const n) -> void * {
    if (n != 0) {
        copy_forward(static_cast<u8 *>(dst), static_cast<u8 const *>(src), n);
    }
    return dst;
}

/// Forwards unless the destination starts strictly inside [src, src + n), so
/// an overlapping source byte is always read before the copy overwrites it.
/// Equal pointers do nothing.
auto memmove(void *const dst, void const *const src, usize const n) -> void * {
    if (n == 0 || dst == src) {
        return dst;
    }
    auto *const d = static_cast<u8 *>(dst);
    auto const *const s = static_cast<u8 const *>(src);
    auto const d_addr = reinterpret_cast<usize>(d);
    auto const s_addr = reinterpret_cast<usize>(s);
    if (d_addr > s_addr && d_addr - s_addr < n) {
        copy_backward(d, s, n);
    } else {
        copy_forward(d, s, n);
    }
    return dst;
}

/// Only the low byte of |c| is stored, as C requires (converted to unsigned
/// char, C17 7.24.6.1).
auto memset(void *const dst, int const c, usize const n) -> void * {
    if (n == 0) {
        return dst;
    }
    auto *d = static_cast<u8 *>(dst);
    auto const byte = static_cast<u8>(c);
    usize remaining = n;

    while (remaining > 0 && (reinterpret_cast<usize>(d) & WORD_MASK) != 0) {
        *d = byte;
        ++d;
        --remaining;
    }

    auto const fill = static_cast<Word>(byte) * 0x0101'0101'0101'0101ULL;
    while (remaining >= 4 * WORD_BYTES) {
        auto *const dw = reinterpret_cast<Word *>(d);
        dw[0] = fill;
        dw[1] = fill;
        dw[2] = fill;
        dw[3] = fill;
        d += 4 * WORD_BYTES;
        remaining -= 4 * WORD_BYTES;
    }
    while (remaining >= WORD_BYTES) {
        *reinterpret_cast<Word *>(d) = fill;
        d += WORD_BYTES;
        remaining -= WORD_BYTES;
    }

    while (remaining > 0) {
        *d = byte;
        ++d;
        --remaining;
    }
    return dst;
}

/// Compares the bytes as unsigned char, as C requires (C17 7.24.4), so that
/// the sign of the answer orders the buffers by byte value.
///
/// It used to read them as `char`, which is signed on x86-64: any byte of
/// 0x80 or above counted as negative, and memcmp({0x80}, {0x01}, 1) answered
/// -129 where it must be positive. Equality came out right -- the difference
/// is still non-zero -- and every caller in the tree only asks for equality
/// (ELF magic, symbol names), which is why it went unnoticed. The caller that
/// asks for order is libc++: std::string_view's compare() and operator< go
/// through char_traits<char>::compare, which is this function at run time,
/// while the same comparison evaluated at compile time orders by unsigned
/// char. The two would disagree on any name with a byte past ASCII, and a
/// lookup in a table sorted one way and searched the other would miss
/// without an error.
auto memcmp(void const *const lhs, void const *const rhs, usize const n) -> int {
    auto const *const p1 = static_cast<u8 const *>(lhs);
    auto const *const p2 = static_cast<u8 const *>(rhs);
    for (usize i = 0; i < n; ++i) {
        if (p1[i] != p2[i]) {
            return p1[i] - p2[i];
        }
    }
    return 0;
}

/// Returns a pointer to the *matching byte*, not to the start of the buffer.
///
/// It used to return `p`, so every hit looked as though it were at offset 0.
/// Nothing in the kernel calls memchr() by name, which is why that survived:
/// the caller that does is libc++, which lowers `std::string_view::find(char)`
/// onto `char_traits<char>::find` and that onto this function. Every such
/// search therefore answered 0 whenever the character occurred anywhere at all
/// -- `"kernel.select.userboot=shell".find('=')` was 0, so
/// obi::CommandLineView::value() split the token at the wrong place and every
/// `key=value` boot option parsed as an empty key with the whole token as its
/// value. A wrong answer rather than a failed one, which is exactly why it
/// stayed hidden: callers test for npos and got a plausible index instead.
///
/// |c| is compared as a byte: both sides go through `char`, and the
/// conversion from int to char keeps exactly the low byte, which is the
/// unsigned-char comparison C asks for (C17 7.24.5.1) whether char is signed
/// or not.
auto memchr(void const *const str, int const c, usize const n) -> void const * {
    auto const *const p = static_cast<char const *>(str);
    for (usize i = 0; i < n; ++i) {
        if (p[i] == static_cast<char>(c)) {
            return p + i;
        }
    }
    return nullptr;
}

auto strlen(char const *str) -> usize {
    usize n = 0;
    while (*str++ != 0) {
        n += 1;
    }
    return n;
}
} // namespace ours::libc
