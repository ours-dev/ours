/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef OURS_OBJECT_ENDPOINT_DISPATCHER_HPP
#define OURS_OBJECT_ENDPOINT_DISPATCHER_HPP 1

#include <ours/lockdep.hpp>
#include <ours/object/dispatcher.hpp>
#include <ours/object/handle.hpp>
#include <ours/sync/mutex.hpp>
#include <ours/types.hpp>

#include <array>
#include <atomic>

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
/// The object holds which workers are attached and whose turn it is, and nothing of what a worker
/// is: a worker is a number its attacher chose, never zero. Attaching and detaching take the
/// object's lock; a sender reads the list with no lock, so it may read one that is changing and
/// must check that the worker it picked is still there.
class EndpointDispatcher final: public EndpointDispatcherBase {
    using Base = EndpointDispatcherBase;
    using Self = EndpointDispatcher;

  public:
    static constexpr auto TYPE_TAG = type_tag(ObjectType::Endpoint);
    static constexpr u32 MAX_WORKERS = 8;

    [[nodiscard]]
    static auto create(KernelHandle<EndpointDispatcher> *out, Rights *rights) -> Status;

    /// Adds |worker|, after dropping those |is_live| says are gone: a worker that died is not
    /// detached by anyone. True also when it is attached already; false when the list is full.
    template <typename IsLive>
    [[nodiscard]]
    auto attach(u64 const worker, IsLive is_live) -> bool {
        Guard guard{get_lock()};
        u32 kept = 0;
        for (u32 i = 0; i < m_count.load(std::memory_order_relaxed); ++i) {
            auto const present = m_workers[i].load(std::memory_order_relaxed);
            if (is_live(present)) {
                m_workers[kept++].store(present, std::memory_order_release);
            }
        }
        publish_locked(kept);
        for (u32 i = 0; i < kept; ++i) {
            if (m_workers[i].load(std::memory_order_relaxed) == worker) {
                return true;
            }
        }
        if (kept == MAX_WORKERS) {
            return false;
        }
        m_workers[kept].store(worker, std::memory_order_release);
        publish_locked(kept + 1u);
        return true;
    }

    /// False when |worker| is not attached.
    [[nodiscard]]
    auto detach(u64 worker) -> bool;

    [[nodiscard]]
    auto worker_count() const -> u32 {
        return m_count.load(std::memory_order_acquire);
    }

    /// Zero for a place whose worker has just left.
    [[nodiscard]]
    auto worker(u32 const index) const -> u64 {
        return m_workers[index].load(std::memory_order_acquire);
    }

    /// The next turn among the workers, for a sender with no badge to choose by.
    [[nodiscard]]
    auto take_turn() -> u32 {
        return m_turn.fetch_add(1u, std::memory_order_relaxed);
    }

  private:
    EndpointDispatcher() = default;

    /// Makes |count| the length of the list, clearing the places past it.
    auto publish_locked(u32 const count) -> void {
        for (u32 i = count; i < MAX_WORKERS; ++i) {
            m_workers[i].store(0u, std::memory_order_release);
        }
        m_count.store(count, std::memory_order_release);
    }

    std::array<std::atomic<u64>, MAX_WORKERS> m_workers{};
    std::atomic<u32> m_count{0};
    std::atomic<u32> m_turn{0};
};
} // namespace ours::object

#endif // #ifndef OURS_OBJECT_ENDPOINT_DISPATCHER_HPP
