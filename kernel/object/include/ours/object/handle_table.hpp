/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef OURS_OBJECT_HANDLE_TABLE_HPP
#define OURS_OBJECT_HANDLE_TABLE_HPP 1

#include <ours/lockdep.hpp>
#include <ours/object.hpp>
#include <ours/object/dispatcher.hpp>
#include <ours/object/handle.hpp>
#include <ours/status.hpp>
#include <ours/sync/mutex.hpp>
#include <ours/task/irq_rcu.hpp>
#include <ours/types.hpp>

#include <atomic>

#include <ustl/box.hpp>
#include <ustl/rc.hpp>
#include <ustl/util/noncopyable.hpp>

namespace ours::object {
/// What revoking a badge acts on, taken from a handle that may revoke it
/// (HandleTable::get_revocable()). Apart from the handle, so that a caller can check its other
/// arguments between the two, with no lock held.
struct RevocationTarget {
    ustl::Arc<Badge> badge;
    ustl::Arc<Dispatcher> object;

    /// Cuts off every handle of the badge and ends the waits made through them, as closing each
    /// would. BadHandle when the badge is already revoked: of two revokers one does it.
    [[nodiscard]]
    auto revoke() -> Status;
};

/// The handles one process holds, and the only way from a handle value in a register to the object
/// it names. The Handles themselves live in the system-wide arena (handle.hpp); a table only links
/// the ones that are its own and answers for them. A value resolves here after five checks
/// (docs/architecture/object/handle-lookup.md), each of which stops a different thing:
///
///   1. the low two bits are both set: rules out zero and small integers made up by hand;
///   2. XOR with this table's random value: a program cannot compute another's values or
///      read the arena layout off its own (the random is zero until there is a CPRNG to
///      draw it from);
///   3. the index lies in the backed part of the arena;
///   4. the slot holds a live handle with exactly this base value: a value kept after
///      close() fails here once the slot is reused;
///   5. that handle is in *this* table: process A's values do not resolve in process B.
///
/// Every failure is BadHandle; which check failed is not the caller's business. A handle that
/// resolves but is the wrong kind of object is BadType, and one that lacks a right is AccessDenied,
/// in that order.
///
/// Locking: one Mutex per table. No Handle is ever destroyed under it, because destroying the last
/// handle to an object runs its on_zero_handles(), which may take that object's lock; remove()
/// hands the handle back and the caller lets it go after the lock is released.
///
/// Borrowing: while one thread is the only one that takes handles out, that thread may read one
/// with no lock and no reference (may_borrow(), borrow()). share() ends that for good, and has to
/// return before any other thread takes a handle out. Adding a handle needs no share().
class HandleTable: public ustl::RefCounted<HandleTable, ustl::sync::ThreadSafePolicy> {
    using Self = HandleTable;

  public:
    HandleTable();
    ~HandleTable();

    [[nodiscard]]
    auto koid() const -> KoId {
        return m_koid;
    }

    /// The value a program will name |handle| by once it is in this table.
    ///
    /// A pure function of the handle's base value and this table's random,
    /// which is what lets a system call work out an out-parameter's value,
    /// copy it to the caller, and only then install the handle: if the copy
    /// fails, nothing was ever visible and nothing has to be taken back.
    [[nodiscard]]
    auto value_of(Handle const &handle) const -> ours::Uandle;

    /// Installs |handle| and returns its value.
    auto add(ustl::Box<Handle> handle) -> ours::Uandle;

    /// Closes every handle in the table and says how many there were. The
    /// table stays usable -- it is simply empty -- which is what a process
    /// needs when it dies: its handles go at once, while the table itself
    /// lives on with the process object.
    auto clean() -> u32;

    /// Takes the handle named |value| out of this table; empty if |value|
    /// names nothing here. The caller owns the handle now, and destroying it
    /// -- which closes it -- happens outside this table's lock.
    [[nodiscard]]
    auto remove(ours::Uandle value) -> ustl::Box<Handle>;

    /// Takes the handle |value| names out, revoked or not, for the caller to destroy or to put
    /// back: closing is the one thing a revoked handle still allows. Empty when the value names
    /// nothing.
    [[nodiscard]]
    auto close(ours::Uandle value) -> ustl::Box<Handle>;

