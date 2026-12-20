/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef EVENT_RING_K_ENGINE_HPP
#define EVENT_RING_K_ENGINE_HPP 1

#include <ours/event_ring.hpp>
#include <ours/irq/registration.hpp>
#include <ours/irq/types.hpp>
#include <ours/lockdep.hpp>
#include <ours/mm/vm_object.hpp>
#include <ours/object/dispatcher.hpp>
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
#include <user_copy/user_copy.hpp>
#include <ustl/box.hpp>
#include <ustl/option.hpp>
#include <ustl/rc.hpp>

namespace ours::event_ring_k {
/// First-principles kernel-resident ECS capability, logical Endpoint, entangled Session stream,
/// and shared-memory EventRing routing engine.
///
/// Architectural invariants:
/// 1. **Lock-Free Per-Domain Capability Space**: Each active domain (`KoId`, cached in O(1) on
///    `ProcessDispatcher::sandbox_token()`) owns a lazily allocated, generation-recycled
///    `DomainCapSpace` containing a wait-free generational SeqLock `CapTable`. Hot `enter_ring`
///    submissions and `Session` operations resolve capabilities with **zero global `m_lock`
///    acquisitions**.
/// 2. **Decoupled Logical Endpoints & Entangled Session Streams**: `PrimitiveKind::Endpoint`
///    separates stable badged service routing identity from physical SPSC `EventRing` buffers
///    (`16..256` entries, `1..8` attached worker rings), while `PrimitiveKind::Session` provides
///    pre-bind FIFO queuing, mixed capability + non-IPC `Uandle` envelopes, epitaph retention
///    after peer close, and zero-allocation Oneshot `EventRing` delivery (`SessionReady`).
/// 3. **Exact Reserved-Credit Lossless Flow Control**: Every armed asynchronous Oneshot kernel
///    source (`HwToken`, `TimerToken`, `SignalToken`, `Session`) pre-reserves one completion
///    credit on its bound `EventRing` (`unreserved_free = total_free - reserved_async_slots`),
///    guaranteeing zero dropped hardware interrupts, timers, lifecycle signals, or session events
///    under 100% RPC saturation.
/// 4. **Unified Deadlines, HandleTransfer, and Chained Transactions**: `enter_ring` enforces
///    monotonic `Instant` deadlines across send backpressure and completion waits, while
///    `SQE_FLAG_CHAIN` executes multi-capability and non-IPC `HandleTransfer` delegations as
///    all-or-nothing transactions.
class KernelRingEngine final {
  public:
    static constexpr usize MAX_DOMAINS = 64;
    static constexpr usize MAX_QUOTAS = 1024;
    static constexpr usize MAX_RINGS = 64;
    static constexpr usize MAX_ENDPOINTS = 128;
    static constexpr usize MAX_ENDPOINT_WORKERS = 8;
    static constexpr usize MAX_FRAMES = 128;
    static constexpr usize MAX_HW_TOKENS = 64;
    static constexpr usize MAX_TIMERS = 64;
    static constexpr usize MAX_SIGNALS = 128;
    static constexpr usize MAX_SESSIONS = 1024;
    static constexpr u32 MAX_SESSION_MESSAGES = 128;
    static constexpr usize LOCAL_REPLIES_PER_RING = 64;
    static constexpr usize DOMAIN_CAP_SLOTS = 1024;
    static constexpr u32 DOMAIN_QUOTA_LIMIT = 1024;
    static constexpr u32 SESSION_QUOTA_LIMIT = 128;
    static constexpr usize RING_CAPACITY = EVENT_RING_CAPACITY;

    using SharedPage = ::event_ring::SharedRingPage<RING_CAPACITY>;

    KernelRingEngine() = default;

    KernelRingEngine(KernelRingEngine const &) = delete;
    auto operator=(KernelRingEngine const &) -> KernelRingEngine & = delete;

    /// Returns the boot-initialized singleton engine.
    [[nodiscard]]
    static auto global() noexcept -> KernelRingEngine &;

