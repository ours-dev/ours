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

namespace event_ring {
template <typename M>
concept TypedRpcMethod = requires {
    { M::ORDINAL } -> std::convertible_to<u64>;
    typename M::Request;
    typename M::Response;
} && ours::InlinePayload<typename M::Request> && ours::InlinePayload<typename M::Response>;

namespace detail {
    template <ours::InlinePayload T>
    [[nodiscard]]
    inline auto make_typed_send(ours::Uandle const target, ours::Uandle const reply_ring,
                                u64 const ordinal, u32 const corr, T const &req) noexcept
        -> ours::SubmissionEntry {
        if constexpr (std::is_same_v<T, ours::HandleTransferDesc>) {
            return ours::SubmissionEntry::make_handle_transfer_send(target, reply_ring, req,
                                                                    ordinal, corr);
        } else if constexpr (std::is_same_v<T, ours::FrameSliceDesc>) {
            return ours::SubmissionEntry::make_frame_slice_send(
                target, reply_ring, req.frame, req.offset, req.length, ordinal, corr);
        } else {
            return ours::SubmissionEntry::make_send(target, reply_ring, ordinal, corr, req);
        }
    }

    template <ours::InlinePayload T>
    [[nodiscard]]
    inline auto make_typed_one_way(ours::Uandle const target, u64 const ordinal, u32 const corr,
                                   T const &req) noexcept -> ours::SubmissionEntry {
        if constexpr (std::is_same_v<T, ours::HandleTransferDesc>) {
            return ours::SubmissionEntry::make_handle_transfer_one_way(target, req, ordinal, corr);
        } else {
            return ours::SubmissionEntry::make_one_way(target, ordinal, corr, req);
        }
    }

    template <ours::InlinePayload T>
    [[nodiscard]]
    inline auto decode_typed_cqe(ours::CompletionEntry const &cqe) noexcept
        -> std::expected<T, ours::RingErr> {
        if constexpr (std::is_same_v<T, ours::HandleTransferDesc>) {
            return cqe.read_handle_transfer();
        } else if constexpr (std::is_same_v<T, ours::FrameSliceDesc>) {
            return cqe.read_frame_slice();
        } else {
            return cqe.read_inline<T>();
        }
    }

    struct VdsoRingEnter {
        [[nodiscard]]
        auto operator()(ours::Uandle const ring, u32 const max_submit,
                        ours::EventRingEnterOptions const options, ours::Instant const deadline,
                        u32 *const submitted_out, u32 *const cq_ready_out) const noexcept
            -> ours::Status {
            return ours::event_ring_enter(ring, max_submit, options, deadline, submitted_out,
                                          cq_ready_out);
        }
    };
} // namespace detail

/// Ergonomic typed synchronous RPC client operating over any mapped EventRing (`ours::EventRingView`),
/// collapsing submission + completion wait into a single deadline-bounded `event_ring_enter`
/// transition.
template <typename Ring = ours::EventRingView, typename EnterFn = detail::VdsoRingEnter>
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
    constexpr auto handle() const noexcept -> ours::Uandle {
        return m_ring.handle();
    }

    /// Executes a typed two-way RPC on |target| with optional absolute |deadline| in a single
    /// `WaitSend | Wait` system call, filtering out stale completions from prior timed-out calls.
    template <TypedRpcMethod Method>
    [[nodiscard]]
    auto call(ours::Uandle const target, typename Method::Request const &req,
              ours::Instant const deadline = ours::INSTANT_INFINITE) noexcept
        -> std::expected<typename Method::Response, ours::Status> {
        auto const corr = next_correlation();
        auto const sqe = detail::make_typed_send<typename Method::Request>(
            target, m_ring.handle(), Method::ORDINAL, corr, req);
        if (!m_ring.push_sq(sqe).has_value()) {
            return std::unexpected(ours::Status::ShouldWait);
        }

        u32 to_submit = 1u;
        for (;;) {
            u32 submitted = 0;
            u32 cq_ready = 0;
            auto const opts =
                to_submit > 0u
                    ? (ours::EventRingEnterOptions::WaitSend | ours::EventRingEnterOptions::Wait)
                    : ours::EventRingEnterOptions::Wait;
            auto const st =
                m_enter(m_ring.handle(), to_submit, opts, deadline, &submitted, &cq_ready);
            if (submitted >= to_submit) {
                to_submit = 0u;
            } else {
                to_submit -= submitted;
            }
            if (st != ours::Status::Ok) {
                return std::unexpected(st);
            }

            bool matched = false;
            auto failure = ours::Status::Ok;
            std::expected<typename Method::Response, ours::RingErr> decoded =
                std::unexpected(ours::RingErr::PayloadMismatch);
            auto const drained =
                m_ring.drain_cq(m_ring.capacity(), [&](ours::CompletionEntry const &cqe) {
                    if (!matched && cqe.kind == ours::CompletionKind::RpcResponse &&
                        cqe.correlation_id == corr) {
                        matched = true;
                        failure = static_cast<ours::Status>(cqe.status);
                        decoded = detail::decode_typed_cqe<typename Method::Response>(cqe);
                    }
                });
            if (!drained.has_value()) {
                return std::unexpected(ours::Status::BadState);
            }
            if (matched) {
                if (failure != ours::Status::Ok) {
                    return std::unexpected(failure);
                }
                if (!decoded.has_value()) {
                    return std::unexpected(ours::Status::BadState);
                }
                return *decoded;
            }
        }
    }

