/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef OURS_OBJECT_DISPATCHER_HPP
#define OURS_OBJECT_DISPATCHER_HPP 1

#include <ours/compiler.hpp>
#include <ours/lockdep.hpp>
#include <ours/object/observer.hpp>
#include <ours/object/types.hpp>
#include <ours/rights.hpp>
#include <ours/signals.hpp>
#include <ours/sync/mutex.hpp>
#include <ours/types.hpp>

#include <atomic>

#include <cstdint>

#include <gktl/canary.hpp>
#include <ktl/name.hpp>
#include <ustl/collections/intrusive/slist.hpp>
#include <ustl/option.hpp>
#include <ustl/rc.hpp>

namespace ours::object {
class Badge;
class Handle;
template <typename KernelObject>
class KernelHandle;

class Dispatcher: public ustl::RefCounted<Dispatcher, ustl::sync::ThreadSafePolicy> {
    using Self = Dispatcher;
    using Base = ustl::RefCounted<Dispatcher, ustl::sync::ThreadSafePolicy>;

  public:
    auto koid() const -> KoId {
        return m_koid;
    }

    /// The class of this object, fixed at construction.
    [[nodiscard]]
    FORCE_INLINE
    auto kind() const -> DispatcherKind {
        return m_kind;
    }

    /// The ABI type of this object, which its class decides.
    [[nodiscard]]
    FORCE_INLINE
    auto type() const -> ObjectType {
        return DispatcherRegistry::object_type_of(m_kind);
    }

    /// Whether this object is a T: of that class, or of that family.
    template <RegisteredDispatcher T>
    [[nodiscard]]
    FORCE_INLINE
    auto is() const -> bool {
        return DispatcherRegistry::is_a<T>(m_kind);
    }

    /// Returns this object as a T, or nullptr when it is not one.
    template <RegisteredDispatcher T>
    [[nodiscard]]
    FORCE_INLINE
    auto as() const -> T const * {
        if (!is<T>()) {
            return nullptr;
        }
        return static_cast<T const *>(this);
    }

    /// Returns this object as a T to change, or nullptr when it is not one.
    template <RegisteredDispatcher T>
    [[nodiscard]]
    FORCE_INLINE
    auto as_mut() -> T * {
        if (!is<T>()) {
            return nullptr;
        }
        return static_cast<T *>(this);
    }

    /// Returns a retained Arc<T> when |dispatcher| names a T, or an empty Arc otherwise.
    template <RegisteredDispatcher T>
    [[nodiscard]]
    static auto downcast(ustl::Arc<Dispatcher> &dispatcher) noexcept -> ustl::Arc<T> {
        if (!dispatcher) {
            return {};
        }
        auto *const concrete = dispatcher->as_mut<T>();
        if (concrete == nullptr) {
            return {};
        }
        return ustl::Arc<T>::adopt(concrete);
    }

    /// Transfers ownership into an Arc<T> when |dispatcher| names a T, with no reference-count
    /// changes.
    ///
    /// Behavior: returns an empty Arc and leaves |dispatcher| untouched when null or another kind.
    template <RegisteredDispatcher T>
    [[nodiscard]]
    static auto downcast(ustl::Arc<Dispatcher> &&dispatcher) noexcept -> ustl::Arc<T> {
        if (!dispatcher || !dispatcher->is<T>()) {
            return {};
        }
        return ustl::Arc<T>::from_raw(static_cast<T *>(dispatcher.into_raw()));
    }

    auto get_lock() -> lockdep::Lock<sync::Mutex> & {
        return m_lock;
    }

    /// Makes the first holder of |fresh|, which nobody holds a handle to.
    ///
    /// Behavior: a holder is a KernelHandle or a Handle. The object is told when the last one goes
    /// (on_zero_handles()), and a plain reference to it is no holder.
    ///
    /// Returns:
    ///   - the holder; one that is empty when |fresh| is.
    ///
    /// Pre:
    ///   - the object has no holder.
    template <typename T>
    [[nodiscard]]
    static auto adopt_new(ustl::Arc<T> fresh) -> KernelHandle<T>;

    /// How many holders the object has, the kernel's own among them.
    ///
    /// Behavior: a snapshot, which another thread may change the moment it is read.
    [[nodiscard]]
    auto handle_count() const -> u32 {
        return m_handle_count.load(std::memory_order_relaxed);
    }

