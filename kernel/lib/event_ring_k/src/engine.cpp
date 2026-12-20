/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#include <ours/mm/physmap.hpp>

#include <utility>

#include <cstring>

#include <event_ring_k/engine.hpp>
#include <gktl/init_hook.hpp>
#include <ustl/lazy_init.hpp>

namespace ours::event_ring_k {
namespace {
    constexpr u32 VALID_CAP_RIGHTS_MASK =
        std::to_underlying(CapRights::Read) | std::to_underlying(CapRights::Write) |
        std::to_underlying(CapRights::Execute) | std::to_underlying(CapRights::Send) |
        std::to_underlying(CapRights::Receive) | std::to_underlying(CapRights::Grant) |
        std::to_underlying(CapRights::Mint) | std::to_underlying(CapRights::Manage);

    [[nodiscard]]
    constexpr auto has_unknown_rights_bits(CapRights const rights) noexcept -> bool {
        return (std::to_underlying(rights) & ~VALID_CAP_RIGHTS_MASK) != 0u;
    }

    [[nodiscard]]
    constexpr auto to_ecs_rights(CapRights const rights) noexcept -> ecs_cap::Rights {
        return static_cast<ecs_cap::Rights>(
            static_cast<u16>(std::to_underlying(rights) & VALID_CAP_RIGHTS_MASK));
    }

    [[nodiscard]]
    constexpr auto to_public_rights(ecs_cap::Rights const rights) noexcept -> CapRights {
        return static_cast<CapRights>(static_cast<u32>(std::to_underlying(rights)));
    }

    [[nodiscard]]
    constexpr auto to_status(ecs_cap::Err const err) noexcept -> Status {
        switch (err) {
            case ecs_cap::Err::InvalidId:
            case ecs_cap::Err::InvalidCap:
            case ecs_cap::Err::Revoked:
                return Status::BadHandle;
            case ecs_cap::Err::AccessDenied:
                return Status::AccessDenied;
            case ecs_cap::Err::QuotaExhausted:
            case ecs_cap::Err::PoolFull:
                return Status::NoResource;
        }
        return Status::InternalError;
    }

    ustl::LazyInit<KernelRingEngine> GLOBAL_ENGINE;

