/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef EVENT_RING_K_EVENT_BROKER_HPP
#define EVENT_RING_K_EVENT_BROKER_HPP 1

#include <ours/event_ring.hpp>
#include <ours/lockdep.hpp>
#include <ours/mm/vm_object.hpp>
#include <ours/object/dispatcher.hpp>
#include <ours/object/endpoint_dispatcher.hpp>
#include <ours/object/event_ring_dispatcher.hpp>
#include <ours/object/handle.hpp>
#include <ours/object/handle_table.hpp>
#include <ours/object/interrupt_dispatcher.hpp>
#include <ours/object/timer_dispatcher.hpp>
#include <ours/object/vmo_dispatcher.hpp>
#include <ours/rights.hpp>
#include <ours/status.hpp>
#include <ours/sync/mutex.hpp>
#include <ours/sync/spin_lock.hpp>
#include <ours/syscall.hpp>
#include <ours/types.hpp>

#include <array>
#include <atomic>
#include <expected>
#include <span>

#include <event_ring_k/cap_uandle.hpp>
#include <event_ring_k/ring_waiters.hpp>
#include <ustl/box.hpp>
#include <ustl/option.hpp>
#include <ustl/rc.hpp>

namespace ours::event_ring_k {
/// The kernel router for shared-memory `EventRing` IPC, logical endpoints, and bound asynchronous
/// sources on top of `object::HandleTable`.
///
/// Architectural invariants:
/// 1. **Single Capability Table**: Every ring, endpoint, VMO, interrupt, and timer is an
///    `object::Dispatcher` reached through the caller's `object::HandleTable` (`0b11` handles).
///    Only per-ring one-shot `Reply` handles (`0b10`) live in the broker.
/// 2. **Decoupled Logical Endpoints**: `object::EndpointDispatcher` separates a service's identity
///    from the physical SPSC `EventRing` buffers (`16..256` entries) that serve it. Badged handles
///    carry `object::Badge` serials recorded on pending calls so `revoke_badge()` can fail them.
/// 3. **Exact Reserved-Credit Lossless Flow Control**: Every armed asynchronous Oneshot source
///    (`object::InterruptDispatcher`, `object::TimerDispatcher`) and every call awaiting its answer
///    keeps one completion slot set aside on its `EventRing`
///    (`unreserved_free = total_free - reserved_async_slots`), so no interrupt, timer, or answer
///    is dropped under 100% RPC saturation. A slot is set aside only out of those neither set
///    aside already nor holding a completion the ring's owner has not read, and an operation that
///    gets none stays on the submission queue. A Send the kernel consumes ends in exactly one
///    `RpcResponse` on its reply ring: the server's, or one whose `status` says why there is none.
/// 4. **Unified Deadlines, HandleTransfer, and Chained Transactions**: `enter_ring` enforces
///    monotonic `Instant` deadlines across send backpressure and completion waits, while
///    `SQE_FLAG_CHAIN` executes `FrameSlice` and `HandleTransfer` delegations atomically across
///    `HandleTable`s.
class EventBroker final {
  public:
    static constexpr usize MAX_RINGS = 64;
    static constexpr usize LOCAL_REPLIES_PER_RING = 64;
    static constexpr usize RING_CAPACITY = EVENT_RING_CAPACITY;

    using SharedPage = SharedRingPage<RING_CAPACITY>;

    EventBroker() = default;

    EventBroker(EventBroker const &) = delete;
    auto operator=(EventBroker const &) -> EventBroker & = delete;

    /// Returns the boot-initialized singleton broker.
    [[nodiscard]]
    static auto global() noexcept -> EventBroker &;

    /// Revokes the badge of |target| and answers every call still pending under it with
    /// `Status::Cancelled`.
    ///
    /// Returns:
    /// - `Status::Ok` when the badge transitions to revoked and pending calls are cancelled.
    /// - `Status::BadHandle` when the badge is already revoked.
    [[nodiscard]]
    auto revoke_badge(object::RevocationTarget &target) -> Status;

