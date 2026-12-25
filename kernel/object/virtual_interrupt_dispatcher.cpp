/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#include <ours/mm/alloc_flags.hpp>
#include <ours/object/virtual_interrupt_dispatcher.hpp>

#include <heap/new.hpp>

namespace ours::object {
constinit InterruptDispatcher::BackendOps const VirtualInterruptDispatcher::OPS{
    .unmask = [](InterruptDispatcher *const base) -> void {
        static_cast<Self *>(base)->sync_signals();
    },
    .unregister = nullptr,
    .destroy = [](InterruptDispatcher *const base) noexcept -> void {
        static_cast<Self *>(base)->~Self();
    },
};

VirtualInterruptDispatcher::VirtualInterruptDispatcher() : Base(Flags::Virtual, OPS) {}

auto VirtualInterruptDispatcher::create(KernelHandle<InterruptDispatcher> *const out,
                                        Rights *const rights, InterruptOptions const options)
    -> Status {
    if (options != InterruptOptions::Virtual) {
        return Status::InvArgs;
    }

    auto self = ustl::Arc<Self>::adopt(new (mm::ALLOC_KERNEL) Self());
    if (!self) {
        return Status::NoMemory;
    }
    // Nothing is owed yet. No handle exists, so no one can be told.
    self->sync_signals();
    *out = KernelHandle<InterruptDispatcher>(ustl::move(self));
    *rights = default_right();
    return Status::Ok;
}
} // namespace ours::object
