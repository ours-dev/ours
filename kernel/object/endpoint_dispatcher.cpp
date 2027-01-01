/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#include <ours/mm/alloc_flags.hpp>
#include <ours/object/endpoint_dispatcher.hpp>
#include <ours/object/event_ring_dispatcher.hpp>

#include <utility>

#include <heap/new.hpp>

namespace ours::object {
// Out of line, where the ring is complete.
EndpointDispatcher::~EndpointDispatcher() = default;

auto EndpointDispatcher::create(KernelHandle<EndpointDispatcher> *const out, Rights *const rights)
    -> Status {
    auto self = ustl::Arc<Self>::adopt(new (mm::ALLOC_KERNEL) Self());
    if (!self) {
        return Status::NoMemory;
    }
    *rights = default_right();
    *out = adopt_new(ustl::move(self));
    return Status::Ok;
}

auto EndpointDispatcher::attach(ustl::Arc<EventRingDispatcher> const &ring) -> bool {
    // Everything let go of here is dropped after the lock, since it may be the last reference.
    std::array<ustl::Arc<EventRingDispatcher>, MAX_WORKERS> looked_at;
    std::array<WeakRing, MAX_WORKERS> closed;
    Guard const guard{m_workers_lock, IrqSave};
    u32 num_kept = 0;
    u32 num_closed = 0;
    bool is_attached = false;
    for (u32 i = 0; i < m_num_workers; ++i) {
        auto worker = ustl::move(m_workers[i]);
        looked_at[i] = worker.lock();
        if (!looked_at[i] || !looked_at[i]->is_open()) {
            closed[num_closed++] = ustl::move(worker);
            continue;
        }
        is_attached = is_attached || looked_at[i] == ring;
        m_workers[num_kept++] = ustl::move(worker);
    }
    m_num_workers = num_kept;
    if (is_attached) {
        return true;
    }
    if (m_num_workers == MAX_WORKERS) {
        return false;
    }
    m_workers[m_num_workers++] = ring.downgrade();
    return true;
}

auto EndpointDispatcher::detach(EventRingDispatcher const &ring) -> bool {
    std::array<ustl::Arc<EventRingDispatcher>, MAX_WORKERS> looked_at;
    WeakRing detached;
    Guard const guard{m_workers_lock, IrqSave};
    for (u32 i = 0; i < m_num_workers; ++i) {
        looked_at[i] = m_workers[i].lock();
        if (looked_at[i].as_ptr() != &ring) {
            continue;
        }
        detached = ustl::move(m_workers[i]);
        for (u32 next = i + 1; next < m_num_workers; ++next) {
            m_workers[next - 1] = ustl::move(m_workers[next]);
        }
        m_num_workers -= 1;
        return true;
    }
    return false;
}

auto EndpointDispatcher::workers() -> Workers {
    Workers open;
    // Dropped after the lock, as what attach() lets go of.
    Workers closed;
    // Asked under the lock whether they are open: a service that attaches the next ring before it
    // detaches and closes the last has an open one on the list at every moment.
    Guard const guard{m_workers_lock, IrqSave};
    for (u32 i = 0; i < m_num_workers; ++i) {
        auto ring = m_workers[i].lock();
        if (ring && ring->is_open()) {
            auto _ = open.push_back(ustl::move(ring));
        } else {
            auto _ = closed.push_back(ustl::move(ring));
        }
    }
    return open;
}
} // namespace ours::object