    /// Allocates a logical `Endpoint` entity under |domain_koid|'s quota and mints its root
    /// `Send|Receive|Mint|Grant|Manage` capability token.
    [[nodiscard]]
    auto create_endpoint(KoId domain_koid, EndpointCreateOptions options, CapToken *cap_out,
                         u64 *token_io = nullptr) -> Status;

    /// Allocates a pinned physically contiguous shared VMO (`16..256` entries selected by
    /// |options|), initializes its SQ/CQ headers and per-ring runtime state, registers an
    /// `EventRing` entity under |domain_koid|'s quota, and mints its root capability token.
    [[nodiscard]]
    auto create_ring(KoId domain_koid, RingCreateOptions options, CapToken *cap_out,
                     object::KernelHandle<object::VmoDispatcher> *vmo_out, Rights *vmo_rights_out,
                     SharedPage **page_out = nullptr, u64 *token_io = nullptr) -> Status;

    /// Checks whether |vmo| with |handle_rights| may be imported with |rights_mask| (`AccessDenied`
    /// ahead of `InvArgs`).
    [[nodiscard]]
    auto precheck_import_vmo(ustl::Arc<mm::VmObject> const &vmo, Rights handle_rights,
                             CapRights rights_mask) -> Status;

    /// Imports |vmo| into |domain_koid| either as an `EventRing` capability (when |vmo| backs a
    /// live pinned EventRing, capped to `Receive|Send|Mint|Grant`) or as a `FrameObject`
    /// capability bounded by |handle_rights|.
    [[nodiscard]]
    auto import_vmo(KoId domain_koid, ustl::Arc<mm::VmObject> vmo, Rights handle_rights,
                    CapRights rights_mask, CapToken *out_cap, u64 *token_io = nullptr) -> Status;

    /// Allocates a virtual `HwToken` actor in |domain_koid| controlled via SQEs (`Bind`, `Ack`,
    /// `Unbind`, `Trigger`).
    [[nodiscard]]
    auto create_virtual_hw_token(KoId domain_koid, CapRights rights, CapToken *out_cap,
                                 u64 *token_io = nullptr) -> Status;

    /// Allocates a physical `HwToken` actor over |virq| in |domain_koid|, claiming exclusive
    /// masked ownership of |virq| immediately via `ours::irq::attach` (`Status::AlreadyBound` on
    /// conflict), unmasking on `HwTokenOp::Bind`, re-arming on `HwTokenOp::Ack`, and detaching on
    /// capability revocation or domain teardown.
    [[nodiscard]]
    auto create_physical_hw_token(KoId domain_koid, VIrqNum virq, CapRights rights,
                                  CapToken *out_cap, u64 *token_io = nullptr, u32 mode_options = 0)
        -> Status;

    /// Allocates a monotonic `TimerToken` actor in |domain_koid| armed and cancelled via
    /// `TimerOp::{ArmAbsolute, Cancel}` SQEs.
    [[nodiscard]]
    auto create_timer_token(KoId domain_koid, CapRights rights, CapToken *out_cap,
                            u64 *token_io = nullptr) -> Status;

    /// Allocates a oneshot `SignalToken` actor watching |watched| (such as a child
    /// `ProcessDispatcher` for `Signals::Terminated`) via `object::SignalObserver` upon
    /// `SignalOp::Bind`.
    [[nodiscard]]
    auto create_signal_token(KoId domain_koid, ustl::Arc<object::Dispatcher> watched,
                             Signals default_signals, CapRights rights, CapToken *out_cap,
                             u64 *token_io = nullptr) -> Status;

    /// Allocates an entangled bidirectional `Session` stream pair inside |domain_koid| and writes
    /// their `0b01` capability `Uandle`s to |out0| and |out1|.
    [[nodiscard]]
    auto create_session(KoId domain_koid, SessionCreateOptions options, ours::Uandle *out0,
                        ours::Uandle *out1, u64 *token_io = nullptr) -> Status;

