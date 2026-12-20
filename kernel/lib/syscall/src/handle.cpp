/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#include <syscall/handlers.hpp>

#include <event_ring_k/engine.hpp>
#include <ours/event_ring.hpp>
#include <ours/object/handle_table.hpp>
#include <ours/object/process_dispatcher.hpp>
#include <ours/status.hpp>
#include <ours/types.hpp>

namespace ours::syscall {
auto handle_close(ours::Uandle const handle) -> Status {
    // Invalid is accepted as a no-op: it lets a program close a slot it may
    // or may not have filled without asking first, which is what every
    // cleanup path wants.
    if (handle == ours::Uandle::Invalid) {
        return Status::Ok;
    }

    // Never null here: syscall_dispatch() refuses any trap that does not come
    // from a user process's vDSO before a handler runs.
    auto *const process = object::ProcessDispatcher::current();

    if (ours::is_cap_uandle(handle)) {
        auto const before_tok = process->sandbox_token();
        auto cached_tok = before_tok;
        auto const st = event_ring_k::KernelRingEngine::global().revoke_cap(
            process->koid(), ours::uandle_to_cap(handle), CapToken::Invalid, &cached_tok);
        if (cached_tok != 0 && cached_tok != before_tok) {
            process->set_sandbox_token(cached_tok);
        }
        return st;
    }

    // remove() returns the object::Handle rather than destroying it, and it
    // goes out of scope at the end of this statement -- after the table's
    // lock was released inside remove(). Destroying the last handle to an
    // object runs its on_zero_handles(), which may take locks of its own; the
    // table's lock must not be held around that.
    auto closed = process->handle_table().remove(handle);
    if (!closed) {
        return Status::BadHandle;
    }
    return Status::Ok;
}

/// The checks and the copy are the table's (HandleTable::duplicate(), under its lock); this handler
/// does the out-parameter in the order of design 4.1: the new handle's value is worked out and
/// written to the program first, and the handle goes into the table only after that write has
/// worked. A write that faults drops the duplicate here, after every lock, and nothing was ever
/// visible.
///
/// The other order (add the handle, then copy its value out) would leave a handle in the table
/// whose value the program never learned whenever the copy faults, and taking it back out would not
/// undo that: from the moment it went in, any thread of the process could have found and used it.
auto handle_duplicate(ours::Uandle const handle, Rights const rights,
                      user_copy::UserOutPtr<ours::Uandle> const out) -> Status {
    auto &table = object::ProcessDispatcher::current()->handle_table();
    ustl::Box<object::Handle> duplicate;
    if (auto const status = table.duplicate(handle, rights, &duplicate); status != Status::Ok) {
        return status;
    }
    if (auto const status = out.copy_to_user(table.value_of(*duplicate)); status != Status::Ok) {
        return status;
    }
    auto _ = table.add(ustl::move(duplicate));
    return Status::Ok;
}
} // namespace ours::syscall
