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
/// The tag ustl::Rc<Dispatcher>::downcast<T>() checks before it casts: a class publishes `TYPE_TAG`
/// and answers it from RefCounted::rc_type_tag(), and downcast<T>() returns an empty Arc on a
/// mismatch instead of a pointer to the wrong type. Handles store an Arc<Dispatcher> and every
/// system call has to turn one back into the object it expected; the tag is the object's
/// ObjectType.
[[nodiscard]]
constexpr auto type_tag(ObjectType const type) -> std::uintptr_t {
    return static_cast<std::uintptr_t>(type);
}

class Dispatcher: public ustl::RefCounted<Dispatcher, ustl::sync::ThreadSafePolicy> {
    using Self = Dispatcher;
    using Base = ustl::RefCounted<Dispatcher, ustl::sync::ThreadSafePolicy>;

  public:
    auto koid() const -> KoId {
        return m_koid;
    }

    /// What kind of object this is, from the tag each concrete dispatcher
    /// publishes (see type_tag()).
    [[nodiscard]]
    auto type() const -> ObjectType {
        return static_cast<ObjectType>(rc_type_tag());
    }

    auto get_lock() -> lockdep::Lock<sync::Mutex> & {
        return m_lock;
    }

    auto increase_handle_count() -> void {
        m_handle_count.fetch_add(1, std::memory_order_relaxed);
    }

    auto decrease_handle_count() -> bool {
        return m_handle_count.fetch_sub(1, std::memory_order_acq_rel) == 1;
    }

    /// How many handles name the object now: a snapshot, which another thread
    /// may change the moment it is read.
    [[nodiscard]]
    auto handle_count() const -> u32 {
        return m_handle_count.load(std::memory_order_relaxed);
    }

    /// Starts |observer| watching for any of |signals|.
    ///
    /// Level-triggered: if one of them is already asserted the observer is
    /// told at once (on_match) and is never linked. Without that, a waiter
    /// that arrives after the signal went up would wait for a change that
    /// already happened. |handle| identifies the handle the observer watches
    /// through, for cancel(), and |badge| that handle's badge, for
    /// cancel_badged().
    auto attach_observer(SignalObserver *, void const *handle, Signals, void const *badge = nullptr)
        -> Status;

    /// attach_observer() for an object_wait_async observer, which is first
    /// registered with |port|, under this object's lock and before the level
    /// check. Under the lock, because a port closing on another CPU tears its
    /// registered observers down by taking each off its object: registered
    /// and linked in one hold of the lock, the observer is either not yet
    /// known to the port or already on this object's list, never one without
    /// the other. Fails as PortDispatcher::register_observer() does, and then
    /// nothing is attached and the caller still owns |observer|.
    auto attach_port_observer(PortObserver *observer, PortDispatcher &port, void const *handle,
                              Signals signals, void const *badge = nullptr) -> Status;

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
    auto cancel(void const *handle) -> void;

    /// cancel() for every handle that carries |badge|, which has been revoked.
    auto cancel_badged(void const *badge) -> void;

    /// The signals asserted right now. A snapshot: they may change the moment
    /// this returns.
    [[nodiscard]]
    auto signals() const -> Signals {
        return m_signals.load(std::memory_order_acquire);
    }

    virtual auto on_zero_handles() -> void {}

    /// The object a mint from a handle to this one yields a handle to, or empty for this object.
    ///
    /// Behavior: an EventRing returns its endpoint so that senders do not keep a dead receiver
    /// alive.
    [[nodiscard]]
    virtual auto mint_target() -> ustl::Arc<Dispatcher> {
        return {};
    }

    /// The koid of the object this one is bound to from its creation, for
    /// object_get_info(HandleBasic): a process's job, a thread's process, a
    /// channel end's peer. Zero for an object bound to none.
    ///
    /// Read with no lock held, and safe so: every override answers from a
    /// link set before the object was reachable and never changed after.
    [[nodiscard]]
    virtual auto related_koid() const -> KoId {
        return 0;
    }

