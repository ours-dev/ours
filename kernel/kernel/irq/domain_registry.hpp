/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef KERNEL_IRQ_DOMAIN_REGISTRY_HPP
#define KERNEL_IRQ_DOMAIN_REGISTRY_HPP 1

#include <ours/irq/domain.hpp>
#include <ours/irq/types.hpp>
#include <ours/status.hpp>
#include <ours/sync/irq_rcu.hpp>
#include <ours/sync/spin_lock.hpp>

#include <kernel/kernel/irq/domain.hpp>
#include <lockdep/lock_class.hpp>
#include <ustl/box.hpp>
#include <ustl/views/span.hpp>

namespace ours::irq {
class Domain;

/// Private directory and owner of published domains. Readers borrow through
/// an IRQ RCU scope; writers transfer unique ownership outside the lock.
/// Destruction requires all users of the directory to have quiesced.
class DomainRegistry final {
  public:
    static constexpr usize CAPACITY = 8;

    constexpr DomainRegistry() = default;
    DomainRegistry(DomainRegistry const &) = delete ("it owns its domains");
    auto operator=(DomainRegistry const &) -> DomainRegistry & = delete ("it owns its domains");
    ~DomainRegistry();

    [[nodiscard]]
    auto register_domain(DomainId id, ustl::views::Span<HIrqNum const> sources,
                         ControllerOps const &controller, DomainEndpoint &endpoint,
                         void *context = nullptr) -> Status;
    [[nodiscard]]
    auto unregister_domain(DomainId id) -> Status;
    [[nodiscard]]
    auto domain_for(VIrqNum line, sync::IrqRcuReadGuard const &guard [[clang::lifetimebound]]) const
        -> Domain *;
    auto domain_for(VIrqNum line, sync::IrqRcuReadGuard const &&guard) const
        -> Domain * = delete ("name the guard");

    [[nodiscard]]
    auto find(DomainId id, sync::IrqRcuReadGuard const &guard [[clang::lifetimebound]]) const
        -> Domain *;
    auto find(DomainId id, sync::IrqRcuReadGuard const &&guard) const
        -> Domain * = delete ("name the guard");

    [[nodiscard]]
    auto irq_for_source(DomainId id, HIrqNum source, sync::IrqRcuReadGuard const &guard) const
        -> VIrqNum;
    auto irq_for_source(DomainId id, HIrqNum source, sync::IrqRcuReadGuard const &&guard) const
        -> VIrqNum = delete ("name the guard");

    [[nodiscard]]
    auto find_line(VIrqNum line, sync::IrqRcuReadGuard const &guard [[clang::lifetimebound]]) const
        -> ktl::Result<Line *>;
    auto find_line(VIrqNum line, sync::IrqRcuReadGuard const &&guard) const
        -> ktl::Result<Line *> = delete ("name the guard");

    /// Internal test seam for publication/reclamation checks. Production
    /// controller code can only dispatch through the endpoint.
    [[nodiscard]]
    static auto published_domain(DomainEndpoint const &endpoint, sync::IrqRcuReadGuard const &guard
                                 [[clang::lifetimebound]]) -> Domain *;
    static auto published_domain(DomainEndpoint const &endpoint,
                                 sync::IrqRcuReadGuard const &&guard)
        -> Domain * = delete ("name the guard");

  private:
    struct Entry {
        DomainId const id;
        ustl::Box<Domain> domain;
        DomainEndpoint *const endpoint;
    };

    enum class State : u8 {
        Free,
        Live,
        Removing,
    };
    struct Slot {
        State state = State::Free;
        ustl::Box<Entry> entry;
    };

    [[nodiscard]]
    TA_REQUIRES(m_lock) auto claim_locked(DomainId id, usize *index) const -> Status;

    lockdep::Lock<sync::SpinLock> m_lock{lockdep::lock_class<struct IrqDomainRegistryLock>};
    Slot m_slots[CAPACITY] TA_GUARDED(m_lock);
    VIrqNum m_next_id TA_GUARDED(m_lock) = VIrqNum{0};
    sync::IrqRcuPointer<Entry> m_published[CAPACITY];
};
} // namespace ours::irq

#endif // KERNEL_IRQ_DOMAIN_REGISTRY_HPP
