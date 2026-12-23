/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
//
// Coverage-guided fuzz target for //system/lib/wire framing decoders and
// round-trip invariants. Every untrusted channel peer can send arbitrary
// bytes and handle counts; the decoder must reject malformed messages cleanly
// without reading out of bounds or triggering UB.
#include <wire/wire.hpp>

#include <array>
#include <span>

#include <cstdio>
#include <cstdlib>

#include <ours/status.hpp>
#include <ours/types.hpp>

namespace {
constexpr auto FUZZ_TWO_WAY = wire::method("fuzz/Protocol.TwoWay", wire::MethodKind::TwoWay);
constexpr auto FUZZ_ONE_WAY = wire::method("fuzz/Protocol.OneWay", wire::MethodKind::OneWay);

auto fuzz_check(bool const condition, char const *const message) -> void {
    if (!condition) {
        std::fprintf(stderr, "wire_fuzzer invariant failed: %s\n", message);
        std::abort();
    }
}
} // namespace

// NOLINTNEXTLINE(readability-identifier-naming) -- libFuzzer ABI entry point
extern "C" auto LLVMFuzzerTestOneInput(u8 const *const data, usize const size) -> int {
    auto const input = std::span<u8 const>{data, size};

    // Derive a bounded synthetic handle table from the first byte so handle
    // count mismatches and valid handle indices are both explored.
    auto handles_buf = std::array<ours::Uandle, 4>{};
    auto handle_count = usize{0};
    if (!input.empty()) {
        handle_count = static_cast<usize>(input[0] % (handles_buf.size() + 1));
        for (auto i = usize{0}; i < handle_count; ++i) {
            handles_buf[i] = static_cast<ours::Uandle>(i + 1);
        }
    }
    auto const msg = wire::Message{
        .bytes = input,
        .handles = std::span<ours::Uandle const>{handles_buf.data(), handle_count},
    };

    for (auto const dir: {wire::Direction::ToServer, wire::Direction::ToClient}) {
        auto const header = wire::decode_header(input, dir);
        if (header.is_ok()) {
            fuzz_check(input.size() >= wire::HEADER_SIZE && input.size() <= wire::MAX_MESSAGE_BYTES,
                       "decoded header size invariant violated");
            fuzz_check(header->magic == wire::MAGIC, "decoded header magic invariant violated");
            fuzz_check(header->direction == dir, "decoded header direction invariant violated");
            auto _ = wire::is_epitaph(*header); // exercise epitaph classifier
        }
    }

    auto _ = wire::decode_request_header(msg, FUZZ_TWO_WAY); // arbitrary input probe
    auto _ = wire::decode_request_header(msg, FUZZ_ONE_WAY); // arbitrary input probe

    auto txid = u32{1};
    if (input.size() >= sizeof(u32)) {
        txid = wire::load<u32>(input, 0);
    }
    auto _ = wire::decode_reply_status(msg, FUZZ_TWO_WAY, txid); // arbitrary input probe

    auto const epitaph = wire::decode_epitaph(msg);
    if (epitaph.is_ok()) {
        // Any accepted epitaph must round-trip cleanly through encode_epitaph().
        auto roundtrip_buf = std::array<u8, wire::STATUS_FORM_SIZE>{};
        auto const encoded = wire::encode_epitaph(roundtrip_buf, epitaph.unwrap());
        fuzz_check(encoded.is_ok(), "decoded epitaph failed to re-encode");
        auto const decoded_again = wire::decode_epitaph(encoded.unwrap());
        fuzz_check(decoded_again.is_ok() && decoded_again.unwrap() == epitaph.unwrap(),
                   "epitaph round-trip mismatch");
    }

    if (input.size() >= wire::HEADER_SIZE + sizeof(u32)) {
        auto _ = wire::decode_handle(msg, wire::HEADER_SIZE, 0); // handle field probe
    }

    return 0;
}
