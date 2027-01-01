/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef SYSCALL_SRC_PUBLISH_HPP
#define SYSCALL_SRC_PUBLISH_HPP 1

#include <ours/object/dispatcher.hpp>
#include <ours/object/handle.hpp>
#include <ours/status.hpp>
#include <ours/types.hpp>
#include <user_copy/user_copy.hpp>
#include <ustl/box.hpp>

/// How a system call gives the program a new handle. The value goes out before the handle goes into
/// the calling process's table, so a call that fails leaves no handle the program could have used:
/// from the moment one is in the table, any thread of the process can find it, and taking it back
/// out would not undo that.
namespace ours::syscall {
/// An object to hand out, and where the program wants its handle's value.
struct NewHandle {
    object::KernelHandle<object::Dispatcher> object;
    Rights rights;
    user_copy::UserOutPtr<ours::Uandle> out;
};

/// Gives the program |handle|, which is in no table yet.
///
/// Returns:
///   - Ok: the handle is in the table and its value at |out|.
///   - NoResource: |handle| is empty, as Handle::make() answers at the quota.
///   - InvArgs: |out| cannot be written.
///
/// Post:
///   - After a failure the handle is destroyed.
[[nodiscard]]
auto publish(ustl::Box<object::Handle> handle, user_copy::UserOutPtr<ours::Uandle> out) -> Status;

/// Gives the program a handle to |object|, charged to the calling process.
///
/// Returns:
///   - Ok: the handle is in the table and its value at |out|.
///   - NoResource: the process is at its handle quota, or the arena is full.
///   - InvArgs: |out| cannot be written.
///
/// Post:
///   - After a failure the object has been told it lost its holder.
[[nodiscard]]
auto publish(object::KernelHandle<object::Dispatcher> object, Rights rights,
             user_copy::UserOutPtr<ours::Uandle> out) -> Status;

/// Gives the program both handles or neither.
///
/// Returns:
///   - Ok: both handles are in the table and both values are written.
///   - NoResource: the quota or the arena has no room for both.
///   - InvArgs: one of the values cannot be written.
///
/// Post:
///   - After a failure both objects have been told they lost their holder.
///   - After InvArgs the first value may be written, and names nothing.
[[nodiscard]]
auto publish_pair(NewHandle first, NewHandle second) -> Status;
} // namespace ours::syscall

#endif // SYSCALL_SRC_PUBLISH_HPP