    /// Starts |observer| watching for any of |signals| through |handle|, until that closes or its
    /// badge is revoked.
    ///
    /// Behavior: level-triggered: if one of them is already asserted the observer is told at once
    /// (on_match) and is never linked, or a waiter that came after the signal went up would wait
    /// for a change that already happened. The badge is asked under this object's lock, which a
    /// revoker takes after it has set the flag: either it finds the observer here and ends it, or
    /// the flag is seen here.
    ///
    /// Returns:
    ///   - Ok: the observer watches, or has been told.
    ///   - BadHandle: the badge of |handle| is revoked. The observer was told nothing.
    auto attach_observer(SignalObserver *observer, Handle const &handle, Signals signals) -> Status;

    /// Does attach_observer() for an object_wait_async observer, which is registered with |port| first.
    ///
    /// Behavior: under this object's lock, because a port closing on another CPU tears its
    /// registered observers down by taking each off its object. Registered and linked in one hold
    /// of the lock, the observer is either not yet known to the port or already on this object's
    /// list, never one without the other.
    ///
    /// Returns:
    ///   - Ok: the observer watches, or its packet is queued.
    ///   - BadHandle: the badge of |handle| is revoked, or the port has no handles left.
    ///   - NoResource: PORT_MAX_OBSERVERS are live on the port.
    ///
    /// Post:
    ///   - After a failure nothing is attached or queued, and the caller still owns |observer|.
    auto attach_port_observer(PortObserver *observer, PortDispatcher &port, Handle const &handle,
                              Signals signals) -> Status;

    /// Stops |observer| watching, if it still is, and reports the signals
    /// asserted now.
    auto detach_observer(SignalObserver *, Signals *) -> Status;

    /// Clears |clear|, then sets |set|, and tells every observer the result
    /// matches. Nothing is told when the set of signals did not change.
    ///
    /// Thread context only: the lock is a Mutex. A producer in interrupt
    /// context (a timer, an interrupt object) is meant to defer to a DPC.
    auto update_state(Signals clear, Signals set) -> void;

    /// Ends every observation that was made through |handle|: the handle is
    /// leaving its process's table -- closed, or consumed by a call that takes
    /// it (channel_write, process_start, ...) -- and nothing there can satisfy
    /// a wait through it any more. Each such observer is told on_cancel().
    /// HandleTable calls it, from unlink_locked() and from clean(), under the
    /// table's lock; ~Handle calls it again as the handle dies, with no lock
    /// held, and normally finds nothing left to cancel.
    auto cancel(Handle const &handle) -> void;

    /// cancel() for every handle that carries |badge|, which has been revoked.
    auto cancel_badged(Badge const &badge) -> void;

    /// The signals asserted right now. A snapshot: they may change the moment
    /// this returns.
    [[nodiscard]]
    auto signals() const -> Signals {
        return m_signals.load(std::memory_order_acquire);
    }

    /// The object a mint from a handle to this one yields a handle to, or empty for this object.
    ///
    /// Behavior: an EventRing returns its endpoint so that senders do not keep a dead receiver
    /// alive.
    [[nodiscard]]
    auto mint_target() -> ustl::Arc<Dispatcher>;

    /// The koid of the object this one is bound to from its creation, or zero when unbound.
    ///
    /// Behavior: read with no lock held; every concrete dispatcher answers from a link fixed before
    /// the object was reachable.
    [[nodiscard]]
    auto related_koid() const -> KoId;

    /// ustl's recycle hook: the last reference to this object is gone. It is
    /// destroyed here, or -- when the calling thread is already destroying
    /// one -- queued for that outer deletion to destroy after it. Public
    /// because ustl::RefCounted::release() has to see it; nothing else calls
    /// it. See the definition.
    static auto rc_recycle(Dispatcher *object) noexcept -> void;

    /// Runs the concrete dispatcher's destructor via the compile-time registry without a vtable.
    ///
    /// Behavior: public solely for `ustl::RefCounted::destroy()`; callers must not invoke it.
    static auto rc_destroy(Dispatcher *object) noexcept -> void;

  protected:
    /// RefCounted::destroy() calls ~T() when the last reference goes; the
    /// destructor stays protected otherwise, as MemCache and VmAspace do.
    friend class ustl::RefCounted<Dispatcher, ustl::sync::ThreadSafePolicy>;

    /// Whether an object of this class lives on with no holder, and can be given one again: a job,
    /// a process or a thread, which its parent can still find.
    [[nodiscard]]
    auto outlives_its_holders() const -> bool;

