/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#include <ours/koid.hpp>
#include <ours/lockdep.hpp>
#include <ours/mm/alloc_flags.hpp>
#include <ours/object/handle_table.hpp>
#include <ours/object/port_dispatcher.hpp>
#include <ours/object/reply_name.hpp>

#include <algorithm>
#include <utility>

#include <heap/new.hpp>

namespace ours::object {
namespace {
    /// Every right that is defined: Mint is the highest.
    constexpr auto DEFINED_RIGHTS = (std::to_underlying(Rights::Mint) << 1) - 1;
} // namespace

auto RevocationTarget::revoke() -> Status {
    // The flag first, then the waits: a wait attached after cancel_badged() ran finds the flag set
    // (Dispatcher::attach_observer()).
    if (!badge->revoke()) {
        return Status::BadHandle;
    }
    object->cancel_badged(*badge);
    badge->cancel_calls();
    return Status::Ok;
}

HandleTable::HandleTable()
    : m_koid(KoIdGenerator::generate()), m_random(0), m_handles(), m_count(0) {}

HandleTable::~HandleTable() {
    auto _ = clean();
}

/// Closes every handle in the table, one at a time: each is taken out under the lock and destroyed
/// after it, because closing the last handle to an object runs its on_zero_handles(), which must
/// not happen under a table lock (see the class comment). One at a time, not by swapping the list
/// out, because a Handle is linked by an intrusive hook into exactly one list; the cost is a lock
/// round trip per handle, on a path taken once per process.
auto HandleTable::clean() -> u32 {
    u32 closed = 0;
    for (;;) {
        ustl::Box<Handle> handle;
        {
            Guard guard{m_lock};
            auto front = m_handles.front();
            if (!front) {
                break;
            }
            auto &raw = *front;
            auto _ = m_handles.erase(m_handles.iterator_to(raw));
            raw.set_table_koid(0);
            m_count -= 1;
            raw.dispatcher()->cancel(raw);
            handle = ustl::Box<Handle>::from_raw(&raw);
        }
        closed += 1;
    }
    return closed;
}

/// Where a handle value is minted: the encoding is arithmetic on the number,
/// and this is the only place the kernel makes a new ours::Uandle out of one.
/// A value a program passes in becomes an ours::Uandle in from_register()
/// (kernel/lib/syscall/src/argument.hpp), or as a handle array is copied from
/// user memory.
auto HandleTable::value_of(Handle const &handle) const -> ours::Uandle {
    return static_cast<ours::Uandle>(
        ((handle.base_value() << HANDLE_RESERVED_BITS) | HANDLE_FIXED_BITS_MASK) ^ m_random);
}

auto HandleTable::add(ustl::Box<Handle> handle) -> ours::Uandle {
    DEBUG_ASSERT(handle);
    auto const value = value_of(*handle);
    Guard guard{m_lock};
    link_locked(std::move(handle));
    return value;
}

auto HandleTable::link_locked(ustl::Box<Handle> handle) -> void {
    auto *const raw = handle.into_raw();
    DEBUG_ASSERT(raw->table_koid() == 0, "a handle is in at most one table");
    raw->set_table_koid(m_koid);
    m_handles.push_back(*raw);
    m_count += 1;
}

/// Takes |handle| out of this table and hands it to the caller: unlinked, table koid 0, its waits
/// ended. Every wait made through the handle ends here, as Cancelled: once the handle is gone from
/// this table nothing here can satisfy them, and a thread blocked in object_wait_one on a handle
/// another thread closed (or wrote into a channel) would otherwise sleep forever. Done under the
/// table lock, before anyone else can see the handle gone. A closed handle and a transferred one
/// both leave through this function, so no wait survives the handle leaving the process it was made
/// in.
auto HandleTable::unlink_locked(Handle *const handle) -> ustl::Box<Handle> {
    auto _ = m_handles.erase(m_handles.iterator_to(*handle));
    handle->set_table_koid(0);
    m_count -= 1;
    handle->dispatcher()->cancel(*handle);
    return ustl::Box<Handle>::from_raw(handle);
}

/// Takes the handle |value| names out, to be used: a revoked one is taken too, so that whatever
/// consumes handles consumes it, and is destroyed here, after the lock, and not handed out.
auto HandleTable::remove(ours::Uandle const value) -> ustl::Box<Handle> {
    auto taken = close(value);
    if (taken && taken->is_revoked()) {
        return ustl::Box<Handle>();
    }
    return taken;
}

auto HandleTable::close(ours::Uandle const value) -> ustl::Box<Handle> {
    Guard guard{m_lock};
    auto *const handle = lookup_any_locked(value);
    if (handle == nullptr) {
        return ustl::Box<Handle>();
    }
    return unlink_locked(handle);
}

/// Takes the handles |values| names out of this table for a message, in one
/// hold of the lock, into |out| (count entries; one per value).
///
/// Every handle found is removed, whatever else happens: a handle given to a
/// write is consumed, and one that fails a check below is not put back but
/// left in |out| for the caller to close with the rest. A value that names
/// nothing -- including a value named a second time, whose handle the first
/// removal already took -- leaves its slot empty. The first failure is the
/// answer, in the order the values were given:
///
///   BadHandle      the value names no handle here, or a revoked one, which is taken
///                  like the others;
///   AccessDenied   the handle lacks Transfer;
///   NotSupported   the handle is |channel| itself -- a channel end queued on
///                  its own peer would keep both ends alive through their own
///                  queues, and could never be closed from outside.
///
/// Removed first and checked after, so a check that fails cannot leave the
/// handle half-way.
auto HandleTable::remove_for_transfer(ours::Uandle const *const values, u32 const count,
                                      Dispatcher const *const channel, ustl::Box<Handle> *const out)
    -> Status {
    auto status = Status::Ok;
    auto const latch = [&status](Status const failure) {
        if (status == Status::Ok) {
            status = failure;
        }
    };

    Guard guard{m_lock};
    for (u32 i = 0; i < count; ++i) {
        auto *const handle = lookup_any_locked(values[i]);
        if (handle == nullptr) {
            latch(Status::BadHandle);
            continue;
        }
        out[i] = unlink_locked(handle);
        if (out[i]->is_revoked()) {
            latch(Status::BadHandle);
        } else if (!out[i]->has_rights(Rights::Transfer)) {
            latch(Status::AccessDenied);
        } else if (out[i]->dispatcher().as_ptr() == channel) {
            latch(Status::NotSupported);
        }
    }
    return status;
}

/// Checks, in this order, and answers with the first that fails:
///
///   BadHandle     |value| names no handle in this table;
///   AccessDenied  the handle lacks Duplicate;
///   InvArgs       |rights| asks for a right the handle does not have;
///   NoResource    the calling process is at its handle quota, or the arena
///                 is full.
///
/// Rights::SameRights means "the handle's own rights", and only as the whole
/// word: SameRights | Read is not "the same, plus Read" but a request for
/// bit 31, which no handle has, and fails the subset test like any other
/// right the handle lacks. Asking for exactly the handle's rights, or for
/// none at all, is allowed.
///
/// Under this table's lock from the lookup to the clone: the clone takes its
/// reference to the object from the source handle, which must not be closed
/// in between (Handle::clone()). The clone takes the arena's lock inside this
/// one -- table, then arena -- and the arena's lock takes nothing further.
auto HandleTable::get_untyped(ours::Uandle const value, ustl::Arc<Dispatcher> *const out,
                              Rights *const rights, ustl::Arc<Badge> *const badge) -> Status {
    Guard guard{m_lock};
    auto const *const handle = lookup_locked(value);
    if (handle == nullptr) {
        return Status::BadHandle;
    }
    *out = handle->dispatcher();
    *rights = handle->rights();
    if (badge != nullptr) {
        *badge = handle->badge();
    }
    return Status::Ok;
}

auto HandleTable::duplicate(ours::Uandle const value, Rights rights, ustl::Box<Handle> *const out)
    -> Status {
    if (is_reply_uandle(value)) {
        return Status::AccessDenied;
    }
    Guard guard{m_lock};
    auto *const source = lookup_locked(value);
    if (source == nullptr) {
        return Status::BadHandle;
    }
    if (!source->has_rights(Rights::Duplicate)) {
        return Status::AccessDenied;
    }
    if (rights == Rights::SameRights) {
        rights = source->rights();
    } else if (!source->has_rights(rights)) {
        return Status::InvArgs;
    }
    *out = Handle::clone({}, *source, rights);
    if (!*out) {
        return Status::NoResource;
    }
    return Status::Ok;
}

auto HandleTable::mint(ours::Uandle const value, Rights const mask, u64 const badge,
                       ustl::Box<Handle> *const out) -> Status {
    if (is_reply_uandle(value)) {
        return Status::AccessDenied;
    }
    Guard guard{m_lock};
    auto *const source = lookup_locked(value);
    if (source == nullptr) {
        return Status::BadHandle;
    }
    auto needed = Rights::Duplicate;
    if (badge != 0u) {
        needed = Rights::Mint;
    }
    if (!source->has_rights(needed)) {
        return Status::AccessDenied;
    }
    auto rights = source->rights();
    if (mask != Rights::SameRights) {
        if ((std::to_underlying(mask) & ~DEFINED_RIGHTS) != 0u) {
            return Status::InvArgs;
        }
        rights = rights & mask;
    }

    auto target = source->dispatcher()->mint_target();
    if (!target) {
        target = source->dispatcher();
    }
    if (badge == 0u) {
        *out = Handle::mint({}, *source, std::move(target), rights, source->badge());
    } else {
        auto made = ustl::Arc<Badge>::adopt(new (mm::ALLOC_KERNEL) Badge(badge));
        if (!made) {
            return Status::NoMemory;
        }
        *out =
            Handle::mint({}, *source, std::move(target), rights & ~Rights::Mint, std::move(made));
    }
    if (!*out) {
        return Status::NoResource;
    }
    return Status::Ok;
}

auto HandleTable::get_revocable(ours::Uandle const value, RevocationTarget *const out) -> Status {
    if (is_reply_uandle(value)) {
        return Status::AccessDenied;
    }
    Guard guard{m_lock};
    auto const *const handle = lookup_locked(value);
    if (handle == nullptr) {
        return Status::BadHandle;
    }
    if (!handle->has_rights(Rights::Destroy)) {
        return Status::AccessDenied;
    }
    if (!handle->badge()) {
        return Status::InvArgs;
    }
    out->badge = handle->badge();
    out->object = handle->dispatcher();
    return Status::Ok;
}

auto HandleTable::attach_observer(ours::Uandle const value, SignalObserver *const observer,
                                  Signals const signals, ustl::Arc<Dispatcher> *const object)
    -> Status {
    Guard guard{m_lock};
    auto *const handle = lookup_locked(value);
    if (handle == nullptr) {
        return Status::BadHandle;
    }
    if (!handle->has_rights(Rights::Wait)) {
        return Status::AccessDenied;
    }
    *object = handle->dispatcher();
    return (*object)->attach_observer(observer, *handle, signals);
}

auto HandleTable::attach_port_observer(ours::Uandle const value, ours::Uandle const port_value,
                                       u64 const key, Signals const signals,
                                       WaitAsyncOptions const options) -> Status {
    Guard guard{m_lock};

    auto *const port_handle = lookup_locked(port_value);
    if (port_handle == nullptr) {
        return Status::BadHandle;
    }
    if (!port_handle->dispatcher()->is<PortDispatcher>()) {
        return Status::BadType;
    }
    if (!port_handle->has_rights(Rights::Write)) {
        return Status::AccessDenied;
    }

    auto *const handle = lookup_locked(value);
    if (handle == nullptr) {
        return Status::BadHandle;
    }
    if (!handle->has_rights(Rights::Wait)) {
        return Status::AccessDenied;
    }

    // After both handles, so that a bad handle outranks a bad option, and
    // before anything is attached.
    if (options != WaitAsyncOptions::None) {
        return Status::InvArgs;
    }

    auto port = Dispatcher::downcast<PortDispatcher>(port_handle->dispatcher());

    // Allocated under the table lock: the handle has to stay in the table
    // until the observer is on the object, or a close in between would never
    // cancel it.
    auto &object = handle->dispatcher();
    auto &port_ref = *port.as_ptr_mut();
    auto *const observer =
        new (mm::ALLOC_KERNEL) PortObserver(std::move(port), object.as_ptr_mut(), key, signals);
    if (observer == nullptr) {
        return Status::NoMemory;
    }

    // Registered with the port, then, level-triggered, either queued at once
    // or linked on the object, all under the object's lock. Refused (the port
    // is at PORT_MAX_OBSERVERS, or the handle was revoked since the lookup),
    // it was never attached and is freed here.
    auto const status = object->attach_port_observer(observer, port_ref, *handle, signals);
    if (status != Status::Ok) {
        auto refused = ustl::Box<PortObserver>::from_raw(observer);
    }
    return status;
}

TA_NO_THREAD_SAFETY_ANALYSIS
HandleTable::Exchange::Exchange(std::span<HandleTable *const> const tables) {
    DEBUG_ASSERT(tables.size() <= MAX_TABLES, "{} tables in one exchange", tables.size());
    std::array<HandleTable *, MAX_TABLES> sorted{};
    auto const all = std::span{sorted}.first(tables.size());
    std::ranges::copy(tables, all.begin());
    std::ranges::sort(all);
    HandleTable const *last = nullptr;
    for (auto *const table: all) {
        if (table == last) {
            continue;
        }
        m_guards[m_num_guards].emplace(table->m_lock,
                                       LockOrder{reinterpret_cast<usize>(&table->m_lock)});
        m_num_guards += 1;
        last = table;
    }
}

TA_NO_THREAD_SAFETY_ANALYSIS
HandleTable::Exchange::~Exchange() {
    while (m_num_guards != 0) {
        m_num_guards -= 1;
        m_guards[m_num_guards].reset();
    }
}

auto HandleTable::Exchange::find(HandleTable &table, ours::Uandle const value) const -> Handle * {
    table.m_lock.assert_held();
    return table.lookup_locked(value);
}

auto HandleTable::Exchange::move(HandleTable &from, Handle &handle, HandleTable &to,
                                 Rights const rights) -> void {
    from.m_lock.assert_held();
    to.m_lock.assert_held();
    auto taken = from.unlink_locked(&handle);
    taken->narrow({}, rights);
    to.link_locked(std::move(taken));
}

auto HandleTable::Exchange::give(HandleTable &to, ustl::Box<Handle> handle) -> void {
    to.m_lock.assert_held();
    to.link_locked(std::move(handle));
}

auto HandleTable::lookup_locked(ours::Uandle const value) const -> Handle * {
    auto *const handle = lookup_any_locked(value);
    if (handle == nullptr || handle->is_revoked()) {
        return nullptr;
    }
    return handle;
}

auto HandleTable::lookup_any_locked(ours::Uandle const value) const -> Handle * {
    // Decoding is value_of() run backwards, arithmetic on the number.
    auto const number = std::to_underlying(value);

    // 1. The fixed bits.
    if ((number & HANDLE_FIXED_BITS_MASK) != HANDLE_FIXED_BITS_MASK) {
        return nullptr;
    }

    // 2. Undo this table's random, then drop the fixed bits.
    auto const base_value = (number ^ m_random) >> HANDLE_RESERVED_BITS;

    // 3 and 4. In the backed arena, and a live handle with this base value.
    auto *const handle = Handle::from_base_value(base_value);
    if (handle == nullptr) {
        return nullptr;
    }

    // 5. And it is one of ours.
    if (handle->table_koid() != m_koid) {
        return nullptr;
    }
    return handle;
}

} // namespace ours::object
