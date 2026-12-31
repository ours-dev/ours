/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#include "codec.hpp"

#include <lz4.h>
#include <lz4hc.h>

namespace lz4 {
namespace {
    auto chars_of(std::span<u8 const> const bytes) -> char const * {
        return reinterpret_cast<char const *>(bytes.data());
    }

    auto chars_of(std::span<u8> const bytes) -> char * {
        return reinterpret_cast<char *>(bytes.data());
    }

    /// Whether |level| is for the compressor of lz4hc.h, as upstream's own frames decide it.
    auto is_high(usize const level) -> bool {
        return level >= LZ4HC_CLEVEL_MIN;
    }
} // namespace

Checksum::Checksum() {
    auto _ = XXH32_reset(&m_state, 0);
}

auto Checksum::update(std::span<u8 const> const bytes) -> void {
    auto _ = XXH32_update(&m_state, bytes.data(), bytes.size());
}

auto Checksum::finish() const -> u32 {
    return XXH32_digest(&m_state);
}

auto Checksum::of(std::span<u8 const> const bytes) -> u32 {
    return XXH32(bytes.data(), bytes.size(), 0);
}

auto Level::state_size() const -> usize {
    static_assert(MAX == LZ4HC_CLEVEL_MAX);
    return static_cast<usize>(is_high(value) ? LZ4_sizeofStateHC() : LZ4_sizeofState());
}

auto Level::compress(std::span<u8 const> const content, std::span<u8> const state,
                     std::span<u8> const out) const -> ustl::Option<usize> {
    auto const content_size = static_cast<int>(content.size());
    auto const out_size = static_cast<int>(out.size());
    auto const size =
        is_high(value) ? LZ4_compress_HC_extStateHC(state.data(), chars_of(content), chars_of(out),
                                                    content_size, out_size, static_cast<int>(value))
                       : LZ4_compress_fast_extState(state.data(), chars_of(content), chars_of(out),
                                                    content_size, out_size, 1);
    if (size <= 0) {
        return ustl::NONE;
    }
    return ustl::some(static_cast<usize>(size));
}

auto decompress(std::span<u8 const> const data, std::span<u8> const out) -> ustl::Option<usize> {
    auto const size = LZ4_decompress_safe(
        chars_of(data), chars_of(out), static_cast<int>(data.size()), static_cast<int>(out.size()));
    if (size < 0) {
        return ustl::NONE;
    }
    return ustl::some(static_cast<usize>(size));
}
} // namespace lz4
