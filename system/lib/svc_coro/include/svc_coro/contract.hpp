/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef SVC_CORO_CONTRACT_HPP
#define SVC_CORO_CONTRACT_HPP 1

#include <ours/types.hpp>

#include <array>

#include <event_ring/descriptor.hpp>

namespace svc_coro {
/// Compile-time string literal used as a non-type template parameter to derive deterministic
/// 64-bit method and state-vault identifiers without an external IDL code generator.
template <usize N>
struct Symbol {
    std::array<char, N> chars{};

    // NOLINTNEXTLINE(google-explicit-constructor): NTTP string literal ergonomic conversion.
    consteval Symbol(char const (&text)[N]) noexcept {
        for (usize i = 0; i < N; ++i) {
            chars[i] = text[i];
        }
    }

    [[nodiscard]]
    consteval auto fnv1a_64() const noexcept -> u64 {
        u64 hash = 14695981039346656037ull;
        for (usize i = 0; i + 1u < N; ++i) {
            hash ^= static_cast<u8>(chars[i]);
            hash *= 1099511628211ull;
        }
        return hash;
    }
};

/// Compile-time typed two-way RPC contract transported over EventRing descriptors.
template <Symbol Name, event_ring::InlinePayload Req, event_ring::InlinePayload Resp>
struct RpcMethod {
    static constexpr u64 ORDINAL = Name.fnv1a_64();
    using Request = Req;
    using Response = Resp;
};
} // namespace svc_coro

#endif // #ifndef SVC_CORO_CONTRACT_HPP
