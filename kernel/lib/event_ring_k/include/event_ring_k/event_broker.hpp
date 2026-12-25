/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef EVENT_RING_K_EVENT_BROKER_HPP
#define EVENT_RING_K_EVENT_BROKER_HPP 1

#include <ours/event_ring.hpp>
#include <ours/irq/registration.hpp>
#include <ours/irq/types.hpp>
#include <ours/lockdep.hpp>
#include <ours/mm/vm_object.hpp>
#include <ours/object/dispatcher.hpp>
#include <ours/object/endpoint_dispatcher.hpp>
#include <ours/object/event_ring_dispatcher.hpp>
#include <ours/object/handle.hpp>
#include <ours/object/handle_table.hpp>
#include <ours/object/observer.hpp>
#include <ours/object/process_dispatcher.hpp>
#include <ours/object/vmo_dispatcher.hpp>
#include <ours/rights.hpp>
#include <ours/signals.hpp>
#include <ours/status.hpp>
#include <ours/sync/event.hpp>
#include <ours/sync/mutex.hpp>
#include <ours/sync/spin_lock.hpp>
#include <ours/syscall.hpp>
#include <ours/time/timer.hpp>
#include <ours/types.hpp>

#include <array>
#include <atomic>
#include <expected>
#include <span>

#include <ecs_cap/capability.hpp>
#include <ecs_cap/entity_id.hpp>
#include <ecs_cap/quota_pool.hpp>
#include <ecs_cap/soa_pool.hpp>
#include <event_ring/descriptor.hpp>
#include <event_ring/mapped_ring.hpp>
#include <event_ring/ring_buffer.hpp>
#include <event_ring_k/cap_uandle.hpp>
#include <user_copy/user_copy.hpp>
#include <ustl/box.hpp>
#include <ustl/option.hpp>
#include <ustl/rc.hpp>

namespace ours::event_ring_k {
/// The broker of event-ring IPC: it holds who may reach whom, and carries what they send to each
/// other. Capabilities, logical endpoints and shared-memory EventRings stand behind one
/// `ours::Uandle` + `ours::Rights` ABI.
///
/// Architectural invariants:
/// 1. **Kernel-Private `Uandle` Tag Space & Unified Rights**: Userspace holds only `ours::Uandle`
///    and `ours::Rights`. Inside the kernel, low two bits partition `0b00` (`Invalid`), `0b01`
///    (lock-free `DomainCapSpace` capabilities), `0b10` (per-ring 12-bit one-shot `Reply` handles),
///    and `0b11` (`HandleTable` kernel objects).
/// 2. **Lock-Free Per-Domain Capability Space**: Each active domain (`KoId`, cached in O(1) on
///    `ProcessDispatcher::sandbox_token()`) owns a lazily allocated, generation-recycled
///    `DomainCapSpace` containing a wait-free generational SeqLock `CapTable`. Hot `enter_ring`
///    submissions resolve capabilities with **zero global `m_lock` acquisitions**.
/// 3. **Decoupled Logical Endpoints**: `object::EndpointDispatcher`, reached through the
///    submitter's handle table, separates a service's identity from the physical SPSC `EventRing`
///    buffers (`16..256` entries) that serve it. Its handles carry the badges callers are told
///    apart by; a call records the badge it was made under, so that revoke_badge() can find it.
/// 4. **Exact Reserved-Credit Lossless Flow Control**: Every armed asynchronous Oneshot kernel
///    source (`HwToken`, `TimerToken`, `SignalToken`) and every call awaiting its answer keeps one
///    completion slot set aside on its `EventRing`
///    (`unreserved_free = total_free - reserved_async_slots`), so no interrupt, timer, signal or
///    answer is dropped under 100% RPC saturation. A Send the kernel consumes ends in exactly one
///    `RpcResponse` on its reply ring: the server's, or one whose `status` says why there is none.
/// 5. **Unified Deadlines, HandleTransfer, and Chained Transactions**: `enter_ring` enforces
///    monotonic `Instant` deadlines across send backpressure and completion waits, while
///    `SQE_FLAG_CHAIN` executes mixed capability + non-IPC object `HandleTransfer` delegations as
///    all-or-nothing transactions.
class EventBroker final {
  public:
    static constexpr usize MAX_DOMAINS = 64;
    static constexpr usize MAX_QUOTAS = 1024;
    static constexpr usize MAX_RINGS = 64;
    static constexpr usize MAX_FRAMES = 128;
    static constexpr usize MAX_HW_TOKENS = 64;
    static constexpr usize MAX_TIMERS = 64;
    static constexpr usize MAX_SIGNALS = 128;
    static constexpr usize LOCAL_REPLIES_PER_RING = 64;
    static constexpr usize DOMAIN_CAP_SLOTS = 1024;
    static constexpr u32 DOMAIN_QUOTA_LIMIT = 1024;
    static constexpr u32 SESSION_QUOTA_LIMIT = 128;
    static constexpr usize RING_CAPACITY = EVENT_RING_CAPACITY;

    using SharedPage = ::event_ring::SharedRingPage<RING_CAPACITY>;