    /// Creates a kernel-to-user bootstrap `Session`, queues one message carrying |bytes| and
    /// |handles| (`handles[0..num_handles)` moved in), closes the kernel writer half, installs the
    /// reader half into |target_koid|'s `DomainCapSpace`, and returns its `0b01` `Uandle` in
    /// |target_session_out|.
    [[nodiscard]]
    auto create_kernel_bootstrap_session(KoId target_koid,
                                         ustl::Arc<object::HandleTable> target_table,
                                         void const *bytes, u32 num_bytes,
                                         ustl::Box<object::Handle> *handles, u32 num_handles,
                                         ours::Uandle *target_session_out) -> Status;

    /// Validates that |session| names a live `PrimitiveKind::Session` capability in |domain_koid|
    /// granting |required| (`BadHandle > BadType > AccessDenied`).
    [[nodiscard]]
    auto validate_session_cap(KoId domain_koid, ours::Uandle session, CapRights required,
                              u64 *token_io = nullptr) -> Status;

    /// Enqueues a framed user message and mixed `0b01` capability / `0b11` non-IPC handle array
    /// onto the peer half of |session|, consuming all user handles on any post-copy error.
    [[nodiscard]]
    auto write_session_user(object::ProcessDispatcher &caller, ours::Uandle session,
                            SessionWriteOptions options, user_copy::UserInPtr<u8 const> bytes,
                            u32 num_bytes, user_copy::UserInPtr<ours::Uandle const> handles,
                            u32 num_handles) -> Status;

    /// Dequeues the front message from |session| into user memory, optionally blocking up to
    /// |deadline| when `SessionReadOptions::Wait` is set.
    [[nodiscard]]
    auto read_session_user(object::ProcessDispatcher &caller, ours::Uandle session,
                           SessionReadOptions options, Instant deadline,
                           user_copy::UserOutPtr<u8> bytes,
                           user_copy::UserOutPtr<ours::Uandle> handles, u32 max_bytes,
                           u32 max_handles, u32 *actual_bytes, u32 *actual_handles) -> Status;

    /// Fuses `write_session_user` + reply wait + `read_session_user` into one system call,
    /// draining any queued reply or epitaph even if the peer already closed.
    [[nodiscard]]
    auto call_session_user(object::ProcessDispatcher &caller, ours::Uandle session,
                           SessionCallOptions options, Instant deadline,
                           SessionCallArgs const &args, u32 *actual_bytes, u32 *actual_handles)
        -> Status;

    /// Polls or blocks up to |deadline| for |signals| (`Readable`, `Writable`, `PeerClosed`) on a
    /// `Session` capability token (`object_wait_one` integration).
    [[nodiscard]]
    auto wait_session_one(KoId domain_koid, CapToken session_cap, Signals signals, Instant deadline,
                          Signals *observed_out, u64 *token_io = nullptr) -> Status;

    /// Atomically removes |cap_tok| from |domain_koid|'s `CapTable` for cross-process transfer
    /// (such as `process_start`), recording whether it held `CapRights::Grant` in |out_had_grant|
    /// without closing the underlying entity yet.
    [[nodiscard]]
    auto extract_cap_for_transfer(KoId domain_koid, CapToken cap_tok, ecs_cap::Capability *out_cap,
                                  bool *out_had_grant, u64 *token_io = nullptr) -> Status;

    /// Installs a previously extracted capability into |dst_domain_koid|'s `DomainCapSpace` (binding
    /// `Session` capabilities to |dst_domain_koid|'s root quota so sender teardown cannot revoke
    /// the recipient's live endpoint).
    [[nodiscard]]
    auto install_extracted_cap(KoId dst_domain_koid, ustl::Arc<object::HandleTable> dst_table,
                               ecs_cap::Capability const &cap, CapToken *out_cap,
                               u64 *dst_token_io = nullptr) -> Status;

    /// Releases an extracted capability whose transfer failed prior to installation.
    auto release_extracted_cap(ecs_cap::Capability const &cap) noexcept -> void;

    /// Checks whether |src_cap| in |domain_koid| exists and permits derivation with |rights_mask|
    /// and |badge|, enforcing `BadHandle > AccessDenied > InvArgs` precedence before argument
    /// pointer validation.
    [[nodiscard]]
    auto precheck_attenuate(KoId domain_koid, CapToken src_cap, CapRights rights_mask, u64 badge,
                            u64 *token_io = nullptr) -> Status;

