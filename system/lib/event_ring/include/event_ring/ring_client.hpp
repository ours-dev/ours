/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef EVENT_RING_RING_CLIENT_HPP
#define EVENT_RING_RING_CLIENT_HPP 1

#include <ours/event_ring.hpp>
#include <ours/handle.hpp>
#include <ours/status.hpp>
#include <ours/syscall.hpp>
#include <ours/types.hpp>
#include <ours/vma.hpp>

#include <concepts>
#include <expected>
#include <type_traits>
#include <utility>

#include <event_ring/descriptor.hpp>
#include <event_ring/mapped_ring.hpp>

namespace event_ring {
template <typename M>
concept TypedRpcMethod = requires {
    { M::ORDINAL } -> std::convertible_to<u64>;
    typename M::Request;
    typename M::Response;
} && InlinePayload<typename M::Request> && InlinePayload<typename M::Response>;

namespace detail {
    template <InlinePayload T>
    [[nodiscard]]
    inline auto make_typed_send(ecs_cap::CapSlotId const target,
                                ecs_cap::CapSlotId const reply_ring, u64 const ordinal,
                                u32 const corr, T const &req) noexcept -> SubmissionEntry {
        if constexpr (std::is_same_v<T, CapTransferDesc>) {
            return SubmissionEntry::make_cap_transfer_send(target, reply_ring, req, ordinal, corr);
        } else if constexpr (std::is_same_v<T, FrameSliceDesc>) {
            return SubmissionEntry::make_frame_slice_send(target, reply_ring, req.frame_slot,
                                                          req.offset, req.length, ordinal, corr);
        } else {
            return SubmissionEntry::make_send(target, reply_ring, ordinal, corr, req);
        }
    }

    template <InlinePayload T>
    [[nodiscard]]
    inline auto make_typed_one_way(ecs_cap::CapSlotId const target, u64 const ordinal,
                                   u32 const corr, T const &req) noexcept -> SubmissionEntry {
        if constexpr (std::is_same_v<T, CapTransferDesc>) {
            return SubmissionEntry::make_cap_transfer_one_way(target, req, ordinal, corr);
        } else {
            return SubmissionEntry::make_one_way(target, ordinal, corr, req);
        }
    }

    template <InlinePayload T>
    [[nodiscard]]
    inline auto decode_typed_cqe(CompletionEntry const &cqe) noexcept -> std::expected<T, RingErr> {
        if constexpr (std::is_same_v<T, CapTransferDesc>) {
            return cqe.read_cap_transfer();
        } else if constexpr (std::is_same_v<T, FrameSliceDesc>) {
            return cqe.read_frame_slice();
        } else {
            return cqe.read_inline<T>();
        }
    }

    struct VdsoRingEnter {
        [[nodiscard]]
        auto operator()(ours::CapToken const ring_cap, u32 const max_submit,
                        ours::RingEnterOptions const options, ours::Instant const deadline,
                        u32 *const submitted_out, u32 *const cq_ready_out) const noexcept
            -> ours::Status {
            return ours::ring_enter(ring_cap, max_submit, options, deadline, submitted_out,
                                    cq_ready_out);
        }
    };
} // namespace detail

/// Ergonomic typed synchronous RPC client operating over any mapped EventRing (`DynamicMappedRing`
/// or `MappedRingEndpoint<Capacity>`), collapsing submission + completion wait into a single
/// deadline-bounded `ring_enter` transition.
template <typename Ring = DynamicMappedRing, typename EnterFn = detail::VdsoRingEnter>
class RingClient final {
  public:
    constexpr RingClient() = default;

    explicit constexpr RingClient(Ring ring, EnterFn enter_fn = EnterFn{}) noexcept
        : m_ring(std::move(ring)), m_enter(std::move(enter_fn)) {}

    [[nodiscard]]
    constexpr auto ring() noexcept -> Ring & {
        return m_ring;
    }

    [[nodiscard]]
    constexpr auto ring() const noexcept -> Ring const & {
        return m_ring;
    }

    [[nodiscard]]
    constexpr auto token() const noexcept -> ours::CapToken {
        return m_ring.token();
    }

    [[nodiscard]]
    constexpr auto slot() const noexcept -> ecs_cap::CapSlotId {
        return m_ring.slot();
    }

