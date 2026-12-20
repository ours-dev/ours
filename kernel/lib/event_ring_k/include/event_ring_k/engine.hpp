/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef EVENT_RING_K_ENGINE_HPP
#define EVENT_RING_K_ENGINE_HPP 1

#include <ours/event_ring.hpp>
#include <ours/irq/registration.hpp>
#include <ours/irq/types.hpp>
#include <ours/lockdep.hpp>
#include <ours/mm/vm_object.hpp>
#include <ours/object/handle.hpp>
#include <ours/object/vmo_dispatcher.hpp>
#include <ours/rights.hpp>
#include <ours/status.hpp>
#include <ours/sync/event.hpp>
#include <ours/sync/mutex.hpp>
#include <ours/sync/spin_lock.hpp>
#include <ours/types.hpp>

#include <array>
#include <atomic>
#include <expected>

#include <ecs_cap/capability.hpp>
#include <ecs_cap/entity_id.hpp>
#include <ecs_cap/quota_pool.hpp>
#include <ecs_cap/soa_pool.hpp>
#include <event_ring/descriptor.hpp>
#include <event_ring/mapped_ring.hpp>
#include <event_ring/ring_buffer.hpp>
#include <ustl/rc.hpp>

namespace ours::event_ring_k {
/// Kernel-resident ECS capability and shared-page EventRing routing engine.
///
/// Maps each calling domain (`KoId`, cached in O(1) via `ProcessDispatcher::sandbox_token()`)
/// onto an isolated flat `CapTable` and root quota node in a fixed Structure-of-Arrays pool.
/// Each `EventRing` owns a pinned 4 KiB `VmObjectPaged` page accessed directly in ring 0 via
/// the permanent linear `PhysMap` and protected on its completion side by a per-ring leaf
/// IRQ-safe `SpinLock` (`cq_lock`), kernel-authoritative `kernel_cq_tail`, and `sync::Event`.
/// `PrimitiveKind::HwToken` actors attach directly to `ours::irq` (`RegistrationOptions::Oneshot`)
/// and accept `Bind`, `Ack`, `Unbind`, and `Trigger` commands as SQEs via `ring_enter`.
class KernelRingEngine final {
  public:
    static constexpr usize MAX_DOMAINS = 32;
    static constexpr usize MAX_QUOTAS = 128;
    static constexpr usize MAX_RINGS = 32;
    static constexpr usize MAX_FRAMES = 32;
    static constexpr usize MAX_HW_TOKENS = 32;
    static constexpr usize MAX_REPLIES = 128;
    static constexpr usize DOMAIN_CAP_SLOTS = 128;
    static constexpr u32 DOMAIN_QUOTA_LIMIT = 64;
    static constexpr u32 SESSION_QUOTA_LIMIT = 32;
    static constexpr usize RING_CAPACITY = EVENT_RING_CAPACITY;

    using SharedPage = ::event_ring::SharedRingPage<RING_CAPACITY>;

    KernelRingEngine() = default;

    KernelRingEngine(KernelRingEngine const &) = delete;
    auto operator=(KernelRingEngine const &) -> KernelRingEngine & = delete;

    /// Returns the boot-initialized singleton engine.
    [[nodiscard]]
    static auto global() noexcept -> KernelRingEngine &;

    /// Allocates a pinned 4 KiB shared VMO page, initializes its SQ/CQ headers and per-ring
    /// runtime state, registers an EventRing entity under |domain_koid|'s quota, and mints its
    /// root capability token.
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

    /// Allocates a physical `HwToken` actor over |virq| in |domain_koid| that attaches directly to
    /// `ours::irq` (`RegistrationOptions::Oneshot`) upon `HwTokenOp::Bind` and unmasks upon
    /// `HwTokenOp::Ack`.
    [[nodiscard]]
    auto create_physical_hw_token(KoId domain_koid, VIrqNum virq, CapRights rights,
                                  CapToken *out_cap, u64 *token_io = nullptr) -> Status;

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
    /// (`BadHandle > BadType > AccessDenied`).
    [[nodiscard]]
    auto validate_enter_cap(KoId domain_koid, CapToken ring_cap, u64 *token_io = nullptr) -> Status;

    /// Drains up to |max_submit| SQ entries from |ring_cap|, routes capability-checked messages,
    /// `HwToken` SQE commands, in-band capability transfers, and one-shot replies, and reports the
    /// routed count and ready CQ count (blocking when `RingEnterOptions::Wait` is set).
    [[nodiscard]]
    auto enter_ring(KoId domain_koid, CapToken ring_cap, u32 max_submit, RingEnterOptions options,
                    u32 *submitted_out, u32 *cq_ready_out, u64 *token_io = nullptr) -> Status;

