/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef OURS_OBJECT_EVENT_RING_DISPATCHER_HPP
#define OURS_OBJECT_EVENT_RING_DISPATCHER_HPP 1

#include <ours/event_ring.hpp>
#include <ours/lockdep.hpp>
#include <ours/object/badge.hpp>
#include <ours/object/dispatcher.hpp>
#include <ours/object/endpoint_dispatcher.hpp>
#include <ours/object/event_ring_reservation.hpp>
#include <ours/object/handle.hpp>
#include <ours/object/pending_call.hpp>
#include <ours/object/ring_waiters.hpp>
#include <ours/object/vmo_dispatcher.hpp>
#include <ours/rights.hpp>
#include <ours/sync/mutex.hpp>
#include <ours/sync/spin_lock.hpp>
#include <ours/time/timer.hpp>
#include <ours/types.hpp>

#include <array>
#include <atomic>
#include <span>

#include <ktl/result.hpp>
#include <ustl/collections/static_vec.hpp>
#include <ustl/option.hpp>
#include <ustl/rc.hpp>

namespace ours::object {
class HandleTable;

/// Rights a freshly created event ring handle carries: Read enters the ring and names it as a
/// destination of completions, Write is carried onto what is minted from it, and Mint and Destroy
/// stamp a badge on a copy and revoke it.
constexpr auto RIGHTS_DEFAULT_EVENT_RING =
    Rights::Basic | Rights::Read | Rights::Write | Rights::Mint | Rights::Destroy;

class EventRingDispatcher;
using EventRingDispatcherBase = SoloDispatcher<EventRingDispatcher, RIGHTS_DEFAULT_EVENT_RING>;

/// A shared-memory event ring: a submission queue a program fills and the kernel drains, and a
/// completion queue the kernel fills and the program drains.
///
/// The objects:
///   - m_memory, the pinned pages both queues are in, and m_view, where the kernel sees them. A
///     program can write any word of them, so what the kernel relies on is kept here as well
///     (m_cq_tail) and the shared word is checked against it.
///   - m_endpoint, the ring's own name as a server. A mint from a ring handle yields a handle to it,
///     so that senders never keep a dead receiver alive.
///   - m_calls, the calls sent to this ring and not yet answered. Each holds the slot its caller set
///     aside for the answer, so an answer is never lost for want of room.
///   - m_num_set_aside, the completion slots promised to completions that come later
///     (EventRingReservation). A message gets what is neither used nor promised.
///   - m_receiver, the handle table a handle sent to this ring goes into: that of the process that
///     entered it last, or was given it.
///   - m_cq_waiters, the threads waiting here for a completion, and m_space_waiters, those waiting
///     at another ring for room on this one.
///
/// A ring closes as it loses its last holder. Its calls are answered with PeerClosed, its waiters
/// woken, and nothing is queued on it from then on; the object, and its memory, stay for whoever
/// still has a reference.
///
/// Locks: m_submit_lock (the submission queue, one thread's at a time) -> the handle tables' -> an
/// interrupt's or a timer's -> m_ring_lock -> a badge's. m_ring_lock is a spin lock held with
/// interrupts off, since an interrupt queues its completion under it, and no two of them are ever
/// held together.
class EventRingDispatcher final: public EventRingDispatcherBase {
    using Base = EventRingDispatcherBase;
    using Self = EventRingDispatcher;

  public:
    /// How many calls a ring holds unanswered.
    static constexpr u32 MAX_CALLS = 64;

    /// A ring and the memory its program maps.
    struct NewRing {
        KernelHandle<EventRingDispatcher> ring;
        Rights ring_rights = Rights::None;
        KernelHandle<VmoDispatcher> memory;
        Rights memory_rights = Rights::None;
    };

    /// Makes an open ring, whose handles go to |receiver|, with its endpoint attached to it.
    ///
    /// Returns:
    ///   - the ring and its memory.
    ///   - InvArgs: |options| names no capacity.
    ///   - NoMemory, NoResource: there is no memory for it, or no number (ReplyName).
    [[nodiscard]]
    static auto create(ustl::Arc<HandleTable> receiver, EventRingCreateOptions options)
        -> ktl::Result<NewRing>;