    /// A copy of |value|'s handle with the rights of it that |mask| also names (SameRights, alone,
    /// means all of them), for the caller to add. With |badge| not zero the copy is stamped with a
    /// new badge and loses Mint; with zero it keeps the source's badge. BadHandle; AccessDenied
    /// without Mint for a badge, without Duplicate for none; InvArgs for a mask that names no
    /// right; NoMemory; NoResource.
    [[nodiscard]]
    auto mint(ours::Uandle value, Rights mask, u64 badge, ustl::Box<Handle> *out) -> Status;

    /// What revoking through |value| would act on. BadHandle; AccessDenied without Destroy;
    /// InvArgs for a handle with no badge.
    [[nodiscard]]
    auto get_revocable(ours::Uandle value, RevocationTarget *out) -> Status;

    /// Takes the |count| handles |values| names out of this table, for a
    /// message written to |channel|; see the definition. Every handle found
    /// is removed and ends up in |out|, whatever the answer.
    [[nodiscard]]
    auto remove_for_transfer(ours::Uandle const *values, u32 count, Dispatcher const *channel,
                             ustl::Box<Handle> *out) -> Status;

    /// Takes the handle named |value| out of this table, provided it names a T,
    /// and puts it in |out|, which has to be empty: BadHandle for a value that
    /// names nothing, BadType for one that names something else, and then the
    /// table is as it was. The kind is looked at and the handle taken in one
    /// hold of the lock, so that what was looked at is what is taken. For a call
    /// that consumes a handle only when it is the right one.
    template <typename T>
    [[nodiscard]]
    auto remove_as(ours::Uandle const value, ustl::Box<Handle> *const out) -> Status {
        DEBUG_ASSERT(!*out, "remove_as() would drop a handle under the table's lock");
        Guard guard{m_lock};
        auto *const handle = lookup_locked(value);
        if (handle == nullptr) {
            return Status::BadHandle;
        }
        if (!handle->dispatcher().template downcast<T>()) {
            return Status::BadType;
        }
        *out = unlink_locked(handle);
        return Status::Ok;
    }

    /// The object |value| names, as a T, provided the handle grants every
    /// right in |required|.
    template <typename T>
    [[nodiscard]]
    auto get_dispatcher(ours::Uandle const value, Rights const required, ustl::Arc<T> *const out)
        -> Status {
        Rights ignored = Rights::None;
        return get_dispatcher_with_rights(value, required, out, &ignored);
    }

    /// get_dispatcher(), and the handle's rights into |rights|: for a call
    /// that hands out a new handle whose rights derive from the one it was
    /// given (vmo_create_child). Read under the same lock as the lookup, so
    /// the rights are the ones of the handle the object was found through.
    template <typename T>
    [[nodiscard]]
    auto get_dispatcher_with_rights(ours::Uandle const value, Rights const required,
                                    ustl::Arc<T> *const out, Rights *const rights) -> Status {
        Guard guard{m_lock};
        auto const *const handle = lookup_locked(value);
        if (handle == nullptr) {
            return Status::BadHandle;
        }
        auto typed = handle->dispatcher().template downcast<T>();
        if (!typed) {
            return Status::BadType;
        }
        if (!handle->has_rights(required)) {
            return Status::AccessDenied;
        }
        *out = ustl::move(typed);
        *rights = handle->rights();
        return Status::Ok;
    }

    /// The object |value| names, of whatever type, and the handle's rights
    /// into |rights|: for object_get_info(HandleBasic), which asks for no
    /// type and no right, since it only says what the caller's own handle is.
    /// |badge|, when asked for, is the handle's, empty for one with none.
    [[nodiscard]]
    auto get_untyped(ours::Uandle value, ustl::Arc<Dispatcher> *out, Rights *rights,
                     ustl::Arc<Badge> *badge = nullptr) -> Status;

    /// A second handle to the object |value| names, with |rights|, into
    /// |out|, for uandle_duplicate; see the definition. The duplicate is in
    /// no table yet: the caller works out its value (value_of()), copies it
    /// to the program, and only then add()s it.
    [[nodiscard]]
    auto duplicate(ours::Uandle value, Rights rights, ustl::Box<Handle> *out) -> Status;

