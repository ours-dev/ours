/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef EVENT_RING_K_ENGINE_HPP
#define EVENT_RING_K_ENGINE_HPP 1

#include <ours/event_ring.hpp>
#include <ours/lockdep.hpp>
#include <ours/mm/vm_object.hpp>
#include <ours/object/handle.hpp>
#include <ours/object/vmo_dispatcher.hpp>
#include <ours/rights.hpp>
#include <ours/status.hpp>
#include <ours/sync/mutex.hpp>
#include <ours/types.hpp>

#include <array>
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
/// Maps each calling domain (`KoId`) onto an isolated flat `CapTable` and root quota node in a
/// fixed Structure-of-Arrays pool. Each `EventRing` owns a pinned 4 KiB `VmObjectPaged` page
/// accessed directly in ring 0 via the permanent linear `PhysMap` and mapped read-write into
/// ring 3 via `vma_map`.
class KernelRingEngine final {
  public:
    static constexpr usize MAX_DOMAINS = 32;
    static constexpr usize MAX_QUOTAS = 128;
    static constexpr usize MAX_RINGS = 32;
    static constexpr usize MAX_FRAMES = 32;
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

    /// Allocates a pinned 4 KiB shared VMO page, initializes its SQ/CQ headers, registers an
    /// EventRing entity under |domain_koid|'s quota, and mints its root capability token.
    [[nodiscard]]
    auto create_ring(KoId domain_koid, RingCreateOptions options, CapToken *cap_out,
                     object::KernelHandle<object::VmoDispatcher> *vmo_out, Rights *vmo_rights_out,
                     SharedPage **page_out = nullptr) -> Status;

    /// Checks whether |src_cap| in |domain_koid| exists and permits derivation with |rights_mask|
    /// and |badge|, enforcing `BadHandle > AccessDenied > InvArgs` precedence before argument
    /// pointer validation.
    [[nodiscard]]
    auto precheck_attenuate(KoId domain_koid, CapToken src_cap, CapRights rights_mask, u64 badge)
        -> Status;

    /// Derives a narrower capability from |src_cap| inside |domain_koid|, binding a dedicated
    /// child quota node whenever a non-zero sender |badge| is stamped.
    [[nodiscard]]
    auto attenuate_cap(KoId domain_koid, CapToken src_cap, CapRights rights_mask, u64 badge,
                       CapToken *out_cap) -> Status;

    /// Attenuates |src_cap| from |src_domain_koid| (requiring `CapRights::Grant` across distinct
    /// domains) and installs the derived capability into |dst_domain_koid|'s capability table.
    [[nodiscard]]
    auto grant_cap(KoId src_domain_koid, CapToken src_cap, CapRights rights_mask, u64 badge,
                   KoId dst_domain_koid, CapToken *out_dst_cap) -> Status;

    /// Wraps an existing `VmObject` as an ECS `FrameObject` capability in |domain_koid| so
    /// `PayloadMode::FrameSlice` descriptors can transfer read-only zero-copy slices across rings.
    [[nodiscard]]
    auto register_frame_vmo(KoId domain_koid, ustl::Arc<mm::VmObject> vmo, CapRights rights,
                            CapToken *out_cap) -> Status;

    /// Resolves a `FrameObject` capability in |domain_koid| requiring |required| rights and returns
    /// its backing `VmObject` reference and attenuated rights mask.
    [[nodiscard]]
    auto resolve_frame_vmo(KoId domain_koid, CapToken frame_cap, CapRights required,
                           ustl::Arc<mm::VmObject> *vmo_out, CapRights *rights_out = nullptr)
        -> Status;

    /// Revokes |target_cap| in |domain_koid|, sweeping derived session capabilities and one-shot
    /// reply tokens and optionally posting a `BadgeRevoked` completion onto |notify_ring_cap|.
    [[nodiscard]]
    auto revoke_cap(KoId domain_koid, CapToken target_cap, CapToken notify_ring_cap) -> Status;

    /// Verifies that |ring_cap| in |domain_koid| names a live `EventRing` with `CapRights::Receive`
    /// (`BadHandle > BadType > AccessDenied`).
    [[nodiscard]]
    auto validate_enter_cap(KoId domain_koid, CapToken ring_cap) -> Status;