    /// Has |observer| watch for |signals| through |handle|, or tells it at once.
    TA_REQUIRES(get_lock())
    auto watch_locked(SignalObserver &observer, Handle const &handle, Signals signals) -> void;

    /// Ends every observation |ends| answers true for.
    template <typename Predicate>
    auto cancel_if(Predicate &&ends) -> void;

    TA_REQUIRES(get_lock())
    auto notify_observers_locked(Signals signals) -> void;

    /// update_state() for a caller that already holds get_lock(), as a
    /// channel does when it queues a message and raises READABLE in one step.
    TA_REQUIRES(get_lock())
    auto update_state_locked(Signals clear, Signals set) -> void;

    template <typename Tag, lockdep::ValidationOptions Options = lockdep::ValidationOptions::None>
    Dispatcher(u32 magic, DispatcherKind kind, lockdep::LockClassName<Tag, Options> cls)
        : m_canary(magic)
        , m_kind(kind)
        , m_koid(next_koid())
        , m_lock(cls)
        , m_handle_count()
        , m_signals(Signals::None) {}

    ~Dispatcher();

    static auto next_koid() -> KoId;

    gktl::Canary m_canary;
    DispatcherKind const m_kind;
    KoId m_koid;
    lockdep::Lock<sync::Mutex> m_lock;
    std::atomic<u32> m_handle_count;
    std::atomic<Signals> m_signals;

    SignalObserver::List m_observers TA_GUARDED(get_lock());

  private:
    // The two kinds of holder, which alone move the count.
    friend class Handle;
    template <typename KernelObject>
    friend class KernelHandle;

    /// Counts the first holder of a new object.
    auto take_first_holder() -> void;

    /// Counts one more holder.
    ///
    /// Returns:
    ///   - false: the object has lost its last holder, and does not outlive that. Nothing changed.
    [[nodiscard]]
    auto add_holder() -> bool;

    /// Counts one holder less, and tells the object when that was the last.
    auto drop_holder() -> void;

    /// Runs the concrete dispatcher's teardown hook when its last holder goes.
    auto on_zero_handles() -> void;

    /// Links this object into the deleting thread's pending list while it
    /// waits there (rc_recycle()). Unlinked otherwise: an object is only ever
    /// linked after its last reference is gone, and is taken off the list
    /// before it is destroyed, which the hook checks as it is destroyed.
    ustl::collections::intrusive::SlistMemberHook<> m_deletion_hook;
    USTL_DECLARE_HOOK_OPTION(Dispatcher, m_deletion_hook, DeletionOption);

    /// A thread's pending deletions, pushed and popped at the front.
    USTL_DECLARE_SLIST(Dispatcher, DeletionList, Dispatcher::DeletionOption);
    friend struct PendingDeletions;
};

/// The objects a thread has been handed to delete while it was already deleting
/// one (Dispatcher::rc_recycle()).
struct PendingDeletions final {
    constexpr static auto THREAD_SLOT = task::ThreadSlot::PendingDeletions;

    Dispatcher::DeletionList list;
};

template <typename Derived, Rights DefaultRights, Signals ExtraSignals = Signals::None>
class SoloDispatcher: public Dispatcher {
    using Base = Dispatcher;
    using Self = SoloDispatcher;

  public:
    constexpr static auto default_right() -> Rights {
        return DefaultRights;
    }

    /// The canary is seeded with the concrete type's own magic, so that a
    /// method of that type checks it with m_canary.verify<Self>().
    SoloDispatcher()
        : Base(gktl::magic<Derived>(), DispatcherRegistry::kind_of<Derived>(),
               lockdep::lock_class<Derived>) {
        static_assert(!std::is_polymorphic_v<Derived>, "Dispatcher must not have a vtable");
    }

    ~SoloDispatcher() = default;
};

/// The lock two peered objects share, the two ends of one channel. Every operation on a peered
/// object touches both ends (a write queues on the peer and raises the peer's READABLE; a close
/// clears the peer's WRITABLE), and one lock for the pair makes each a single step the other end
/// never sees half done. The holder lock guards the pair's state; each end keeps its own Dispatcher
/// lock for signals and observers; the order between them is fixed, holder first (design 2.4 defers
/// having each end's get_lock() return the holder's).
class PeerHolder final: public ustl::RefCounted<PeerHolder, ustl::sync::ThreadSafePolicy> {
  public:
    PeerHolder() = default;

