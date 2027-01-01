/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#include "publish.hpp"

#include <ours/object/handle_table.hpp>
#include <ours/object/process_dispatcher.hpp>

namespace ours::syscall {
auto publish(ustl::Box<object::Handle> handle, user_copy::UserOutPtr<ours::Uandle> const out)
    -> Status {
    if (!handle) {
        return Status::NoResource;
    }
    auto &table = object::ProcessDispatcher::current()->handle_table();
    if (auto const status = out.copy_to_user(table.value_of(*handle)); status != Status::Ok) {
        return status;
    }
    auto _ = table.add(ustl::move(handle));
    return Status::Ok;
}

auto publish(object::KernelHandle<object::Dispatcher> object, Rights const rights,
             user_copy::UserOutPtr<ours::Uandle> const out) -> Status {
    return publish(object::Handle::make(ustl::move(object), rights), out);
}

auto publish_pair(NewHandle first, NewHandle second) -> Status {
    auto first_handle = object::Handle::make(ustl::move(first.object), first.rights);
    if (!first_handle) {
        return Status::NoResource;
    }
    auto second_handle = object::Handle::make(ustl::move(second.object), second.rights);
    if (!second_handle) {
        return Status::NoResource;
    }

    // Both values before either handle: a fault on the second must not leave the first installed.
    auto &table = object::ProcessDispatcher::current()->handle_table();
    if (auto const status = first.out.copy_to_user(table.value_of(*first_handle));
        status != Status::Ok) {
        return status;
    }
    if (auto const status = second.out.copy_to_user(table.value_of(*second_handle));
        status != Status::Ok) {
        return status;
    }

    auto _ = table.add(ustl::move(first_handle));
    auto _ = table.add(ustl::move(second_handle));
    return Status::Ok;
}
} // namespace ours::syscall
