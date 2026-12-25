/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef SVC_CORO_CORO_HOST_HPP
#define SVC_CORO_CORO_HOST_HPP 1

#include <ours/types.hpp>

#include <array>
#include <bit>
#include <coroutine>
#include <expected>
#include <type_traits>
#include <utility>

#include <cstddef>

#include <event_ring/descriptor.hpp>
#include <svc_coro/contract.hpp>

namespace svc_coro {
namespace detail {
    struct alignas(16) SlabBlockHeader {
        auto (*release)(void *pool, u32 slot_index) noexcept -> void = nullptr;
        void *pool = nullptr;
        u32 slot_index = 0;
        u32 reserved = 0;
    };
    static_assert(sizeof(SlabBlockHeader) == 24 || sizeof(SlabBlockHeader) == 32);

    struct ActiveSlabHooks {
        void *pool = nullptr;
        auto (*allocate)(void *pool, usize bytes) noexcept -> void * = nullptr;
    };

#if defined(__STDC_HOSTED__) && __STDC_HOSTED__ == 1
    inline thread_local ActiveSlabHooks ACTIVE_SLAB{};
#else
    // Freestanding ring-3 binaries run without a PT_TLS segment; keep hooks in zero-initialized
    // .bss and bind deterministically around single-threaded ring pumps.
    inline constinit ActiveSlabHooks ACTIVE_SLAB{};
#endif

    template <typename Ep>
    [[nodiscard]]
    constexpr auto extract_ring_handle(Ep const &ep) noexcept -> ours::Uandle {
        if constexpr (std::is_same_v<Ep, ours::Uandle>) {
            return ep;
        } else {
            return ep.handle;
        }
    }
} // namespace detail

/// Fixed-slot, zero-heap coroutine frame allocator with O(1) 64-bit word occupancy bitmask
/// allocation providing deterministic backpressure under `-fno-exceptions`.
template <usize SlotBytes = 512, usize MaxFrames = 16>
class CoroSlabPool final {
  public:
    static_assert(SlotBytes > sizeof(detail::SlabBlockHeader));
    static_assert(MaxFrames > 0);

    constexpr CoroSlabPool() = default;

    CoroSlabPool(CoroSlabPool const &) = delete;
    auto operator=(CoroSlabPool const &) -> CoroSlabPool & = delete;

    [[nodiscard]]
    auto allocate(usize const frame_bytes) noexcept -> void * {
        if (frame_bytes + sizeof(detail::SlabBlockHeader) > SlotBytes || m_used >= MaxFrames) {
            return nullptr;
        }
        for (usize w = 0; w < WORDS; ++w) {
            u64 const free_bits = (~m_used_mask[w]) & word_valid_mask(w);
            if (free_bits == 0u) {
                continue;
            }
            auto const bit = static_cast<u32>(std::countr_zero(free_bits));
            auto const i = static_cast<u32>(w * 64u) + bit;
            m_used_mask[w] |= (u64{1} << bit);
            ++m_used;
            auto *const raw = m_storage[i].bytes.data();
            auto *const hdr = reinterpret_cast<detail::SlabBlockHeader *>(raw);
            *hdr = detail::SlabBlockHeader{
                .release = &CoroSlabPool::release_thunk,
                .pool = this,
                .slot_index = i,
                .reserved = 0,
            };
            return raw + sizeof(detail::SlabBlockHeader);
        }
        return nullptr;
    }

    [[nodiscard]]
    auto used() const noexcept -> usize {
        return m_used;
    }

    static auto allocate_thunk(void *const pool, usize const bytes) noexcept -> void * {
        return static_cast<CoroSlabPool *>(pool)->allocate(bytes);
    }

    static auto release_thunk(void *const pool, u32 const slot_index) noexcept -> void {
        auto *const self = static_cast<CoroSlabPool *>(pool);
        if (slot_index < MaxFrames) {
            auto const w = slot_index >> 6u;
            auto const mask = u64{1} << (slot_index & 63u);
            if ((self->m_used_mask[w] & mask) != 0u) {
                self->m_used_mask[w] &= ~mask;
                --self->m_used;
            }
        }
    }

  private:
    static constexpr usize WORDS = (MaxFrames + 63u) / 64u;

    [[nodiscard]]
    static constexpr auto word_valid_mask(usize const w) noexcept -> u64 {
        auto const rem = MaxFrames - w * 64u;
        return rem >= 64u ? ~u64{0} : ((u64{1} << rem) - 1u);
    }

    struct alignas(16) SlotStorage {
        std::array<std::byte, SlotBytes> bytes{};
    };