    /// const, with the lock mutable, because the ends hold the holder through
    /// an `Arc<PeerHolder> const` -- the link never changes -- and ustl::Rc
    /// makes the pointee of a const Arc const. Taking a lock is not a change
    /// to what the holder is.
    ///
    /// TA_RETURN_CAPABILITY names m_lock as what this returns, so that a lock
    /// taken through here and a member guarded by an end's peer_lock() are
    /// the same capability to the thread-safety analysis.
    [[nodiscard]]
    TA_RETURN_CAPABILITY(m_lock) auto lock() const -> lockdep::Lock<sync::Mutex> & {
        return m_lock;
    }

  private:
    mutable lockdep::Lock<sync::Mutex> m_lock{lockdep::lock_class<struct PeerHolderLock>};
};

template <typename Derived, Rights DefaultRights, Signals ExtraSignals = Signals::None>
class PeeredDispatcher: public Dispatcher {
    using Base = Dispatcher;
    using Self = PeeredDispatcher;

  public:
    constexpr static auto default_right() -> Rights {
        return DefaultRights;
    }

    /// The last handle to this end went away: cut the pair apart and tell the peer. Centralised for
    /// every peered type: Derived supplies on_zero_handles_locked() (what this end does about
    /// itself) and on_peer_zero_handles_locked() (what the surviving end does), and this function
    /// owns the part they share, breaking the reference cycle in both directions under the holder
    /// lock (each end holds an Arc to the other, so otherwise neither would be freed). The peer's
    /// Arc is moved out before the lock and dropped after it, so that if this was the last
    /// reference the peer is destroyed outside the lock.
    ///
    /// The peer's koid, from init_peer(): still the peer's after it has lost its last handle and
    /// m_peer is empty, since the koid, unlike the link, never changes and needs no lock to read.
    [[nodiscard]]
    auto related_koid() const -> KoId {
        return m_peer_koid;
    }

    auto on_zero_handles() -> void {
        ustl::Arc<Derived> peer;
        {
            Guard guard{m_holder->lock()};
            peer = std::move(m_peer);
            static_cast<Derived *>(this)->on_zero_handles_locked();
            if (peer) {
                DEBUG_ASSERT(static_cast<Self &>(*peer).m_holder.as_ptr() == m_holder.as_ptr());
                static_cast<Self &>(*peer).peer_lock().assert_held();
                static_cast<Self &>(*peer).m_peer = ustl::Arc<Derived>();
                peer->on_peer_zero_handles_locked();
            }
        }
    }

  protected:
    /// Seeded as SoloDispatcher's are: m_canary.verify<Self>() in the
    /// concrete type's methods.
    explicit PeeredDispatcher(ustl::Arc<PeerHolder> holder)
        : Base(gktl::magic<Derived>(), DispatcherRegistry::kind_of<Derived>(),
               lockdep::lock_class<Derived>)
        , m_holder(std::move(holder)) {
        static_assert(!std::is_polymorphic_v<Derived>, "Dispatcher must not have a vtable");
    }

    /// Links this end to |peer|. Part of construction: called once, before
    /// either end is reachable from anywhere else, which is why it takes no
    /// lock.
    auto init_peer(ustl::Arc<Derived> peer) -> void {
        DEBUG_ASSERT(!m_peer);
        m_peer_koid = peer->koid();
        m_peer = std::move(peer);
    }

    /// The lock this end shares with its peer: the holder's, by
    /// TA_RETURN_CAPABILITY, so that a Derived member annotated
    /// TA_GUARDED(peer_lock()) is checked against a Guard taken on it.
    [[nodiscard]]
    TA_RETURN_CAPABILITY(m_holder->lock()) auto peer_lock() -> lockdep::Lock<sync::Mutex> & {
        return m_holder->lock();
    }

    /// The other end, or empty once it has lost its last handle. Read under
    /// peer_lock().
    [[nodiscard]]
    auto peer() -> ustl::Arc<Derived> & {
        return m_peer;
    }

    [[nodiscard]]
    auto peer_koid() const -> KoId {
        return m_peer_koid;
    }

  private:
    ustl::Arc<PeerHolder> const m_holder;
    ustl::Arc<Derived> m_peer;
    KoId m_peer_koid = 0;
};

} // namespace ours::object

#endif // #ifndef OURS_OBJECT_DISPATCHER_HPP
