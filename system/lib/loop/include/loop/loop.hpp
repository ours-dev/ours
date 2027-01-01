/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef LOOP_LOOP_HPP
#define LOOP_LOOP_HPP 1

#include <loop/source.hpp>

#include <span>

#include <ours/signals.hpp>
#include <ours/status.hpp>
#include <ours/types.hpp>
#include <ustl/option.hpp>
#include <ustl/result.hpp>
#include <ustl/util/enum_bits.hpp>

/// One port and a fixed table of slots, through which a single-threaded
/// server waits on many things at once: the root's every wait
/// (docs/design/261004/component-framework.md, "Concurrency: one thread and
/// one Loop"), and a provider's, through ioservice::Outgoing
/// (examples/echo). It delivers events and nothing else: no tasks, no timers,
/// no threads. Each event source lives in a slot of a table the caller sizes,
/// not in an object the caller allocates, because a user program has no heap.
///
/// The objects:
///   - the port, which every source's packets arrive on;
///   - the slots, each {source, waiter, generation, flags};
///   - the source a slot holds by value, which says how to ask for packets
///     and how to let go (<loop/source.hpp>): a handle's signals (WaitSource),
///     a one-shot, level-triggered wait; or an interrupt object
///     (InterruptSource, <loop/interrupt_source.hpp>), bound once and acked
///     after each packet;
///   - the Waiter each slot in use points at, which the caller owns.
///
/// The events: add() takes a free slot and arms its source; run() takes a
/// packet, finds its slot by the key and, if the slot's source accepts it,
/// calls the slot's Waiter, which handles one event and answers Rearm, Close
/// or Suspend; run() then asks the source for the next packet, or lets go of
/// it and frees the slot, or leaves the slot in use with nothing asked for
/// until someone calls resume() with its key. When the source refuses the
/// next packet, either of them also tells the Waiter, once the slot is free.
/// close() frees a slot from outside its Waiter's answer.
namespace loop {
/// What a Waiter asks the Loop to do with its slot once on_signals() returns.
enum class Action : u8 {
    /// Ask the source for its next packet, under the same key.
    Rearm,

    /// Let go of the source, which closes its handle, and free the slot.
    Close,

