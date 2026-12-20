/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef SVC_CORO_CORO_HOST_HPP
#define SVC_CORO_CORO_HOST_HPP 1

#include <ours/types.hpp>

#include <array>
#include <coroutine>
#include <utility>

#include <cstddef>

#include <event_ring/descriptor.hpp>
#include <event_ring/router.hpp>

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
    // .bss and prefer C++20 coroutine parameter preview via HandlerContext.
    inline constinit ActiveSlabHooks ACTIVE_SLAB{};
#endif
} // namespace detail

/// Fixed-slot, zero-heap coroutine frame allocator providing deterministic backpressure under
/// `-fno-exceptions`.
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
        if (frame_bytes + sizeof(detail::SlabBlockHeader) > SlotBytes) {
            return nullptr;
        }
        for (u32 i = 0; i < static_cast<u32>(MaxFrames); ++i) {
            if (!m_in_use[i]) {
                m_in_use[i] = true;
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
        if (slot_index < MaxFrames && self->m_in_use[slot_index]) {
            self->m_in_use[slot_index] = false;
            --self->m_used;
        }
    }

  private:
    struct alignas(16) SlotStorage {
        std::array<std::byte, SlotBytes> bytes{};
    };

    std::array<SlotStorage, MaxFrames> m_storage{};
    std::array<bool, MaxFrames> m_in_use{};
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

class IrqSuspendHooks {
  public:
    virtual auto park_on_irq(u32 slot, u32 irq_vector) noexcept -> void = 0;
    [[nodiscard]]
    virtual auto delivered_irq_timestamp(u32 slot) const noexcept -> u64 = 0;

  protected:
    ~IrqSuspendHooks() = default;
};

/// Context passed into each coroutine handler so it can suspend on hardware IRQs arriving on the
/// service's unified EventRing.
class HandlerContext final {
  public:
    constexpr HandlerContext(IrqSuspendHooks &hooks, u32 const slot) noexcept
        : m_hooks(hooks), m_slot(slot) {}

    struct IrqAwaiter {
        IrqSuspendHooks &hooks;
        u32 slot = 0;
        u32 irq_vector = 0;

        [[nodiscard]]
        constexpr auto await_ready() const noexcept -> bool {
            return false;
        }

        auto await_suspend(std::coroutine_handle<> const /*caller*/) noexcept -> void {
            hooks.park_on_irq(slot, irq_vector);
        }

        [[nodiscard]]
        auto await_resume() const noexcept -> u64 {
            return hooks.delivered_irq_timestamp(slot);
        }
    };

    [[nodiscard]]
    constexpr auto wait_for_irq(u32 const irq_vector) noexcept -> IrqAwaiter {
        return IrqAwaiter{.hooks = m_hooks, .slot = m_slot, .irq_vector = irq_vector};
    }

  private:
    IrqSuspendHooks &m_hooks;
    u32 m_slot;
};

/// Structure-of-Arrays coroutine service host multiplexing incoming EventRing requests, IRQ
/// wakeups, and automatic BadgeRevoked coroutine teardown onto a fixed slab pool.
template <usize MaxInFlight = 16, usize FrameSlotBytes = 512>
class CoroServiceHost final: public IrqSuspendHooks {
  public:
    constexpr CoroServiceHost() = default;

    CoroServiceHost(CoroServiceHost const &) = delete;
    auto operator=(CoroServiceHost const &) -> CoroServiceHost & = delete;

    ~CoroServiceHost() {
        for (u32 i = 0; i < static_cast<u32>(MaxInFlight); ++i) {
            if (m_active[i] && m_coro_addrs[i] != nullptr) {
                std::coroutine_handle<>::from_address(m_coro_addrs[i]).destroy();
                m_coro_addrs[i] = nullptr;
                m_active[i] = false;
            }
        }
    }

    auto park_on_irq(u32 const slot, u32 const irq_vector) noexcept -> void override {
        if (slot < MaxInFlight) {
            m_waiting_irqs[slot] = irq_vector;
        }
    }

    [[nodiscard]]
    auto delivered_irq_timestamp(u32 const slot) const noexcept -> u64 override {
        return slot < MaxInFlight ? m_irq_timestamps[slot] : 0u;
    }

    [[nodiscard]]
    auto in_flight_count() const noexcept -> usize {
        return m_in_flight;
    }

    [[nodiscard]]
    auto slab_used() const noexcept -> usize {
        return m_slab.used();
    }

    /// Drains all ready completions from |server_ring|, spawning coroutines for RpcRequests,
    /// resuming parked coroutines on IrqFired, and destroying orphaned coroutine frames on
    /// BadgeRevoked.
    template <typename Method, typename Router, typename HandlerFn, typename RevokeFn>
    auto pump(Router &router, event_ring::SandboxId const server_sb,
              event_ring::RingEndpointHandle const server_ring, HandlerFn &&handler,
              RevokeFn &&on_revoked) noexcept -> void {
        ScopedSlabBinding slab_scope{m_slab};
        auto _ =
            router.drain_completions(server_ring, 64, [&](event_ring::CompletionEntry const &cqe) {
                switch (cqe.kind) {
                    case event_ring::CompletionKind::RpcRequest: {
                        if (cqe.ordinal != Method::ORDINAL) {
                            return;
                        }
                        auto const req = cqe.read_inline<typename Method::Request>();
                        if (!req.has_value()) {
                            return;
                        }
                        auto const slot = find_free_slot();
                        if (slot == NO_SLOT) {
                            return;
                        }
                        m_waiting_irqs[slot] = NO_IRQ;
                        m_irq_timestamps[slot] = 0;
                        HandlerContext ctx{*this, slot};
                        auto task = handler(ctx, cqe.sender_badge, *req);
                        if (!task.valid()) {
                            return;
                        }
                        task.resume();
                        if (task.done()) {
                            auto const resp = task.take_result();
                            auto _ = router.submit(
                                server_sb, server_ring,
                                event_ring::SubmissionEntry::make_reply(
                                    cqe.reply_token, cqe.ordinal, cqe.correlation_id, resp));
                            return;
                        }
                        m_active[slot] = true;
                        m_badges[slot] = cqe.sender_badge;
                        m_reply_tokens[slot] = cqe.reply_token;
                        m_ordinals[slot] = cqe.ordinal;
                        m_correlations[slot] = cqe.correlation_id;
                        m_coro_addrs[slot] = task.release_address();
                        ++m_in_flight;
                        return;
                    }
                    case event_ring::CompletionKind::IrqFired: {
                        auto const irq = static_cast<u32>(cqe.sender_badge);
                        auto const ts = cqe.read_inline<u64>().value_or(0u);
                        for (u32 i = 0; i < static_cast<u32>(MaxInFlight); ++i) {
                            if (!m_active[i] || m_waiting_irqs[i] != irq) {
                                continue;
                            }
                            m_waiting_irqs[i] = NO_IRQ;
                            m_irq_timestamps[i] = ts;
                            auto resumed =
                                SlabTask<typename Method::Response>::from_address(m_coro_addrs[i]);
                            m_coro_addrs[i] = nullptr;
                            resumed.resume();
                            if (resumed.done()) {
                                auto const resp = resumed.take_result();
                                auto _ = router.submit(
                                    server_sb, server_ring,
                                    event_ring::SubmissionEntry::make_reply(
                                        m_reply_tokens[i], m_ordinals[i], m_correlations[i], resp));
                                clear_slot(i);
                            } else {
                                m_coro_addrs[i] = resumed.release_address();
                            }
                        }
                        return;
                    }
                    case event_ring::CompletionKind::BadgeRevoked: {
                        auto const dead_badge = cqe.sender_badge;
                        for (u32 i = 0; i < static_cast<u32>(MaxInFlight); ++i) {
                            if (!m_active[i] || m_badges[i] != dead_badge) {
                                continue;
                            }
                            if (m_coro_addrs[i] != nullptr) {
                                std::coroutine_handle<>::from_address(m_coro_addrs[i]).destroy();
                                m_coro_addrs[i] = nullptr;
                            }
                            clear_slot(i);
                        }
                        on_revoked(dead_badge);
                        return;
                    }
                    default:
                        return;
                }
            });
    }

  private:
    static constexpr u32 NO_SLOT = 0xFFFF'FFFFu;
    static constexpr u32 NO_IRQ = 0xFFFF'FFFFu;

    [[nodiscard]]
    auto find_free_slot() const noexcept -> u32 {
        for (u32 i = 0; i < static_cast<u32>(MaxInFlight); ++i) {
            if (!m_active[i]) {
                return i;
            }
        }
        return NO_SLOT;
    }

    auto clear_slot(u32 const i) noexcept -> void {
        m_active[i] = false;
        m_badges[i] = 0;
        m_reply_tokens[i] = {};
        m_ordinals[i] = 0;
        m_correlations[i] = 0;
        m_waiting_irqs[i] = NO_IRQ;
        m_irq_timestamps[i] = 0;
        --m_in_flight;
    }

    CoroSlabPool<FrameSlotBytes, MaxInFlight> m_slab{};
    std::array<bool, MaxInFlight> m_active{};
    std::array<u64, MaxInFlight> m_badges{};
    std::array<event_ring::ReplyToken, MaxInFlight> m_reply_tokens{};
    std::array<u64, MaxInFlight> m_ordinals{};
    std::array<u32, MaxInFlight> m_correlations{};
    std::array<u32, MaxInFlight> m_waiting_irqs{};
    std::array<u64, MaxInFlight> m_irq_timestamps{};
    std::array<void *, MaxInFlight> m_coro_addrs{};
    usize m_in_flight = 0;
};
} // namespace svc_coro

#endif // #ifndef SVC_CORO_CORO_HOST_HPP