    /// Drains up to |max_submit| SQ entries from |ring_cap|, routes capability-checked messages
    /// and one-shot replies, and reports the routed count and ready CQ count.
    [[nodiscard]]
    auto enter_ring(KoId domain_koid, CapToken ring_cap, u32 max_submit, RingEnterOptions options,
                    u32 *submitted_out, u32 *cq_ready_out) -> Status;

    /// Delivers a hardware or synthetic IRQ completion directly onto |ring_cap| in |domain_koid|.
    [[nodiscard]]
    auto post_irq(KoId domain_koid, CapToken ring_cap, u64 irq_vector, u64 timestamp) -> Status;

    /// Revokes a domain's root quota node and reclaims all capabilities, rings, frames, and
    /// pending replies owned by |domain_koid|.
    auto reclaim_domain(KoId domain_koid) -> void;

  private:
    struct DomainTag {};
    struct RingTag {};
    struct FrameTag {};

    using DomainId = ecs_cap::EntityId<DomainTag>;
    using RingId = ecs_cap::EntityId<RingTag>;
    using FrameId = ecs_cap::EntityId<FrameTag>;
    using DoomList = std::array<ustl::Arc<mm::VmObject>, MAX_RINGS + MAX_FRAMES>;

    struct DomainMeta {
        KoId koid = 0;
        ecs_cap::QuotaId root_quota{};
    };

    struct RingMeta {
        DomainId owner{};
        SharedPage *page = nullptr;
    };

    struct FrameMeta {
        DomainId owner{};
        u64 size_bytes = 0;
    };

    struct ReplyRoute {
        RingId server_ring{};
        RingId client_reply_ring{};
        u64 client_badge = 0;
        u32 correlation_id = 0;
    };

    TA_REQUIRES(m_lock)
    auto find_domain_locked(KoId domain_koid) const noexcept -> ustl::Option<DomainId>;

    TA_REQUIRES(m_lock)
    auto ensure_domain_locked(KoId domain_koid) noexcept -> std::expected<DomainId, Status>;

    TA_REQUIRES(m_lock)
    auto derive_session_quota_locked(ecs_cap::QuotaId parent) noexcept
        -> std::expected<ecs_cap::QuotaId, Status>;

    TA_REQUIRES(m_lock)
    auto sweep_all_locked(DoomList &doomed, usize &doomed_count) noexcept -> void;

    TA_REQUIRES(m_lock)
    auto drop_replies_for_ring_locked(RingId dead_ring) noexcept -> void;

    TA_REQUIRES(m_lock)
    auto route_one_locked(DomainId sender_domain, ecs_cap::QuotaId sender_quota,
                          ecs_cap::CapTable<DOMAIN_CAP_SLOTS> &sender_caps, RingId source_ring,
                          ::event_ring::SubmissionEntry const &sqe) noexcept -> bool;

    mutable lockdep::Lock<sync::Mutex> m_lock{lockdep::lock_class<struct KernelRingEngineLock>()};

    ecs_cap::QuotaLedger<MAX_QUOTAS> m_quotas TA_GUARDED(m_lock){};
    ecs_cap::SoaObjectPool<DomainTag, MAX_DOMAINS, DomainMeta> m_domains TA_GUARDED(m_lock){};
    std::array<ecs_cap::CapTable<DOMAIN_CAP_SLOTS>, MAX_DOMAINS> m_cap_tables TA_GUARDED(m_lock){};

    ecs_cap::SoaObjectPool<RingTag, MAX_RINGS, RingMeta> m_rings TA_GUARDED(m_lock){};
    std::array<ustl::Arc<mm::VmObject>, MAX_RINGS> m_ring_vmos TA_GUARDED(m_lock){};

    ecs_cap::SoaObjectPool<FrameTag, MAX_FRAMES, FrameMeta> m_frames TA_GUARDED(m_lock){};
    std::array<ustl::Arc<mm::VmObject>, MAX_FRAMES> m_frame_vmos TA_GUARDED(m_lock){};

    ecs_cap::SoaObjectPool<::event_ring::ReplyTag, MAX_REPLIES, ReplyRoute>
        m_replies TA_GUARDED(m_lock){};
};
} // namespace ours::event_ring_k

#endif // #ifndef EVENT_RING_K_ENGINE_HPP