    /// Leave the slot in use and ask for nothing: the handle stays open, the
    /// generation stays, the key stays valid. Nothing calls the Waiter again
    /// until Loop::resume(key) rearms the source, and what happens at it in
    /// the meantime stays in the object (a channel keeps its messages and its
    /// closed peer, an interrupt stays unacked), not on the port. See Waiter.
    Suspend,
};

/// What a slot calls: an object whose on_signals() the Loop calls for each packet the slot's
/// source accepts. Whatever a source serves (a connection, a client, a device's interrupt) is a
/// Waiter, and the Loop calls it directly. |observed| is what the source made of the packet: the
/// signals a handle asserted when it was queued (PacketSignal::observed), or Signals::None for an
/// interrupt.
///
/// on_signals() handles one unit of work (one message read, one device drained) and answers. It
/// never closes its slot's handle itself (it answers Close, or calls Loop::close()), and never
/// waits or acks (it answers Rearm, or Suspend and leaves it to resume()); it may add() new slots,
/// resume() the suspended slot of another Waiter, and close() any slot, its own included, whose
/// answer is then not read.
///
/// It answers Rearm only once it has consumed what asserted the signal. A handle's wait is
/// level-triggered, so a Waiter that answers Rearm with its message still unread, or with only
/// PeerClosed or Terminated asserted, has its packet queued again at once: run() calls it again on
/// every turn, and run(0) never finds the port empty. That spins on the one thread's CPU, though it
/// starves no other slot (the packet queues behind everyone else's, I4). An interrupt's Waiter
/// answers Rearm once it has taken what the device holds, since the ack lets the line raise the
/// next packet.
///
/// It answers Suspend when the unit of work it took is not finished and the next one must not be
/// handed to it before it is: a connection that took a request whose reply waits on another party.
/// run() marks the slot suspended and does nothing else: nothing is asked of the source, so nothing
/// calls the Waiter again and no signal reaches it, PeerClosed included. The handle stays open and
/// the slot stays in use, so add() never takes it and its key stays valid. The Waiter, or whoever
/// knows the slot's key, calls Loop::resume(key) once the Waiter is ready for the next unit of
/// work; the source is rearmed then, under the same key, and a message or a closed peer that
/// arrived meanwhile queues its packet at once, behind the packets already queued (I4); a closed
/// peer is seen as PeerClosed alone if nothing else was queued, and answered Close as for any
/// closed peer. resume() from inside the on_signals() that is about to answer Suspend is BadState:
/// the slot is marked only after on_signals() returns. A Waiter that answers Suspend and is never
/// resumed keeps its slot and its handle for good; the Loop's destructor lets go of a suspended
/// slot's source as of any other.
///
/// on_rearm_failed() is the one other thing the Loop tells a Waiter. Rearming is the Loop's, and it
/// can fail: for a handle, object_wait_async answers NoMemory when the kernel has no memory for the
/// wait, and BadHandle when a Waiter broke the rules above and closed or sent away its own handle
/// and still answered Rearm; for an interrupt, it is whatever interrupt_ack answers. The same goes
/// for the rearm resume() makes for a slot that answered Suspend. The Loop then frees the slot as
/// it does for Close, and tells the Waiter, whose owner is the only one who knows what it keeps for
/// a slot (an entry of a connection table, a client's state) and so the only one who can let it go.
///
/// The Loop calls on_rearm_failed() once, with the status the source's rearm() answered as |cause|,
/// after it has let go of the source, bumped the slot's generation and freed the slot. run() calls
/// it after an answer of Rearm, and resume() before it returns, after an answer of Suspend; the
/// Waiter cannot tell the two apart, and need not. So the Waiter must not touch the handle, which
/// is closed and whose number may name another object by now, and must release whatever it holds
/// for the slot, the way it does when it answers Close. It may add() new slots, this one's among
/// them: the slot is free, and a source armed in it has the new generation. Like on_signals(), it
/// never waits and never calls run(). It is not called after the answer Close, whose release the
/// Waiter has done itself; not after close(), whose caller has done the same; not after the answer
/// Suspend, which frees nothing; not when add() fails, whose caller has the status and keeps the
/// handle; not by a resume() unless the source refused its rearm; and not by the Loop's destructor.
/// Its default does nothing, which is right for a Waiter that only ever answers Close.
///
/// The Loop does not own a Waiter: add() keeps its address, and nothing copies, moves or deletes
/// it. It must stay where it is from add() until the slot is freed (by its Close, by close(), by a
/// rearm that failed, or by the Loop's destructor), and also until the call it is running returns:
/// the on_signals() that closed its own slot, or the on_rearm_failed() of a rearm that failed. A
/// suspended slot is in use, so its Waiter stays where it is for as long as the slot is
/// suspended. The Loop reaches it only through on_signals(), for a packet that names its slot in
/// use and not suspended (step 1 of run()), and through on_rearm_failed(), once, right after it
/// frees the slot.
///
/// Nothing is deleted through a Waiter, so its destructor is not virtual: a virtual one would add a
/// deleting destructor, which a program with no heap has no use for. Its constructor is constexpr,
/// so that a derived class can be constant-initialised.
class Waiter {
  public:
    virtual auto on_signals(ours::Signals observed) -> Action = 0;

    virtual auto on_rearm_failed([[maybe_unused]] ours::Status const cause) -> void {}