    std::array<SlotStorage, MaxFrames> m_storage{};
    std::array<u64, WORDS> m_used_mask{};
    usize m_used = 0;
};

/// Binds a CoroSlabPool on the current thread while spawning coroutine frames.
class ScopedSlabBinding final {
  public:
    template <usize SlotBytes, usize MaxFrames>
    explicit ScopedSlabBinding(CoroSlabPool<SlotBytes, MaxFrames> &pool) noexcept
        : m_previous(detail::ACTIVE_SLAB) {
        detail::ACTIVE_SLAB = detail::ActiveSlabHooks{
            .pool = &pool,
            .allocate = &CoroSlabPool<SlotBytes, MaxFrames>::allocate_thunk,
        };
    }

    ScopedSlabBinding(ScopedSlabBinding const &) = delete;
    auto operator=(ScopedSlabBinding const &) -> ScopedSlabBinding & = delete;

    ~ScopedSlabBinding() {
        detail::ACTIVE_SLAB = m_previous;
    }

  private:
    detail::ActiveSlabHooks m_previous{};
};

/// Stackless C++20 coroutine task whose frame is allocated exclusively from the bound CoroSlabPool.
template <typename T>
class [[nodiscard]] SlabTask final {
  public:
    struct promise_type {
        T result{};

        [[nodiscard]]
        static auto operator new(usize const bytes) noexcept -> void * {
            if (detail::ACTIVE_SLAB.allocate == nullptr) {
                return nullptr;
            }
            return detail::ACTIVE_SLAB.allocate(detail::ACTIVE_SLAB.pool, bytes);
        }

        static auto operator delete(void *const frame_ptr, usize const /*bytes*/) noexcept -> void {
            if (frame_ptr == nullptr) {
                return;
            }
            auto *const raw = static_cast<std::byte *>(frame_ptr) - sizeof(detail::SlabBlockHeader);
            auto const *const hdr = reinterpret_cast<detail::SlabBlockHeader const *>(raw);
            if (hdr->release != nullptr) {
                hdr->release(hdr->pool, hdr->slot_index);
            }
        }

        [[nodiscard]]
        static auto get_return_object_on_allocation_failure() noexcept -> SlabTask {
            return SlabTask{};
        }

        [[nodiscard]]
        auto get_return_object() noexcept -> SlabTask {
            return SlabTask{std::coroutine_handle<promise_type>::from_promise(*this)};
        }

        [[nodiscard]]
        auto initial_suspend() noexcept -> std::suspend_always {
            return {};
        }

        [[nodiscard]]
        auto final_suspend() noexcept -> std::suspend_always {
            return {};
        }

        auto return_value(T value) noexcept -> void {
            result = std::move(value);
        }

        auto unhandled_exception() noexcept -> void {
            __builtin_trap();
        }
    };

    constexpr SlabTask() = default;

    explicit constexpr SlabTask(std::coroutine_handle<promise_type> const handle) noexcept
        : m_handle(handle) {}

    SlabTask(SlabTask const &) = delete;
    auto operator=(SlabTask const &) -> SlabTask & = delete;

    constexpr SlabTask(SlabTask &&other) noexcept
        : m_handle(std::exchange(other.m_handle, std::coroutine_handle<promise_type>{})) {}

    auto operator=(SlabTask &&other) noexcept -> SlabTask & {
        if (this != &other) {
            reset();
            m_handle = std::exchange(other.m_handle, std::coroutine_handle<promise_type>{});
        }
        return *this;
    }

    ~SlabTask() {
        reset();
    }

    [[nodiscard]]
    constexpr auto valid() const noexcept -> bool {
        return static_cast<bool>(m_handle);
    }

    [[nodiscard]]
    auto done() const noexcept -> bool {
        return m_handle && m_handle.done();
    }

    auto resume() noexcept -> void {
        if (m_handle && !m_handle.done()) {
            m_handle.resume();
        }
    }

    [[nodiscard]]
    auto take_result() noexcept -> T {
        return std::move(m_handle.promise().result);
    }

    [[nodiscard]]
    auto release_address() noexcept -> void * {
        auto const h = std::exchange(m_handle, std::coroutine_handle<promise_type>{});
        return h ? h.address() : nullptr;
    }

    [[nodiscard]]
    static auto from_address(void *const addr) noexcept -> SlabTask {
        return SlabTask{std::coroutine_handle<promise_type>::from_address(addr)};
    }

    auto reset() noexcept -> void {
        if (auto const h = std::exchange(m_handle, std::coroutine_handle<promise_type>{}); h) {
            h.destroy();
        }
    }

