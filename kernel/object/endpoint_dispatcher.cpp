/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#include <ours/mm/alloc_flags.hpp>
#include <ours/object/endpoint_dispatcher.hpp>

#include <heap/new.hpp>

namespace ours::object {
auto EndpointDispatcher::create(KernelHandle<EndpointDispatcher> *const out, Rights *const rights)
    -> Status {
    auto self = ustl::Arc<Self>::adopt(new (mm::ALLOC_KERNEL) Self());
    if (!self) {
        return Status::NoMemory;
    }
    *rights = default_right();
    *out = KernelHandle<EndpointDispatcher>(ustl::move(self));
    return Status::Ok;
}

auto EndpointDispatcher::detach(u64 const worker) -> bool {
    Guard guard{get_lock()};
    auto const count = m_count.load(std::memory_order_relaxed);
    for (u32 i = 0; i < count; ++i) {
        if (m_workers[i].load(std::memory_order_relaxed) != worker) {
            continue;
        }
        for (u32 j = i + 1u; j < count; ++j) {
            m_workers[j - 1u].store(m_workers[j].load(std::memory_order_relaxed),
                                    std::memory_order_release);
        }
        publish_locked(count - 1u);
        return true;
    }
    return false;
}
} // namespace ours::object
