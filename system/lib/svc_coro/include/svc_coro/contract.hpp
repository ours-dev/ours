/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef SVC_CORO_CONTRACT_HPP
#define SVC_CORO_CONTRACT_HPP 1

#include <ours/types.hpp>

#include <array>
#include <expected>
#include <type_traits>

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
///
/// Request and Response may be any 32-byte InlinePayload struct, event_ring::HandleTransferDesc
/// (selecting PayloadMode::HandleTransfer automatically), or event_ring::FrameSliceDesc.
template <Symbol Name, event_ring::InlinePayload Req, event_ring::InlinePayload Resp>
struct RpcMethod {
    static constexpr u64 ORDINAL = Name.fnv1a_64();
    using Request = Req;
    using Response = Resp;
};

/// Zero-size tag disambiguating methods inside a Protocol that share identical Request types.
template <typename Method>
struct MethodTag {};

/// Ergonomic overload set combiner for multi-method Protocol coroutine handlers.
template <typename... Fns>
struct Overloaded: Fns... {
    using Fns::operator()...;
};
template <typename... Fns>
Overloaded(Fns...) -> Overloaded<Fns...>;

/// Variadic compile-time service protocol verifying FNV-1a 64-bit ordinal uniqueness across all
/// constituent RpcMethods at compile time.
template <typename... Methods>
struct Protocol {
    static constexpr usize METHOD_COUNT = sizeof...(Methods);
    static_assert(METHOD_COUNT > 0, "Protocol requires at least one RpcMethod");

    [[nodiscard]]
    static consteval auto has_unique_ordinals() noexcept -> bool {
        std::array<u64, sizeof...(Methods)> const ordinals{Methods::ORDINAL...};
        for (usize i = 0; i < ordinals.size(); ++i) {
            for (usize j = i + 1u; j < ordinals.size(); ++j) {
                if (ordinals[i] == ordinals[j]) {
                    return false;
                }
            }
        }
        return true;
    }

    static_assert(has_unique_ordinals(),
                  "Duplicate 64-bit FNV-1a method ordinal detected in Protocol");
};

namespace detail {
    template <event_ring::InlinePayload T>
    [[nodiscard]]
    inline auto decode_cqe_payload(event_ring::CompletionEntry const &cqe) noexcept
        -> std::expected<T, event_ring::RingErr> {
        if constexpr (std::is_same_v<T, event_ring::HandleTransferDesc>) {
            return cqe.read_handle_transfer();
        } else if constexpr (std::is_same_v<T, event_ring::FrameSliceDesc>) {
            return cqe.read_frame_slice();
        } else {
            return cqe.read_inline<T>();
        }
    }

    template <event_ring::InlinePayload T>
    [[nodiscard]]
    inline auto encode_method_send(ours::Uandle const target, ours::Uandle const reply_ring,
                                   u64 const ordinal, u32 const correlation_id,
                                   T const &req) noexcept -> event_ring::SubmissionEntry {
        if constexpr (std::is_same_v<T, event_ring::HandleTransferDesc>) {
            return event_ring::SubmissionEntry::make_handle_transfer_send(target, reply_ring, req,
                                                                          ordinal, correlation_id);
        } else if constexpr (std::is_same_v<T, event_ring::FrameSliceDesc>) {
            return event_ring::SubmissionEntry::make_frame_slice_send(
                target, reply_ring, req.frame, req.offset, req.length, ordinal, correlation_id);
        } else {
            return event_ring::SubmissionEntry::make_send(target, reply_ring, ordinal,
                                                          correlation_id, req);
        }
    }

    template <event_ring::InlinePayload T>
    [[nodiscard]]
    inline auto encode_method_reply(ours::Uandle const reply_handle, u64 const ordinal,
                                    u32 const correlation_id, T const &resp) noexcept
        -> event_ring::SubmissionEntry {
        if constexpr (std::is_same_v<T, event_ring::HandleTransferDesc>) {
            return event_ring::SubmissionEntry::make_handle_transfer_reply(reply_handle, resp,
                                                                           ordinal, correlation_id);
        } else {
            return event_ring::SubmissionEntry::make_reply(reply_handle, ordinal, correlation_id,
                                                           resp);
        }
    }
} // namespace detail
} // namespace svc_coro

#endif // #ifndef SVC_CORO_CONTRACT_HPP
