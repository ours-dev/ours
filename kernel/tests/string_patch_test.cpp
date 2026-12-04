/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
//
// Exercises the kernel's runtime memcpy, memmove, and memset entry points
// through volatile function pointers (preventing compiler constant-folding) so
// both unpatched and boot-patched instruction streams are verified across
// sub-word, short (< 32B), multi-word, unaligned, overlapping, and multi-page
// buffer shapes.
#include <ours/mm/alloc_flags.hpp>

#include <array>

#include <cstring>

#include <heap/new.hpp>
#include <ktest/ktest.hpp>

namespace {
using MemcpyFn = auto (*)(void *, void const *, usize) -> void *;
using MemmoveFn = auto (*)(void *, void const *, usize) -> void *;
using MemsetFn = auto (*)(void *, int, usize) -> void *;

class TestScratch final {
  public:
    TestScratch() = default;
    ~TestScratch() {
        delete[] m_bytes;
    }
    TestScratch(TestScratch const &) = delete;
    auto operator=(TestScratch const &) -> TestScratch & = delete;

    [[nodiscard]]
    auto allocate(usize const size) -> bool {
        m_bytes = new (ours::mm::ALLOC_KERNEL) u8[size];
        if (m_bytes == nullptr) {
            return false;
        }
        m_size = size;
        return true;
    }

    [[nodiscard]]
    auto data() -> u8 * {
        return m_bytes;
    }

    [[nodiscard]]
    auto size() const -> usize {
        return m_size;
    }

  private:
    u8 *m_bytes = nullptr;
    usize m_size = 0;
};

auto fill_pattern(u8 *const buf, usize const size, u8 const seed) -> void {
    for (usize i = 0; i < size; ++i) {
        buf[i] = static_cast<u8>(seed + i * 13 + (i >> 5));
    }
}

KTEST(StringPatch, MemcpyShortUnalignedAndMultiPage) {
    MemcpyFn volatile fn = &std::memcpy;
    constexpr usize BUF_BYTES = 8256;
    TestScratch src;
    TestScratch dst;
    ASSERT_TRUE(src.allocate(BUF_BYTES));
    ASSERT_TRUE(dst.allocate(BUF_BYTES));
    fill_pattern(src.data(), src.size(), 0x23);

    constexpr std::array<usize, 18> LENGTHS{{
        0,
        1,
        2,
        3,
        4,
        7,
        8,
        15,
        16,
        24,
        31,
        32,
        33,
        63,
        64,
        129,
        4096,
        4103,
    }};

    for (usize src_off = 0; src_off < 16; ++src_off) {
        for (usize dst_off = 0; dst_off < 16; ++dst_off) {
            for (usize const len: LENGTHS) {
                fill_pattern(dst.data(), dst.size(), 0x91);
                auto *const target = dst.data() + 16 + dst_off;
                auto const *const source = src.data() + 16 + src_off;
                auto *const ret = fn(target, source, len);
                ASSERT_EQ(ret, target);

                for (usize i = 0; i < 16 + dst_off; ++i) {
                    ASSERT_EQ(dst.data()[i], static_cast<u8>(0x91 + i * 13 + (i >> 5)));
                }
                for (usize i = 0; i < len; ++i) {
                    ASSERT_EQ(target[i], source[i]);
                }
                for (usize i = 16 + dst_off + len; i < 16 + dst_off + len + 16; ++i) {
                    ASSERT_EQ(dst.data()[i], static_cast<u8>(0x91 + i * 13 + (i >> 5)));
                }
            }
        }
    }
}

KTEST(StringPatch, MemsetLowByteShortAndMultiPage) {
    MemsetFn volatile fn = &std::memset;
    constexpr usize BUF_BYTES = 4224;
    TestScratch dst;
    ASSERT_TRUE(dst.allocate(BUF_BYTES));

    constexpr std::array<usize, 16> LENGTHS{{
        0,
        1,
        2,
        3,
        4,
        7,
        8,
        15,
        16,
        31,
        32,
        33,
        63,
        64,
        4096,
        4101,
    }};
    constexpr std::array<int, 3> PATTERNS{{0, 0x1ab, -1}};

    for (int const pattern: PATTERNS) {
        auto const expected = static_cast<u8>(pattern);
        for (usize dst_off = 0; dst_off < 16; ++dst_off) {
            for (usize const len: LENGTHS) {
                fill_pattern(dst.data(), dst.size(), 0x4d);
                auto *const target = dst.data() + 16 + dst_off;
                auto *const ret = fn(target, pattern, len);
                ASSERT_EQ(ret, target);

                for (usize i = 0; i < 16 + dst_off; ++i) {
                    ASSERT_EQ(dst.data()[i], static_cast<u8>(0x4d + i * 13 + (i >> 5)));
                }
                for (usize i = 0; i < len; ++i) {
                    ASSERT_EQ(target[i], expected);
                }
                for (usize i = 16 + dst_off + len; i < 16 + dst_off + len + 16; ++i) {
                    ASSERT_EQ(dst.data()[i], static_cast<u8>(0x4d + i * 13 + (i >> 5)));
                }
            }
        }
    }
}

KTEST(StringPatch, MemmoveExhaustiveSmallAndMultiPageOverlap) {
    MemmoveFn volatile fn = &std::memmove;
    constexpr usize SMALL_SIZE = 72;
    std::array<u8, SMALL_SIZE> work{};
    std::array<u8, SMALL_SIZE> orig{};
    fill_pattern(orig.data(), orig.size(), 0x17);

    for (usize from = 0; from < SMALL_SIZE; ++from) {
        for (usize to = 0; to < SMALL_SIZE; ++to) {
            usize const max_len = SMALL_SIZE - std::max(from, to);
            for (usize len = 0; len <= max_len; ++len) {
                work = orig;
                auto *const ret = fn(work.data() + to, work.data() + from, len);
                ASSERT_EQ(ret, work.data() + to);
                for (usize i = 0; i < SMALL_SIZE; ++i) {
                    u8 expected = orig[i];
                    if (i >= to && i < to + len) {
                        expected = orig[from + (i - to)];
                    }
                    ASSERT_EQ(work[i], expected);
                }
            }
        }
    }

    constexpr usize LARGE_BYTES = 4224;
    TestScratch large;
    TestScratch ref;
    ASSERT_TRUE(large.allocate(LARGE_BYTES));
    ASSERT_TRUE(ref.allocate(LARGE_BYTES));
    fill_pattern(ref.data(), ref.size(), 0x63);

    for (usize const shift: {usize{1}, usize{7}, usize{16}, usize{33}}) {
        constexpr usize COPY_LEN = 4103;
        for (usize i = 0; i < LARGE_BYTES; ++i) {
            large.data()[i] = ref.data()[i];
        }
        // Backward overlap: dst > src.
        auto *const bwd = fn(large.data() + shift, large.data(), COPY_LEN);
        ASSERT_EQ(bwd, large.data() + shift);
        for (usize i = 0; i < COPY_LEN; ++i) {
            ASSERT_EQ(large.data()[shift + i], ref.data()[i]);
        }

        for (usize i = 0; i < LARGE_BYTES; ++i) {
            large.data()[i] = ref.data()[i];
        }
        // Forward overlap: dst < src.
        auto *const fwd = fn(large.data(), large.data() + shift, COPY_LEN);
        ASSERT_EQ(fwd, large.data());
        for (usize i = 0; i < COPY_LEN; ++i) {
            ASSERT_EQ(large.data()[i], ref.data()[shift + i]);
        }
    }
}
} // namespace
