#include <ours/koid.hpp>
#include <ours/lockdep.hpp>
#include <ours/object/dispatcher.hpp>
#include <ours/object/port_dispatcher.hpp>
#include <ours/task/thread.hpp>

#include <atomic>

namespace ours::object {
/// The next koid, from KoIdGenerator, the allocator task::Thread also draws its tid from, so a
/// thread and the dispatcher wrapping it never collide. A handle table's own koid is the fifth of
/// the five checks a handle value has to pass (docs/architecture/object/handle-lookup.md): the one
/// that keeps process A's handle values from resolving in process B.
auto Dispatcher::next_koid() -> KoId {
    return KoIdGenerator::generate();
}

/// Every observer is gone by now: an observer is linked only while the handle it was attached
/// through lives, and that handle holds a reference to this object; a handle cancels its observers
/// when it leaves its table (HandleTable) and, should one be destroyed some other way, as it is
/// destroyed (~Handle). An observer still linked here would be freed later by its owner (a waiting
/// thread's stack, or a port) into a list that no longer exists.
Dispatcher::~Dispatcher() {
    DEBUG_ASSERT(m_observers.empty(), "object (koid {}) destroyed with observers attached", m_koid);
}

/// The last reference is gone: destroys the object without letting a chain of objects that own one
/// another recurse down the stack. A dispatcher can hold the last reference to another (a channel's
/// queued messages hold handles, a handle holds its object, a process holds its handle table), so
/// destroying one can release another, whose destructor releases a third; done directly, a channel
/// end sent through a channel sent through a channel, a thousand deep, then closed, would use a
/// stack frame per link. This turns the recursion into a loop: the first release on a thread runs
/// the deletions and records a pending list on the thread; any release during them finds the list
/// and queues its object, and the loop takes the queued objects one by one after the object in hand
/// is gone, so the stack depth is that of one destructor.
///
/// Before there is a current thread (early boot) there is nowhere to keep the list and the object
/// is destroyed at once; no dispatcher chains exist that early. The list's head is a local of the
/// outermost call, and the thread points at it (Thread::pending_deletions()) only while that call
/// runs, by a scope that withdraws it on the way out. It is pushed and popped at its front, so
/// queued objects go last-in first-out.
auto Dispatcher::rc_recycle(Dispatcher *object) noexcept -> void {
    auto *const thread = task::Thread::Current::get();
    if (thread == nullptr) {
        object->rc_finish();
        return;
    }

    auto *const pending = thread->pending_deletions();
    if (pending != nullptr) {
        // A deletion further up this thread's stack owns the loop.
        pending->list.push_front(*object);
        return;
    }

    // Declared after |deletions|, so the scope withdraws it from the thread
    // before the list itself is destroyed.
    PendingDeletions deletions;
    task::Thread::PendingDeletionsScope const scope{*thread, deletions};
    // Each destruction may release other dispatchers, which land on the
    // list. Each is popped before it is destroyed: its hook requires, as it
    // is destroyed, that it is no longer linked.
    object->rc_finish();
    while (!deletions.list.empty()) {
        auto next = deletions.list.pop_front();
        next->rc_finish();
    }
}

// Neither of these verifies the canary: it is seeded with the concrete type's magic
// (SoloDispatcher's and PeeredDispatcher's constructors pass gktl::magic<Derived>()), and the base
// cannot name the concrete type. The dispatcher methods that call these do, with
// m_canary.verify<Self>().
auto Dispatcher::attach_observer(SignalObserver *observer, void const *handle, Signals signals,
                                 void const *badge) -> Status {
    DEBUG_ASSERT(observer);

    Guard guard{get_lock()};

    observer->m_handle = handle;
    observer->m_badge = badge;
    observer->m_triggering_signals = signals;

    // Level-triggered: a condition that already holds is reported now, and
    // the observer is never linked. A wait for READABLE on a channel with a
    // message queued must not wait for the *next* message.
    auto const current = m_signals.load(std::memory_order_relaxed);
    if (!!(current & signals)) {
        observer->on_match(current);
        return Status::Ok;
    }

    m_observers.push_back(*observer);
    return Status::Ok;
}

auto Dispatcher::attach_port_observer(PortObserver *const observer, PortDispatcher &port,
                                      void const *const handle, Signals const signals,
                                      void const *const badge) -> Status {
    DEBUG_ASSERT(observer);

    Guard guard{get_lock()};

    if (auto const status = port.register_observer(observer); status != Status::Ok) {
        return status;
    }

    observer->m_handle = handle;
    observer->m_badge = badge;
    observer->m_triggering_signals = signals;

    // Level-triggered, as attach_observer(): a condition that already holds
    // queues the packet now, and the observer is never linked.
    auto const current = m_signals.load(std::memory_order_relaxed);
    if (!!(current & signals)) {
        observer->on_match(current);
        return Status::Ok;
    }

    m_observers.push_back(*observer);
    return Status::Ok;
}

auto Dispatcher::detach_observer(SignalObserver *observer, Signals *signals) -> Status {
    DEBUG_ASSERT(observer);

    Guard guard{get_lock()};

    if (signals) {
        *signals = m_signals.load(std::memory_order_acquire);
    }

    if (observer->m_managed_hook.is_linked()) {
        auto _ = m_observers.erase(m_observers.iterator_to(*observer));
    }

    return Status::Ok;
}

auto Dispatcher::notify_observers_locked(Signals signals) -> void {
    for (auto iter = m_observers.begin(), end = m_observers.end(); iter != end;) {
        auto &observer = *iter;
        if (!(observer.m_triggering_signals & signals)) {
            ++iter;
            continue;
        }
        iter = m_observers.erase(iter);
        observer.on_match(signals);
    }
}
auto Dispatcher::update_state(Signals const clear, Signals const set) -> void {
    Guard guard{get_lock()};
    update_state_locked(clear, set);
}

auto Dispatcher::update_state_locked(Signals const clear, Signals const set) -> void {
    auto const previous = m_signals.load(std::memory_order_relaxed);
    auto const next = (previous & ~clear) | set;
    if (next == previous) {
        return;
    }
    m_signals.store(next, std::memory_order_release);
    notify_observers_locked(next);
}

auto Dispatcher::cancel(void const *const handle) -> void {
    Guard guard{get_lock()};

    auto const current = m_signals.load(std::memory_order_relaxed);
    for (auto iter = m_observers.begin(), end = m_observers.end(); iter != end;) {
        auto &observer = *iter;
        if (observer.m_handle != handle) {
            ++iter;
            continue;
        }
        iter = m_observers.erase(iter);
        observer.on_cancel(current);
    }
}

auto Dispatcher::cancel_badged(void const *const badge) -> void {
    DEBUG_ASSERT(badge);

    Guard guard{get_lock()};

    auto const current = m_signals.load(std::memory_order_relaxed);
    for (auto iter = m_observers.begin(), end = m_observers.end(); iter != end;) {
        auto &observer = *iter;
        if (observer.m_badge != badge) {
            ++iter;
            continue;
        }
        iter = m_observers.erase(iter);
        observer.on_cancel(current);
    }
}
} // namespace ours::object