    /// Allocates a pinned shared-memory EventRing and its built-in EndpointDispatcher, recording
    /// |owner_table| as its initial receiving handle table.
    ///
    /// Returns:
    /// - `Status::Ok` with the new ring and VMO kernel handles populated.
    /// - `Status::InvArgs` if |owner_table|, |options|, or an output pointer is invalid.
    /// - `Status::NoResource` or `Status::NoMemory` if ring slots or backing pages are exhausted.
    [[nodiscard]]
    auto create_ring(ustl::Arc<object::HandleTable> owner_table, EventRingCreateOptions options,
                     object::KernelHandle<object::EventRingDispatcher> *ring_out,
                     Rights *ring_rights_out, object::KernelHandle<object::VmoDispatcher> *vmo_out,
                     Rights *vmo_rights_out, SharedPage **page_out = nullptr) -> Status;

    /// Cancels a `0b10` one-shot `Reply` `Uandle` owned by |caller_table| (`uandle_close` path).
    ///
    /// Returns:
    /// - `Status::Ok` when the pending reply was claimed and answered with `Status::Cancelled`.
    /// - `Status::BadHandle` if |reply_handle| is invalid, stale, or owned by another table.
    [[nodiscard]]
    auto cancel_reply_handle(object::HandleTable const &caller_table, ours::Uandle reply_handle)
        -> Status;

    /// Posts a `BadgeRevoked` completion for |badge| onto |notify_ring|.
    ///
    /// Returns:
    /// - `Status::Ok` when the notice was queued.
    /// - `Status::BadHandle` if |notify_ring| is not live.
    /// - `Status::ShouldWait` if the ring's completion queue is full.
    [[nodiscard]]
    auto post_badge_revoked(object::EventRingDispatcher const &notify_ring, u64 badge) -> Status;

    /// Commits up to |max_submit| SQ entries from |ring| using |caller_table| to resolve target
    /// handles, and optionally waits for send credits or completions up to |deadline|.
    ///
    /// Returns:
    /// - `Status::Ok` with delivered and ready counts written to |submitted_out| and
    ///   |cq_ready_out|.
    /// - `Status::InvArgs` on null |caller_table|, unknown |options|, or null output pointers.
    /// - `Status::BadHandle`, `Status::BadState`, `Status::TimeOut`, `Status::ShouldWait`,
    ///   `Status::PeerClosed`, or `Status::Cancelled` on ring errors, timeouts, or teardown.
    [[nodiscard]]
    auto enter_ring(ustl::Arc<object::HandleTable> caller_table,
                    object::EventRingDispatcher const &ring, ours::Uandle ring_handle,
                    u32 max_submit, EventRingEnterOptions options, Instant deadline,
                    u32 *submitted_out, u32 *cq_ready_out) -> Status;

    /// Resolves |ring_handle| in |caller_table| and enters it.
    ///
    /// Returns:
    /// - `Status::BadHandle`, `Status::BadType`, or `Status::AccessDenied` if |ring_handle| does
    ///   not name a readable `EventRingDispatcher`.
    /// - Otherwise the result of entering the resolved ring.
    [[nodiscard]]
    auto enter_ring(ustl::Arc<object::HandleTable> caller_table, ours::Uandle ring_handle,
                    u32 max_submit, EventRingEnterOptions options, Instant deadline,
                    u32 *submitted_out, u32 *cq_ready_out) -> Status;

    /// Convenience overload waiting without a deadline (`INSTANT_INFINITE`).
    [[nodiscard]]
    FORCE_INLINE
    auto enter_ring(ustl::Arc<object::HandleTable> caller_table, ours::Uandle const ring_handle,
                    u32 const max_submit, EventRingEnterOptions const options,
                    u32 *const submitted_out, u32 *const cq_ready_out) -> Status {
        return enter_ring(ustl::move(caller_table), ring_handle, max_submit, options,
                          INSTANT_INFINITE, submitted_out, cq_ready_out);
    }

    /// Delivers a synthetic IRQ completion directly onto |ring_handle| in |caller_table| and wakes
    /// any thread sleeping in `enter_ring(..., EventRingEnterOptions::Wait)`.
    ///
    /// Returns:
    /// - `Status::Ok` when the completion was queued.
    /// - `Status::BadHandle`, `Status::BadType`, or `Status::AccessDenied` if |ring_handle| is not
    ///   a readable live ring.
    /// - `Status::ShouldWait` or `Status::BadState` if the completion queue is full or corrupt.
    [[nodiscard]]
    auto post_irq(object::HandleTable &caller_table, ours::Uandle ring_handle, u64 irq_vector,
                  u64 timestamp) -> Status;

  private:
    struct RingId {
        u32 index = 0;
        u32 generation = 0;