    /// Starts |observer| watching the object |value| names for |signals|,
    /// provided the handle grants Wait, and reports the object in |object| so
    /// the caller can stop watching later.
    ///
    /// Under this table's lock, and that is the point of it being a verb here
    /// rather than a lookup followed by an attach: the handle cannot leave the
    /// table between being found and being watched through. One that leaves
    /// after -- closed, or consumed by a call such as channel_write -- cancels
    /// the observer instead (unlink_locked() calls Dispatcher::cancel()).
    /// Lock order: this table, then the object -- as everywhere else.
    auto attach_observer(ours::Uandle value, SignalObserver *observer, Signals signals,
                         ustl::Arc<Dispatcher> *object) -> Status;

    /// object_wait_async: starts a one-shot wait for |signals| on the object
    /// |value| names, delivered to the port |port| names as a SignalOne packet
    /// with |key|.
    ///
    /// Both handles are resolved in one hold of this table's lock, the port's
    /// first, so that a racing close of either behaves as if it came wholly
    /// before or wholly after this call. The answers, in order (design 4.5):
    /// BadHandle, BadType and AccessDenied (Write) for the port; BadHandle and
    /// AccessDenied (Wait) for the object; InvArgs for |options|; NoMemory;
    /// NoResource when the port already has PORT_MAX_OBSERVERS live
    /// observers. Nothing is attached until all of them pass, because a wait
    /// attached and then taken back could already have queued its packet; an
    /// observer the port refuses is freed here.
    auto attach_port_observer(ours::Uandle value, ours::Uandle port, u64 key, Signals signals,
                              WaitAsyncOptions options) -> Status;

    /// Whether borrowing from this table has ended. Never goes back.
    [[nodiscard]]
    auto is_shared() const -> bool {
        return m_shared.load(std::memory_order_acquire);
    }

    /// Ends borrowing, and returns once every borrow that began before the call has ended. Has
    /// the constraints of task::irq_rcu_synchronize(), which it calls.
    auto share() -> void;

    /// Whether the calling thread may borrow() for as long as |guard| is open. Only a thread of
    /// the process whose table this is may ask.
    [[nodiscard]]
    auto may_borrow(task::IrqRcuReadGuard const &) const -> bool {
        return !is_shared();
    }

    /// The handle |value| names, read with no lock and no reference; null when it names none
    /// here or a revoked one. Only after may_borrow() answered true under the same guard, and
    /// the handle and its object are used only while that guard is open.
    [[nodiscard]]
    auto borrow(task::IrqRcuReadGuard const &, ours::Uandle value) const -> Handle *;

  private:
    /// The five checks, for a caller that keeps the handle from being taken out meanwhile.
    [[nodiscard]]
    auto find(ours::Uandle value) const -> Handle *;

    /// The five checks. Null when any of them fails.
    /// The handle |value| names in this table, if it can be used: a revoked one is not found.
    [[nodiscard]]
    TA_REQUIRES(m_lock) auto lookup_locked(ours::Uandle value) const -> Handle *;

    /// The same, revoked or not, for the paths that only take the handle away.
    [[nodiscard]]
    TA_REQUIRES(m_lock) auto lookup_any_locked(ours::Uandle value) const -> Handle *;

    /// Takes |handle|, which is in this table, out of it; see the definition.
    TA_REQUIRES(m_lock) auto unlink_locked(Handle *handle) -> ustl::Box<Handle>;

    USTL_NO_MOVEABLE_AND_COPYABLE(HandleTable);

    /// What every handle in this table carries as its table koid -- the fifth
    /// check, which keeps one process's values from resolving in another.
    KoId m_koid;

    /// Pre-shifted left by HANDLE_RESERVED_BITS, so that the XOR in
    /// value_of() and lookup_locked() leaves the two fixed low bits alone.
    /// Zero until there is a CPRNG to draw it from; the other four checks do
    /// not depend on it.
    u32 const m_random;

    /// No borrow begins once this is set; m_share_done says that those begun before have ended,
    /// which a second caller of share() must not take for granted while the first still waits.
    std::atomic<bool> m_shared{false};
    std::atomic<bool> m_share_done{false};

    mutable lockdep::Lock<sync::Mutex> m_lock{lockdep::lock_class<struct HandleTableLock>()};
    Handle::TableList m_handles TA_GUARDED(m_lock);
    u32 m_count TA_GUARDED(m_lock);
};
} // namespace ours::object

#endif // #ifndef OURS_OBJECT_HANDLE_TABLE_HPP