  private:
    std::coroutine_handle<promise_type> m_handle{};
};

/// Unified completion key on which an in-flight coroutine suspends inside CoroServiceHost.
///
/// Matches incoming EventRing CompletionEntries uniformly across hardware/virtual IRQs
/// (`IrqFired`), monotonic timers (`TimerExpired`), generic object lifecycle signals
/// (`SignalObserved`), and nested sub-RPC responses (`RpcResponse`).
struct CompletionTicket {
    bool armed = false;
    event_ring::CompletionKind kind = event_ring::CompletionKind::IrqFired;
    u64 match_key = 0;

    [[nodiscard]]
    static constexpr auto none() noexcept -> CompletionTicket {
        return CompletionTicket{.armed = false};
    }

    [[nodiscard]]
    static constexpr auto irq(u64 const vector) noexcept -> CompletionTicket {
        return CompletionTicket{
            .armed = true,
            .kind = event_ring::CompletionKind::IrqFired,
            .match_key = vector,
        };
    }

    [[nodiscard]]
    static constexpr auto timer(u64 const timer_badge) noexcept -> CompletionTicket {
        return CompletionTicket{
            .armed = true,
            .kind = event_ring::CompletionKind::TimerExpired,
            .match_key = timer_badge,
        };
    }

    [[nodiscard]]
    static constexpr auto signal(u64 const signal_badge) noexcept -> CompletionTicket {
        return CompletionTicket{
            .armed = true,
            .kind = event_ring::CompletionKind::SignalObserved,
            .match_key = signal_badge,
        };
    }

    [[nodiscard]]
    static constexpr auto rpc_response(u32 const correlation_id) noexcept -> CompletionTicket {
        return CompletionTicket{
            .armed = true,
            .kind = event_ring::CompletionKind::RpcResponse,
            .match_key = correlation_id,
        };
    }

    [[nodiscard]]
    constexpr auto matches(event_ring::CompletionEntry const &cqe) const noexcept -> bool {
        if (!armed || cqe.kind != kind) {
            return false;
        }
        if (kind == event_ring::CompletionKind::IrqFired ||
            kind == event_ring::CompletionKind::TimerExpired ||
            kind == event_ring::CompletionKind::SignalObserved) {
            return cqe.sender_badge == match_key;
        }
        if (kind == event_ring::CompletionKind::RpcResponse) {
            return static_cast<u64>(cqe.correlation_id) == match_key;
        }
        return false;
    }
};

class SuspendHooks {
  public:
    virtual auto park_on_ticket(u32 slot, CompletionTicket ticket) noexcept -> void = 0;
    [[nodiscard]]
    virtual auto resumed_cqe(u32 slot) const noexcept -> event_ring::CompletionEntry const & = 0;
    [[nodiscard]]
    virtual auto request_cqe(u32 slot) const noexcept -> event_ring::CompletionEntry const & = 0;
    [[nodiscard]]
    virtual auto enqueue_sqe(event_ring::SubmissionEntry const &sqe) noexcept -> bool = 0;
    [[nodiscard]]
    virtual auto next_sub_correlation() noexcept -> u32 = 0;
    [[nodiscard]]
    virtual auto self_ring_handle() const noexcept -> ours::Uandle = 0;

  protected:
    ~SuspendHooks() = default;
};

/// Address-stable per-slot context passed into each coroutine handler so it can suspend across
/// arbitrarily many sequential hardware IRQs, monotonic timers, kernel-object signals, and nested
/// downstream RPCs over its unified EventRing.
class HandlerContext final {
  public:
    constexpr HandlerContext() = default;

    constexpr HandlerContext(SuspendHooks &hooks, u32 const slot) noexcept
        : m_hooks(&hooks), m_slot(slot) {}

    struct IrqAwaiter {
        SuspendHooks &hooks;
        u32 slot = 0;
        u64 irq_vector = 0;
        ours::Uandle ack_irq_source = ours::Uandle::Invalid;

        [[nodiscard]]
        constexpr auto await_ready() const noexcept -> bool {
            return false;
        }

        auto await_suspend(std::coroutine_handle<> const /*caller*/) noexcept -> void {
            hooks.park_on_ticket(slot, CompletionTicket::irq(irq_vector));
        }

        [[nodiscard]]
        auto await_resume() const noexcept -> u64 {
            auto const ts = hooks.resumed_cqe(slot).read_inline<u64>().value_or(0u);
            if (ack_irq_source != ours::Uandle::Invalid) {
                auto _ =
                    hooks.enqueue_sqe(event_ring::SubmissionEntry::make_hw_ack(ack_irq_source));
            }
            return ts;
        }
    };