    /// Submits a typed one-way message to |target|, blocking on backpressure up to |deadline|.
    template <TypedRpcMethod Method>
    [[nodiscard]]
    auto send_one_way(ours::Uandle const target, typename Method::Request const &req,
                      ours::Instant const deadline = ours::INSTANT_INFINITE) noexcept
        -> ours::Status {
        auto const corr = next_correlation();
        auto const sqe = detail::make_typed_one_way<typename Method::Request>(
            target, Method::ORDINAL, corr, req);
        if (!m_ring.push_sq(sqe).has_value()) {
            return ours::Status::ShouldWait;
        }
        u32 submitted = 0;
        u32 cq_ready = 0;
        auto const st = m_enter(m_ring.handle(), 1u, ours::EventRingEnterOptions::WaitSend,
                                deadline, &submitted, &cq_ready);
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
/// auto resp = client.call<MyMethod>(service_endpoint, req);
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
        , m_client(std::exchange(other.m_client, RingClient<ours::EventRingView>{})) {}

    auto operator=(OwnedRingClient &&other) noexcept -> OwnedRingClient & {
        if (this != &other) {
            reset();
            m_vma_root = std::exchange(other.m_vma_root, ours::Uandle::Invalid);
            m_mapped_addr = std::exchange(other.m_mapped_addr, ours::VirtAddr{});
            m_mapped_bytes = std::exchange(other.m_mapped_bytes, 0u);
            m_client = std::exchange(other.m_client, RingClient<ours::EventRingView>{});
        }
        return *this;
    }

    ~OwnedRingClient() {
        reset();
    }

    [[nodiscard]]
    static auto
    create(ours::Uandle const vma_root,
           ours::EventRingCreateOptions const options = ours::EventRingCreateOptions::None) noexcept
        -> std::expected<OwnedRingClient, ours::Status> {
        auto const cap_count = ours::event_ring_capacity_from_options(options);
        if (cap_count == 0u || vma_root == ours::Uandle::Invalid) {
            return std::unexpected(ours::Status::InvArgs);
        }
        auto const map_bytes = ours::event_ring_vmo_bytes_for_capacity(cap_count);
        ours::Uandle ring = ours::Uandle::Invalid;
        ours::Uandle ring_vmo = ours::Uandle::Invalid;
        auto const st = ours::event_ring_create(options, &ring, &ring_vmo);
        if (st != ours::Status::Ok) {
            return std::unexpected(st);
        }

        ours::VirtAddr addr{};
        auto const map_st =
            ours::vma_map(vma_root, ours::VmOptions::PermRead | ours::VmOptions::PermWrite, 0,
                          ring_vmo, 0, map_bytes, &addr);
        auto _ = ours::uandle_close(ring_vmo);
        if (map_st != ours::Status::Ok) {
            auto _ = ours::uandle_close(ring);
            return std::unexpected(map_st);
        }

        ours::EventRingView mapped{reinterpret_cast<void *>(std::to_underlying(addr)),
                                   static_cast<u32>(cap_count), ring};
        return OwnedRingClient{vma_root, addr, map_bytes, RingClient<ours::EventRingView>{mapped}};
    }

    [[nodiscard]]
    constexpr auto handle() const noexcept -> ours::Uandle {
        return m_client.handle();
    }

    [[nodiscard]]
    constexpr auto client() noexcept -> RingClient<ours::EventRingView> & {
        return m_client;
    }

    template <TypedRpcMethod Method>
    [[nodiscard]]
    auto call(ours::Uandle const target, typename Method::Request const &req,
              ours::Instant const deadline = ours::INSTANT_INFINITE) noexcept
        -> std::expected<typename Method::Response, ours::Status> {
        return m_client.call<Method>(target, req, deadline);
    }

    template <TypedRpcMethod Method>
    [[nodiscard]]
    auto send_one_way(ours::Uandle const target, typename Method::Request const &req,
                      ours::Instant const deadline = ours::INSTANT_INFINITE) noexcept
        -> ours::Status {
        return m_client.send_one_way<Method>(target, req, deadline);
    }

    auto reset() noexcept -> void {
        auto const ring = m_client.handle();
        if (m_vma_root != ours::Uandle::Invalid && m_mapped_bytes != 0u) {
            auto _ = ours::vma_unmap(m_vma_root, m_mapped_addr, m_mapped_bytes);
        }
        if (ring != ours::Uandle::Invalid) {
            auto _ = ours::uandle_close(ring);
        }
        m_vma_root = ours::Uandle::Invalid;
        m_mapped_addr = ours::VirtAddr{};
        m_mapped_bytes = 0u;
        m_client = RingClient<ours::EventRingView>{};
    }

  private:
    constexpr OwnedRingClient(ours::Uandle const vma_root, ours::VirtAddr const addr,
                              usize const bytes, RingClient<ours::EventRingView> client) noexcept
        : m_vma_root(vma_root)
        , m_mapped_addr(addr)
        , m_mapped_bytes(bytes)
        , m_client(std::move(client)) {}

    ours::Uandle m_vma_root = ours::Uandle::Invalid;
    ours::VirtAddr m_mapped_addr{};
    usize m_mapped_bytes = 0;
    RingClient<ours::EventRingView> m_client{};
};
} // namespace event_ring

#endif // #ifndef EVENT_RING_RING_CLIENT_HPP