    /// Derives a narrower capability from |src_cap| inside |domain_koid|, binding a dedicated
    /// child quota node whenever a non-zero sender |badge| is stamped.
    [[nodiscard]]
    auto attenuate_cap(KoId domain_koid, CapToken src_cap, CapRights rights_mask, u64 badge,
                       CapToken *out_cap, u64 *token_io = nullptr) -> Status;

    /// Attenuates |src_cap| from |src_domain_koid| (requiring `CapRights::Grant` across distinct
    /// domains) and installs the derived capability into |dst_domain_koid|'s capability table.
    [[nodiscard]]
    auto grant_cap(KoId src_domain_koid, CapToken src_cap, CapRights rights_mask, u64 badge,
                   KoId dst_domain_koid, CapToken *out_dst_cap, u64 *src_token_io = nullptr,
                   u64 *dst_token_io = nullptr) -> Status;

    /// Wraps an existing `VmObject` as an ECS `FrameObject` capability in |domain_koid|.
    [[nodiscard]]
    auto register_frame_vmo(KoId domain_koid, ustl::Arc<mm::VmObject> vmo, CapRights rights,
                            CapToken *out_cap, u64 *token_io = nullptr) -> Status;

    /// Resolves a `FrameObject` capability in |domain_koid| requiring |required| rights and returns
    /// its backing `VmObject` reference and attenuated rights mask.
    [[nodiscard]]
    auto resolve_frame_vmo(KoId domain_koid, CapToken frame_cap, CapRights required,
                           ustl::Arc<mm::VmObject> *vmo_out, CapRights *rights_out = nullptr,
                           u64 *token_io = nullptr) -> Status;

    /// Revokes |target_cap| in |domain_koid|, sweeping derived session capabilities and one-shot
    /// reply tokens and optionally posting a `BadgeRevoked` completion onto |notify_ring_cap|.
    [[nodiscard]]
    auto revoke_cap(KoId domain_koid, CapToken target_cap, CapToken notify_ring_cap,
                    u64 *token_io = nullptr) -> Status;

    /// Verifies that |ring_cap| in |domain_koid| names a live `EventRing` with `CapRights::Receive`
    /// (`BadHandle > BadType > AccessDenied`) without acquiring the global engine mutex.
    [[nodiscard]]
    auto validate_enter_cap(KoId domain_koid, CapToken ring_cap, u64 *token_io = nullptr) -> Status;

    /// Commits up to |max_submit| SQ entries from |ring_cap| without acquiring the global engine
    /// mutex on hot paths, honoring in-place backpressure (`RingEnterOptions::WaitSend`), atomic
    /// `SQE_FLAG_CHAIN` transactions, and monotonic `deadline` timeouts (`RingEnterOptions::Wait`).
    [[nodiscard]]
    auto enter_ring(KoId domain_koid, CapToken ring_cap, u32 max_submit, RingEnterOptions options,
                    Instant deadline, u32 *submitted_out, u32 *cq_ready_out,
                    u64 *token_io = nullptr) -> Status;

    /// Convenience overload waiting without a deadline (`INSTANT_INFINITE`).
    [[nodiscard]]
    FORCE_INLINE
    auto enter_ring(KoId const domain_koid, CapToken const ring_cap, u32 const max_submit,
                    RingEnterOptions const options, u32 *const submitted_out,
                    u32 *const cq_ready_out, u64 *const token_io = nullptr) -> Status {
        return enter_ring(domain_koid, ring_cap, max_submit, options, INSTANT_INFINITE,
                          submitted_out, cq_ready_out, token_io);
    }

    /// Delivers a hardware or synthetic IRQ completion directly onto |ring_cap| in |domain_koid|
    /// and wakes any thread sleeping in `enter_ring(..., RingEnterOptions::Wait)`.
    [[nodiscard]]
    auto post_irq(KoId domain_koid, CapToken ring_cap, u64 irq_vector, u64 timestamp,
                  u64 *token_io = nullptr) -> Status;