    struct TimerAwaiter {
        SuspendHooks &hooks;
        u32 slot = 0;
        ours::Uandle timer_source = ours::Uandle::Invalid;
        u64 timer_badge = 0;
        ours::Instant deadline = 0;
        bool enqueue_ok = true;

        [[nodiscard]]
        constexpr auto await_ready() const noexcept -> bool {
            return false;
        }

        auto await_suspend(std::coroutine_handle<> const /*caller*/) noexcept -> bool {
            if (timer_source != ours::Uandle::Invalid) {
                enqueue_ok = hooks.enqueue_sqe(event_ring::SubmissionEntry::make_timer_arm(
                    timer_source, hooks.self_ring_handle(), timer_badge, deadline));
                if (!enqueue_ok) {
                    return false;
                }
            }
            hooks.park_on_ticket(slot, CompletionTicket::timer(timer_badge));
            return true;
        }

        [[nodiscard]]
        auto await_resume() const noexcept -> std::expected<u64, event_ring::RingErr> {
            if (!enqueue_ok) {
                return std::unexpected(event_ring::RingErr::RingFull);
            }
            return hooks.resumed_cqe(slot).read_inline<u64>();
        }
    };

    struct SignalAwaiter {
        SuspendHooks &hooks;
        u32 slot = 0;
        ours::Uandle signal_source = ours::Uandle::Invalid;
        u64 signal_badge = 0;
        u32 trigger_signals = 0;
        bool enqueue_ok = true;

        [[nodiscard]]
        constexpr auto await_ready() const noexcept -> bool {
            return false;
        }

        auto await_suspend(std::coroutine_handle<> const /*caller*/) noexcept -> bool {
            if (signal_source != ours::Uandle::Invalid) {
                enqueue_ok = hooks.enqueue_sqe(event_ring::SubmissionEntry::make_signal_bind(
                    signal_source, hooks.self_ring_handle(), signal_badge, trigger_signals));
                if (!enqueue_ok) {
                    return false;
                }
            }
            hooks.park_on_ticket(slot, CompletionTicket::signal(signal_badge));
            return true;
        }

        [[nodiscard]]
        auto await_resume() const noexcept
            -> std::expected<event_ring::SignalObservedPayload, event_ring::RingErr> {
            if (!enqueue_ok) {
                return std::unexpected(event_ring::RingErr::RingFull);
            }
            return hooks.resumed_cqe(slot).read_inline<event_ring::SignalObservedPayload>();
        }
    };

    template <typename SubMethod>
    struct RpcCallAwaiter {
        SuspendHooks &hooks;
        u32 slot = 0;
        ours::Uandle target = ours::Uandle::Invalid;
        typename SubMethod::Request request{};
        bool enqueue_ok = false;

        [[nodiscard]]
        constexpr auto await_ready() const noexcept -> bool {
            return false;
        }

        auto await_suspend(std::coroutine_handle<> const /*caller*/) noexcept -> bool {
            auto const corr = hooks.next_sub_correlation();
            auto const sqe = detail::encode_method_send<typename SubMethod::Request>(
                target, hooks.self_ring_handle(), SubMethod::ORDINAL, corr, request);
            enqueue_ok = hooks.enqueue_sqe(sqe);
            if (!enqueue_ok) {
                return false;
            }
            hooks.park_on_ticket(slot, CompletionTicket::rpc_response(corr));
            return true;
        }

        [[nodiscard]]
        auto await_resume() const noexcept
            -> std::expected<typename SubMethod::Response, event_ring::RingErr> {
            if (!enqueue_ok) {
                return std::unexpected(event_ring::RingErr::RingFull);
            }
            return detail::decode_cqe_payload<typename SubMethod::Response>(
                hooks.resumed_cqe(slot));
        }
    };

    [[nodiscard]]
    constexpr auto wait_for_irq(u64 const irq_vector) noexcept -> IrqAwaiter {
        return IrqAwaiter{
            .hooks = *m_hooks,
            .slot = m_slot,
            .irq_vector = irq_vector,
            .ack_irq_source = ours::Uandle::Invalid,
        };
    }

    /// Suspends on |irq_vector| and automatically pushes an HwTokenOp::Ack SQE for |irq_source| upon
    /// wakeup so the acknowledgement batches into the same event_ring_enter call as the handler's
    /// reply.
    [[nodiscard]]
    constexpr auto wait_and_ack_irq(ours::Uandle const irq_source, u64 const irq_vector) noexcept
        -> IrqAwaiter {
        return IrqAwaiter{
            .hooks = *m_hooks,
            .slot = m_slot,
            .irq_vector = irq_vector,
            .ack_irq_source = irq_source,
        };
    }