    EventBroker() = default;

    EventBroker(EventBroker const &) = delete;
    auto operator=(EventBroker const &) -> EventBroker & = delete;

    /// Returns the boot-initialized singleton broker.
    [[nodiscard]]
    static auto global() noexcept -> EventBroker &;

    /// The table a submission's handles are decoded in, for a domain that is no process: a
    /// kernel test's. A process's domain takes its table when it is made.
    [[nodiscard]]
    auto bind_handle_table(KoId domain_koid, ustl::Arc<object::HandleTable> table) -> Status;

    /// Revokes the badge of |target| and answers every call still pending under it with
    /// Cancelled. BadHandle when it is revoked already.
    [[nodiscard]]
    auto revoke_badge(object::RevocationTarget &target) -> Status;

    /// Allocates a pinned shared-memory EventRing and its built-in EndpointDispatcher.
    ///
    /// Returns:
    /// - `Status::Ok` with the new ring and VMO kernel handles populated.
    /// - `Status::InvArgs` if |options| or an output pointer is invalid.
    /// - `Status::NoResource` or `Status::NoMemory` if ring slots or backing pages are exhausted.
    [[nodiscard]]
    auto create_ring(KoId domain_koid, RingCreateOptions options,
                     object::KernelHandle<object::EventRingDispatcher> *ring_out,
                     Rights *ring_rights_out, object::KernelHandle<object::VmoDispatcher> *vmo_out,
                     Rights *vmo_rights_out, SharedPage **page_out = nullptr,
                     u64 *token_io = nullptr) -> Status;

    /// Checks whether |vmo| with |handle_rights| may be imported as a `FrameObject` with
    /// |rights_mask|.
    ///
    /// Returns:
    /// - `Status::Ok` when the rights check passes.
    /// - `Status::BadHandle` if |vmo| is null.
    /// - `Status::AccessDenied` if |handle_rights| lacks `Rights::Read` or |rights_mask| exceeds
    ///   what |handle_rights| allows.
    [[nodiscard]]
    auto precheck_import_vmo(ustl::Arc<mm::VmObject> const &vmo, Rights handle_rights,
                             Rights rights_mask) -> Status;

    /// Imports |vmo| into |domain_koid| as a `FrameObject` handle bounded by |handle_rights|.
    ///
    /// Returns:
    /// - `Status::Ok` with the imported capability handle written to |out|.
    /// - `Status::InvArgs` if an argument or rights bit is invalid.
    /// - `Status::AccessDenied` if |handle_rights| does not cover |rights_mask|.
    /// - `Status::NoResource` if the frame pool or capability table is full.
    [[nodiscard]]
    auto import_vmo(KoId domain_koid, ustl::Arc<mm::VmObject> vmo, Rights handle_rights,
                    Rights rights_mask, ours::Uandle *out, u64 *token_io = nullptr) -> Status;

    /// Allocates a virtual `HwToken` source handle in |domain_koid| controlled via SQEs (`Bind`,
    /// `Ack`, `Unbind`, `Trigger`).
    [[nodiscard]]
    auto create_virtual_hw_token(KoId domain_koid, Rights rights, ours::Uandle *out,
                                 u64 *token_io = nullptr) -> Status;

    /// Allocates a physical `HwToken` source handle over |virq| in |domain_koid|, claiming
    /// exclusive masked ownership of |virq| immediately via `ours::irq::attach`
    /// (`Status::AlreadyBound` on conflict), unmasking on `HwTokenOp::Bind`, re-arming on
    /// `HwTokenOp::Ack`, and detaching on handle destruction or domain teardown.
    [[nodiscard]]
    auto create_physical_hw_token(KoId domain_koid, VIrqNum virq, Rights rights, ours::Uandle *out,
                                  u64 *token_io = nullptr, u32 mode_options = 0) -> Status;

    /// Allocates a monotonic `TimerToken` source handle in |domain_koid| armed and cancelled via
    /// `TimerOp::{ArmAbsolute, Cancel}` SQEs.
    [[nodiscard]]
    auto create_timer_token(KoId domain_koid, Rights rights, ours::Uandle *out,
                            u64 *token_io = nullptr) -> Status;

    /// Allocates a oneshot `SignalToken` source handle watching |watched| (such as a child
    /// `ProcessDispatcher` for `Signals::Terminated`) via `object::SignalObserver` upon
    /// `SignalOp::Bind`.
    [[nodiscard]]
    auto create_signal_token(KoId domain_koid, ustl::Arc<object::Dispatcher> watched,
                             Signals default_signals, Rights rights, ours::Uandle *out,
                             u64 *token_io = nullptr) -> Status;

    /// Atomically removes |handle| from |domain_koid|'s `CapTable` for cross-process transfer
    /// (such as `process_start`), recording whether it held `Rights::Transfer` in |out_had_grant|
    /// without closing the underlying entity yet.
    [[nodiscard]]
    auto extract_cap_for_transfer(KoId domain_koid, ours::Uandle handle,
                                  ecs_cap::Capability *out_cap, bool *out_had_grant,
                                  u64 *token_io = nullptr) -> Status;

