/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef OURS_OBJECT_BADGE_HPP
#define OURS_OBJECT_BADGE_HPP 1

#include <ours/lockdep.hpp>
#include <ours/object/pending_call.hpp>
#include <ours/sync/spin_lock.hpp>
#include <ours/types.hpp>

#include <atomic>
#include <span>

#include <ustl/rc.hpp>
#include <ustl/util/passkey.hpp>

namespace ours::object {
class EventRingDispatcher;
/// What a badged mint stamps on a handle, shared by every handle that descends from it: a handle
/// duplicated, copied or transferred keeps its badge. Revoking the badge cuts all of them off at
/// once. One flag is enough, with no tree of descendants, because a badged handle cannot be badged
/// again.
///
/// The calls made through those handles and not yet answered are on a list here, so that revoking
/// ends these calls and looks at no others. Lock order: a ring's lock, then the badge's.
class Badge: public ustl::RefCounted<Badge, ustl::sync::ThreadSafePolicy> {
  public:
    explicit Badge(u64 const value) : m_value(value) {}

    /// The number the minter chose.
    [[nodiscard]]
    auto value() const -> u64 {
        return m_value;
    }

    [[nodiscard]]
    auto is_revoked() const -> bool {
        return m_revoked.load(std::memory_order_acquire);
    }

    /// Marks the badge revoked, and answers false when it already was.
    ///
    /// Behavior: no call is added after it, so cancel_calls() then ends every one there is.
    [[nodiscard]]
    auto revoke() -> bool;

    /// Answers every call pending under the badge with Cancelled.
    ///
    /// Pre:
    ///   - the badge is revoked, and the caller holds no spin lock.
    auto cancel_calls() -> void;

    /// Lists the calls about to be made at |slots|, unless the badge is revoked.
    ///
    /// Returns:
    ///   - false: the badge is revoked, and no call is listed.
    ///
    /// Pre:
    ///   - the lock of the slots' ring is held, with interrupts off, and their serials are set.
    [[nodiscard]]
    auto add_calls(ustl::util::Key<EventRingDispatcher>, std::span<CallSlot *const> slots) -> bool;

    /// Takes the calls at |slots| off the list.
    ///
    /// Pre:
    ///   - the lock of the slots' ring is held, with interrupts off, and the calls are listed here.
    auto remove_calls(ustl::util::Key<EventRingDispatcher>, std::span<CallSlot *const> slots)
        -> void;

  private:
    u64 const m_value;
    /// Set under m_lock; read without it by whoever only looks a handle up.
    std::atomic<bool> m_revoked{false};

    lockdep::Lock<sync::SpinLock> m_lock{lockdep::lock_class<struct BadgeLock>};
    CallSlot::BadgeList m_calls TA_GUARDED(m_lock);
};
} // namespace ours::object

#endif // #ifndef OURS_OBJECT_BADGE_HPP