    /// Arms |timer_source| for |deadline| (when valid) and suspends until `TimerExpired` arrives for
    /// |timer_badge|.
    [[nodiscard]]
    constexpr auto sleep_until(ours::Uandle const timer_source, u64 const timer_badge,
                               ours::Instant const deadline) noexcept -> TimerAwaiter {
        return TimerAwaiter{
            .hooks = *m_hooks,
            .slot = m_slot,
            .timer_source = timer_source,
            .timer_badge = timer_badge,
            .deadline = deadline,
        };
    }

    /// Suspends until `TimerExpired` arrives for an already-armed |timer_badge|.
    [[nodiscard]]
    constexpr auto wait_for_timer(u64 const timer_badge) noexcept -> TimerAwaiter {
        return TimerAwaiter{
            .hooks = *m_hooks,
            .slot = m_slot,
            .timer_source = ours::Uandle::Invalid,
            .timer_badge = timer_badge,
            .deadline = 0,
        };
    }

    /// Binds |signal_source| onto this service's EventRing (when valid) and suspends until
    /// `SignalObserved` arrives for |signal_badge|.
    [[nodiscard]]
    constexpr auto bind_and_wait_signal(ours::Uandle const signal_source, u64 const signal_badge,
                                        u32 const trigger_signals = 0) noexcept -> SignalAwaiter {
        return SignalAwaiter{
            .hooks = *m_hooks,
            .slot = m_slot,
            .signal_source = signal_source,
            .signal_badge = signal_badge,
            .trigger_signals = trigger_signals,
        };
    }

    /// Suspends until `SignalObserved` arrives for an already-bound |signal_badge|.
    [[nodiscard]]
    constexpr auto wait_for_signal(u64 const signal_badge) noexcept -> SignalAwaiter {
        return SignalAwaiter{
            .hooks = *m_hooks,
            .slot = m_slot,
            .signal_source = ours::Uandle::Invalid,
            .signal_badge = signal_badge,
            .trigger_signals = 0,
        };
    }

    /// Issues a two-way nested sub-RPC on |target| with replies routed back onto this service's own
    /// EventRing, suspending the coroutine until its RpcResponse arrives.
    template <typename SubMethod>
    [[nodiscard]]
    constexpr auto call(ours::Uandle const target, typename SubMethod::Request const &req) noexcept
        -> RpcCallAwaiter<SubMethod> {
        return RpcCallAwaiter<SubMethod>{
            .hooks = *m_hooks,
            .slot = m_slot,
            .target = target,
            .request = req,
        };
    }

    /// Enqueues a one-way SubmissionEntry onto the service's outbound submission ring.
    [[nodiscard]]
    auto submit_one_way(event_ring::SubmissionEntry const &sqe) noexcept -> bool {
        return m_hooks->enqueue_sqe(sqe);
    }

    [[nodiscard]]
    auto incoming_cqe() const noexcept -> event_ring::CompletionEntry const & {
        return m_hooks->request_cqe(m_slot);
    }

  private:
    SuspendHooks *m_hooks = nullptr;
    u32 m_slot = 0;
};

/// Structure-of-Arrays coroutine service host multiplexing multi-method Protocol requests,
/// hardware/virtual IRQ wakeups, monotonic timers, object lifecycle signals, nested sub-RPC
/// replies, and BadgeRevoked teardown onto a fixed zero-heap slab pool.
template <usize MaxInFlight = 16, usize FrameSlotBytes = 512>
class CoroServiceHost final: public SuspendHooks {
  public:
    static_assert(MaxInFlight > 0);

    constexpr CoroServiceHost() = default;

    CoroServiceHost(CoroServiceHost const &) = delete;
    auto operator=(CoroServiceHost const &) -> CoroServiceHost & = delete;

    ~CoroServiceHost() {
        for (usize w = 0; w < WORDS; ++w) {
            u64 bits = m_active_mask[w];
            while (bits != 0u) {
                auto const bit = static_cast<u32>(std::countr_zero(bits));
                bits &= (bits - 1u);
                auto const i = static_cast<u32>(w * 64u) + bit;
                if (m_coro_addrs[i] != nullptr) {
                    std::coroutine_handle<>::from_address(m_coro_addrs[i]).destroy();
                    m_coro_addrs[i] = nullptr;
                }
            }
            m_active_mask[w] = 0u;
        }
        m_in_flight = 0;
    }

    auto park_on_ticket(u32 const slot, CompletionTicket const ticket) noexcept -> void override {
        if (slot < MaxInFlight) {
            m_tickets[slot] = ticket;
        }
    }