    /// Revokes a domain's root quota node and reclaims all capabilities, Sessions (propagating
    /// `PeerClosed`), rings, endpoints, frames, HwTokens, TimerTokens, SignalTokens, and pending
    /// replies owned by |domain_koid|.
    auto reclaim_domain(KoId domain_koid, u64 sandbox_token = 0) -> void;

  private:
    struct DomainTag {};
    struct RingTag {};
    struct EndpointTag {};
    struct FrameTag {};
    struct HwTokenTag {};
    struct TimerTag {};
    struct SignalTag {};

    using DomainId = ecs_cap::EntityId<DomainTag>;
    using RingId = ecs_cap::EntityId<RingTag>;
    using EndpointId = ecs_cap::EntityId<EndpointTag>;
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

    struct RingMeta {
        DomainId owner{};
        void *base = nullptr;
        u32 capacity = 0;
    };

    struct EndpointMeta {
        DomainId owner{};
    };

    struct FrameMeta {
        DomainId owner{};
        u64 size_bytes = 0;
    };

    struct HwTokenMeta {
        DomainId owner{};
    };

    struct TimerMeta {
        DomainId owner{};
    };

    struct SignalMeta {
        DomainId owner{};
    };

    struct LocalReplyEntry {
        RingId client_reply_ring{};
        ecs_cap::QuotaId quota{};
        u32 correlation_id = 0;
    };

    struct SessionItem {
        bool is_cap = false;
        std::array<u64, 4> cap_words{};
        ustl::Box<object::Handle> handle{};

        [[nodiscard]]
        auto cap() const noexcept -> ecs_cap::Capability {
            return std::bit_cast<ecs_cap::Capability>(cap_words);
        }

        auto set_cap(ecs_cap::Capability const &c) noexcept -> void {
            cap_words = std::bit_cast<std::array<u64, 4>>(c);
        }
    };
    static_assert(alignof(SessionItem) <= 8);

    struct SessionEnvelope {
        static constexpr usize INLINE_BYTES = 64;

        SessionEnvelope *next = nullptr;
        u32 num_bytes = 0;
        u32 num_items = 0;
        u8 *heap_bytes = nullptr;
        SessionItem *items = nullptr;
        std::array<u8, INLINE_BYTES> inline_bytes{};

        SessionEnvelope() = default;
        ~SessionEnvelope();

        SessionEnvelope(SessionEnvelope const &) = delete;
        auto operator=(SessionEnvelope const &) -> SessionEnvelope & = delete;

        [[nodiscard]]
        auto data() noexcept -> u8 * {
            return heap_bytes != nullptr ? heap_bytes : inline_bytes.data();
        }

        [[nodiscard]]
        auto data() const noexcept -> u8 const * {
            return heap_bytes != nullptr ? heap_bytes : inline_bytes.data();
        }
    };

    struct SessionHalf {
        bool open = false;
        bool credit_reserved = false;
        bool armed = false;
        u32 queued_count = 0;
        u32 sync_waiters = 0;
        SessionEnvelope *head = nullptr;
        SessionEnvelope *tail = nullptr;
        RingId bound_ring{};
        u64 session_badge = 0;
        Signals watched_signals = Signals::None;
        sync::Event read_wake_event{};
    };

    struct alignas(64) SessionPair {
        mutable lockdep::Lock<sync::SpinLock> lock{
            lockdep::lock_class<struct EventRingSessionSpinLock>()};
        u32 live_generation TA_GUARDED(lock) = 0;
        std::array<SessionHalf, 2> halves{};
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
        u32 reserved_async_slots TA_GUARDED(cq_lock) = 0;
        u32 cq_waiters TA_GUARDED(cq_lock) = 0;
        u64 reply_used_mask TA_GUARDED(cq_lock) = 0;
        std::array<u32, LOCAL_REPLIES_PER_RING> reply_gens TA_GUARDED(cq_lock){};
        std::array<LocalReplyEntry, LOCAL_REPLIES_PER_RING> reply_entries TA_GUARDED(cq_lock){};

        sync::Event wake_event{};
        sync::Event space_wake_event{};
    };