    /// Installs a previously extracted capability into |dst_domain_koid|'s `DomainCapSpace`.
    [[nodiscard]]
    auto install_extracted_cap(KoId dst_domain_koid, ustl::Arc<object::HandleTable> dst_table,
                               ecs_cap::Capability const &cap, ours::Uandle *out,
                               u64 *dst_token_io = nullptr) -> Status;

    /// Releases an extracted capability whose transfer failed prior to installation.
    auto release_extracted_cap(ecs_cap::Capability const &cap) noexcept -> void;

    /// Duplicates a `0b01` capability-backed `Uandle` inside |domain_koid| following
    /// `HandleTable::duplicate` precedence (`BadHandle > AccessDenied > InvArgs > NoResource`).
    [[nodiscard]]
    auto duplicate_cap(KoId domain_koid, ours::Uandle src_handle, Rights rights, ours::Uandle *out,
                       u64 *token_io = nullptr) -> Status;

    /// Closes a `0b01` capability-backed `Uandle` inside |domain_koid| (`uandle_close` path).
    [[nodiscard]]
    auto close_cap_handle(KoId domain_koid, ours::Uandle target_handle, u64 *token_io = nullptr)
        -> Status;

    /// Cancels a `0b10` one-shot `Reply` `Uandle` owned by |domain_koid| (`uandle_close` path).
    [[nodiscard]]
    auto cancel_reply_handle(KoId domain_koid, ours::Uandle reply_handle, u64 *token_io = nullptr)
        -> Status;

    /// Checks whether |src_handle| in |domain_koid| exists and permits derivation via `uandle_mint`
    /// with |rights_mask| and |badge| (`BadHandle > AccessDenied > InvArgs`).
    [[nodiscard]]
    auto precheck_mint(KoId domain_koid, ours::Uandle src_handle, Rights rights_mask, u64 badge,
                       u64 *token_io = nullptr) -> Status;

    /// Derives a narrower or badged handle from |src_handle| inside |domain_koid|, binding a
    /// dedicated child quota node whenever a non-zero sender |badge| is stamped.
    [[nodiscard]]
    auto mint_handle(KoId domain_koid, ours::Uandle src_handle, Rights rights_mask, u64 badge,
                     ours::Uandle *out, u64 *token_io = nullptr) -> Status;

    /// Attenuates |src_handle| from |src_domain_koid| (requiring `Rights::Transfer` across distinct
    /// domains) and installs the derived handle into |dst_domain_koid|'s capability table.
    [[nodiscard]]
    auto grant_cap(KoId src_domain_koid, ours::Uandle src_handle, Rights rights_mask, u64 badge,
                   KoId dst_domain_koid, ours::Uandle *out_dst, u64 *src_token_io = nullptr,
                   u64 *dst_token_io = nullptr) -> Status;

    /// Wraps an existing `VmObject` as a `FrameObject` handle in |domain_koid|.
    [[nodiscard]]
    auto register_frame_vmo(KoId domain_koid, ustl::Arc<mm::VmObject> vmo, Rights rights,
                            ours::Uandle *out, u64 *token_io = nullptr) -> Status;

    /// Resolves a `FrameObject` handle in |domain_koid| requiring |required| rights and returns its
    /// backing `VmObject` reference and attenuated `Rights` mask.
    [[nodiscard]]
    auto resolve_frame_vmo(KoId domain_koid, ours::Uandle frame_handle, Rights required,
                           ustl::Arc<mm::VmObject> *vmo_out, Rights *rights_out = nullptr,
                           u64 *token_io = nullptr) -> Status;

    /// Revokes a `0b01` capability handle |target_handle| in |domain_koid| and optionally posts a
    /// `BadgeRevoked` completion onto |notify_ring|.
    ///
    /// Returns:
    /// - `Status::Ok` on revocation (and notification if requested).
    /// - `Status::BadHandle` if |target_handle| or |notify_ring| is not live.
    /// - `Status::ShouldWait` if |notify_ring|'s completion queue is full.
    [[nodiscard]]
    auto revoke_handle(KoId domain_koid, ours::Uandle target_handle,
                       object::EventRingDispatcher const *notify_ring = nullptr,
                       u64 *token_io = nullptr) -> Status;

    /// Posts a `BadgeRevoked` completion for |badge| onto |notify_ring|.
    ///
    /// Returns:
    /// - `Status::Ok` when the notice was queued.
    /// - `Status::BadHandle` if |notify_ring| is not live.
    /// - `Status::ShouldWait` if the ring's completion queue is full.
    [[nodiscard]]
    auto post_badge_revoked(object::EventRingDispatcher const &notify_ring, u64 badge) -> Status;