    [[nodiscard]]
    auto resumed_cqe(u32 const /*slot*/) const noexcept
        -> event_ring::CompletionEntry const & override {
        return m_current_resumed_cqe != nullptr ? *m_current_resumed_cqe : m_empty_cqe;
    }

    [[nodiscard]]
    auto request_cqe(u32 const slot) const noexcept
        -> event_ring::CompletionEntry const & override {
        if (slot == m_starting_slot && m_current_request_cqe != nullptr) {
            return *m_current_request_cqe;
        }
        return slot < MaxInFlight ? m_request_cqes[slot] : m_empty_cqe;
    }

    [[nodiscard]]
    auto enqueue_sqe(event_ring::SubmissionEntry const &sqe) noexcept -> bool override {
        if (m_submit_thunk == nullptr) {
            return false;
        }
        return m_submit_thunk(m_submit_ctx, sqe);
    }

    [[nodiscard]]
    auto next_sub_correlation() noexcept -> u32 override {
        ++m_sub_corr_seq;
        if (m_sub_corr_seq == 0) {
            m_sub_corr_seq = 1;
        }
        return m_sub_corr_seq;
    }

    [[nodiscard]]
    auto self_ring_handle() const noexcept -> ours::Uandle override {
        return m_self_ring_handle;
    }

    [[nodiscard]]
    auto in_flight_count() const noexcept -> usize {
        return m_in_flight;
    }

    [[nodiscard]]
    auto slab_used() const noexcept -> usize {
        return m_slab.used();
    }

    /// Direct Ring-3 overload pumping completions from a mapped ring (`MappedRingEndpoint` or
    /// `DynamicMappedRing`).
    template <typename Proto, typename MappedRing, typename HandlerFn, typename RevokeFn>
    auto pump_protocol(MappedRing &mapped_ring, HandlerFn &&handler, RevokeFn &&on_revoked) noexcept
        -> void {
        pump_protocol<Proto>(mapped_ring, 0, mapped_ring.handle(), std::forward<HandlerFn>(handler),
                             std::forward<RevokeFn>(on_revoked));
    }

    /// Drains ready completions from |server_ring| and dispatches across all methods in |Proto|.
    template <typename Proto, typename Router, typename SbId, typename RingEp, typename HandlerFn,
              typename RevokeFn>
    auto pump_protocol(Router &router, SbId const server_sb, RingEp const server_ring,
                       HandlerFn &&handler, RevokeFn &&on_revoked) noexcept -> void {
        struct SubmitBinding {
            Router *router = nullptr;
            SbId sb{};
            RingEp ring{};
        } binding{.router = &router, .sb = server_sb, .ring = server_ring};

        ScopedPumpSubmit const submit_guard{
            *this,
            &binding,
            [](void *const ctx, event_ring::SubmissionEntry const &sqe) noexcept -> bool {
                auto *const b = static_cast<SubmitBinding *>(ctx);
                return b->router->submit(b->sb, b->ring, sqe).has_value();
            },
            detail::extract_ring_handle(server_ring),
        };

        ScopedSlabBinding slab_scope{m_slab};
        auto _ =
            router.drain_completions(server_ring, 64, [&](event_ring::CompletionEntry const &cqe) {
                switch (cqe.kind) {
                    case event_ring::CompletionKind::RpcRequest: {
                        dispatch_protocol_request(static_cast<Proto const *>(nullptr), cqe,
                                                  handler);
                        return;
                    }
                    case event_ring::CompletionKind::IrqFired:
                    case event_ring::CompletionKind::TimerExpired:
                    case event_ring::CompletionKind::SignalObserved:
                    case event_ring::CompletionKind::RpcResponse: {
                        resume_matching_tickets(cqe);
                        return;
                    }
                    case event_ring::CompletionKind::BadgeRevoked: {
                        auto const dead_badge = cqe.sender_badge;
                        if (m_in_flight > 0u) {
                            for (usize w = 0; w < WORDS; ++w) {
                                u64 bits = m_active_mask[w];
                                while (bits != 0u) {
                                    auto const bit = static_cast<u32>(std::countr_zero(bits));
                                    bits &= (bits - 1u);
                                    auto const i = static_cast<u32>(w * 64u) + bit;
                                    if (m_badges[i] != dead_badge) {
                                        continue;
                                    }
                                    if (m_coro_addrs[i] != nullptr) {
                                        std::coroutine_handle<>::from_address(m_coro_addrs[i])
                                            .destroy();
                                        m_coro_addrs[i] = nullptr;
                                    }
                                    clear_slot(i);
                                }
                            }
                        }
                        on_revoked(dead_badge);
                        return;
                    }
                    default:
                        return;
                }
            });
    }