    /// Lock-free logical Endpoint routing state supporting 1..8 attached worker EventRings.
    struct alignas(64) EndpointRuntime {
        std::atomic<u32> live_generation{0};
        std::atomic<u32> worker_count{0};
        std::atomic<u32> rr_cursor{0};
        std::array<std::atomic<u64>, MAX_ENDPOINT_WORKERS> packed_workers{};
    };

    /// Address-stable interrupt actor state (`L2` in `m_lock -> L1 -> L2 -> L3`).
    struct HwTokenRuntime {
        HwTokenRuntime() noexcept
            : registration(
                  irq::Registration::Callbacks{
                      .handle = &KernelRingEngine::on_hw_interrupt,
                      .revoke = &KernelRingEngine::on_hw_line_revoked,
                      .ready = &KernelRingEngine::is_hw_oneshot_ready,
                  },
                  this, irq::RegistrationOptions::Oneshot) {}

        HwTokenRuntime(HwTokenRuntime const &) = delete;
        auto operator=(HwTokenRuntime const &) -> HwTokenRuntime & = delete;

        mutable lockdep::Lock<sync::SpinLock> lock{
            lockdep::lock_class<struct EventRingHwTokenSpinLock>()};
        KernelRingEngine *engine = nullptr;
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
        KernelRingEngine *engine = nullptr;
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
        KernelRingEngine *engine = nullptr;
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
        DomainId dst_domain{};
        ecs_cap::CapSlotId installed_slot{};
        ecs_cap::QuotaId minted_quota{};
        ustl::Arc<object::HandleTable> src_table{};
        ustl::Arc<object::HandleTable> dst_table{};
        u8 handle_count = 0;
        bool was_move = false;
        std::array<ours::Uandle, ::event_ring::HANDLE_XFER_MAX> dst_handles{};
    };

    enum class RouteOutcome : u8 {
        Delivered = 0,
        Rejected = 1,
        Backpressured = 2,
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
    static constexpr auto pack_reply_index(u32 const ring_index, u32 const slot_index) noexcept
        -> u32 {
        return (ring_index << 8u) | (slot_index & 0xFFu);
    }

    [[nodiscard]]
    static constexpr auto pack_session_entity(u32 const pair_index, u32 const side) noexcept
        -> u32 {
        return (pair_index << 1u) | (side & 1u);
    }

    [[nodiscard]]
    static constexpr auto session_pair_index(u32 const entity_index) noexcept -> u32 {
        return entity_index >> 1u;
    }

    [[nodiscard]]
    static constexpr auto session_side_index(u32 const entity_index) noexcept -> u32 {
        return entity_index & 1u;
    }

    static auto on_hw_interrupt(VIrqNum id, void *context) -> irq::IrqReturn;
    static auto on_hw_line_revoked(VIrqNum id, void *context) -> void;
    static auto is_hw_oneshot_ready(void *context) -> bool;
    static auto on_timer_expired(TimerRuntime *rt, time::Timer *timer)
        -> time::Timer::HandlerResult;

    TA_REQUIRES(hw.lock)
    static auto deliver_hw_irq_locked(HwTokenRuntime &hw, u64 timestamp) noexcept -> void;

    auto deliver_signal_event(SignalRuntime &sig, Signals signals, bool canceled) noexcept -> void;

    [[nodiscard]]
    auto allocate_session_pair(u32 *pair_index_out, u32 *gen_out) noexcept -> bool;
    auto free_session_pair(u32 pair_index) noexcept -> void;
    auto close_session_half_collect(u32 entity_index, u32 entity_generation,
                                    SessionEnvelope **doomed_list_io) noexcept -> void;
    auto close_session_half(u32 entity_index, u32 entity_generation) noexcept -> void;
    auto dispose_session_envelopes(SessionEnvelope *head) noexcept -> void;

    [[nodiscard]]
    auto enqueue_session_envelope(u32 sender_entity_index, u32 entity_generation,
                                  SessionEnvelope *env) noexcept -> Status;

