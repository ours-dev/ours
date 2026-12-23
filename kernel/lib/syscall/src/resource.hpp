/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef SYSCALL_SRC_RESOURCE_HPP
#define SYSCALL_SRC_RESOURCE_HPP 1

#include <ours/resource.hpp>
#include <ours/status.hpp>
#include <ours/syscall.hpp>
#include <ours/types.hpp>

/// How a system call asks "may the caller do X" with the resource handle it was given:
/// vmo_replace_as_executable asks it for VMEX. The handle is looked up here, in the calling
/// process's table, and what the resource grants is ResourceDispatcher's to say. No right is
/// required of the handle: holding it is the capability.
namespace ours::syscall {
/// ResourceDispatcher::validate_range() of the resource |handle| names, with two answers more:
/// BadHandle when |handle| names nothing, and BadType when it names something other than a
/// resource.
[[nodiscard]]
auto check_resource_range(ours::Uandle handle, RsrcKind kind, u64 base, u64 size) -> Status;

/// ResourceDispatcher::validate_root() of the resource |handle| names, with the two answers more
/// that check_resource_range() gives.
[[nodiscard]]
auto check_resource_root(ours::Uandle handle, RsrcKind kind) -> Status;
} // namespace ours::syscall

#endif // SYSCALL_SRC_RESOURCE_HPP
