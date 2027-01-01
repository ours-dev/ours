/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#include <syscall/handlers.hpp>

#include "publish.hpp"
#include <event_ring_k/cap_uandle.hpp>
#include <event_ring_k/event_broker.hpp>
#include <ours/object/handle_table.hpp>
#include <ours/object/process_dispatcher.hpp>
#include <ours/status.hpp>
#include <ours/types.hpp>

namespace ours::syscall {
auto uandle_close(ours::Uandle const handle) -> Status {
    // Invalid is accepted as a no-op: it lets a program close a slot it may
    // or may not have filled without asking first, which is what every
    // cleanup path wants.
    if (handle == ours::Uandle::Invalid) {
        return Status::Ok;
    }

    // Never null here: syscall_dispatch() refuses any trap that does not come
    // from a user process's vDSO before a handler runs.
    auto *const process = object::ProcessDispatcher::current();

    if (event_ring_k::is_reply_uandle(handle)) {
        return event_ring_k::EventBroker::global().cancel_reply_handle(process->handle_table(),
                                                                       handle);
    }

    // remove() returns the object::Handle rather than destroying it, and it
    // goes out of scope at the end of this statement -- after the table's
    // lock was released inside remove(). Destroying the last handle to an
    // object runs its on_zero_handles(), which may take locks of its own; the
    // table's lock must not be held around that.
    auto closed = process->handle_table().close(handle);
    if (!closed) {
        return Status::BadHandle;
    }
    return Status::Ok;
}

/// The checks and the copy are the table's (HandleTable::duplicate(), under its lock). A duplicate
/// that cannot be published dies after every lock.
auto uandle_duplicate(ours::Uandle const handle, Rights const rights,
                      user_copy::UserOutPtr<ours::Uandle> const out) -> Status {
    if (event_ring_k::is_reply_uandle(handle)) {
        return Status::AccessDenied;
    }

    auto *const process = object::ProcessDispatcher::current();
    auto &table = process->handle_table();
    ustl::Box<object::Handle> duplicate;
    if (auto const status = table.duplicate(handle, rights, &duplicate); status != Status::Ok) {
        return status;
    }
    return publish(ustl::move(duplicate), out);
}
} // namespace ours::syscall