  protected:
    constexpr Waiter() = default;
    constexpr Waiter(Waiter const &) = default;
    constexpr auto operator=(Waiter const &) -> Waiter & = default;
    constexpr ~Waiter() = default;
};

/// The key of a slot's packets: its generation in the high 32 bits and its
/// index in the low 32 (FS:311, docs/design/260924/userspace-filesystem.md).
/// A packet's key names the slot and the slot's life it was armed in: a slot
/// freed and taken again has a new generation, so a packet from its earlier
/// life no longer matches.
///
/// Why a key carries a generation: ours has no port_cancel, so a
/// packet already queued cannot be withdrawn. A key that named only where
/// the source lives -- a slot's index or address -- would hand a stale
/// packet, one queued for a slot freed and taken again since, to the
/// slot's new Waiter; a key that was the address of a wait object the
/// caller frees would make the same packet a use-after-free. A stale key
/// only fails step 1's check, and the packet is dropped; the same check in
/// resume() answers NotFound to it. And a Waiter never asks for its next
/// packet itself: its answer tells run() to (step 3), or resume() to after
/// a Suspend, so add() arms a slot's source, run() rearms it after a
/// Rearm, and resume() after a Suspend.
class Key final {
  public:
    constexpr Key(u32 const index, u32 const generation)
        : m_raw{(static_cast<u64>(generation) << 32) | index} {}

    /// The key a packet carries, taken back apart. Any u64 is some key; it is
    /// run()'s job to find out whether it names a slot in use.
    static constexpr auto from_raw(u64 const raw) -> Key {
        return Key{static_cast<u32>(raw), static_cast<u32>(raw >> 32)};
    }

    [[nodiscard]]
    constexpr auto index() const -> u32 {
        return static_cast<u32>(m_raw);
    }

    [[nodiscard]]
    constexpr auto generation() const -> u32 {
        return static_cast<u32>(m_raw >> 32);
    }

    /// The value a source is armed with and PortPacket::key hands back.
    [[nodiscard]]
    constexpr auto raw() const -> u64 {
        return m_raw;
    }

    friend constexpr auto operator==(Key, Key) -> bool = default;

  private:
    u64 m_raw;
};

class Loop;

/// One entry of the table a Loop delivers through. The caller provides the
/// storage, sized at build time (FS §4.2), and never touches a slot: its
/// fields are the Loop's.
class Slot final {
  public:
    constexpr Slot() = default;

  private:
    friend class Loop;

    /// What is true of the slot beyond what its other fields say. Nothing
    /// else is stored for it, so a free slot has none.
    enum class Flags : u8 {
        None = 0,

        /// Its Waiter answered Suspend and the slot has not been resumed: in
        /// use, with nothing asked of its source and no packet queued. run() sets it once
        /// on_signals() has returned, which is why a resume() from inside
        /// that on_signals() finds it clear; resume() clears it, and so does
        /// freeing the slot.
        Suspended = 1U << 0,
    };
    USTL_ENABLE_INNER_ENUM_BITMASK(Flags);

    /// What the slot delivers from. None held is what "free" means.
    InlineSource m_source;

    /// What run() calls for the source's packets: the Waiter add() was
    /// given, which the caller owns. Null while the slot is free.
    Waiter *m_waiter = nullptr;

    /// The slot's life, the high half of its key. Bumped each time the slot
    /// is freed, so that no key handed out before matches it again. It wraps
    /// after 2^32 lives, which no table lives long enough to see twice with a
    /// packet still queued.
    u32 m_generation = 0;