    /// Commits up to |max_submit| SQ entries from |ring| and optionally waits for send credits or
    /// completions up to |deadline|.
    ///
    /// Returns:
    /// - `Status::Ok` with delivered and ready counts written to |submitted_out| and
    ///   |cq_ready_out|.
    /// - `Status::InvArgs` on unknown |options| or null output pointers.
    /// - `Status::BadHandle`, `Status::BadState`, `Status::TimeOut`, `Status::ShouldWait`,
    ///   `Status::PeerClosed`, or `Status::Cancelled` on ring errors, timeouts, or teardown.
    [[nodiscard]]
    auto enter_ring(KoId domain_koid, object::EventRingDispatcher const &ring,
                    ours::Uandle ring_handle, u32 max_submit, RingEnterOptions options,
                    Instant deadline, u32 *submitted_out, u32 *cq_ready_out,
                    u64 *token_io = nullptr) -> Status;

    /// Resolves |ring_handle| in |domain_koid|'s handle table and enters it.
    ///
    /// Returns:
    /// - `Status::BadHandle`, `Status::BadType`, or `Status::AccessDenied` if |ring_handle| does
    ///   not name a readable `EventRingDispatcher`.
    /// - Otherwise the result of entering the resolved ring.
    [[nodiscard]]
    auto enter_ring(KoId domain_koid, ours::Uandle ring_handle, u32 max_submit,
                    RingEnterOptions options, Instant deadline, u32 *submitted_out,
                    u32 *cq_ready_out, u64 *token_io = nullptr) -> Status;

    /// Convenience overload waiting without a deadline (`INSTANT_INFINITE`).
    [[nodiscard]]
    FORCE_INLINE
    auto enter_ring(KoId const domain_koid, ours::Uandle const ring_handle, u32 const max_submit,
                    RingEnterOptions const options, u32 *const submitted_out,
                    u32 *const cq_ready_out, u64 *const token_io = nullptr) -> Status {
        return enter_ring(domain_koid, ring_handle, max_submit, options, INSTANT_INFINITE,
                          submitted_out, cq_ready_out, token_io);
    }

    /// Delivers a hardware or synthetic IRQ completion directly onto |ring_handle| in |domain_koid|
    /// and wakes any thread sleeping in `enter_ring(..., RingEnterOptions::Wait)`.
    [[nodiscard]]
    auto post_irq(KoId domain_koid, ours::Uandle ring_handle, u64 irq_vector, u64 timestamp,
                  u64 *token_io = nullptr) -> Status;

    /// Revokes a domain's root quota node and reclaims all capabilities, rings, endpoints, frames, HwTokens, TimerTokens, SignalTokens, and pending
    /// replies owned by |domain_koid|.
    auto reclaim_domain(KoId domain_koid, u64 sandbox_token = 0) -> void;

  private:
    struct DomainTag {};
    struct RingTag {};
    struct FrameTag {};
    struct HwTokenTag {};
    struct TimerTag {};
    struct SignalTag {};

    using DomainId = ecs_cap::EntityId<DomainTag>;
    using RingId = ecs_cap::EntityId<RingTag>;
    using FrameId = ecs_cap::EntityId<FrameTag>;
    using HwTokenId = ecs_cap::EntityId<HwTokenTag>;
    using TimerId = ecs_cap::EntityId<TimerTag>;
    using SignalId = ecs_cap::EntityId<SignalTag>;

    struct DoomedObjects {
        std::array<ustl::Arc<mm::VmObject>, 16> inline_vmos{};
        usize vmo_count = 0;
        ktl::Vec<ustl::Arc<mm::VmObject>> extra_vmos{};
        std::array<ustl::Arc<object::Dispatcher>, 16> inline_disps{};
        usize disp_count = 0;
        ktl::Vec<ustl::Arc<object::Dispatcher>> extra_disps{};
        std::array<ustl::Arc<object::HandleTable>, 4> inline_tables{};
        usize table_count = 0;
        ktl::Vec<ustl::Arc<object::HandleTable>> extra_tables{};

        auto push_vmo(ustl::Arc<mm::VmObject> v) noexcept -> void {
            if (!v) {
                return;
            }
            if (vmo_count < inline_vmos.size()) {
                inline_vmos[vmo_count++] = ustl::move(v);
            } else {
                auto _ = extra_vmos.push_back(ustl::move(v));
            }
        }

        auto push_disp(ustl::Arc<object::Dispatcher> d) noexcept -> void {
            if (!d) {
                return;
            }
            if (disp_count < inline_disps.size()) {
                inline_disps[disp_count++] = ustl::move(d);
            } else {
                auto _ = extra_disps.push_back(ustl::move(d));
            }
        }

        auto push_table(ustl::Arc<object::HandleTable> t) noexcept -> void {
            if (!t) {
                return;
            }
            if (table_count < inline_tables.size()) {
                inline_tables[table_count++] = ustl::move(t);
            } else {
                auto _ = extra_tables.push_back(ustl::move(t));
            }
        }
    };

    struct DomainMeta {
        KoId koid = 0;
        ecs_cap::QuotaId root_quota{};
        ustl::Arc<object::HandleTable> handle_table{};
    };