    /// The queues, as the kernel maps them.
    [[nodiscard]]
    auto view() const -> DynamicRingView const & {
        return m_view;
    }

    /// The endpoint this ring serves from its creation.
    [[nodiscard]]
    auto endpoint() const -> ustl::Arc<EndpointDispatcher> const & {
        return m_endpoint.dispatcher();
    }

    /// Whether the ring has a holder still; once false it stays so.
    [[nodiscard]]
    auto is_open() const -> bool {
        return m_is_open.load(std::memory_order_acquire);
    }

    /// What a call of enter() got done.
    struct Progress {
        /// Entries delivered.
        u32 num_submitted = 0;
        /// Completions on the queue, read when the call ended.
        u32 num_ready = 0;
    };

    /// Delivers what is on the submission queue, and waits for completions if asked to.
    ///
    /// Behavior: takes up to |max_submit| entries, whose handles are |caller|'s; |own_handle| is this
    /// ring's name there. WaitSend waits for room on a full destination, and Wait for a completion
    /// on this ring, both until |deadline|. From here on a handle sent to this ring goes to |caller|.
    /// |out| is written whatever the answer.
    ///
    /// Returns:
    ///   - Ok: what could be delivered has been, and with Wait a completion is ready.
    ///   - BadHandle: the ring had closed. Cancelled: it closed while this waited.
    ///   - BadState: the program has spoilt the ring's shared words.
    ///   - TimeOut: |deadline| passed first.
    ///   - what the sleep answers when a kill or a suspend ends it.
    ///
    /// Pre:
    ///   - |options| has known bits only.
    [[nodiscard]]
    auto enter(ustl::Arc<HandleTable> caller, ours::Uandle own_handle, u32 max_submit,
               EventRingEnterOptions options, time::Deadline const &deadline, Progress *out)
        -> Status;

    /// Queues |cqe| in a slot nobody set aside.
    ///
    /// Returns:
    ///   - Ok: it is on the queue.
    ///   - ShouldWait: every slot is used or promised.
    ///   - PeerClosed, BadState: as EventRingReservation::post().
    auto post(CompletionEntry const &cqe) -> Status;

    /// What a slot is set aside for.
    enum class For : u8 {
        /// A completion that may come much later. One slot of a ring is never given for this, so
        /// that a message can always get through.
        Answer,
        /// A message about to be queued.
        Message,
        /// The same for a call, which takes a place among the ring's unanswered calls too.
        Call,
    };

    /// Sets aside up to |want| slots of |ring|.
    ///
    /// Returns:
    ///   - as many as there are, which may be none: a slot whose completion is unread is as taken
    ///     as one set aside. None once the ring has closed.
    [[nodiscard]]
    static auto reserve(ustl::Arc<EventRingDispatcher> &ring, u32 want, For what)
        -> EventRingReservation;

    /// Ends the call |reply| names with Cancelled: its server closed the reply unused.
    ///
    /// Returns:
    ///   - Ok: the caller has been told.
    ///   - BadHandle: |reply| names no pending call of a ring that belongs to |caller|.
    [[nodiscard]]
    static auto cancel_reply(HandleTable const &caller, ours::Uandle reply) -> Status;

    /// Takes the call numbered |serial| off this ring, for the caller to answer.
    ///
    /// Returns:
    ///   - the call; none when it has been answered, or never was.
    [[nodiscard]]
    auto take_call(u32 serial) -> ustl::Option<PendingCall>;

    /// Names |table| as where a handle sent to this ring goes, and hands back the one before it for
    /// the caller to drop once it holds no lock.
    ///
    /// Behavior: a closed ring keeps none, and hands |table| back.
    [[nodiscard]]
    auto set_receiver(ustl::Arc<HandleTable> table) -> ustl::Arc<HandleTable>;

    /// The koid of the ring's endpoint.
    [[nodiscard]]
    auto related_koid() const -> KoId {
        return endpoint()->koid();
    }

    [[nodiscard]]
    auto mint_target() -> ustl::Arc<Dispatcher> {
        return endpoint();
    }

    /// Closes the ring.
    auto on_zero_handles() -> void;

  private:
    friend class Dispatcher;
    friend class EventRingReservation;

    /// One call of enter(): reads entries and delivers them.
    class Entry;

