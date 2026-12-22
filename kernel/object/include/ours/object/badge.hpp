/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef OURS_OBJECT_BADGE_HPP
#define OURS_OBJECT_BADGE_HPP 1

#include <ours/types.hpp>

#include <atomic>

#include <ustl/rc.hpp>

namespace ours::object {
/// What a badged mint stamps on a handle, shared by every handle that descends from it: a handle
/// duplicated, copied or transferred keeps its badge. Revoking the badge cuts all of them off at
/// once. One flag is enough, with no tree of descendants, because a badged handle cannot be badged
/// again.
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

    /// Marks the badge revoked. False when it already was.
    [[nodiscard]]
    auto revoke() -> bool {
        return !m_revoked.exchange(true, std::memory_order_acq_rel);
    }

  private:
    u64 const m_value;
    std::atomic<bool> m_revoked{false};
};
} // namespace ours::object

#endif // #ifndef OURS_OBJECT_BADGE_HPP