        [[nodiscard]]
        constexpr auto alive() const noexcept -> bool {
            return (generation & 1u) != 0u;
        }

        constexpr auto operator==(RingId const &) const noexcept -> bool = default;
    };

    struct RingSlot {
        bool occupied = false;
        u32 generation = 1;
    };

    struct LocalReplyEntry {
        RingId client_reply_ring{};
        u32 correlation_id = 0;
        /// The badge the call was made under, by Badge::serial(); zero for none.
        u64 badge_serial = 0;
    };

    /// What a submission's object handle named: an endpoint, the rights the handle holds, and
    /// its badge. Empty until `resolve_endpoint()` fills it.
    struct EndpointTarget {
        ours::Uandle handle = ours::Uandle::Invalid;
        ustl::Arc<object::EndpointDispatcher> endpoint{};
        ustl::Arc<object::Badge> badge{};
        Rights rights = Rights::None;

        [[nodiscard]]
        auto has(Rights const needed) const -> bool {
            return (rights & needed) == needed;
        }

        [[nodiscard]]
        auto badge_value() const -> u64 {
            return badge ? badge->value() : 0u;
        }

        [[nodiscard]]
        auto badge_serial() const -> u64 {
            return badge ? badge->serial() : 0u;
        }
    };

    /// Per-ring synchronization, local one-shot reply bitmask, Oneshot async credit reservation,
    /// receiver table tracking, and wait queues.
    ///
    /// Lock order: `sq_lock -> m_lock -> actor op_lock -> L1 -> L2 -> cq_lock (L3 leaf)`.
    struct alignas(64) RingRuntime {
        mutable lockdep::Lock<sync::Mutex> sq_lock{lockdep::lock_class<struct EventRingSqMutex>()};
        std::atomic<u32> fast_generation{0};
        std::atomic<KoId> receiver_table_koid{0};
        void *sq_base TA_GUARDED(sq_lock) = nullptr;
        u32 sq_capacity TA_GUARDED(sq_lock) = 0;
        ustl::Arc<object::HandleTable> receiver_table{};

        mutable lockdep::Lock<sync::SpinLock> cq_lock{
            lockdep::lock_class<struct EventRingCqSpinLock>()};
        u32 live_generation TA_GUARDED(cq_lock) = 0;
        DynamicRingView view TA_GUARDED(cq_lock){};
        u32 kernel_cq_tail TA_GUARDED(cq_lock) = 0;
        /// Slots set aside for completions that come later: one for each armed InterruptDispatcher
        /// or TimerDispatcher bound here, and one for each call awaiting its answer here.
        u32 reserved_async_slots TA_GUARDED(cq_lock) = 0;
        u64 reply_used_mask TA_GUARDED(cq_lock) = 0;
        std::array<u32, LOCAL_REPLIES_PER_RING> reply_gens TA_GUARDED(cq_lock){};
        std::array<LocalReplyEntry, LOCAL_REPLIES_PER_RING> reply_entries TA_GUARDED(cq_lock){};

        /// Threads in `enter_ring(Wait)` at this ring, for a completion.
        RingWaiters cq_waiters{};
        /// Threads in `enter_ring(WaitSend)` at another ring, for room on this one's queue.
        RingWaiters space_waiters{};
    };

    struct DelegatedPayloadCleanup {
        ustl::Arc<object::HandleTable> src_table{};
        ustl::Arc<object::HandleTable> dst_table{};
        u8 obj_count = 0;
        bool was_move = false;
        std::array<ours::Uandle, HANDLE_XFER_MAX> dst_obj_handles{};
        std::array<ustl::Box<object::Handle>, HANDLE_XFER_MAX> moved_orig_objs{};
    };

    enum class RouteOutcome : u8 {
        Delivered = 0,
        Rejected = 1,
        Backpressured = 2,
        /// A Send, a timer's arming, or an interrupt's binding found no slot to set aside on the
        /// ring its completion goes to, or an interrupt's ack found its last completion unread.
        /// Only that ring's owner helps, by draining it, so the submitter is not parked for it.
        NoCompletionSlot = 3,
    };

    [[nodiscard]]
    static constexpr auto outcome_of(Status const status) noexcept -> RouteOutcome {
        return status == Status::Ok ? RouteOutcome::Delivered : RouteOutcome::Rejected;
    }