    /// Sits in the 4 bytes of padding that follow the generation, so a slot
    /// takes nothing more.
    Flags m_flags = Flags::None;
};

/// The port and the table; see the namespace's comment. test/loop_test.cpp and the shell's
/// check_loop() pin down what follows. It all runs on one thread, the one that calls run(): add(),
/// close() and resume() are called from a Waiter's functions or between calls to run().
///
/// For each packet port_wait hands out, in this order:
///   1. Drop it, calling nothing, unless its key names a slot in use in its
///      current life and not suspended, and the slot's source accepts it.
///   2. Call the slot's Waiter's on_signals() once, with what the source's
///      accept() answered. The slot stays in use while it runs, and is not
///      marked suspended, whatever the Waiter is about to answer.
///   3. If on_signals() answered Rearm, rearm() the slot's source under the
///      same key. If it answered Suspend, mark the slot suspended and go on
///      to the next packet: ask nothing of the source, close nothing, leave
///      the generation and the Waiter as they are. resume() rearms later.
///      Whatever it answered is not read if close() freed the slot while
///      on_signals() ran: the answer was about a life that is over.
///   4. If it answered Close, or if rearm() failed in step 3: disarm() the
///      source, which closes its handle, bump the slot's generation and
///      free the slot, so that add() may take it. Nothing else is closed,
///      and nothing is armed for it. If it was rearm() that failed, then,
///      with the slot already free, call the slot's Waiter's
///      on_rearm_failed() once, with the status rearm() answered. The
///      Waiter and the status are taken before the slot is cleared. run()
///      touches the slot no more after the call: an add() from it may have
///      taken the slot again, in its new life.
///
/// Invariants it keeps (the design's "Concurrency" section):
///   - I1: it blocks only in port_wait, and makes no other system call of
///     its own than the uandle_close of its port: the rest are those of
///     its slots' sources. on_rearm_failed() adds none. resume() makes the
///     same ones and no more.
///   - I3: a slot's handle is closed only by its source's disarm(): in
///     step 4, for that slot's own Waiter's answer, or for the failure of
///     the rearm that answer asked for (step 3, or the resume() of a
///     Suspend), by close(), and by the destructor. Only close() can leave
///     a packet of a freed slot on the port, which the generation check of
///     step 1 drops.
///   - I4: one on_signals() per packet, then rearm, close or suspend. A
///     client with more messages queued is not called again at once: its
///     level-triggered wait queues a fresh packet behind everyone else's,
///     so a busy client is served in turns. A suspended client is not
///     called at all until resumed, and then its packet queues behind
///     everyone else's as well.
///   - At most one packet asked for per slot in use, armed or queued, and
///     none for a free slot or a suspended one.
class Loop final {
  public:
    /// Makes every slot of |slots| free, at generation 0, and takes |port|, a port of this process.
    ///
    /// Behavior: the port is the Loop's from here on, and it never hands it out. A caller that keeps
    /// a duplicate may forge only keys that name no slot in use, since a wait it arms under a key in
    /// use cannot be told from the Loop's own. An InterruptSource needs a port made with
    /// PortCreateOptions::BindToInterrupt.
    ///
    /// Pre:
    ///   - |slots| outlives the Loop.
    ///   - |slots| holds at most PORT_MAX_OBSERVERS entries, since each slot in use can hold one
    ///     wait on the port (<ours/port.hpp>).
    Loop(ours::Uandle port, std::span<Slot> slots);

    /// Lets go of every slot's source, which closes its handle, then closes the port.
    ///
    /// Pre:
    ///   - run() is not running.
    ~Loop();

    Loop(Loop const &) = delete;
    auto operator=(Loop const &) -> Loop & = delete;
    Loop(Loop &&) = delete;
    auto operator=(Loop &&) -> Loop & = delete;

    /// Waits on |handle| for any of |signals|: takes the lowest free slot,
    /// fills it in, and arms its wait. When the wait fires, run() calls
    /// waiter.on_signals() with the signals the packet observed. |waiter|
    /// must outlive the slot; see Waiter.
    ///
    /// On success the handle is the Loop's, closed by the slot's Waiter
    /// answering Close or by close(). The key is the slot's index and
    /// generation, which close() and resume() take.
    ///
    /// On failure nothing changed: the slot stays free, and the handle stays
    /// the caller's, who may still send an epitaph on it before closing it.
    ///   - InvArgs: |handle| is Invalid or |signals| is None.
    ///   - NoResource: every slot is in use.
    ///   - otherwise object_wait_async's answer: BadHandle, AccessDenied
    ///     without the Wait right, and so on.
    ///
    /// A Waiter may call add() from on_signals(): the slot whose Waiter is
    /// running is in use, so it is never the one taken. Nor is a suspended
    /// slot: it is in use, with its handle open, until its Waiter is resumed
    /// and answers Close.
    [[nodiscard]]
    auto add(ours::Uandle handle, ours::Signals signals, Waiter &waiter)
        -> ustl::Result<Key, ours::Status>;