    /// Delivers a hardware or synthetic IRQ completion directly onto |ring_cap| in |domain_koid|
    /// and wakes any thread sleeping in `enter_ring(..., RingEnterOptions::Wait)`.
    [[nodiscard]]
    auto post_irq(KoId domain_koid, CapToken ring_cap, u64 irq_vector, u64 timestamp,
                  u64 *token_io = nullptr) -> Status;

    /// Revokes a domain's root quota node and reclaims all capabilities, rings, frames, HwTokens,
    /// and pending replies owned by |domain_koid|.
    auto reclaim_domain(KoId domain_koid, u64 sandbox_token = 0) -> void;

  private:
    struct DomainTag {};
    struct RingTag {};
    struct FrameTag {};
    struct HwTokenTag {};

    using DomainId = ecs_cap::EntityId<DomainTag>;
    using RingId = ecs_cap::EntityId<RingTag>;
    using FrameId = ecs_cap::EntityId<FrameTag>;
    using HwTokenId = ecs_cap::EntityId<HwTokenTag>;
    using DoomList = std::array<ustl::Arc<mm::VmObject>, MAX_RINGS + MAX_FRAMES>;

    struct DomainMeta {
        KoId koid = 0;
        ecs_cap::QuotaId root_quota{};
    };

    struct RingMeta {
        DomainId owner{};
        DomainId receiver{};
        SharedPage *page = nullptr;
    };

    /// Per-ring leaf IRQ-safe completion synchronization and blocking wait runtime (`L3` in the
    /// `m_lock -> L1 -> L2 -> L3` lock hierarchy). Never acquires `m_lock` or `L2`.
    struct RingRuntime {
        mutable lockdep::Lock<sync::SpinLock> cq_lock{
            lockdep::lock_class<struct EventRingCqSpinLock>()};
        u32 live_generation TA_GUARDED(cq_lock) = 0;
        SharedPage *page TA_GUARDED(cq_lock) = nullptr;
        u32 kernel_cq_tail TA_GUARDED(cq_lock) = 0;
        sync::Event wake_event{};
    };

    struct FrameMeta {
        DomainId owner{};
        u64 size_bytes = 0;
    };

    struct HwTokenMeta {
        DomainId owner{};
    };

    /// Address-stable interrupt actor state (`L2` in `m_lock -> L1 -> L2 -> L3`).
    /// `irq::attach`, `irq::unmask`, `irq::finalize_oneshot`, and `irq::detach` are always invoked
    /// with `lock` (`L2`) and `RingRuntime::cq_lock` (`L3`) dropped.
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
        VIrqNum virq TA_GUARDED(lock) = VIrqNum::Invalid;
        RingId bound_ring TA_GUARDED(lock){};
        u64 vector_badge TA_GUARDED(lock) = 0;
        bool in_flight TA_GUARDED(lock) = false;
        bool pending_coalesced TA_GUARDED(lock) = false;
        u64 pending_timestamp TA_GUARDED(lock) = 0;
        bool line_revoked TA_GUARDED(lock) = false;
        irq::Registration registration;
    };

    struct ReplyRoute {
        RingId server_ring{};
        RingId client_reply_ring{};
        u64 client_badge = 0;
        u32 correlation_id = 0;
    };

    struct DelegatedCapCleanup {
        DomainId dst_domain{};
        ecs_cap::CapSlotId installed_slot{};
        ecs_cap::QuotaId minted_quota{};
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

    static auto on_hw_interrupt(VIrqNum id, void *context) -> irq::IrqReturn;
    static auto on_hw_line_revoked(VIrqNum id, void *context) -> void;
    static auto is_hw_oneshot_ready(void *context) -> bool;

    TA_REQUIRES(hw.lock)
    static auto deliver_hw_irq_locked(HwTokenRuntime &hw, u64 timestamp) noexcept -> void;

    auto activate_ring_runtime(RingId ring_id, SharedPage *page) noexcept -> void;
    auto teardown_ring_runtime(u32 ring_index) noexcept -> void;
    auto teardown_hw_token_runtime(u32 hw_index) noexcept -> void;

    [[nodiscard]]
    auto create_hw_token_impl(KoId domain_koid, bool is_virtual, VIrqNum virq, CapRights rights,
                              CapToken *out_cap, u64 *token_io) -> Status;