    template <typename Method, typename Router, typename SbId, typename RingEp, typename HandlerFn,
              typename RevokeFn>
    /// Single-method convenience alias forwarding directly to `pump_protocol<Protocol<Method>>`.
    auto pump(Router &router, SbId const server_sb, RingEp const server_ring, HandlerFn &&handler,
              RevokeFn &&on_revoked) noexcept -> void {
        pump_protocol<Protocol<Method>>(router, server_sb, server_ring,
                                        std::forward<HandlerFn>(handler),
                                        std::forward<RevokeFn>(on_revoked));
    }

  private:
    static constexpr u32 NO_SLOT = 0xFFFF'FFFFu;
    static constexpr usize WORDS = (MaxInFlight + 63u) / 64u;

    [[nodiscard]]
    static constexpr auto word_valid_mask(usize const w) noexcept -> u64 {
        auto const rem = MaxInFlight - w * 64u;
        return rem >= 64u ? ~u64{0} : ((u64{1} << rem) - 1u);
    }

    using SubmitThunk = auto (*)(void *ctx, event_ring::SubmissionEntry const &sqe) noexcept
        -> bool;
    using SlotResumeFn = auto (*)(CoroServiceHost &self, u32 slot) noexcept -> void;

    class ScopedPumpSubmit final {
      public:
        ScopedPumpSubmit(CoroServiceHost &host, void *const ctx, SubmitThunk const thunk,
                         ours::Uandle const ring_handle) noexcept
            : m_host(host)
            , m_prev_ctx(host.m_submit_ctx)
            , m_prev_thunk(host.m_submit_thunk)
            , m_prev_handle(host.m_self_ring_handle) {
            m_host.m_submit_ctx = ctx;
            m_host.m_submit_thunk = thunk;
            m_host.m_self_ring_handle = ring_handle;
        }

        ScopedPumpSubmit(ScopedPumpSubmit const &) = delete;
        auto operator=(ScopedPumpSubmit const &) -> CoroServiceHost::ScopedPumpSubmit & = delete;

        ~ScopedPumpSubmit() {
            m_host.m_submit_ctx = m_prev_ctx;
            m_host.m_submit_thunk = m_prev_thunk;
            m_host.m_self_ring_handle = m_prev_handle;
        }

      private:
        CoroServiceHost &m_host;
        void *m_prev_ctx;
        SubmitThunk m_prev_thunk;
        ours::Uandle m_prev_handle;
    };

    template <typename... Methods, typename HandlerFn>
    auto dispatch_protocol_request(Protocol<Methods...> const * /*tag*/,
                                   event_ring::CompletionEntry const &cqe,
                                   HandlerFn &handler) noexcept -> void {
        (void)(try_start_method<Methods>(cqe, handler) || ...);
    }

    template <typename Method, typename HandlerFn>
    [[nodiscard]]
    auto try_start_method(event_ring::CompletionEntry const &cqe, HandlerFn &handler) noexcept
        -> bool {
        if (cqe.ordinal != Method::ORDINAL) {
            return false;
        }
        auto const req = detail::decode_cqe_payload<typename Method::Request>(cqe);
        if (!req.has_value()) {
            return true;
        }
        auto const slot = find_free_slot();
        if (slot == NO_SLOT) {
            return true;
        }

        m_tickets[slot] = CompletionTicket::none();
        m_contexts[slot] = HandlerContext{*this, slot};
        auto const *const prev_req_cqe = m_current_request_cqe;
        auto const prev_starting = m_starting_slot;
        m_current_request_cqe = &cqe;
        m_starting_slot = slot;

        auto task =
            invoke_method_handler<Method>(handler, m_contexts[slot], cqe.sender_badge, *req);
        if (!task.valid()) {
            m_current_request_cqe = prev_req_cqe;
            m_starting_slot = prev_starting;
            return true;
        }
        task.resume();
        m_current_request_cqe = prev_req_cqe;
        m_starting_slot = prev_starting;

        if (task.done()) {
            auto const resp = task.take_result();
            auto _ = enqueue_sqe(detail::encode_method_reply<typename Method::Response>(
                cqe.reply, cqe.ordinal, cqe.correlation_id, resp));
            return true;
        }

        m_request_cqes[slot] = cqe;
        m_active_mask[slot >> 6u] |= (u64{1} << (slot & 63u));
        m_badges[slot] = cqe.sender_badge;
        m_reply_handles[slot] = cqe.reply;
        m_ordinals[slot] = cqe.ordinal;
        m_correlations[slot] = cqe.correlation_id;
        m_coro_addrs[slot] = task.release_address();
        m_resume_fns[slot] = &resume_typed_slot<typename Method::Response>;
        ++m_in_flight;
        return true;
    }