    [[nodiscard]]
    auto resolve_domain_fast(KoId domain_koid, u64 *token_io,
                             DomainId *id_out = nullptr) const noexcept -> DomainCapSpace *;

    [[nodiscard]]
    auto resolve_domain_by_id_fast(DomainId id) const noexcept -> DomainCapSpace *;

    auto activate_ring_runtime(RingId ring_id, DomainId owner, void *base, u32 capacity) noexcept
        -> void;
    auto teardown_ring_runtime(u32 ring_index) noexcept -> void;
    auto teardown_endpoint_runtime(u32 ep_index) noexcept -> void;
    auto teardown_hw_token_runtime(u32 hw_index) noexcept -> void;
    auto teardown_timer_runtime(u32 timer_index) noexcept -> void;
    auto teardown_signal_runtime(u32 signal_index, DoomedObjects &doomed) noexcept -> void;

    [[nodiscard]]
    auto reserve_async_slot(RingId ring_id) noexcept -> bool;
    auto release_async_slot(RingId ring_id) noexcept -> void;

    [[nodiscard]]
    auto push_cqe_to_ring(RingId ring_id, ::event_ring::CompletionEntry const &cqe,
                          bool use_reserved_async = false,
                          bool consume_reserved_async = false) noexcept -> Status;

    [[nodiscard]]
    auto ring_unreserved_free(RingId ring_id) const noexcept -> u32;

    [[nodiscard]]
    auto select_endpoint_worker_fast(EndpointId ep_id, u64 badge, RingId *wait_ring_out) noexcept
        -> std::expected<RingId, RouteOutcome>;

    [[nodiscard]]
    auto create_hw_token_impl(KoId domain_koid, bool is_virtual, VIrqNum virq, CapRights rights,
                              CapToken *out_cap, u64 *token_io, u32 mode_options = 0) -> Status;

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
    auto route_session_op(DomainCapSpace &sender_space, ecs_cap::Capability const &sess_cap,
                          ::event_ring::SubmissionEntry const &sqe) noexcept -> bool;

    [[nodiscard]]
    auto route_endpoint_op(DomainCapSpace &sender_space, ecs_cap::Capability const &ep_cap,
                           ::event_ring::SubmissionEntry const &sqe) noexcept -> bool;

    [[nodiscard]]
    auto commit_fast_inline_run(DomainCapSpace &sender_space, ecs_cap::QuotaId sender_quota,
                                RingId source_ring,
                                std::span<::event_ring::SubmissionEntry const> sqes,
                                u32 *committed_out, RingId *blocked_ring_out) noexcept
        -> RouteOutcome;

    [[nodiscard]]
    auto commit_chain_transaction(DomainId sender_domain, DomainCapSpace &sender_space,
                                  ecs_cap::QuotaId sender_quota, RingId source_ring,
                                  std::span<::event_ring::SubmissionEntry const> chain,
                                  RingId *blocked_ring_out) noexcept -> RouteOutcome;

    [[nodiscard]]
    auto prepare_handle_transfer(DomainId sender_domain, DomainId dst_domain,
                                 ::event_ring::SubmissionEntry const &sqe,
                                 ::event_ring::CompletionEntry &cqe,
                                 DelegatedCapCleanup &cleanup) noexcept -> bool;

    static auto rollback_handle_transfer(DelegatedCapCleanup const &cleanup) noexcept -> void;

    TA_REQUIRES(m_lock)
    auto detach_ring_from_endpoints_locked(RingId dead_ring) noexcept -> void;

    TA_REQUIRES(m_lock)
    auto unbind_actors_for_ring_locked(RingId dead_ring) noexcept -> void;

    TA_REQUIRES(m_lock)
    auto drop_replies_for_ring_locked(RingId dead_ring) noexcept -> void;

    TA_REQUIRES(m_lock)
    auto find_ring_by_vmo_locked(mm::VmObject const *vmo) const noexcept -> ustl::Option<RingId>;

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
    auto prepare_delegated_payload_locked(DomainId sender_domain, DomainCapSpace &sender_space,
                                          DomainId dst_domain,
                                          ::event_ring::SubmissionEntry const &sqe,
                                          ::event_ring::CompletionEntry &cqe,
                                          DelegatedCapCleanup &cleanup) noexcept -> bool;