    /// ustl's recycle hook: the last reference to this object is gone. It is
    /// destroyed here, or -- when the calling thread is already destroying
    /// one -- queued for that outer deletion to destroy after it. Public
    /// because ustl::RefCounted::release() has to see it; nothing else calls
    /// it. See the definition.
    static auto rc_recycle(Dispatcher *object) noexcept -> void;

  protected:
    /// RefCounted::destroy() calls ~T() when the last reference goes; the
    /// destructor stays protected otherwise, as MemCache and VmAspace do.
    friend class ustl::RefCounted<Dispatcher, ustl::sync::ThreadSafePolicy>;

    auto notify_observers_locked(Signals signals) -> void;

    /// update_state() for a caller that already holds get_lock(), as a
    /// channel does when it queues a message and raises READABLE in one step.
    auto update_state_locked(Signals clear, Signals set) -> void;

    template <typename Tag, lockdep::ValidationOptions Options = lockdep::ValidationOptions::None>
    Dispatcher(u32 magic, lockdep::LockClassName<Tag, Options> cls)
        : m_canary(magic)
        , m_koid(next_koid())
        , m_lock(cls)
        , m_handle_count()
        , m_signals(Signals::None) {}

    ~Dispatcher() override;

    static auto next_koid() -> KoId;

    gktl::Canary m_canary;
    KoId m_koid;
    lockdep::Lock<sync::Mutex> m_lock;
    std::atomic<u32> m_handle_count;
    std::atomic<Signals> m_signals;

    SignalObserver::List m_observers;

  private:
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

/// A thread's pending deletions (Dispatcher::rc_recycle()), under the name
/// the task layer knows them by: a thread keeps a pointer to one without
/// knowing what a dispatcher is.
struct PendingDeletions final {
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
    SoloDispatcher() : Base(gktl::magic<Derived>(), lockdep::lock_class<Derived>()) {}

    ~SoloDispatcher() = default;

    [[nodiscard]]
    auto rc_type_tag() const noexcept -> std::uintptr_t final {
        return Derived::TYPE_TAG;
    }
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
    mutable lockdep::Lock<sync::Mutex> m_lock{lockdep::lock_class<struct PeerHolderLock>()};
};

template <typename Derived, Rights DefaultRights, Signals ExtraSignals = Signals::None>
class PeeredDispatcher: public Dispatcher {
    using Base = Dispatcher;
    using Self = PeeredDispatcher;

  public:
    constexpr static auto default_right() -> Rights {
        return DefaultRights;
    }

    [[nodiscard]]
    auto rc_type_tag() const noexcept -> std::uintptr_t final {
        return Derived::TYPE_TAG;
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
    auto related_koid() const -> KoId final {
        return m_peer_koid;
    }

    auto on_zero_handles() -> void final {
        ustl::Arc<Derived> peer;
        {
            Guard guard{m_holder->lock()};
            peer = ustl::move(m_peer);
            static_cast<Derived *>(this)->on_zero_handles_locked();
            if (peer) {
                static_cast<Self &>(*peer).m_peer = ustl::Arc<Derived>();
                peer->on_peer_zero_handles_locked();
            }
        }
    }

  protected:
    /// Seeded as SoloDispatcher's are: m_canary.verify<Self>() in the
    /// concrete type's methods.
    explicit PeeredDispatcher(ustl::Arc<PeerHolder> holder)
        : Base(gktl::magic<Derived>(), lockdep::lock_class<Derived>())
        , m_holder(ustl::move(holder)) {}

    /// Links this end to |peer|. Part of construction: called once, before
    /// either end is reachable from anywhere else, which is why it takes no
    /// lock.
    auto init_peer(ustl::Arc<Derived> peer) -> void {
        DEBUG_ASSERT(!m_peer);
        m_peer_koid = peer->koid();
        m_peer = ustl::move(peer);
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