    /// Lazily allocated, generation-recycled per-domain capability space. Retained across domain
    /// generations so wait-free concurrent readers never touch freed memory.
    struct alignas(64) DomainCapSpace {
        std::atomic<u32> live_generation{0};
        u32 slot_index = 0;
        std::atomic<KoId> koid{0};
        std::atomic<u64> packed_root_quota{0};
        ecs_cap::CapTable<DOMAIN_CAP_SLOTS> caps{};
    };

    struct RingSlot {
        bool occupied = false;
        u32 generation = 1;
        DomainId owner{};
    };

    struct FrameMeta {
        DomainId owner{};
        u64 size_bytes = 0;
        u32 manage_refs = 1;
    };

    struct HwTokenMeta {
        DomainId owner{};
        u32 manage_refs = 1;
    };

    struct TimerMeta {
        DomainId owner{};
        u32 manage_refs = 1;
    };

    struct SignalMeta {
        DomainId owner{};
        u32 manage_refs = 1;
    };

    struct LocalReplyEntry {
        RingId client_reply_ring{};
        ecs_cap::QuotaId quota{};
        u32 correlation_id = 0;
        /// The badge the call was made under, by Badge::serial(); zero for none.
        u64 badge_serial = 0;
    };

    /// What a submission's object handle named: an endpoint, the rights the handle holds and
    /// its badge. Empty until resolve_endpoint() fills it.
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
    /// and wait queues.
    ///
    /// Lock order: `sq_lock -> m_lock -> actor op_lock -> L1 -> L2 -> cq_lock (L3 leaf)`.
    struct alignas(64) RingRuntime {
        mutable lockdep::Lock<sync::Mutex> sq_lock{lockdep::lock_class<struct EventRingSqMutex>()};
        std::atomic<u32> fast_generation{0};
        std::atomic<u64> packed_consumer_domain{0};
        std::atomic<u32> space_waiters{0};
        void *sq_base TA_GUARDED(sq_lock) = nullptr;
        u32 sq_capacity TA_GUARDED(sq_lock) = 0;

        mutable lockdep::Lock<sync::SpinLock> cq_lock{
            lockdep::lock_class<struct EventRingCqSpinLock>()};
        u32 live_generation TA_GUARDED(cq_lock) = 0;
        ::event_ring::DynamicRingView view TA_GUARDED(cq_lock){};
        u32 kernel_cq_tail TA_GUARDED(cq_lock) = 0;
        /// Slots set aside for completions that come later: one for each armed HwToken,
        /// TimerToken or SignalToken bound here, and one for each call awaiting its answer here.
        u32 reserved_async_slots TA_GUARDED(cq_lock) = 0;
        u32 cq_waiters TA_GUARDED(cq_lock) = 0;
        u64 reply_used_mask TA_GUARDED(cq_lock) = 0;
        std::array<u32, LOCAL_REPLIES_PER_RING> reply_gens TA_GUARDED(cq_lock){};
        std::array<LocalReplyEntry, LOCAL_REPLIES_PER_RING> reply_entries TA_GUARDED(cq_lock){};

        sync::Event wake_event{};
        sync::Event space_wake_event{};
    };

    /// Address-stable interrupt actor state (`L2` in `m_lock -> L1 -> L2 -> L3`).
    struct HwTokenRuntime {
        HwTokenRuntime() noexcept
            : registration(
                  irq::Registration::Callbacks{
                      .handle = &EventBroker::on_hw_interrupt,
                      .revoke = &EventBroker::on_hw_line_revoked,
                      .ready = &EventBroker::is_hw_oneshot_ready,
                  },
                  this, irq::RegistrationOptions::Oneshot) {}

        HwTokenRuntime(HwTokenRuntime const &) = delete;
        auto operator=(HwTokenRuntime const &) -> HwTokenRuntime & = delete;

        mutable lockdep::Lock<sync::SpinLock> lock{
            lockdep::lock_class<struct EventRingHwTokenSpinLock>()};
        EventBroker *broker = nullptr;
        u32 live_generation TA_GUARDED(lock) = 0;
        bool is_virtual TA_GUARDED(lock) = true;
        bool attached_physical TA_GUARDED(lock) = false;
        VIrqNum virq TA_GUARDED(lock) = VIrqNum::Invalid;
        RingId bound_ring TA_GUARDED(lock){};
        u64 vector_badge TA_GUARDED(lock) = 0;
        bool credit_reserved TA_GUARDED(lock) = false;
        bool in_flight TA_GUARDED(lock) = false;
        bool pending_coalesced TA_GUARDED(lock) = false;
        u64 pending_timestamp TA_GUARDED(lock) = 0;
        bool line_revoked TA_GUARDED(lock) = false;
        irq::Registration registration;
    };

    /// Address-stable monotonic timer actor state (`op_lock` serializes thread-context arm/cancel
    /// so `timer.cancel()` runs with `state_lock` dropped, preventing timer callback deadlocks).
    struct TimerRuntime {
        TimerRuntime() = default;
        TimerRuntime(TimerRuntime const &) = delete;
        auto operator=(TimerRuntime const &) -> TimerRuntime & = delete;

