/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef OURS_OBJECT_ENDPOINT_DISPATCHER_HPP
#define OURS_OBJECT_ENDPOINT_DISPATCHER_HPP 1

#include <ours/lockdep.hpp>
#include <ours/object/dispatcher.hpp>
#include <ours/object/handle.hpp>
#include <ours/sync/spin_lock.hpp>
#include <ours/types.hpp>

#include <array>
#include <atomic>
#include <span>

#include <ustl/collections/static_vec.hpp>
#include <ustl/rc.hpp>

namespace ours::object {
/// Rights a freshly created endpoint handle carries. Write is what a send asks for; Read and
/// Destroy together are what attaching and detaching a worker ask for; Mint and Destroy stamp a
/// badge on a copy and revoke it.
constexpr auto RIGHTS_DEFAULT_ENDPOINT =
    Rights::Basic | Rights::Read | Rights::Write | Rights::Mint | Rights::Destroy;

class EndpointDispatcher;
using EndpointDispatcherBase = SoloDispatcher<EndpointDispatcher, RIGHTS_DEFAULT_ENDPOINT>;

/// Where callers send: a name for a service that stays while the rings serving it come and go.
///
/// The object holds which rings are attached and whose turn it is. It keeps none of them alive: a
/// ring that has closed is passed over, and dropped at the next attach. The list is changed and
/// copied under one lock, so a sender always sees it whole.
class EndpointDispatcher final: public EndpointDispatcherBase {
    using Base = EndpointDispatcherBase;
    using Self = EndpointDispatcher;
    using WeakRing = ustl::Weak<EventRingDispatcher, ustl::sync::ThreadSafePolicy>;

  public:
    static constexpr u32 MAX_WORKERS = 8;

    /// The open rings attached at one moment, in the order they were attached. It keeps them alive,
    /// so it is dropped in thread context with no spin lock held.
    using Workers = ustl::collections::StaticVec<ustl::Arc<EventRingDispatcher>, MAX_WORKERS>;

    [[nodiscard]]
    static auto create(KernelHandle<EndpointDispatcher> *out, Rights *rights) -> Status;

    /// Adds |ring|, after dropping the rings that have closed: nobody detaches those.
    ///
    /// Returns:
    ///   - true: it is attached, or was already.
    ///   - false: MAX_WORKERS open rings are.
    [[nodiscard]]
    auto attach(ustl::Arc<EventRingDispatcher> const &ring) -> bool;

    /// False when |ring| is not attached.
    [[nodiscard]]
    auto detach(EventRingDispatcher const &ring) -> bool;

    [[nodiscard]]
    auto workers() -> Workers;

    /// The next turn among the workers, for a sender with no badge to choose by.
    [[nodiscard]]
    auto take_turn() -> u32 {
        return m_turn.fetch_add(1u, std::memory_order_relaxed);
    }

  private:
    friend class Dispatcher;

    EndpointDispatcher() = default;
    ~EndpointDispatcher();

    lockdep::Lock<sync::SpinLock> m_workers_lock{lockdep::lock_class<struct EndpointWorkersLock>};
    std::array<WeakRing, MAX_WORKERS> m_workers TA_GUARDED(m_workers_lock);
    u32 m_num_workers TA_GUARDED(m_workers_lock) = 0;
    std::atomic<u32> m_turn{0};
};
} // namespace ours::object

#endif // #ifndef OURS_OBJECT_ENDPOINT_DISPATCHER_HPP
