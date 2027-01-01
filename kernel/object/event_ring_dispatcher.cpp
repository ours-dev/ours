/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#include <ours/mm/alloc_flags.hpp>
#include <ours/object/event_ring_dispatcher.hpp>

#include <heap/new.hpp>

namespace ours::object {
EventRingDispatcher::EventRingDispatcher(u64 const ring_id,
                                         KernelHandle<EndpointDispatcher> endpoint,
                                         ustl::Arc<mm::VmObjectPaged> vmo,
                                         TeardownFn const teardown, void *const context)
    : m_ring_id(ring_id)
    , m_endpoint(ustl::move(endpoint))
    , m_vmo(ustl::move(vmo))
    , m_teardown(teardown)
    , m_context(context) {}

auto EventRingDispatcher::create(u64 const ring_id, KernelHandle<EndpointDispatcher> endpoint,
                                 ustl::Arc<mm::VmObjectPaged> vmo, TeardownFn const teardown,
                                 void *const context, KernelHandle<EventRingDispatcher> *const out,
                                 Rights *const rights) -> Status {
    if (ring_id == 0u || !endpoint.dispatcher() || !vmo || out == nullptr || rights == nullptr) {
        return Status::InvArgs;
    }
    auto self = ustl::Arc<Self>::adopt(new (mm::ALLOC_KERNEL) Self(
        ring_id, ustl::move(endpoint), ustl::move(vmo), teardown, context));
    if (!self) {
        return Status::NoMemory;
    }
    *rights = default_right();
    *out = adopt_new(ustl::move(self));
    return Status::Ok;
}

EventRingDispatcher::~EventRingDispatcher() {
    teardown_once();
}

auto EventRingDispatcher::teardown_once() -> void {
    if (!m_torn_down.exchange(true, std::memory_order_acq_rel) && m_teardown != nullptr) {
        m_teardown(m_context, m_ring_id);
    }
}

auto EventRingDispatcher::on_zero_handles() -> void {
    teardown_once();
}
} // namespace ours::object