    /// Executes a typed two-way RPC on |target_cap| with optional absolute |deadline| in a single
    /// `WaitSend | Wait` system call, filtering out stale completions from prior timed-out calls.
    template <TypedRpcMethod Method>
    [[nodiscard]]
    auto call(ours::CapToken const target_cap, typename Method::Request const &req,
              ours::Instant const deadline = ours::INSTANT_INFINITE) noexcept
        -> std::expected<typename Method::Response, ours::Status> {
        auto const corr = next_correlation();
        auto const sqe = detail::make_typed_send<typename Method::Request>(
            slot_from_token(target_cap), m_ring.slot(), Method::ORDINAL, corr, req);
        if (!m_ring.push_sq(sqe).has_value()) {
            return std::unexpected(ours::Status::ShouldWait);
        }

        u32 to_submit = 1u;
        for (;;) {
            u32 submitted = 0;
            u32 cq_ready = 0;
            auto const opts =
                to_submit > 0u ? (ours::RingEnterOptions::WaitSend | ours::RingEnterOptions::Wait)
                               : ours::RingEnterOptions::Wait;
            auto const st =
                m_enter(m_ring.token(), to_submit, opts, deadline, &submitted, &cq_ready);
            if (submitted >= to_submit) {
                to_submit = 0u;
            } else {
                to_submit -= submitted;
            }
            if (st != ours::Status::Ok) {
                return std::unexpected(st);
            }

            bool matched = false;
            std::expected<typename Method::Response, RingErr> decoded =
                std::unexpected(RingErr::PayloadMismatch);
            auto const drained =
                m_ring.drain_cq(m_ring.capacity(), [&](CompletionEntry const &cqe) {
                    if (!matched && cqe.kind == CompletionKind::RpcResponse &&
                        cqe.correlation_id == corr) {
                        matched = true;
                        decoded = detail::decode_typed_cqe<typename Method::Response>(cqe);
                    }
                });
            if (!drained.has_value()) {
                return std::unexpected(ours::Status::BadState);
            }
            if (matched) {
                if (!decoded.has_value()) {
                    return std::unexpected(ours::Status::BadState);
                }
                return *decoded;
            }
        }
    }

    /// Submits a typed one-way message to |target_cap|, blocking on backpressure up to |deadline|.
    template <TypedRpcMethod Method>
    [[nodiscard]]
    auto send_one_way(ours::CapToken const target_cap, typename Method::Request const &req,
                      ours::Instant const deadline = ours::INSTANT_INFINITE) noexcept
        -> ours::Status {
        auto const corr = next_correlation();
        auto const sqe = detail::make_typed_one_way<typename Method::Request>(
            slot_from_token(target_cap), Method::ORDINAL, corr, req);
        if (!m_ring.push_sq(sqe).has_value()) {
            return ours::Status::ShouldWait;
        }
        u32 submitted = 0;
        u32 cq_ready = 0;
        auto const st = m_enter(m_ring.token(), 1u, ours::RingEnterOptions::WaitSend, deadline,
                                &submitted, &cq_ready);
        if (st != ours::Status::Ok) {
            return st;
        }
        return submitted == 1u ? ours::Status::Ok : ours::Status::ShouldWait;
    }

  private:
    [[nodiscard]]
    auto next_correlation() noexcept -> u32 {
        ++m_corr_seq;
        if (m_corr_seq == 0u) {
            m_corr_seq = 1u;
        }
        return m_corr_seq;
    }

    Ring m_ring{};
    [[no_unique_address]]
    EnterFn m_enter{};
    u32 m_corr_seq = 0;
};

/// Two-line RAII synchronous RPC client managing EventRing creation, VMA mapping, and teardown:
///
/// ```cpp
/// auto client = event_ring::OwnedRingClient::create(vma_root).value();
/// auto resp = client.call<MyMethod>(service_endpoint_cap, req);
/// ```
class OwnedRingClient final {
  public:
    constexpr OwnedRingClient() = default;

    OwnedRingClient(OwnedRingClient const &) = delete;
    auto operator=(OwnedRingClient const &) -> OwnedRingClient & = delete;

    OwnedRingClient(OwnedRingClient &&other) noexcept
        : m_vma_root(std::exchange(other.m_vma_root, ours::Uandle::Invalid))
        , m_mapped_addr(std::exchange(other.m_mapped_addr, ours::VirtAddr{}))
        , m_mapped_bytes(std::exchange(other.m_mapped_bytes, 0u))
        , m_client(std::exchange(other.m_client, RingClient<DynamicMappedRing>{})) {}