    template <typename Method, typename HandlerFn>
    [[nodiscard]]
    static auto invoke_method_handler(HandlerFn &handler, HandlerContext &ctx, u64 const badge,
                                      typename Method::Request const &req) noexcept
        -> SlabTask<typename Method::Response> {
        if constexpr (std::is_invocable_v<HandlerFn &, MethodTag<Method>, HandlerContext &, u64,
                                          typename Method::Request>) {
            return handler(MethodTag<Method>{}, ctx, badge, req);
        } else {
            return handler(ctx, badge, req);
        }
    }

    template <typename Resp>
    static auto resume_typed_slot(CoroServiceHost &self, u32 const slot) noexcept -> void {
        auto resumed = SlabTask<Resp>::from_address(self.m_coro_addrs[slot]);
        self.m_coro_addrs[slot] = nullptr;
        resumed.resume();
        if (resumed.done()) {
            auto const resp = resumed.take_result();
            auto _ = self.enqueue_sqe(
                detail::encode_method_reply<Resp>(self.m_reply_handles[slot], self.m_ordinals[slot],
                                                  self.m_correlations[slot], resp));
            self.clear_slot(slot);
        } else {
            self.m_coro_addrs[slot] = resumed.release_address();
        }
    }

    auto resume_matching_tickets(event_ring::CompletionEntry const &cqe) noexcept -> void {
        if (m_in_flight == 0u) {
            return;
        }
        auto const *const prev_resumed = m_current_resumed_cqe;
        m_current_resumed_cqe = &cqe;
        for (usize w = 0; w < WORDS; ++w) {
            u64 bits = m_active_mask[w];
            while (bits != 0u) {
                auto const bit = static_cast<u32>(std::countr_zero(bits));
                bits &= (bits - 1u);
                auto const i = static_cast<u32>(w * 64u) + bit;
                if (!m_tickets[i].matches(cqe) || m_resume_fns[i] == nullptr) {
                    continue;
                }
                m_tickets[i] = CompletionTicket::none();
                m_resume_fns[i](*this, i);
            }
        }
        m_current_resumed_cqe = prev_resumed;
    }

    [[nodiscard]]
    auto find_free_slot() const noexcept -> u32 {
        if (m_in_flight >= MaxInFlight) {
            return NO_SLOT;
        }
        for (usize w = 0; w < WORDS; ++w) {
            u64 const free_bits = (~m_active_mask[w]) & word_valid_mask(w);
            if (free_bits != 0u) {
                return static_cast<u32>(w * 64u) + static_cast<u32>(std::countr_zero(free_bits));
            }
        }
        return NO_SLOT;
    }

    auto clear_slot(u32 const i) noexcept -> void {
        m_active_mask[i >> 6u] &= ~(u64{1} << (i & 63u));
        m_badges[i] = 0;
        m_reply_handles[i] = ours::Uandle::Invalid;
        m_ordinals[i] = 0;
        m_correlations[i] = 0;
        m_tickets[i] = CompletionTicket::none();
        m_resume_fns[i] = nullptr;
        --m_in_flight;
    }

    CoroSlabPool<FrameSlotBytes, MaxInFlight> m_slab{};
    std::array<u64, WORDS> m_active_mask{};
    std::array<u64, MaxInFlight> m_badges{};
    std::array<ours::Uandle, MaxInFlight> m_reply_handles{};
    std::array<u64, MaxInFlight> m_ordinals{};
    std::array<u32, MaxInFlight> m_correlations{};
    std::array<CompletionTicket, MaxInFlight> m_tickets{};
    std::array<HandlerContext, MaxInFlight> m_contexts{};
    std::array<event_ring::CompletionEntry, MaxInFlight> m_request_cqes{};
    std::array<void *, MaxInFlight> m_coro_addrs{};
    std::array<SlotResumeFn, MaxInFlight> m_resume_fns{};
    event_ring::CompletionEntry m_empty_cqe{};
    event_ring::CompletionEntry const *m_current_request_cqe = nullptr;
    event_ring::CompletionEntry const *m_current_resumed_cqe = nullptr;
    u32 m_starting_slot = NO_SLOT;
    void *m_submit_ctx = nullptr;
    SubmitThunk m_submit_thunk = nullptr;
    ours::Uandle m_self_ring_handle = ours::Uandle::Invalid;
    u32 m_sub_corr_seq = 0x8000'0000u;
    usize m_in_flight = 0;
};
} // namespace svc_coro

#endif // #ifndef SVC_CORO_CORO_HOST_HPP