    TA_REQUIRES(m_lock)
    auto rollback_delegated_cap_locked(DelegatedCapCleanup const &cleanup) noexcept -> void;

    TA_REQUIRES(m_lock)
    auto sweep_all_locked(DoomedObjects &doomed) noexcept -> void;

    struct SweepScratch {
        std::array<u32, MAX_HW_TOKENS> hw{};
        std::array<u32, MAX_TIMERS> tm{};
        std::array<u32, MAX_SIGNALS> sig{};
        std::array<u32, MAX_ENDPOINTS> ep{};
        std::array<u32, MAX_RINGS> rings{};
        std::array<u32, MAX_FRAMES> frames{};
        std::array<DomainId, MAX_DOMAINS> doms{};
    };

    std::atomic<u32> m_live_domains{0};
    std::array<std::atomic<DomainCapSpace *>, MAX_DOMAINS> m_domain_spaces{};
    std::array<RingRuntime, MAX_RINGS> m_ring_runtimes{};
    std::array<EndpointRuntime, MAX_ENDPOINTS> m_endpoint_runtimes{};
    std::array<HwTokenRuntime, MAX_HW_TOKENS> m_hw_runtimes{};
    std::array<TimerRuntime, MAX_TIMERS> m_timer_runtimes{};
    std::array<SignalRuntime, MAX_SIGNALS> m_signal_runtimes{};
    std::array<SessionPair, MAX_SESSIONS> m_sessions{};

    mutable lockdep::Lock<sync::SpinLock> m_session_pool_lock{
        lockdep::lock_class<struct EventRingSessionPoolSpinLock>()};
    u32 m_session_bump TA_GUARDED(m_session_pool_lock) = 0;
    u32 m_session_free_top TA_GUARDED(m_session_pool_lock) = 0;
    std::array<u32, MAX_SESSIONS> m_session_free_stack TA_GUARDED(m_session_pool_lock){};

    mutable lockdep::Lock<sync::Mutex> m_lock{lockdep::lock_class<struct KernelRingEngineLock>()};

    // Used exclusively inside sweep_all_locked (under m_lock) so kernel stacks remain small.
    SweepScratch m_sweep_scratch{};
    // Note: QuotaLedger::is_active() is atomic and safe for lock-free hot-path liveness checks;
    // quota mutations (create_root, derive, revoke, reclaim) serialize under m_lock.
    ecs_cap::QuotaLedger<MAX_QUOTAS> m_quotas{};
    ecs_cap::SoaObjectPool<DomainTag, MAX_DOMAINS, DomainMeta> m_domains TA_GUARDED(m_lock){};
    ecs_cap::SoaObjectPool<RingTag, MAX_RINGS, RingMeta> m_rings TA_GUARDED(m_lock){};
    std::array<ustl::Arc<mm::VmObject>, MAX_RINGS> m_ring_vmos TA_GUARDED(m_lock){};
    ecs_cap::SoaObjectPool<EndpointTag, MAX_ENDPOINTS, EndpointMeta>
        m_endpoints TA_GUARDED(m_lock){};
    ecs_cap::SoaObjectPool<FrameTag, MAX_FRAMES, FrameMeta> m_frames TA_GUARDED(m_lock){};
    std::array<ustl::Arc<mm::VmObject>, MAX_FRAMES> m_frame_vmos TA_GUARDED(m_lock){};
    ecs_cap::SoaObjectPool<HwTokenTag, MAX_HW_TOKENS, HwTokenMeta> m_hw_tokens TA_GUARDED(m_lock){};
    ecs_cap::SoaObjectPool<TimerTag, MAX_TIMERS, TimerMeta> m_timers TA_GUARDED(m_lock){};
    ecs_cap::SoaObjectPool<SignalTag, MAX_SIGNALS, SignalMeta> m_signals TA_GUARDED(m_lock){};
};
} // namespace ours::event_ring_k

#endif // #ifndef EVENT_RING_K_ENGINE_HPP