    /// Gives |source| to the Loop, which calls |waiter| for each packet the source accepts.
    ///
    /// Behavior: takes the lowest free slot and arms |source| under the slot's key; add() above is
    /// this with a WaitSource. A source larger than InlineSource::SIZE, or one with a destructor,
    /// does not compile. |waiter| must outlive the slot; see Waiter.
    ///
    /// Returns:
    ///   - the slot's key: armed, and the source's handle is the Loop's.
    ///   - NoResource: every slot is in use.
    ///   - otherwise arm()'s answer. The handle stays the caller's.
    template <EventSource S>
    [[nodiscard]]
    auto add(S const &source, Waiter &waiter) -> ustl::Result<Key, ours::Status> {
        auto const index = free_index();
        if (index.is_none()) {
            return ustl::err(ours::Status::NoResource);
        }
        m_slots[*index].m_source.emplace(source);
        return arm_slot(*index, waiter);
    }

    /// Rearms the source of the slot |key| names, which its Waiter left suspended.
    ///
    /// Behavior: the next packet queues behind everyone else's (I4). What arrived while the slot was
    /// suspended (a message, a closed peer, an interrupt) queues it at once. A resume() from inside
    /// the on_signals() that is about to answer Suspend finds the slot not yet marked.
    ///
    /// Returns:
    ///   - Ok: rearmed, under the same key.
    ///   - BadState: the slot is in use in the key's life and not suspended. Nothing changes.
    ///   - NotFound: |key| names no slot in use in its life. Nothing changes.
    ///   - otherwise rearm()'s refusal: the slot is freed and its Waiter told, as by run().
    ///
    /// Post:
    ///   - After a refusal |key| is stale and on_rearm_failed() has run.
    [[nodiscard]]
    auto resume(Key key) -> ours::Status;

    /// Lets go of the source of the slot |key| names, which closes its handle, and frees the slot.
    ///
    /// Behavior: takes a slot whose Waiter is waiting, suspended or running, and does not tell the
    /// Waiter, since the caller releases what it kept for the slot. Called from the slot's own
    /// on_signals(), the answer that follows is not read.
    ///
    /// Returns:
    ///   - Ok: closed, and every key of this life of the slot is stale.
    ///   - NotFound: |key| names no slot in use in its life. Nothing changes.
    [[nodiscard]]
    auto close(Key key) -> ours::Status;

    /// Dispatches packets until port_wait answers anything but Ok.
    ///
    /// Behavior: |deadline| is handed to every port_wait unchanged: INSTANT_INFINITE for a server
    /// that never stops, a time on the monotonic clock to stop at, or 0 to dispatch what is queued
    /// and return once the port is empty. What
    /// is done with each packet is in the class's comment, and whatever goes wrong inside one
    /// dispatch is dealt with there.
    ///
    /// Returns:
    ///   - TimeOut: the port was empty when the deadline had passed. Ok is never returned.
    ///   - BadHandle, BadType, AccessDenied: the port is not one this process can read.
    ///   - InvArgs: a packet it cannot write.
    [[nodiscard]]
    auto run(ours::Instant deadline) -> ours::Status;

  private:
    /// The slot |key| names, none when no slot is in use in its life.
    [[nodiscard]]
    auto find(Key key) -> ustl::Option<Slot &>;

    /// The lowest free slot, none when every slot is in use.
    [[nodiscard]]
    auto free_index() const -> ustl::Option<u32>;

    /// Arms the source just put in the free slot at |index| and fills the slot in. On a refusal
    /// the source is dropped, so the slot stays free.
    [[nodiscard]]
    auto arm_slot(u32 index, Waiter &waiter) -> ustl::Result<Key, ours::Status>;

    /// Frees the slot at |index|, which is in use: disarms its source, clears
    /// the fields, bumps the generation, and answers the Waiter it had, so that
    /// a caller that must tell it can. It is step 4 of run().
    auto free_slot(u32 index) -> Waiter &;

    /// The rearm of the slot at |index| was refused with |cause|: frees the
    /// slot and tells its Waiter, once, with on_rearm_failed(). The slot is
    /// cleared first, since the call may add() and so take this very slot
    /// again; the caller touches it no more.
    auto fail_rearm(u32 index, ours::Status cause) -> void;

    ours::Uandle m_port;
    std::span<Slot> m_slots;
};
} // namespace loop

#endif // #ifndef LOOP_LOOP_HPP