    [[nodiscard]]
    static constexpr auto pack_ring_id(RingId const id) noexcept -> u64 {
        return (static_cast<u64>(id.generation) << 32u) | static_cast<u64>(id.index);
    }

    [[nodiscard]]
    static constexpr auto unpack_ring_id(u64 const raw) noexcept -> RingId {
        return RingId{
            .index = static_cast<u32>(raw & 0xFFFF'FFFFull),
            .generation = static_cast<u32>(raw >> 32u),
        };
    }

    [[nodiscard]]
    static auto deliver_ring_irq(void *context, u64 ring_id, u64 key, Instant timestamp)
        -> ustl::Option<u32>;
    static auto ring_irq_unread(void *context, u64 ring_id, u32 position) -> bool;
    static auto release_ring_irq_credit(void *context, u64 ring_id) -> void;
    static auto deliver_ring_timer(void *context, u64 ring_id, u64 key, Instant now) -> void;
    static auto release_ring_timer_credit(void *context, u64 ring_id) -> void;

    static auto on_ring_zero_handles(void *context, u64 ring_id) -> void;

    auto destroy_ring(u64 packed_ring_id) noexcept -> void;

    TA_REQUIRES(m_lock)
    [[nodiscard]]
    auto allocate_ring_slot_locked() noexcept -> ustl::Option<RingId>;

    TA_REQUIRES(m_lock)
    [[nodiscard]]
    auto ring_slot_live_locked(RingId ring_id) const noexcept -> bool;

    auto activate_ring_runtime(RingId ring_id, void *base, u32 capacity) noexcept -> void;
    auto teardown_ring_runtime(u32 ring_index) noexcept -> void;

    auto set_ring_receiver_table(RingId ring_id, ustl::Arc<object::HandleTable> table) noexcept
        -> void;

    [[nodiscard]]
    auto ring_receiver_table(RingId ring_id) noexcept -> ustl::Arc<object::HandleTable>;

    [[nodiscard]]
    auto reserve_async_slot(RingId ring_id) noexcept -> bool;

    /// Sets aside up to |want| completion slots of |ring_id| for completions that come later,
    /// and returns how many. A slot whose completion is unread is not given, and one slot of a
    /// ring is never set aside.
    [[nodiscard]]
    auto reserve_async_slots(RingId ring_id, u32 want) noexcept -> u32;
    auto release_async_slots(RingId ring_id, u32 count = 1u) noexcept -> void;

    /// Completes a call the kernel accepted and nobody will answer, in the slot its Send set
    /// aside. Call with no cq_lock held, and only for a reply slot whose used bit the caller
    /// cleared: whoever clears that bit owes the call its single completion.
    auto fail_call(LocalReplyEntry const &call, Status why) noexcept -> void;

    /// Clears reply slot |slot| of |server| if it is still the one |gen| names.
    [[nodiscard]]
    auto claim_reply(RingId server, u32 slot, u32 gen, LocalReplyEntry *call_out) noexcept -> bool;

    /// Completes every pending call made under the badge whose serial is |revoked_badge|.
    TA_REQUIRES(m_lock)
    auto fail_revoked_replies_locked(u64 revoked_badge) noexcept -> void;

    /// The endpoint |handle| names in |table|: BadHandle for no handle or a revoked one, BadType
    /// for another object.
    [[nodiscard]]
    auto resolve_endpoint(object::HandleTable &table, ours::Uandle handle,
                          EndpointTarget *out) const noexcept -> Status;

    /// The live ring |handle| names in |table| with Rights::Read.
    [[nodiscard]]
    auto resolve_ring(object::HandleTable &table, ours::Uandle handle, RingId *out) const noexcept
        -> Status;

    [[nodiscard]]
    auto endpoint_has_live_worker(object::EndpointDispatcher const &endpoint) const noexcept
        -> bool;

    [[nodiscard]]
    auto ring_is_live(RingId ring_id) const noexcept -> bool;

    /// Queues the `BadgeRevoked` completion for |badge| on the ring |ring_id|.
    [[nodiscard]]
    auto push_badge_revoked(RingId ring_id, u64 badge) -> Status;

    /// Why the Send |sqe| was not delivered.
    [[nodiscard]]
    auto refusal_of(object::HandleTable &caller_table, ours::Uandle source_ring_handle,
                    SubmissionEntry const &sqe, bool chained) const noexcept -> Status;

    /// Answers with a failure every Send among |refused|, entries the kernel consumes without
    /// delivering them; |answered| has a bit for each that already has its completion. False,
    /// with nothing posted, when a reply ring has no slot: the entries must stay queued.
    [[nodiscard]]
    auto fail_refused_sends(object::HandleTable &caller_table, RingId source_ring,
                            ours::Uandle source_ring_handle,
                            std::span<SubmissionEntry const> refused, u32 answered,
                            RingId *blocked_ring_out) noexcept -> bool;

    /// Queues |cqe| on |ring_id| and returns its position: the count of completions queued there
    /// before it, modulo 2^32.
    [[nodiscard]]
    auto place_cqe(RingId ring_id, CompletionEntry const &cqe, bool use_reserved_async,
                   bool consume_reserved_async) noexcept -> std::expected<u32, Status>;

    /// Whether the completion at |position| of |ring_id| is still on the queue, as far as the
    /// ring's owner has published. False once the ring is gone.
    [[nodiscard]]
    auto cqe_unread(RingId ring_id, u32 position) const noexcept -> bool;

    [[nodiscard]]
    auto push_cqe_to_ring(RingId ring_id, CompletionEntry const &cqe,
                          bool use_reserved_async = false,
                          bool consume_reserved_async = false) noexcept -> Status;

    [[nodiscard]]
    auto ring_unreserved_free(RingId ring_id) const noexcept -> u32;

    /// Waits until |ring_id| may have room for a message.
    ///
    /// Returns:
    ///   - Ok: there is room, or a wakeup came and the caller tries again.
    ///   - PeerClosed: the ring is gone.
    ///   - TimeOut, or the status of the signal that ended the wait.
    [[nodiscard]]
    auto wait_for_space(RingId ring_id, time::Deadline const &deadline) noexcept -> Status;

    [[nodiscard]]
    auto select_endpoint_worker_fast(object::EndpointDispatcher &endpoint, u64 badge,
                                     RingId *wait_ring_out) noexcept
        -> std::expected<RingId, RouteOutcome>;

    [[nodiscard]]
    auto route_interrupt_op(object::HandleTable &caller_table,
                            object::InterruptDispatcher &irq_disp, Rights held_rights,
                            SubmissionEntry const &sqe, RingId *blocked_ring_out) noexcept
        -> RouteOutcome;

    [[nodiscard]]
    auto route_timer_op(object::HandleTable &caller_table, object::TimerDispatcher &timer_disp,
                        Rights held_rights, SubmissionEntry const &sqe,
                        RingId *blocked_ring_out) noexcept -> RouteOutcome;

    [[nodiscard]]
    auto route_endpoint_op(object::HandleTable &caller_table, object::EndpointDispatcher &endpoint,
                           SubmissionEntry const &sqe) noexcept -> bool;

    [[nodiscard]]
    auto commit_fast_inline_run(object::HandleTable &caller_table, RingId source_ring,
                                ours::Uandle source_ring_handle,
                                std::span<SubmissionEntry const> sqes, u32 *committed_out,
                                RingId *blocked_ring_out) noexcept -> RouteOutcome;

    [[nodiscard]]
    auto commit_chain_transaction(ustl::Arc<object::HandleTable> caller_table, RingId source_ring,
                                  ours::Uandle source_ring_handle,
                                  std::span<SubmissionEntry const> chain, RingId *blocked_ring_out,
                                  u32 *answered_out) noexcept -> RouteOutcome;

    [[nodiscard]]
    auto prepare_delegated_payload(ustl::Arc<object::HandleTable> src_table,
                                   ustl::Arc<object::HandleTable> dst_table,
                                   SubmissionEntry const &sqe, CompletionEntry &cqe,
                                   DelegatedPayloadCleanup &cleanup) noexcept -> bool;

    auto rollback_delegated_payload(DelegatedPayloadCleanup &cleanup) noexcept -> void;

    TA_REQUIRES(m_lock)
    auto drop_replies_for_ring_locked(RingId dead_ring) noexcept -> void;

    std::array<RingRuntime, MAX_RINGS> m_ring_runtimes{};
    mutable lockdep::Lock<sync::Mutex> m_lock{lockdep::lock_class<struct EventBrokerLock>()};
    std::array<RingSlot, MAX_RINGS> m_ring_slots TA_GUARDED(m_lock){};
};
} // namespace ours::event_ring_k

#endif // #ifndef EVENT_RING_K_EVENT_BROKER_HPP