    auto init_event_ring_engine() -> void {
        GLOBAL_ENGINE.init();
    }
} // namespace

GKTL_INIT_HOOK(EVENT_RING_ENGINE, init_event_ring_engine, gktl::InitLevel::Threading);

auto KernelRingEngine::global() noexcept -> KernelRingEngine & {
    return *GLOBAL_ENGINE;
}

auto KernelRingEngine::create_ring(KoId const domain_koid, RingCreateOptions const options,
                                   CapToken *const cap_out,
                                   object::KernelHandle<object::VmoDispatcher> *const vmo_out,
                                   Rights *const vmo_rights_out, SharedPage **const page_out)
    -> Status {
    if (options != RingCreateOptions::None || domain_koid == 0 || cap_out == nullptr ||
        vmo_out == nullptr || vmo_rights_out == nullptr) {
        return Status::InvArgs;
    }

    object::KernelHandle<object::VmoDispatcher> vmo_disp;
    Rights vmo_rights = Rights::None;
    if (auto const st =
            object::VmoDispatcher::create_paged(EVENT_RING_VMO_BYTES, vmo_disp, vmo_rights);
        st != Status::Ok) {
        return st;
    }

    PhysAddr phys{};
    auto backing_vmo = vmo_disp.dispatcher()->vmo();
    if (auto const st = backing_vmo->lookup_contiguous(0, EVENT_RING_VMO_BYTES, &phys);
        st != Status::Ok) {
        return st;
    }
    if (!mm::PhysMap::is_valid_phys_addr(phys) ||
        !mm::PhysMap::is_valid_phys_addr(phys + (EVENT_RING_VMO_BYTES - 1))) {
        return Status::InternalError;
    }
    auto *const shared_page = mm::PhysMap::phys_to_virt<SharedPage>(phys);
    if (shared_page == nullptr) {
        return Status::InternalError;
    }
    shared_page->reset();

    ustl::Arc<mm::VmObject> doomed_vmo;
    {
        Guard guard{m_lock};
        auto const domain_id = ensure_domain_locked(domain_koid);
        if (!domain_id.has_value()) {
            return domain_id.error();
        }
        auto const domain_meta = m_domains.column<DomainMeta>(*domain_id);
        if (!domain_meta.has_value()) {
            return Status::InternalError;
        }
        auto const quota = (*domain_meta)->root_quota;

        auto const ring_id =
            m_rings.allocate(m_quotas, quota, RingMeta{.owner = *domain_id, .page = shared_page});
        if (!ring_id.has_value()) {
            return to_status(ring_id.error());
        }
        m_ring_vmos[ring_id->index] = backing_vmo;

        constexpr auto ROOT_RING_RIGHTS = ecs_cap::Rights::Receive | ecs_cap::Rights::Send |
                                          ecs_cap::Rights::Mint | ecs_cap::Rights::Grant |
                                          ecs_cap::Rights::Manage;
        auto const cap =
            ecs_cap::Capability::make(ecs_cap::PrimitiveKind::EventRing, ROOT_RING_RIGHTS,
                                      ring_id->index, ring_id->generation, quota, /*badge=*/0);
        auto const slot = m_cap_tables[domain_id->index].insert(cap);
        if (!slot.has_value()) {
            doomed_vmo = std::move(m_ring_vmos[ring_id->index]);
            auto _ = m_rings.destroy(m_quotas, *ring_id);
            return to_status(slot.error());
        }

        *cap_out = ::event_ring::token_from_slot(*slot);
    }

    *vmo_out = ustl::move(vmo_disp);
    *vmo_rights_out = vmo_rights;
    if (page_out != nullptr) {
        *page_out = shared_page;
    }
    return Status::Ok;
}

auto KernelRingEngine::precheck_attenuate(KoId const domain_koid, CapToken const src_cap,
                                          CapRights const rights_mask, u64 const badge) -> Status {
    Guard guard{m_lock};
    auto const domain_id = find_domain_locked(domain_koid);
    if (domain_id.is_none()) {
        return Status::BadHandle;
    }
    auto const base = m_cap_tables[domain_id->index].resolve(::event_ring::slot_from_token(src_cap),
                                                             ecs_cap::Rights::None);
    if (!base.has_value()) {
        return to_status(base.error());
    }
    if (!m_quotas.is_active(base->quota)) {
        return Status::BadHandle;
    }
    auto const derived = base->attenuate(to_ecs_rights(rights_mask), badge);
    if (!derived.has_value()) {
        return to_status(derived.error());
    }
    if (has_unknown_rights_bits(rights_mask)) {
        return Status::InvArgs;
    }
    return Status::Ok;
}

auto KernelRingEngine::attenuate_cap(KoId const domain_koid, CapToken const src_cap,
                                     CapRights const rights_mask, u64 const badge,
                                     CapToken *const out_cap) -> Status {
    return grant_cap(domain_koid, src_cap, rights_mask, badge, domain_koid, out_cap);
}

auto KernelRingEngine::grant_cap(KoId const src_domain_koid, CapToken const src_cap,
                                 CapRights const rights_mask, u64 const badge,
                                 KoId const dst_domain_koid, CapToken *const out_dst_cap)
    -> Status {
    Guard guard{m_lock};
    auto const src_domain = find_domain_locked(src_domain_koid);
    if (src_domain.is_none()) {
        return Status::BadHandle;
    }

    auto const required =
        (src_domain_koid == dst_domain_koid) ? ecs_cap::Rights::None : ecs_cap::Rights::Grant;
    auto const base =
        m_cap_tables[src_domain->index].resolve(::event_ring::slot_from_token(src_cap), required);
    if (!base.has_value()) {
        return to_status(base.error());
    }
    if (!m_quotas.is_active(base->quota)) {
        return Status::BadHandle;
    }
    auto derived = base->attenuate(to_ecs_rights(rights_mask), badge);
    if (!derived.has_value()) {
        return to_status(derived.error());
    }
    if (has_unknown_rights_bits(rights_mask) || dst_domain_koid == 0 || out_dst_cap == nullptr) {
        return Status::InvArgs;
    }

    auto const dst_domain = (src_domain_koid == dst_domain_koid)
                                ? std::expected<DomainId, Status>{*src_domain}
                                : ensure_domain_locked(dst_domain_koid);
    if (!dst_domain.has_value()) {
        return dst_domain.error();
    }

    ecs_cap::QuotaId minted_session_quota{};
    if (badge != 0) {
        auto const session_q = derive_session_quota_locked(base->quota);
        if (!session_q.has_value()) {
            return session_q.error();
        }
        minted_session_quota = *session_q;
        derived->quota = minted_session_quota;
    }

    auto const installed = m_cap_tables[dst_domain->index].insert(*derived);
    if (!installed.has_value()) {
        if (minted_session_quota.alive()) {
            auto _ = m_quotas.revoke(minted_session_quota);
            auto _ = m_quotas.reclaim_inactive();
        }
        return to_status(installed.error());
    }

    *out_dst_cap = ::event_ring::token_from_slot(*installed);
    return Status::Ok;
}

auto KernelRingEngine::register_frame_vmo(KoId const domain_koid, ustl::Arc<mm::VmObject> vmo,
                                          CapRights const rights, CapToken *const out_cap)
    -> Status {
    if (domain_koid == 0 || !vmo || has_unknown_rights_bits(rights) || out_cap == nullptr) {
        return Status::InvArgs;
    }
    auto const size_bytes = vmo->size();

    ustl::Arc<mm::VmObject> doomed_vmo;
    {
        Guard guard{m_lock};
        auto const domain_id = ensure_domain_locked(domain_koid);
        if (!domain_id.has_value()) {
            return domain_id.error();
        }
        auto const domain_meta = m_domains.column<DomainMeta>(*domain_id);
        if (!domain_meta.has_value()) {
            return Status::InternalError;
        }
        auto const quota = (*domain_meta)->root_quota;

        auto const frame_id = m_frames.allocate(
            m_quotas, quota, FrameMeta{.owner = *domain_id, .size_bytes = size_bytes});
        if (!frame_id.has_value()) {
            return to_status(frame_id.error());
        }
        m_frame_vmos[frame_id->index] = ustl::move(vmo);

        auto const cap =
            ecs_cap::Capability::make(ecs_cap::PrimitiveKind::FrameObject, to_ecs_rights(rights),
                                      frame_id->index, frame_id->generation, quota, /*badge=*/0);
        auto const slot = m_cap_tables[domain_id->index].insert(cap);
        if (!slot.has_value()) {
            doomed_vmo = std::move(m_frame_vmos[frame_id->index]);
            auto _ = m_frames.destroy(m_quotas, *frame_id);
            return to_status(slot.error());
        }
        *out_cap = ::event_ring::token_from_slot(*slot);
    }
    return Status::Ok;
}

auto KernelRingEngine::resolve_frame_vmo(KoId const domain_koid, CapToken const frame_cap,
                                         CapRights const required,
                                         ustl::Arc<mm::VmObject> *const vmo_out,
                                         CapRights *const rights_out) -> Status {
    if (has_unknown_rights_bits(required) || vmo_out == nullptr) {
        return Status::InvArgs;
    }

    Guard guard{m_lock};
    auto const domain_id = find_domain_locked(domain_koid);
    if (domain_id.is_none()) {
        return Status::BadHandle;
    }
    auto const resolved = m_cap_tables[domain_id->index].resolve(
        ::event_ring::slot_from_token(frame_cap), ecs_cap::Rights::None);
    if (!resolved.has_value()) {
        return to_status(resolved.error());
    }
    if (!m_quotas.is_active(resolved->quota)) {
        return Status::BadHandle;
    }
    if (resolved->kind != ecs_cap::PrimitiveKind::FrameObject) {
        return Status::BadType;
    }
    if (!ecs_cap::has_all(resolved->rights, to_ecs_rights(required))) {
        return Status::AccessDenied;
    }

    FrameId const frame_id{.index = resolved->entity_index,
                           .generation = resolved->entity_generation};
    if (!m_frames.column<FrameMeta>(frame_id).has_value() || !m_frame_vmos[frame_id.index]) {
        return Status::BadHandle;
    }
    *vmo_out = m_frame_vmos[frame_id.index];
    if (rights_out != nullptr) {
        *rights_out = to_public_rights(resolved->rights);
    }
    return Status::Ok;
}

auto KernelRingEngine::revoke_cap(KoId const domain_koid, CapToken const target_cap,
                                  CapToken const notify_ring_cap) -> Status {
    DoomList doomed{};
    usize doomed_count = 0;

    {
        Guard guard{m_lock};
        auto const domain_id = find_domain_locked(domain_koid);
        if (domain_id.is_none()) {
            return Status::BadHandle;
        }
        auto &caps = m_cap_tables[domain_id->index];
        auto const target_slot = ::event_ring::slot_from_token(target_cap);
        auto const target = caps.resolve(target_slot, ecs_cap::Rights::None);
        if (!target.has_value()) {
            return to_status(target.error());
        }

        RingId notify_ring{};
        if (notify_ring_cap != CapToken::Invalid) {
            auto const notify =
                caps.resolve(::event_ring::slot_from_token(notify_ring_cap), ecs_cap::Rights::None);
            if (!notify.has_value()) {
                return to_status(notify.error());
            }
            if (notify->kind != ecs_cap::PrimitiveKind::EventRing) {
                return Status::BadType;
            }
            if (!ecs_cap::has_all(notify->rights, ecs_cap::Rights::Receive)) {
                return Status::AccessDenied;
            }
            notify_ring = RingId{
                .index = notify->entity_index,
                .generation = notify->entity_generation,
            };
            if (!m_rings.column<RingMeta>(notify_ring).has_value()) {
                return Status::BadHandle;
            }
        }

        if (target->badge != 0) {
            auto const revoked_badge = target->badge;
            if (!m_quotas.revoke(target->quota).has_value()) {
                return Status::BadHandle;
            }
            sweep_all_locked(doomed, doomed_count);

            if (notify_ring.alive()) {
                if (auto const meta = m_rings.column<RingMeta>(notify_ring);
                    meta.has_value() && (*meta)->page != nullptr) {
                    ::event_ring::CompletionEntry const notice{
                        .kind = ::event_ring::CompletionKind::BadgeRevoked,
                        .mode = ::event_ring::PayloadMode::Inline,
                        .inline_size = 0,
                        .status = 0,
                        .correlation_id = 0,
                        .sender_badge = revoked_badge,
                        .reply_token = {},
                        .ordinal = 0,
                    };
                    ::event_ring::SpscRingView<::event_ring::CompletionEntry> cq{
                        (*meta)->page->cq_ctrl, (*meta)->page->cq_entries};
                    if (!cq.try_push(notice).has_value()) {
                        return Status::ShouldWait;
                    }
                }
            }
            return Status::Ok;
        }

        auto const removed = caps.remove(target_slot);
        if (!removed.has_value()) {
            return to_status(removed.error());
        }

        if (ecs_cap::has_all(removed->rights, ecs_cap::Rights::Manage)) {
            if (removed->kind == ecs_cap::PrimitiveKind::EventRing) {
                RingId const ring_id{
                    .index = removed->entity_index,
                    .generation = removed->entity_generation,
                };
                if (m_rings.destroy(m_quotas, ring_id).has_value()) {
                    drop_replies_for_ring_locked(ring_id);
                    if (m_ring_vmos[ring_id.index]) {
                        doomed[doomed_count++] = std::move(m_ring_vmos[ring_id.index]);
                    }
                }
            } else if (removed->kind == ecs_cap::PrimitiveKind::FrameObject) {
                FrameId const frame_id{
                    .index = removed->entity_index,
                    .generation = removed->entity_generation,
                };
                if (m_frames.destroy(m_quotas, frame_id).has_value() &&
                    m_frame_vmos[frame_id.index]) {
                    doomed[doomed_count++] = std::move(m_frame_vmos[frame_id.index]);
                }
            }
        }
    }
    return Status::Ok;
}

auto KernelRingEngine::validate_enter_cap(KoId const domain_koid, CapToken const ring_cap)
    -> Status {
    Guard guard{m_lock};
    auto const domain_id = find_domain_locked(domain_koid);
    if (domain_id.is_none()) {
        return Status::BadHandle;
    }
    auto const resolved = m_cap_tables[domain_id->index].resolve(
        ::event_ring::slot_from_token(ring_cap), ecs_cap::Rights::None);
    if (!resolved.has_value()) {
        return to_status(resolved.error());
    }
    if (!m_quotas.is_active(resolved->quota)) {
        return Status::BadHandle;
    }
    if (resolved->kind != ecs_cap::PrimitiveKind::EventRing) {
        return Status::BadType;
    }
    if (!ecs_cap::has_all(resolved->rights, ecs_cap::Rights::Receive)) {
        return Status::AccessDenied;
    }
    RingId const ring_id{.index = resolved->entity_index,
                         .generation = resolved->entity_generation};
    if (!m_rings.column<RingMeta>(ring_id).has_value()) {
        return Status::BadHandle;
    }
    return Status::Ok;
}

auto KernelRingEngine::enter_ring(KoId const domain_koid, CapToken const ring_cap,
                                  u32 const max_submit, RingEnterOptions const options,
                                  u32 *const submitted_out, u32 *const cq_ready_out) -> Status {
    Guard guard{m_lock};
    auto const domain_id = find_domain_locked(domain_koid);
    if (domain_id.is_none()) {
        return Status::BadHandle;
    }
    auto &sender_caps = m_cap_tables[domain_id->index];
    auto const resolved =
        sender_caps.resolve(::event_ring::slot_from_token(ring_cap), ecs_cap::Rights::None);
    if (!resolved.has_value()) {
        return to_status(resolved.error());
    }
    if (!m_quotas.is_active(resolved->quota)) {
        return Status::BadHandle;
    }
    if (resolved->kind != ecs_cap::PrimitiveKind::EventRing) {
        return Status::BadType;
    }
    if (!ecs_cap::has_all(resolved->rights, ecs_cap::Rights::Receive)) {
        return Status::AccessDenied;
    }
    if (options != RingEnterOptions::None || submitted_out == nullptr || cq_ready_out == nullptr) {
        return Status::InvArgs;
    }

    RingId const ring_id{.index = resolved->entity_index,
                         .generation = resolved->entity_generation};
    auto const ring_meta = m_rings.column<RingMeta>(ring_id);
    auto const domain_meta = m_domains.column<DomainMeta>(*domain_id);
    if (!ring_meta.has_value() || !domain_meta.has_value() || (*ring_meta)->page == nullptr) {
        return Status::BadHandle;
    }

    auto *const page = (*ring_meta)->page;
    auto const sender_quota = (*domain_meta)->root_quota;

    ::event_ring::SpscRingView<::event_ring::SubmissionEntry> sq{page->sq_ctrl, page->sq_entries};
    std::array<::event_ring::SubmissionEntry, RING_CAPACITY> batch{};
    usize batch_count = 0;
    auto const budget = max_submit < RING_CAPACITY ? static_cast<usize>(max_submit) : RING_CAPACITY;
    auto const drained = sq.drain(
        budget, [&](::event_ring::SubmissionEntry const &sqe) { batch[batch_count++] = sqe; });
    if (!drained.has_value()) {
        return Status::BadState;
    }
    usize delivered = 0;
    for (usize i = 0; i < batch_count; ++i) {
        if (route_one_locked(*domain_id, sender_quota, sender_caps, ring_id, batch[i])) {
            ++delivered;
        }
    }

    ::event_ring::SpscRingView<::event_ring::CompletionEntry> cq{page->cq_ctrl, page->cq_entries};
    if (!cq.valid_shape()) {
        return Status::BadState;
    }
    auto const cq_head = page->cq_ctrl.head.load(std::memory_order_relaxed);
    auto const cq_tail = page->cq_ctrl.tail.load(std::memory_order_acquire);
    auto const ready = cq_tail - cq_head;
    if (ready > page->cq_ctrl.capacity) {
        return Status::BadState;
    }

    *submitted_out = static_cast<u32>(delivered);
    *cq_ready_out = ready;
    return Status::Ok;
}

auto KernelRingEngine::post_irq(KoId const domain_koid, CapToken const ring_cap,
                                u64 const irq_vector, u64 const timestamp) -> Status {
    Guard guard{m_lock};
    auto const domain_id = find_domain_locked(domain_koid);
    if (domain_id.is_none()) {
        return Status::BadHandle;
    }
    auto const resolved = m_cap_tables[domain_id->index].resolve(
        ::event_ring::slot_from_token(ring_cap), ecs_cap::Rights::Receive);
    if (!resolved.has_value()) {
        return to_status(resolved.error());
    }
    if (resolved->kind != ecs_cap::PrimitiveKind::EventRing) {
        return Status::BadType;
    }
    RingId const ring_id{.index = resolved->entity_index,
                         .generation = resolved->entity_generation};
    auto const meta = m_rings.column<RingMeta>(ring_id);
    if (!meta.has_value() || (*meta)->page == nullptr) {
        return Status::BadHandle;
    }

    ::event_ring::CompletionEntry cqe{
        .kind = ::event_ring::CompletionKind::IrqFired,
        .mode = ::event_ring::PayloadMode::Inline,
        .inline_size = sizeof(u64),
        .status = 0,
        .correlation_id = 0,
        .sender_badge = irq_vector,
        .reply_token = {},
        .ordinal = 0,
    };
    std::memcpy(cqe.payload.data(), &timestamp, sizeof(timestamp));
    ::event_ring::SpscRingView<::event_ring::CompletionEntry> cq{(*meta)->page->cq_ctrl,
                                                                 (*meta)->page->cq_entries};
    auto const pushed = cq.try_push(cqe);
    if (!pushed.has_value()) {
        return pushed.error() == ::event_ring::RingErr::RingFull ? Status::ShouldWait
                                                                 : Status::BadState;
    }
    return Status::Ok;
}

auto KernelRingEngine::reclaim_domain(KoId const domain_koid) -> void {
    if (domain_koid == 0) {
        return;
    }
    DoomList doomed{};
    usize doomed_count = 0;
    {
        Guard guard{m_lock};
        auto const domain_id = find_domain_locked(domain_koid);
        if (domain_id.is_none()) {
            return;
        }
        auto const meta = m_domains.column<DomainMeta>(*domain_id);
        if (!meta.has_value()) {
            return;
        }
        auto const root_quota = (*meta)->root_quota;
        auto _ = m_quotas.revoke(root_quota);
        sweep_all_locked(doomed, doomed_count);
    }
}

auto KernelRingEngine::find_domain_locked(KoId const domain_koid) const noexcept
    -> ustl::Option<DomainId> {
    if (domain_koid == 0) {
        return ustl::none();
    }
    std::array<DomainId, MAX_DOMAINS> live{};
    usize live_count = 0;
    m_domains.for_each_live([&](DomainId const id) { live[live_count++] = id; });
    for (usize i = 0; i < live_count; ++i) {
        if (auto const meta = m_domains.column<DomainMeta>(live[i]);
            meta.has_value() && (*meta)->koid == domain_koid) {
            return ustl::some(live[i]);
        }
    }
    return ustl::none();
}

auto KernelRingEngine::ensure_domain_locked(KoId const domain_koid) noexcept
    -> std::expected<DomainId, Status> {
    if (auto const existing = find_domain_locked(domain_koid); existing.is_some()) {
        return *existing;
    }
    auto root_quota = m_quotas.create_root(DOMAIN_QUOTA_LIMIT);
    if (!root_quota.has_value()) {
        auto _ = m_quotas.reclaim_inactive();
        root_quota = m_quotas.create_root(DOMAIN_QUOTA_LIMIT);
        if (!root_quota.has_value()) {
            return std::unexpected(to_status(root_quota.error()));
        }
    }
    auto const allocated = m_domains.allocate(
        m_quotas, *root_quota, DomainMeta{.koid = domain_koid, .root_quota = *root_quota});
    if (!allocated.has_value()) {
        auto _ = m_quotas.revoke(*root_quota);
        auto _ = m_quotas.reclaim_inactive();
        return std::unexpected(to_status(allocated.error()));
    }
    return *allocated;
}

auto KernelRingEngine::derive_session_quota_locked(ecs_cap::QuotaId const parent) noexcept
    -> std::expected<ecs_cap::QuotaId, Status> {
    auto derived = m_quotas.derive(parent, SESSION_QUOTA_LIMIT);
    if (!derived.has_value() && derived.error() == ecs_cap::Err::PoolFull) {
        auto _ = m_quotas.reclaim_inactive();
        derived = m_quotas.derive(parent, SESSION_QUOTA_LIMIT);
    }
    if (!derived.has_value()) {
        return std::unexpected(to_status(derived.error()));
    }
    return *derived;
}

auto KernelRingEngine::sweep_all_locked(DoomList &doomed, usize &doomed_count) noexcept -> void {
    for (auto &table: m_cap_tables) {
        auto _ = table.sweep_revoked(m_quotas);
    }
    auto _ = m_replies.sweep_revoked(m_quotas);

    std::array<u32, MAX_RINGS> reclaimed_rings{};
    usize nr_rings = 0;
    auto _ =
        m_rings.sweep_revoked(m_quotas, [&](u32 const idx) { reclaimed_rings[nr_rings++] = idx; });
    for (usize i = 0; i < nr_rings; ++i) {
        auto const idx = reclaimed_rings[i];
        if (m_ring_vmos[idx] && doomed_count < doomed.size()) {
            doomed[doomed_count++] = std::move(m_ring_vmos[idx]);
        }
    }

    std::array<u32, MAX_FRAMES> reclaimed_frames{};
    usize nr_frames = 0;
    auto _ = m_frames.sweep_revoked(m_quotas,
                                    [&](u32 const idx) { reclaimed_frames[nr_frames++] = idx; });
    for (usize i = 0; i < nr_frames; ++i) {
        auto const idx = reclaimed_frames[i];
        if (m_frame_vmos[idx] && doomed_count < doomed.size()) {
            doomed[doomed_count++] = std::move(m_frame_vmos[idx]);
        }
    }

    auto _ = m_domains.sweep_revoked(m_quotas);
    auto _ = m_quotas.reclaim_inactive();
}

auto KernelRingEngine::drop_replies_for_ring_locked(RingId const dead_ring) noexcept -> void {
    std::array<::event_ring::ReplyToken, MAX_REPLIES> live_replies{};
    usize live_count = 0;
    m_replies.for_each_live(
        [&](::event_ring::ReplyToken const token) { live_replies[live_count++] = token; });
    for (usize i = 0; i < live_count; ++i) {
        if (auto const route = m_replies.column<ReplyRoute>(live_replies[i]);
            route.has_value() &&
            ((*route)->server_ring == dead_ring || (*route)->client_reply_ring == dead_ring)) {
            auto _ = m_replies.destroy(m_quotas, live_replies[i]);
        }
    }
}

auto KernelRingEngine::route_one_locked(DomainId const /*sender_domain*/,
                                        ecs_cap::QuotaId const sender_quota,
                                        ecs_cap::CapTable<DOMAIN_CAP_SLOTS> &sender_caps,
                                        RingId const source_ring,
                                        ::event_ring::SubmissionEntry const &sqe) noexcept -> bool {
    if (sqe.op == ::event_ring::SubmissionOp::Reply) {
        ::event_ring::ReplyToken const token{
            .index = sqe.target_slot.index,
            .generation = sqe.target_slot.generation,
        };
        auto const route = m_replies.column<ReplyRoute>(token);
        if (!route.has_value() || (*route)->server_ring != source_ring) {
            return false;
        }
        auto const dst_ring_id = (*route)->client_reply_ring;
        auto const corr = (*route)->correlation_id;
        if (!m_replies.destroy(m_quotas, token).has_value()) {
            return false;
        }
        auto const dst_meta = m_rings.column<RingMeta>(dst_ring_id);
        if (!dst_meta.has_value() || (*dst_meta)->page == nullptr) {
            return false;
        }
        ::event_ring::CompletionEntry const cqe{
            .kind = ::event_ring::CompletionKind::RpcResponse,
            .mode = sqe.mode,
            .inline_size = sqe.inline_size,
            .status = 0,
            .correlation_id = corr,
            .sender_badge = 0,
            .reply_token = {},
            .ordinal = sqe.ordinal,
            .payload = sqe.payload,
        };
        ::event_ring::SpscRingView<::event_ring::CompletionEntry> cq{(*dst_meta)->page->cq_ctrl,
                                                                     (*dst_meta)->page->cq_entries};
        return cq.try_push(cqe).has_value();
    }

    if (sqe.op != ::event_ring::SubmissionOp::Send &&
        sqe.op != ::event_ring::SubmissionOp::OneWay) {
        return false;
    }

    auto const target_cap = sender_caps.resolve(sqe.target_slot, ecs_cap::Rights::Send);
    if (!target_cap.has_value() || target_cap->kind != ecs_cap::PrimitiveKind::EventRing ||
        !m_quotas.is_active(target_cap->quota)) {
        return false;
    }
    RingId const dst_ring_id{
        .index = target_cap->entity_index,
        .generation = target_cap->entity_generation,
    };
    auto const dst_meta = m_rings.column<RingMeta>(dst_ring_id);
    if (!dst_meta.has_value() || (*dst_meta)->page == nullptr) {
        return false;
    }

    ::event_ring::ReplyToken minted_reply{};
    if (sqe.op == ::event_ring::SubmissionOp::Send) {
        auto const reply_cap = sender_caps.resolve(sqe.aux_slot, ecs_cap::Rights::Receive);
        if (!reply_cap.has_value() || reply_cap->kind != ecs_cap::PrimitiveKind::EventRing ||
            !m_quotas.is_active(reply_cap->quota)) {
            return false;
        }
        RingId const reply_ring_id{
            .index = reply_cap->entity_index,
            .generation = reply_cap->entity_generation,
        };
        if (!m_rings.column<RingMeta>(reply_ring_id).has_value()) {
            return false;
        }
        auto const reply_quota = (target_cap->badge != 0) ? target_cap->quota : sender_quota;
        auto const allocated = m_replies.allocate(m_quotas, reply_quota,
                                                  ReplyRoute{
                                                      .server_ring = dst_ring_id,
                                                      .client_reply_ring = reply_ring_id,
                                                      .client_badge = target_cap->badge,
                                                      .correlation_id = sqe.correlation_id,
                                                  });
        if (!allocated.has_value()) {
            return false;
        }
        minted_reply = *allocated;
    }

    ::event_ring::CompletionEntry cqe{
        .kind = sqe.op == ::event_ring::SubmissionOp::Send
                    ? ::event_ring::CompletionKind::RpcRequest
                    : ::event_ring::CompletionKind::OneWayMessage,
        .mode = sqe.mode,
        .inline_size = sqe.inline_size,
        .status = 0,
        .correlation_id = sqe.correlation_id,
        .sender_badge = target_cap->badge,
        .reply_token = minted_reply,
        .ordinal = sqe.ordinal,
        .payload = sqe.payload,
    };

    ecs_cap::CapSlotId installed_ro_frame{};
    auto const dst_domain = (*dst_meta)->owner;
    if (sqe.mode == ::event_ring::PayloadMode::FrameSlice) {
        auto const slice = sqe.read_frame_slice();
        if (!slice.has_value()) {
            if (minted_reply.alive()) {
                auto _ = m_replies.destroy(m_quotas, minted_reply);
            }
            return false;
        }
        auto const src_frame =
            sender_caps.resolve(slice->frame_slot, ecs_cap::Rights::Read | ecs_cap::Rights::Grant);
        if (!src_frame.has_value() || src_frame->kind != ecs_cap::PrimitiveKind::FrameObject ||
            !m_quotas.is_active(src_frame->quota)) {
            if (minted_reply.alive()) {
                auto _ = m_replies.destroy(m_quotas, minted_reply);
            }
            return false;
        }
        FrameId const frame_id{
            .index = src_frame->entity_index,
            .generation = src_frame->entity_generation,
        };
        auto const frame_meta = m_frames.column<FrameMeta>(frame_id);
        if (!frame_meta.has_value() || slice->length > (*frame_meta)->size_bytes ||
            slice->offset > (*frame_meta)->size_bytes - slice->length) {
            if (minted_reply.alive()) {
                auto _ = m_replies.destroy(m_quotas, minted_reply);
            }
            return false;
        }
        auto ro_frame = src_frame->attenuate(ecs_cap::Rights::Read, /*new_badge=*/0);
        if (!ro_frame.has_value()) {
            if (minted_reply.alive()) {
                auto _ = m_replies.destroy(m_quotas, minted_reply);
            }
            return false;
        }
        auto const installed = m_cap_tables[dst_domain.index].insert(*ro_frame);
        if (!installed.has_value()) {
            if (minted_reply.alive()) {
                auto _ = m_replies.destroy(m_quotas, minted_reply);
            }
            return false;
        }
        installed_ro_frame = *installed;
        ::event_ring::FrameSliceDesc delivered_slice = *slice;
        delivered_slice.frame_slot = installed_ro_frame;
        std::memcpy(cqe.payload.data(), &delivered_slice, sizeof(delivered_slice));
    }

    ::event_ring::SpscRingView<::event_ring::CompletionEntry> cq{(*dst_meta)->page->cq_ctrl,
                                                                 (*dst_meta)->page->cq_entries};
    if (!cq.try_push(cqe).has_value()) {
        if (installed_ro_frame.alive()) {
            auto _ = m_cap_tables[dst_domain.index].remove(installed_ro_frame);
        }
        if (minted_reply.alive()) {
            auto _ = m_replies.destroy(m_quotas, minted_reply);
        }
        return false;
    }
    return true;
}
} // namespace ours::event_ring_k
