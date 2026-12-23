/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#include "resource.hpp"

#include <ours/object/handle_table.hpp>
#include <ours/object/process_dispatcher.hpp>
#include <ours/object/resource_dispatcher.hpp>

namespace ours::syscall {
using object::ProcessDispatcher;
using object::ResourceDispatcher;

namespace {
    /// The resource |handle| names in the calling process's table, or BadHandle or BadType.
    auto resource_of(ours::Uandle const handle, ustl::Arc<ResourceDispatcher> *const out)
        -> Status {
        return ProcessDispatcher::current()->handle_table().get_dispatcher(handle, Rights::None,
                                                                           out);
    }
} // namespace

auto check_resource_range(ours::Uandle const handle, RsrcKind const kind, u64 const base,
                          u64 const size) -> Status {
    ustl::Arc<ResourceDispatcher> resource;
    if (auto const status = resource_of(handle, &resource); status != Status::Ok) {
        return status;
    }
    return resource->validate_range(kind, base, size);
}

auto check_resource_root(ours::Uandle const handle, RsrcKind const kind) -> Status {
    ustl::Arc<ResourceDispatcher> resource;
    if (auto const status = resource_of(handle, &resource); status != Status::Ok) {
        return status;
    }
    return resource->validate_root(kind);
}
} // namespace ours::syscall