        mutable lockdep::Lock<sync::Mutex> op_lock{
            lockdep::lock_class<struct EventRingTimerOpMutex>()};
        mutable lockdep::Lock<sync::SpinLock> state_lock{
            lockdep::lock_class<struct EventRingTimerSpinLock>()};
        EventBroker *broker = nullptr;
        std::atomic<u32> fast_generation{0};
        u32 live_generation TA_GUARDED(state_lock) = 0;
        RingId bound_ring TA_GUARDED(state_lock){};
        u64 timer_badge TA_GUARDED(state_lock) = 0;
        bool credit_reserved TA_GUARDED(state_lock) = false;
        time::Timer timer{time::ClockId::Monotonic};
    };

    /// Address-stable generic kernel-object signal actor implementing `object::SignalObserver`.
    struct SignalRuntime final: public object::SignalObserver {
        SignalRuntime() = default;
        SignalRuntime(SignalRuntime const &) = delete;
        auto operator=(SignalRuntime const &) -> SignalRuntime & = delete;

        auto on_match(Signals signals) -> void override;
        auto on_cancel(Signals signals) -> void override;

        mutable lockdep::Lock<sync::Mutex> op_lock{
            lockdep::lock_class<struct EventRingSignalOpMutex>()};
        mutable lockdep::Lock<sync::SpinLock> state_lock{
            lockdep::lock_class<struct EventRingSignalSpinLock>()};
        EventBroker *broker = nullptr;
        std::atomic<u32> fast_generation{0};
        u32 live_generation TA_GUARDED(state_lock) = 0;
        KoId watched_koid = 0;
        Signals default_signals = Signals::None;
        ustl::Arc<object::Dispatcher> watched TA_GUARDED(op_lock){};
        bool attached TA_GUARDED(op_lock) = false;
        RingId bound_ring TA_GUARDED(state_lock){};
        u64 signal_badge TA_GUARDED(state_lock) = 0;
        bool credit_reserved TA_GUARDED(state_lock) = false;
    };

    struct DelegatedCapCleanup {
        DomainId src_domain{};
        DomainId dst_domain{};
        u8 cap_count = 0;
        bool was_move = false;
        std::array<ecs_cap::CapSlotId, ::event_ring::HANDLE_XFER_MAX> installed_slots{};
        std::array<ecs_cap::Capability, ::event_ring::HANDLE_XFER_MAX> moved_caps{};
        std::array<ecs_cap::Capability, ::event_ring::HANDLE_XFER_MAX> retained_manage_caps{};
        std::array<bool, ::event_ring::HANDLE_XFER_MAX> has_retained_manage{};
        ecs_cap::QuotaId minted_quota{};

        ustl::Arc<object::HandleTable> src_table{};
        ustl::Arc<object::HandleTable> dst_table{};
        u8 obj_count = 0;
        std::array<ours::Uandle, ::event_ring::HANDLE_XFER_MAX> dst_obj_handles{};
        std::array<ustl::Box<object::Handle>, ::event_ring::HANDLE_XFER_MAX> moved_orig_objs{};
    };

    enum class RouteOutcome : u8 {
        Delivered = 0,
        Rejected = 1,
        Backpressured = 2,
        /// A Send found no completion slot free on its reply ring. Only that ring's owner makes
        /// one, by draining it, so the sender is not parked for it.
        NoReplyCredit = 3,
    };

    [[nodiscard]]
    static constexpr auto pack_domain_token(DomainId const id) noexcept -> u64 {
        return (static_cast<u64>(id.generation) << 32u) | static_cast<u64>(id.index);
    }