    [[nodiscard]]
    auto push_cqe_to_ring(RingId ring_id, ::event_ring::CompletionEntry const &cqe) noexcept
        -> Status;

    TA_REQUIRES(m_lock)
    auto find_ring_by_vmo_locked(mm::VmObject const *vmo) const noexcept -> ustl::Option<RingId>;

    TA_REQUIRES(m_lock)
    auto find_domain_locked(KoId domain_koid, u64 *token_io = nullptr) const noexcept
        -> ustl::Option<DomainId>;

    TA_REQUIRES(m_lock)
    auto ensure_domain_locked(KoId domain_koid, u64 *token_io = nullptr) noexcept
        -> std::expected<DomainId, Status>;

    TA_REQUIRES(m_lock)
    auto derive_session_quota_locked(ecs_cap::QuotaId parent) noexcept
        -> std::expected<ecs_cap::QuotaId, Status>;

    TA_REQUIRES(m_lock)
    auto is_live_entity_locked(ecs_cap::Capability const &cap) const noexcept -> bool;

    TA_REQUIRES(m_lock)
    auto prepare_delegated_payload_locked(DomainId sender_domain,
                                          ecs_cap::CapTable<DOMAIN_CAP_SLOTS> &sender_caps,
                                          DomainId dst_domain,
                                          ::event_ring::SubmissionEntry const &sqe,
                                          ::event_ring::CompletionEntry &cqe,
                                          DelegatedCapCleanup &cleanup) noexcept -> bool;

    TA_REQUIRES(m_lock)
    auto rollback_delegated_cap_locked(DelegatedCapCleanup const &cleanup) noexcept -> void;

    TA_REQUIRES(m_lock)
    auto sweep_all_locked(DoomList &doomed, usize &doomed_count) noexcept -> void;

    TA_REQUIRES(m_lock)
    auto drop_replies_for_ring_locked(RingId dead_ring) noexcept -> void;

    TA_REQUIRES(m_lock)
    auto unbind_hw_tokens_for_ring_locked(RingId dead_ring) noexcept -> void;

    TA_REQUIRES(m_lock)
    auto route_hw_token_op_locked(ecs_cap::CapTable<DOMAIN_CAP_SLOTS> &sender_caps,
                                  ecs_cap::Capability const &hw_cap,
                                  ::event_ring::SubmissionEntry const &sqe) noexcept -> bool;

    TA_REQUIRES(m_lock)
    auto route_one_locked(DomainId sender_domain, ecs_cap::QuotaId sender_quota,
                          ecs_cap::CapTable<DOMAIN_CAP_SLOTS> &sender_caps, RingId source_ring,
                          ::event_ring::SubmissionEntry const &sqe) noexcept -> bool;

    std::atomic<u32> m_live_domains{0};
    std::array<RingRuntime, MAX_RINGS> m_ring_runtimes{};
    std::array<HwTokenRuntime, MAX_HW_TOKENS> m_hw_runtimes{};

    mutable lockdep::Lock<sync::Mutex> m_lock{lockdep::lock_class<struct KernelRingEngineLock>()};

    ecs_cap::QuotaLedger<MAX_QUOTAS> m_quotas TA_GUARDED(m_lock){};
    ecs_cap::SoaObjectPool<DomainTag, MAX_DOMAINS, DomainMeta> m_domains TA_GUARDED(m_lock){};
    std::array<ecs_cap::CapTable<DOMAIN_CAP_SLOTS>, MAX_DOMAINS> m_cap_tables TA_GUARDED(m_lock){};

    ecs_cap::SoaObjectPool<RingTag, MAX_RINGS, RingMeta> m_rings TA_GUARDED(m_lock){};
    std::array<ustl::Arc<mm::VmObject>, MAX_RINGS> m_ring_vmos TA_GUARDED(m_lock){};

    ecs_cap::SoaObjectPool<FrameTag, MAX_FRAMES, FrameMeta> m_frames TA_GUARDED(m_lock){};
    std::array<ustl::Arc<mm::VmObject>, MAX_FRAMES> m_frame_vmos TA_GUARDED(m_lock){};

    ecs_cap::SoaObjectPool<HwTokenTag, MAX_HW_TOKENS, HwTokenMeta> m_hw_tokens TA_GUARDED(m_lock){};

    ecs_cap::SoaObjectPool<::event_ring::ReplyTag, MAX_REPLIES, ReplyRoute>
        m_replies TA_GUARDED(m_lock){};
};
} // namespace ours::event_ring_k

#endif // #ifndef EVENT_RING_K_ENGINE_HPP