    auto operator=(OwnedRingClient &&other) noexcept -> OwnedRingClient & {
        if (this != &other) {
            reset();
            m_vma_root = std::exchange(other.m_vma_root, ours::Uandle::Invalid);
            m_mapped_addr = std::exchange(other.m_mapped_addr, ours::VirtAddr{});
            m_mapped_bytes = std::exchange(other.m_mapped_bytes, 0u);
            m_client = std::exchange(other.m_client, RingClient<DynamicMappedRing>{});
        }
        return *this;
    }

    ~OwnedRingClient() {
        reset();
    }

    [[nodiscard]]
    static auto
    create(ours::Uandle const vma_root,
           ours::RingCreateOptions const options = ours::RingCreateOptions::None) noexcept
        -> std::expected<OwnedRingClient, ours::Status> {
        auto const cap_count = ours::ring_capacity_from_options(options);
        if (cap_count == 0u || vma_root == ours::Uandle::Invalid) {
            return std::unexpected(ours::Status::InvArgs);
        }
        auto const map_bytes = ours::ring_vmo_bytes_for_capacity(cap_count);
        ours::CapToken ring_cap = ours::CapToken::Invalid;
        ours::Uandle ring_vmo = ours::Uandle::Invalid;
        auto const st = ours::ring_create(options, &ring_cap, &ring_vmo);
        if (st != ours::Status::Ok) {
            return std::unexpected(st);
        }

        ours::VirtAddr addr{};
        auto const map_st =
            ours::vma_map(vma_root, ours::VmOptions::PermRead | ours::VmOptions::PermWrite, 0,
                          ring_vmo, 0, map_bytes, &addr);
        auto _ = ours::handle_close(ring_vmo);
        if (map_st != ours::Status::Ok) {
            auto _ = ours::cap_revoke(ring_cap, ours::CapToken::Invalid);
            return std::unexpected(map_st);
        }

        DynamicMappedRing mapped{reinterpret_cast<void *>(std::to_underlying(addr)),
                                 static_cast<u32>(cap_count), ring_cap};
        return OwnedRingClient{vma_root, addr, map_bytes, RingClient<DynamicMappedRing>{mapped}};
    }

    [[nodiscard]]
    constexpr auto token() const noexcept -> ours::CapToken {
        return m_client.token();
    }

    [[nodiscard]]
    constexpr auto slot() const noexcept -> ecs_cap::CapSlotId {
        return m_client.slot();
    }

    [[nodiscard]]
    constexpr auto client() noexcept -> RingClient<DynamicMappedRing> & {
        return m_client;
    }

    template <TypedRpcMethod Method>
    [[nodiscard]]
    auto call(ours::CapToken const target_cap, typename Method::Request const &req,
              ours::Instant const deadline = ours::INSTANT_INFINITE) noexcept
        -> std::expected<typename Method::Response, ours::Status> {
        return m_client.call<Method>(target_cap, req, deadline);
    }

    template <TypedRpcMethod Method>
    [[nodiscard]]
    auto send_one_way(ours::CapToken const target_cap, typename Method::Request const &req,
                      ours::Instant const deadline = ours::INSTANT_INFINITE) noexcept
        -> ours::Status {
        return m_client.send_one_way<Method>(target_cap, req, deadline);
    }

    auto reset() noexcept -> void {
        auto const tok = m_client.token();
        if (m_vma_root != ours::Uandle::Invalid && m_mapped_bytes != 0u) {
            auto _ = ours::vma_unmap(m_vma_root, m_mapped_addr, m_mapped_bytes);
        }
        if (tok != ours::CapToken::Invalid) {
            auto _ = ours::cap_revoke(tok, ours::CapToken::Invalid);
        }
        m_vma_root = ours::Uandle::Invalid;
        m_mapped_addr = ours::VirtAddr{};
        m_mapped_bytes = 0u;
        m_client = RingClient<DynamicMappedRing>{};
    }

  private:
    constexpr OwnedRingClient(ours::Uandle const vma_root, ours::VirtAddr const addr,
                              usize const bytes, RingClient<DynamicMappedRing> client) noexcept
        : m_vma_root(vma_root)
        , m_mapped_addr(addr)
        , m_mapped_bytes(bytes)
        , m_client(std::move(client)) {}

    ours::Uandle m_vma_root = ours::Uandle::Invalid;
    ours::VirtAddr m_mapped_addr{};
    usize m_mapped_bytes = 0;
    RingClient<DynamicMappedRing> m_client{};
};
} // namespace event_ring

#endif // #ifndef EVENT_RING_RING_CLIENT_HPP