    [[nodiscard]]
    static constexpr auto unpack_domain_token(u64 const token) noexcept -> DomainId {
        return DomainId{
            .index = static_cast<u32>(token & 0xFFFF'FFFFull),
            .generation = static_cast<u32>(token >> 32u),
        };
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
    static constexpr auto pack_quota_id(ecs_cap::QuotaId const id) noexcept -> u64 {
        return (static_cast<u64>(id.generation) << 32u) | static_cast<u64>(id.index);
    }

    [[nodiscard]]
    static constexpr auto unpack_quota_id(u64 const raw) noexcept -> ecs_cap::QuotaId {
        return ecs_cap::QuotaId{
            .index = static_cast<u32>(raw & 0xFFFF'FFFFull),
            .generation = static_cast<u32>(raw >> 32u),
        };
    }

    [[nodiscard]]
    static auto on_hw_interrupt(VIrqNum id, void *context) -> irq::IrqReturn;
    static auto on_hw_line_revoked(VIrqNum id, void *context) -> void;
    static auto is_hw_oneshot_ready(void *context) -> bool;
    static auto on_timer_expired(TimerRuntime *rt, time::Timer *timer)
        -> time::Timer::HandlerResult;

    TA_REQUIRES(hw.lock)
    static auto deliver_hw_irq_locked(HwTokenRuntime &hw, u64 timestamp) noexcept -> void;

    auto deliver_signal_event(SignalRuntime &sig, Signals signals, bool canceled) noexcept -> void;

    [[nodiscard]]
    auto resolve_domain_fast(KoId domain_koid, u64 *token_io,
                             DomainId *id_out = nullptr) const noexcept -> DomainCapSpace *;

    [[nodiscard]]
    auto resolve_domain_by_id_fast(DomainId id) const noexcept -> DomainCapSpace *;

    static auto on_ring_zero_handles(void *context, u64 ring_id) -> void;

    auto destroy_ring(u64 packed_ring_id) noexcept -> void;

    TA_REQUIRES(m_lock)
    [[nodiscard]]
    auto allocate_ring_slot_locked(DomainId owner) noexcept -> ustl::Option<RingId>;

    TA_REQUIRES(m_lock)
    [[nodiscard]]
    auto ring_slot_live_locked(RingId ring_id) const noexcept -> bool;

    auto activate_ring_runtime(RingId ring_id, DomainId owner, void *base, u32 capacity) noexcept
        -> void;
    auto teardown_ring_runtime(u32 ring_index) noexcept -> void;
    auto teardown_hw_token_runtime(u32 hw_index) noexcept -> void;
    auto teardown_timer_runtime(u32 timer_index) noexcept -> void;
    auto teardown_signal_runtime(u32 signal_index, DoomedObjects &doomed) noexcept -> void;

    [[nodiscard]]
    auto reserve_async_slot(RingId ring_id) noexcept -> bool;

    /// Sets aside up to |want| completion slots of |ring_id| for completions that come later,
    /// and returns how many. One slot of a ring is never set aside.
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

    /// Completes every pending call made under a quota that is no longer active, or under the
    /// badge whose serial is |revoked_badge|.
    TA_REQUIRES(m_lock)
    auto fail_revoked_replies_locked(u64 revoked_badge = 0) noexcept -> void;

    /// The handle table of the domain that submits through |sender_space|.
    [[nodiscard]]
    auto submitter_table(DomainCapSpace const &sender_space) noexcept
        -> ustl::Arc<object::HandleTable>;

    /// The endpoint |handle| names in the submitter's table: BadHandle for no handle or a revoked
    /// one, BadType for another object.
    [[nodiscard]]
    auto resolve_endpoint(DomainCapSpace const &sender_space, ours::Uandle handle,
                          EndpointTarget *out) noexcept -> Status;

    /// The live ring |handle| names in the submitter's table with Rights::Read.
    [[nodiscard]]
    auto resolve_ring(DomainCapSpace const &sender_space, ours::Uandle handle, RingId *out) noexcept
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
    auto refusal_of(DomainCapSpace &sender_space, ours::Uandle source_ring_handle,
                    ::event_ring::SubmissionEntry const &sqe, bool chained) noexcept -> Status;

    /// Answers with a failure every Send among |refused|, entries the kernel consumes without
    /// delivering them; |answered| has a bit for each that already has its completion. False,
    /// with nothing posted, when a reply ring has no slot: the entries must stay queued.
    [[nodiscard]]
    auto fail_refused_sends(DomainCapSpace &sender_space, RingId source_ring,
                            ours::Uandle source_ring_handle,
                            std::span<::event_ring::SubmissionEntry const> refused, u32 answered,
                            RingId *blocked_ring_out) noexcept -> bool;

    [[nodiscard]]
    auto push_cqe_to_ring(RingId ring_id, ::event_ring::CompletionEntry const &cqe,
                          bool use_reserved_async = false,
                          bool consume_reserved_async = false) noexcept -> Status;

    [[nodiscard]]
    auto ring_unreserved_free(RingId ring_id) const noexcept -> u32;

    [[nodiscard]]
    auto select_endpoint_worker_fast(object::EndpointDispatcher &endpoint, u64 badge,
                                     RingId *wait_ring_out) noexcept
        -> std::expected<RingId, RouteOutcome>;

    [[nodiscard]]
    auto create_hw_token_impl(KoId domain_koid, bool is_virtual, VIrqNum virq, Rights rights,
                              ours::Uandle *out, u64 *token_io, u32 mode_options = 0) -> Status;

    [[nodiscard]]
    auto route_hw_token_op(DomainCapSpace &sender_space, ecs_cap::Capability const &hw_cap,
                           ::event_ring::SubmissionEntry const &sqe) noexcept -> bool;

    [[nodiscard]]
    auto route_timer_op(DomainCapSpace &sender_space, ecs_cap::Capability const &timer_cap,
                        ::event_ring::SubmissionEntry const &sqe) noexcept -> bool;

    [[nodiscard]]
    auto route_signal_op(DomainCapSpace &sender_space, ecs_cap::Capability const &sig_cap,
                         ::event_ring::SubmissionEntry const &sqe) noexcept -> bool;

    [[nodiscard]]
    auto route_endpoint_op(DomainCapSpace &sender_space, object::EndpointDispatcher &endpoint,
                           ::event_ring::SubmissionEntry const &sqe) noexcept -> bool;

    [[nodiscard]]
    auto commit_fast_inline_run(DomainCapSpace &sender_space, ecs_cap::QuotaId sender_quota,
                                RingId source_ring, ours::Uandle source_ring_handle,
                                std::span<::event_ring::SubmissionEntry const> sqes,
                                u32 *committed_out, RingId *blocked_ring_out) noexcept
        -> RouteOutcome;

    [[nodiscard]]
    auto commit_chain_transaction(DomainId sender_domain, DomainCapSpace &sender_space,
                                  ecs_cap::QuotaId sender_quota, RingId source_ring,
                                  ours::Uandle source_ring_handle,
                                  std::span<::event_ring::SubmissionEntry const> chain,
                                  RingId *blocked_ring_out, u32 *answered_out) noexcept
        -> RouteOutcome;

    [[nodiscard]]
    auto prepare_delegated_payload(DomainId sender_domain, DomainCapSpace &sender_space,
                                   DomainId dst_domain, ::event_ring::SubmissionEntry const &sqe,
                                   ::event_ring::CompletionEntry &cqe,
                                   DelegatedCapCleanup &cleanup) noexcept -> bool;

    auto rollback_delegated_payload(DelegatedCapCleanup &cleanup) noexcept -> void;

    TA_REQUIRES(m_lock)
    [[nodiscard]]
    auto retain_manage_ref_locked(ecs_cap::Capability const &cap) noexcept -> bool;

    TA_REQUIRES(m_lock)
    auto release_manage_ref_locked(ecs_cap::Capability const &cap, bool force_destroy,
                                   DoomedObjects &doomed) noexcept -> void;

    TA_REQUIRES(m_lock)
    auto unbind_actors_for_ring_locked(RingId dead_ring) noexcept -> void;

    TA_REQUIRES(m_lock)
    auto drop_replies_for_ring_locked(RingId dead_ring) noexcept -> void;

    TA_REQUIRES(m_lock)
    auto find_domain_locked(KoId domain_koid, u64 *token_io = nullptr) const noexcept
        -> ustl::Option<DomainId>;

    TA_REQUIRES(m_lock)
    auto ensure_domain_locked(KoId domain_koid, u64 *token_io = nullptr,
                              ustl::Arc<object::HandleTable> explicit_table = {}) noexcept
        -> std::expected<DomainId, Status>;

    TA_REQUIRES(m_lock)
    auto derive_session_quota_locked(ecs_cap::QuotaId parent) noexcept
        -> std::expected<ecs_cap::QuotaId, Status>;

    TA_REQUIRES(m_lock)
    auto is_live_entity_locked(ecs_cap::Capability const &cap) const noexcept -> bool;

    TA_REQUIRES(m_lock)
    auto sweep_all_locked(DoomedObjects &doomed) noexcept -> void;

    struct SweepScratch {
        std::array<u32, MAX_HW_TOKENS> hw{};
        std::array<u32, MAX_TIMERS> tm{};
        std::array<u32, MAX_SIGNALS> sig{};
        std::array<u32, MAX_FRAMES> frames{};
        std::array<DomainId, MAX_DOMAINS> doms{};
    };

    std::atomic<u32> m_live_domains{0};
    std::array<std::atomic<DomainCapSpace *>, MAX_DOMAINS> m_domain_spaces{};
    std::array<RingRuntime, MAX_RINGS> m_ring_runtimes{};
    std::array<HwTokenRuntime, MAX_HW_TOKENS> m_hw_runtimes{};
    std::array<TimerRuntime, MAX_TIMERS> m_timer_runtimes{};
    std::array<SignalRuntime, MAX_SIGNALS> m_signal_runtimes{};
    mutable lockdep::Lock<sync::Mutex> m_lock{lockdep::lock_class<struct EventBrokerLock>()};

    // Used exclusively inside sweep_all_locked (under m_lock) so kernel stacks remain small.
    SweepScratch m_sweep_scratch{};
    // Note: QuotaLedger::is_active() is atomic and safe for lock-free hot-path liveness checks;
    // quota mutations (create_root, derive, revoke, reclaim) serialize under m_lock.
    ecs_cap::QuotaLedger<MAX_QUOTAS> m_quotas{};
    ecs_cap::SoaObjectPool<DomainTag, MAX_DOMAINS, DomainMeta> m_domains TA_GUARDED(m_lock){};
    std::array<RingSlot, MAX_RINGS> m_ring_slots TA_GUARDED(m_lock){};
    ecs_cap::SoaObjectPool<FrameTag, MAX_FRAMES, FrameMeta> m_frames TA_GUARDED(m_lock){};
    std::array<ustl::Arc<mm::VmObject>, MAX_FRAMES> m_frame_vmos TA_GUARDED(m_lock){};
    ecs_cap::SoaObjectPool<HwTokenTag, MAX_HW_TOKENS, HwTokenMeta> m_hw_tokens TA_GUARDED(m_lock){};
    ecs_cap::SoaObjectPool<TimerTag, MAX_TIMERS, TimerMeta> m_timers TA_GUARDED(m_lock){};
    ecs_cap::SoaObjectPool<SignalTag, MAX_SIGNALS, SignalMeta> m_signals TA_GUARDED(m_lock){};
};
} // namespace ours::event_ring_k

#endif // #ifndef EVENT_RING_K_EVENT_BROKER_HPP