    /// The most messages, or answers, one hold of the ring's lock queues.
    static constexpr usize MAX_RUN = 16;
    template <typename T>
    using Run = ustl::collections::StaticVec<T, MAX_RUN>;

    /// A message on its way to this ring.
    struct Message {
        CompletionEntry cqe;
        bool is_call = false;
        /// The badge of the handle it was sent through, which the sender keeps; null without one.
        ustl::Arc<Badge> *badge = nullptr;
    };

    /// How far deliver() got.
    struct Delivery {
        usize count = 0;
        /// Why it stopped: Ok when it did not, ShouldWait for want of room, or of a place for a call
        /// (|lacks_call_slot|), BadHandle for a revoked badge, and as post().
        Status why = Status::Ok;
        bool lacks_call_slot = false;
    };

    EventRingDispatcher(KernelHandle<EndpointDispatcher> endpoint,
                        ustl::Arc<mm::VmObjectPaged> memory, DynamicRingView view,
                        ustl::Arc<HandleTable> receiver);
    ~EventRingDispatcher();

    /// Queues |messages| in one hold of the lock, up to the first that cannot be.
    ///
    /// Behavior: each call among them takes one slot of |answers|, on the ring its answer goes to.
    ///
    /// Pre:
    ///   - there are at most MAX_RUN.
    [[nodiscard]]
    auto deliver(std::span<Message> messages, EventRingReservation &answers) -> Delivery;

    /// Queues one message in |room|, a slot of this ring's, which is used up if it succeeds.
    ///
    /// Behavior: when |expected_receiver| is non-null, requires it to be this ring's current
    /// receiver under m_ring_lock.
    ///
    /// Returns:
    ///   - Ok: it is on the queue.
    ///   - BadHandle: its badge is revoked.
    ///   - ShouldWait: |expected_receiver| does not match this ring's receiver.
    ///   - PeerClosed, BadState: as post().
    [[nodiscard]]
    auto deliver_reserved(EventRingReservation &room, Message &message,
                          EventRingReservation &answer,
                          HandleTable const *expected_receiver = nullptr) -> Status;

    /// Queues |answers|, one for each of |calls|, whose slots are all on this ring.
    ///
    /// Returns:
    ///   - Ok: they are on the queue, and the slots used up.
    ///   - PeerClosed, BadState: as post(). The calls are over either way.
    auto answer(std::span<PendingCall> calls, std::span<CompletionEntry const> answers) -> Status;

    /// A pending call, as a chain looks at it before it takes it.
    struct CallPreview {
        ustl::Arc<EventRingDispatcher> caller;
        u32 correlation_id = 0;
    };
    [[nodiscard]]
    auto preview_call(u32 serial) -> ustl::Option<CallPreview>;

    /// The table a handle sent to this ring goes into; empty once it has closed.
    [[nodiscard]]
    auto receiver() -> ustl::Arc<HandleTable>;

    /// Whether |table| is currently this ring's receiver, without copying an Arc.
    [[nodiscard]]
    auto is_receiver(HandleTable const &table) const -> bool;

    /// Waits until this ring may have room for a message, or for a call.
    ///
    /// Returns:
    ///   - Ok: there is room, or a wakeup came and the caller tries again.
    ///   - PeerClosed: the ring has closed.
    ///   - TimeOut, or what the sleep answers when a signal ends it.
    [[nodiscard]]
    auto wait_for_room(bool for_call, time::Deadline const &deadline) -> Status;

    /// Waits for a completion until |deadline|, or only looks when |may_wait| is not set.
    [[nodiscard]]
    auto wait_for_completion(bool may_wait, time::Deadline const &deadline, u32 *num_ready)
        -> Status;

    /// Ends every call, wakes every waiter, and refuses whatever comes after.
    auto close() -> void;

    /// The slots of the completion queue that hold something, by the program's head.
    ///
    /// Returns:
    ///   - none: the ring has closed, or its shared words make no sense.
    [[nodiscard]]
    TA_REQUIRES(m_ring_lock) auto num_used_locked() const -> ktl::Result<u32>;

    /// How many slots a message may take.
    [[nodiscard]]
    TA_REQUIRES(m_ring_lock) auto num_free_locked(u32 num_used) const -> u32;

