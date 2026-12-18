/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#include <syscall/handlers.hpp>

#include <logz4/log.hpp>
#include <ours/boot/options.hpp>
#include <ours/debug.hpp>
#include <ours/object/resource_dispatcher.hpp>
#include <ours/platform/debug_console.hpp>
#include <ours/resource.hpp>
#include <ours/status.hpp>
#include <ours/syscall.hpp>
#include <ours/types.hpp>

namespace ours::syscall {
auto debug_write(user_copy::UserInPtr<char const> const buffer, usize const length) -> Status {
    if (length == 0) {
        return Status::Ok;
    }
    if (length > MAX_DEBUG_WRITE) {
        return Status::OutOfRange;
    }

    // Into a kernel buffer first, and only then to the logger: the first touch of user memory must
    // not happen inside the logger with its lock held. A copy can fault, and on a SMAP CPU it does;
    // the fault handler's own log line would wait on the lock this CPU already holds. The rule is
    // general: a plain copy, which resolves its own fault, is never made under a spin lock or a
    // lock the fault path takes; a copy that has to run under one uses the *_capture_faults
    // variants (user_copy/user_copy.hpp).
    //
    // MAX_DEBUG_WRITE bounds the buffer, which makes a stack array the right place for it.
    char text[MAX_DEBUG_WRITE];
    if (auto const status = buffer.copy_array_from_user(text, length); status != Status::Ok) {
        return status;
    }

    // Straight to the sink, not through log::info(). std::format assembles into an output buffer
    // that heap-allocates once the line outgrows its inline array, and this kernel has no global
    // operator new, only a panic stub (kernel/lib/libc/cpp_dependencies.cpp:16), so a long write
    // through the formatter would panic the kernel from ring 3.
    //
    // Logger::write() is the sink's own entry point: logz4 hands it a fully assembled line and it
    // does no formatting, which is what bytes that are already bytes need. The output is the user's
    // and nothing else: no level prefix, no timestamp wrapped around a fragment of a line the
    // program intends to continue.
    log::get_global_logger().write(text, length);
    return Status::Ok;
}

auto debug_read(Uandle const resource, user_copy::UserOutPtr<char> const buffer, usize const length,
                user_copy::UserOutPtr<usize> const actual) -> Status {
    if (!ours::boot::options().debug_read()) {
        return Status::NotSupported;
    }
    if (auto const status =
            object::validate_ranged_resource(resource, RsrcKind::System, RSRC_SYSTEM_DEBUG_BASE, 1);
        status != Status::Ok) {
        return status;
    }
    if (length > MAX_DEBUG_READ) {
        return Status::OutOfRange;
    }

    usize bytes_read = 0;
    if (auto const status = actual.copy_to_user(bytes_read); status != Status::Ok) {
        return status;
    }
    if (length == 0) {
        return Status::Ok;
    }

    char text[MAX_DEBUG_READ];
    if (auto const status = platform::debug_console_read(text, length, &bytes_read);
        status != Status::Ok) {
        return status;
    }
    if (auto const status = buffer.copy_array_to_user(text, bytes_read); status != Status::Ok) {
        return status;
    }
    return actual.copy_to_user(bytes_read);
}
} // namespace ours::syscall