    /// Writes |cqe| at the tail and returns its position. The caller has made sure of the slot.
    TA_REQUIRES(m_ring_lock) auto place_locked(CompletionEntry const &cqe) -> u32;

    /// post(), in a slot set aside or not. Returns the completion's position.
    [[nodiscard]]
    TA_REQUIRES(m_ring_lock) auto post_locked(CompletionEntry const &cqe, bool in_set_aside_slot)
        -> ktl::Result<u32>;

    /// How many more calls can be taken, beyond those promised a place.
    [[nodiscard]]
    TA_REQUIRES(m_ring_lock) auto num_free_calls_locked() const -> u32;

    /// Takes the next free place for a call and numbers it. The call is for place_group_locked().
    ///
    /// Pre:
    ///   - there is a free place.
    [[nodiscard]]
    TA_REQUIRES(m_ring_lock) auto take_place_locked() -> CallSlot &;

    /// Queues |messages|, all sent under one badge, whose calls get the places |calls|.
    ///
    /// Returns:
    ///   - false: the badge is revoked, and nothing is queued.
    ///
    /// Pre:
    ///   - there is a slot for each.
    [[nodiscard]]
    TA_REQUIRES(m_ring_lock) auto place_group_locked(std::span<Message> messages,
                                                     std::span<CallSlot *const> calls,
                                                     EventRingReservation &answers) -> bool;

    /// The place of the call numbered |serial|; null when there is no such call.
    [[nodiscard]]
    TA_REQUIRES(m_ring_lock) auto find_call_locked(u32 serial) -> CallSlot *;

    TA_REQUIRES(m_ring_lock) auto free_places_locked(std::span<CallSlot *const> slots) -> void;

    /// Frees the places |slots|, and takes their calls off their badges' lists. What the slots hold
    /// is for the caller to move out before it lets go of the lock.
    TA_REQUIRES(m_ring_lock) auto end_calls_locked(std::span<CallSlot *const> slots) -> void;

    TA_REQUIRES(m_ring_lock) auto take_call_locked(CallSlot &slot) -> PendingCall;

    /// Fixed. Not const: ustl::Arc passes its own constness on to the endpoint.
    KernelHandle<EndpointDispatcher> m_endpoint;
    ustl::Arc<mm::VmObjectPaged> const m_memory;
    DynamicRingView const m_view;
    /// What ReplyName calls this ring. Set once, by create().
    ustl::Option<u32> m_number;

    /// Cleared under m_ring_lock.
    std::atomic<bool> m_is_open{true};

    lockdep::Lock<sync::Mutex> m_submit_lock{lockdep::lock_class<struct EventRingSubmitLock>};
    /// True while discarding the unread tail of a rejected over-length SQE chain until its
    /// terminating unchained entry is consumed.
    bool m_discarding_chain TA_GUARDED(m_submit_lock) = false;

    mutable lockdep::Lock<sync::SpinLock> m_ring_lock{lockdep::lock_class<struct EventRingLock>};
    /// Counts the completions queued so far; the shared tail is a copy of it.
    u32 m_cq_tail TA_GUARDED(m_ring_lock) = 0;
    u32 m_num_set_aside TA_GUARDED(m_ring_lock) = 0;
    /// Places among the calls promised by reservations For::Call.
    u32 m_num_calls_promised TA_GUARDED(m_ring_lock) = 0;
    /// A bit for each of m_calls that holds one.
    u64 m_calls_used TA_GUARDED(m_ring_lock) = 0;
    /// The next call's serial. It picks the place too, so a place is used again only once the others
    /// have had their turn, and a serial comes back after 2^SERIAL_BITS calls.
    u32 m_next_serial TA_GUARDED(m_ring_lock) = 0;
    std::array<CallSlot, MAX_CALLS> m_calls TA_GUARDED(m_ring_lock);

    ustl::Arc<HandleTable> m_receiver TA_GUARDED(m_ring_lock);
    /// m_receiver's koid, or 0, for a look without the lock.
    std::atomic<KoId> m_receiver_koid;

    RingWaiters m_cq_waiters;
    RingWaiters m_space_waiters;
};
} // namespace ours::object

#endif // #ifndef OURS_OBJECT_EVENT_RING_DISPATCHER_HPP
