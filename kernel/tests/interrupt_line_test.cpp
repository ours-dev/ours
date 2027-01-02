/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
//
// InterruptLine.CreateDeliveryMaskingAndTeardownOnAPhysicalLine: interrupt
// objects on a physical line (.agents/tasks/archive/2610/microkernel-interrupts/PLAN.md,
// step 11). dbg image only: it is the one with a kernel shell, and with the
// assertions this relies on.
//
// The line is ISA 3, COM2's: QEMU has no COM2 with a single -serial, the
// platform programs the line masked, and no kernel driver is on it. Nothing
// raises it, so the test does, in two ways:
//   - fire(): a dispatch of the line from a thread, through
//     irq::handle_irq_for_test(), the flow a real interrupt runs without its
//     end of interrupt, with preemption off as interrupt context has it;
//   - raise(): an IPI to this CPU on the line's vector, which comes in through
//     the interrupt entry as one from the IO-APIC does, end of interrupt
//     through the line's chip included, and so runs the object's handler in
//     interrupt context.
// Neither goes through the IO-APIC, whose mask an IPI goes around. What the
// objects do to the mask is read back from the pin's IO-APIC entry instead,
// through irq::is_masked_for_test(): the register itself, not a copy kept in
// software. A create's mode is read back the same way, through
// irq::trigger_mode().
//
// The checks:
//   - the timer's line refuses an object, with a mode or without
//     (AccessDenied: the kernel holds it), and keeps its own mode; it is the
//     only line the kernel holds, and irq::is_kernel_owned() says so;
//   - an object takes the free line: an interrupt reaches it, and a second
//     create on the line answers AlreadyBound;
//   - an interrupt, dispatched or raised, wakes a parked waiter, whose wait
//     returns a time taken while the interrupt came in;
//   - bound to a port, an interrupt sends one packet, and those before the
//     ack fold into the next, which the ack sends; raised, the same;
//   - a vector no line has, raised by IPI, is ended by the root handler,
//     since no line's flow can end it: the free line's interrupt, raised
//     after it and in a lower priority class, still comes in;
//   - a destroy wakes a parked waiter with Cancelled and lets the line go: a
//     dispatch then finds nobody on it, and a create takes it again; the
//     last handle going does the same, and closing a handle to an object
//     destroyed already leaves the line's new owner alone;
//   - the kernel taking the line away (irq::revoke_line_for_test(), what the
//     removal of the line's domain does): a parked waiter wakes with Cancelled,
//     a bound port loses the packet it holds, and an ack answers Cancelled;
//     the marked line refuses a new object (NoResource), the object's own
//     destroy() that follows answers Ok, and once the mark is taken off the
//     line is free again;
//   - a mode sets how the line signals, and the default mode leaves it so;
//   - a level object's line is unmasked once created, masked by an interrupt
//     until it is acked -- by the next wait when unbound, by ack() when bound
//     to a port -- and masked again by the next interrupt; an ack that sends
//     the interrupts since, or a wait that takes them, leaves it masked, and
//     an interrupt raised through the interrupt entry masks it as a dispatch
//     does;
//   - an edge object's line is never masked: not by its create, an
//     interrupt, a wait, a packet or an ack;
//   - a destroy masks the line it lets go, a level object's and an edge
//     object's alike, from unmasked;
//   - two creates on the free line from two CPUs at once, one asking for an
//     edge and the other for a level, round after round: one takes the line,
//     the other answers AlreadyBound, and the line signals as the one that
//     took it asked. Setting the mode and taking the line are one step under
//     the line's lock (L1); as two steps, the loser's mode could land between
//     the winner's, and the winner would hold a line in the loser's mode;
//   - create refuses an option a physical line does not take, a mode that
//     names none, and a number no line has;
//   - a destroy returns while another CPU's interrupts keep reaching the
//     object, round after round. The handler holds the line's lock (L1) and
//     takes the object's (L2); destroy() sets Destroyed under L2, lets it go,
//     and only then takes L1 to detach, so each waits for the other in one
//     order only.
//
// Why an in-kernel test: the handler's path is the interrupt entry, the irq
// layer and the scheduler's wakeups, on real CPUs.
#include <ours/arch/apic.hpp>
#include <ours/cpu.hpp>
#include <ours/interrupt.hpp>
#include <ours/irq/mod.hpp>
#include <ours/lockdep.hpp>
#include <ours/mm/alloc_flags.hpp>
#include <ours/object/handle.hpp>
#include <ours/object/interrupt_dispatcher.hpp>
#include <ours/object/interrupt_event_dispatcher.hpp>
#include <ours/object/port_dispatcher.hpp>
#include <ours/platform/pc/isa.hpp>
#include <ours/port.hpp>
#include <ours/syscall.hpp>
#include <ours/task/auto_preempt_disabler.hpp>
#include <ours/task/thread.hpp>
#include <ours/time/clock.hpp>

#include <array>
#include <atomic>

#include <arch/spin_hint.hpp>
#include <arch/x86/interrupt.hpp>
#include <gktl/defer.hpp>
#include <heap/new.hpp>
#include <kernel/kernel/irq/mod_test_access.hpp>
#include <ktest/ktest.hpp>
#include <logz4/log.hpp>

namespace ours {
namespace {
    using object::InterruptDispatcher;
    using object::InterruptEventDispatcher;
    using object::KernelHandle;
    using object::PortDispatcher;
    using task::Thread;

    constexpr auto LOST_AFTER = Seconds(10);
    constexpr auto POLL_INTERVAL = Milliseconds(1);
    /// The key the port checks bind with; any value a packet would not carry
    /// by chance.
    constexpr auto PACKET_KEY = u64{0x1A7E'0000'0000'0011};
    /// A number past every pin of q35's one IO-APIC, so no line has it.
    constexpr auto NO_SUCH_LINE = u32{200};
    constexpr usize TEARDOWN_ROUNDS = 200;
    constexpr usize MODE_RACE_ROUNDS = 200;
    /// How many wrong rounds of the mode race are logged one by one.
    constexpr usize MODE_RACE_LOGGED = 5;

    /// The free line, by the number the irq layer names it: q35 has no
    /// override for ISA 3, so it is GSI 3.
    auto free_line() -> VIrqNum {
        return platform::pc::isa_irq_line(platform::pc::ISA_IRQ_SERIAL2);
    }

    auto timer_line() -> VIrqNum {
        return platform::pc::isa_irq_line(platform::pc::ISA_IRQ_PIT);
    }

    /// Whether the free line's pin is masked, and unmasked, read from its
    /// IO-APIC entry. A read that fails is neither: both answer false.
    auto line_masked() -> bool {
        auto const read = irq::is_masked_for_test(free_line());
        return read.is_ok() && *read;
    }

    auto line_unmasked() -> bool {
        auto const read = irq::is_masked_for_test(free_line());
        return read.is_ok() && !*read;
    }

    auto now() -> Instant {
        return time::SteadyClock::now().time_since_epoch().count();
    }

    /// An object on the free line, with |mode| for its mode.
    auto make(KernelHandle<InterruptDispatcher> *const out,
              InterruptOptions const mode = InterruptOptions::ModeDefault) -> Status {
        auto rights = Rights::None;
        return InterruptEventDispatcher::create(out, &rights, free_line(), mode);
    }

    /// Plays one interrupt on the free line from this thread: the dispatch a
    /// real one makes, with preemption off as interrupt context has it, so
    /// that a wakeup's reschedule waits until the line's lock is dropped. No
    /// end of interrupt: nothing is in service to end.
    auto fire() -> irq::IrqReturn {
        task::AutoPreemptDisabler const no_preemption;
        return irq::handle_irq_for_test(free_line());
    }

    /// Raises the free line's vector on this CPU by IPI. The platform gave
    /// every pin the vector PlatformIrqMin + its hardware number, which is
    /// not the line's virq, so this comes in through the interrupt entry as
    /// the line's own interrupt would.
    auto raise() -> void {
        auto const vector =
            static_cast<arch::IrqVec>(static_cast<usize>(arch::IrqVec::PlatformIrqMin) +
                                      static_cast<usize>(irq::source_for_irq(free_line())));
        apic_send_ipi_self(vector, ApicDeliveryMode::Fixed);
    }

    /// Polls |condition| until it holds or LOST_AFTER has passed.
    template <typename Condition>
    auto poll_until(Condition const &condition) -> bool {
        auto const give_up = time::SteadyClock::now() + LOST_AFTER;
        while (!condition()) {
            if (time::SteadyClock::now() >= give_up) {
                return false;
            }
            auto _ = Thread::Current::sleep_for(POLL_INTERVAL, task::Interruptible::No);
        }
        return true;
    }

    /// Whether |thread| is parked. Read under its PI lock, which guards the
    /// state; |thread| must be one nobody can have freed.
    auto is_parked(Thread *const thread) -> bool {
        Guard const guard{thread->get_pi_lock(), IrqSave};
        return thread->is_state_parked();
    }

    /// Whether |thread| ended within LOST_AFTER, reaped if so.
    auto joined(Thread *const thread) -> bool {
        i32 retcode = 0;
        return thread->join(&retcode, time::Deadline::at(time::SteadyClock::now() + LOST_AFTER)) ==
               Status::Ok;
    }

    /// One thread waiting on an object, and what its wait answered. On the
    /// heap, and freed only once the thread is reaped -- or leaked.
    struct Waiter {
        ustl::Arc<InterruptDispatcher> interrupt;
        std::atomic<bool> waiting{false};
        /// Written by the waiter before it returns, read after the join.
        Status status = Status::Ok;
        Instant timestamp = -1;
    };

    auto waiter_routine(void *const arg) -> i32 {
        auto &waiter = *static_cast<Waiter *>(arg);
        waiter.waiting.store(true, std::memory_order_release);
        waiter.status = waiter.interrupt->wait(&waiter.timestamp);
        return 0;
    }

    /// Starts a thread waiting on |interrupt| and waits until it has parked.
    /// Null if it did not get there; whatever is left then is destroyed or
    /// leaked, and logged.
    auto park_waiter(ustl::Arc<InterruptDispatcher> interrupt, Waiter **const out) -> Thread * {
        auto *const waiter = new (mm::ALLOC_KERNEL) Waiter{};
        if (waiter == nullptr) {
            EXPECT_TRUE(false, "allocate a waiter");
            return nullptr;
        }
        waiter->interrupt = interrupt;
        auto *const thread =
            Thread::spawn("interruptline-waiter", waiter_routine, waiter, task::DEFAULT_PRIORITY);
        if (thread == nullptr) {
            EXPECT_TRUE(false, "spawn a waiter");
            delete waiter;
            return nullptr;
        }
        auto _ = thread->resume();
        auto const parked = poll_until([waiter, thread] {
            return waiter->waiting.load(std::memory_order_acquire) && is_parked(thread);
        });
        if (!parked) {
            EXPECT_TRUE(false, "a wait with nothing pending parks");
            // Whatever it is doing, a destroy ends its wait.
            auto _ = interrupt->destroy();
            if (joined(thread)) {
                delete waiter;
            } else {
                log::error("interruptline:   leaking a waiter; its thread may still use it");
            }
            return nullptr;
        }
        *out = waiter;
        return thread;
    }

    /// Reaps the waiter's thread and frees the waiter; false, with both
    /// leaked, if the thread never ended.
    auto reap(Thread *const thread, Waiter *const waiter) -> bool {
        if (!joined(thread)) {
            log::error("interruptline:   leaking a waiter; its thread may still use it");
            return false;
        }
        delete waiter;
        return true;
    }

    auto check_timer_line() -> void {
        auto const before = irq::trigger_mode(timer_line());
        KernelHandle<InterruptDispatcher> interrupt;
        auto rights = Rights::None;
        auto const plain = InterruptEventDispatcher::create(&interrupt, &rights, timer_line(),
                                                            InterruptOptions::ModeDefault);
        auto const level = InterruptEventDispatcher::create(&interrupt, &rights, timer_line(),
                                                            InterruptOptions::ModeLevelHigh);
        auto const after = irq::trigger_mode(timer_line());

        EXPECT_TRUE(plain == Status::AccessDenied, "the timer's line refuses an object");
        EXPECT_TRUE(level == Status::AccessDenied,
                    "and one that would set its mode, before setting it");
        EXPECT_TRUE(irq::is_kernel_owned(timer_line()),
                    "the timer's line is the kernel's own: Permanent");
        EXPECT_TRUE(!irq::is_kernel_owned(free_line()), "the free line is not");
        EXPECT_TRUE(!irq::is_kernel_owned(VIrqNum::Invalid),
                    "and VIrqNum::Invalid, which is no line, is not");
        // Every line the machine has: the timer's and the console's, COM1's,
        // are the only two.
        EXPECT_TRUE(irq::is_kernel_owned(platform::pc::isa_irq_line(platform::pc::ISA_IRQ_SERIAL1)),
                    "the console's line, COM1's, is the kernel's own too");
        auto owned = usize{0};
        for (u32 source = 0; source < 256; ++source) {
            auto const hwirq = HIrqNum{source};
            auto const virq = irq::irq_for_source(irq::DomainId::Root, hwirq);
            if (virq != VIrqNum::Invalid && irq::is_kernel_owned(virq)) {
                owned += 1;
            }
        }
        EXPECT_EQ(owned, usize{2}, "and they are the only lines of the machine that are");
        EXPECT_TRUE(before.is_ok() && after.is_ok() && *before == irq::TriggerMode::Edge &&
                        *after == irq::TriggerMode::Edge,
                    "the timer's line is still edge-triggered after both");
    }

    auto check_take_line() -> void {
        KernelHandle<InterruptDispatcher> first;
        KernelHandle<InterruptDispatcher> second;
        EXPECT_TRUE(make(&first) == Status::Ok, "an object takes the free line");
        if (!first.dispatcher()) {
            return;
        }
        EXPECT_TRUE(make(&second) == Status::AlreadyBound,
                    "a second object on the line answers AlreadyBound");
        EXPECT_TRUE(make(&second, InterruptOptions::ModeEdgeHigh) == Status::AlreadyBound,
                    "so does one that would set the line's mode");

        auto const from = now();
        auto const result = fire();
        auto const to = now();
        auto at = Instant{-1};
        auto const waited = first.dispatcher()->wait(&at);
        EXPECT_TRUE(result == irq::IrqReturn::WakeThread,
                    "a dispatch on the line is handled, and wakes the object's thread "
                    "(WakeThread)");
        EXPECT_TRUE(waited == Status::Ok && at >= from && at <= to,
                    "by the first object: a wait takes it, with a time from while it came in");
        EXPECT_TRUE(first.dispatcher()->trigger(1) == Status::BadState,
                    "an object on a line cannot be triggered by hand");
    }

    auto check_wakes_waiter(bool const by_ipi, char const *const name) -> void {
        KernelHandle<InterruptDispatcher> interrupt;
        if (make(&interrupt) != Status::Ok) {
            FAIL("take the line for a waiter");
        }
        Waiter *waiter = nullptr;
        auto *const thread = park_waiter(interrupt.dispatcher(), &waiter);
        if (thread == nullptr) {
            return;
        }
        auto const from = now();
        if (by_ipi) {
            raise();
        } else {
            auto _ = fire();
        }
        auto const ended = joined(thread);
        auto const to = now();
        EXPECT_TRUE(ended, "{}", name);
        if (!ended) {
            // A destroy ends the wait; then it is reaped or leaked.
            auto _ = interrupt.dispatcher()->destroy();
            auto _ = reap(thread, waiter);
            return;
        }
        EXPECT_TRUE(waiter->status == Status::Ok && waiter->timestamp >= from &&
                        waiter->timestamp <= to,
                    "the woken wait returns a time from while the interrupt came in");
        delete waiter;
    }

    /// Takes one packet off |port| within LOST_AFTER: what a port reader of
    /// an interrupt raised by IPI sees, the IPI being taken a few
    /// instructions after it is sent.
    auto read_within(PortDispatcher &port, PortPacket *const packet) -> bool {
        return poll_until([&port, packet] {
            return port.dequeue(time::Deadline::passed(), packet) == Status::Ok;
        });
    }

    auto is_packet(PortPacket const &packet, Instant const from, Instant const to) -> bool {
        return packet.type == PacketType::Interrupt && packet.key == PACKET_KEY &&
               packet.status == Status::Ok && packet.interrupt.timestamp >= from &&
               packet.interrupt.timestamp <= to;
    }

    auto check_port() -> void {
        KernelHandle<InterruptDispatcher> interrupt;
        KernelHandle<PortDispatcher> port;
        auto rights = Rights::None;
        if (make(&interrupt) != Status::Ok ||
            PortDispatcher::create(PortCreateOptions::BindToInterrupt, &port, &rights) !=
                Status::Ok ||
            interrupt.dispatcher()->bind(port.dispatcher(), PACKET_KEY) != Status::Ok) {
            FAIL("take the line and bind it to a port");
        }
        auto &object = *interrupt.dispatcher();
        auto &queue = *port.dispatcher();

        auto packet = PortPacket{};
        auto const first_from = now();
        auto _ = fire();
        auto const first_to = now();
        EXPECT_TRUE(queue.dequeue(time::Deadline::passed(), &packet) == Status::Ok &&
                        is_packet(packet, first_from, first_to),
                    "bound, an interrupt sends a packet with the key and its time");

        auto const fold_from = now();
        auto _ = fire();
        auto const fold_to = now();
        auto _ = fire();
        EXPECT_TRUE(queue.dequeue(time::Deadline::passed(), &packet) == Status::TimeOut,
                    "two more before the ack send nothing");
        EXPECT_TRUE(object.ack() == Status::Ok, "the ack");
        EXPECT_TRUE(queue.dequeue(time::Deadline::passed(), &packet) == Status::Ok &&
                        is_packet(packet, fold_from, fold_to),
                    "sends them as one packet, with the first one's time");
        EXPECT_TRUE(object.ack() == Status::Ok, "and the next ack has nothing to send");

        auto const raised_from = now();
        raise();
        auto const read = read_within(queue, &packet);
        auto const raised_to = now();
        EXPECT_TRUE(read && is_packet(packet, raised_from, raised_to),
                    "an interrupt raised through the interrupt entry sends its packet too");
        EXPECT_TRUE(object.ack() == Status::Ok, "which is acked");
        EXPECT_TRUE(queue.dequeue(time::Deadline::passed(), &packet) == Status::TimeOut,
                    "leaving the port empty");
    }

    // A platform vector, and so in the interrupt entry's platform range,
    // whatever the number of IO-APIC pins.
    static_assert(static_cast<usize>(arch::IrqVec::PlatformIrqMin) + NO_SUCH_LINE <=
                  static_cast<usize>(arch::IrqVec::PlatformIrqMax));

    /// A vector no line has, raised by IPI on this CPU, then the free line's.
    /// No line's flow ends the first, so the root handler has to; left in
    /// service it would hold back on this CPU every vector of its priority
    /// class and below, the free line's among them, and the second would
    /// never come in. Preemption stays off across the two sends, so both
    /// reach the same CPU.
    auto check_vector_without_line() -> void {
        KernelHandle<InterruptDispatcher> interrupt;
        KernelHandle<PortDispatcher> port;
        auto rights = Rights::None;
        if (make(&interrupt) != Status::Ok ||
            PortDispatcher::create(PortCreateOptions::BindToInterrupt, &port, &rights) !=
                Status::Ok ||
            interrupt.dispatcher()->bind(port.dispatcher(), PACKET_KEY) != Status::Ok) {
            FAIL("take the line and bind it to a port, beside a vector no line has");
        }
        auto const unowned = static_cast<arch::IrqVec>(
            static_cast<usize>(arch::IrqVec::PlatformIrqMin) + NO_SUCH_LINE);

        auto packet = PortPacket{};
        auto const from = now();
        {
            task::AutoPreemptDisabler const same_cpu;
            apic_send_ipi_self(unowned, ApicDeliveryMode::Fixed);
            raise();
        }
        auto const read = read_within(*port.dispatcher(), &packet);
        auto const to = now();
        EXPECT_TRUE(irq::spurious_count(VIrqNum{NO_SUCH_LINE}).is_none(),
                    "a vector past every line has no line");
        EXPECT_TRUE(read && is_packet(packet, from, to),
                    "raised before the line's own, it is ended by the root handler: the line's "
                    "interrupt still comes in");
    }

    auto check_destroy() -> void {
        KernelHandle<InterruptDispatcher> interrupt;
        if (make(&interrupt) != Status::Ok) {
            FAIL("take the line for the destroy");
        }
        Waiter *waiter = nullptr;
        auto *const thread = park_waiter(interrupt.dispatcher(), &waiter);
        if (thread == nullptr) {
            return;
        }
        EXPECT_TRUE(interrupt.dispatcher()->destroy() == Status::Ok, "a destroy");
        if (!joined(thread)) {
            log::error("interruptline:   leaking a waiter; its thread may still use it");
            EXPECT_TRUE(false, "wakes the parked waiter");
            return;
        }
        EXPECT_TRUE(waiter->status == Status::Cancelled, "wakes the parked waiter with Cancelled");
        delete waiter;

        auto const spurious_before = irq::spurious_count(free_line());
        auto const result = fire();
        auto const spurious_after = irq::spurious_count(free_line());
        EXPECT_TRUE(result == irq::IrqReturn::None && spurious_before.is_some() &&
                        spurious_after.is_some() && *spurious_after == *spurious_before + 1,
                    "and lets the line go: a dispatch finds nobody on it");

        // The handle is still open; the line is free all the same.
        KernelHandle<InterruptDispatcher> next;
        EXPECT_TRUE(make(&next) == Status::Ok, "a create takes the line again");
        // Closing the destroyed object's last handle destroys nothing more:
        // the new owner keeps its line.
        interrupt.reset();
        KernelHandle<InterruptDispatcher> third;
        EXPECT_TRUE(make(&third) == Status::AlreadyBound,
                    "closing the destroyed object's handle leaves the new owner the line");

        // The last handle going destroys the object, which lets the line go.
        next.reset();
        EXPECT_TRUE(make(&third) == Status::Ok, "the last handle going lets the line go");
    }

    /// The kernel taking the line away from the object, as the removal of
    /// the line's domain does (irq::revoke_line_for_test()): the object is
    /// destroyed from the line's side, with the line's lock held, and its own
    /// destroy() that follows still has to be safe.
    auto check_revoked() -> void {
        KernelHandle<InterruptDispatcher> interrupt;
        if (make(&interrupt) != Status::Ok) {
            FAIL("take the line for the revoke");
        }
        Waiter *waiter = nullptr;
        auto *const thread = park_waiter(interrupt.dispatcher(), &waiter);
        if (thread == nullptr) {
            return;
        }
        EXPECT_TRUE(irq::revoke_line_for_test(free_line()) == Status::Ok,
                    "the kernel takes the line away");
        if (!joined(thread)) {
            log::error("interruptline:   leaking a waiter; its thread may still use it");
            EXPECT_TRUE(false, "wakes the parked waiter");
            // The line stays marked for the rest of the boot otherwise, and
            // every later check on it would fail for it.
            irq::unmark_dying_for_test(free_line());
            return;
        }
        EXPECT_TRUE(waiter->status == Status::Cancelled, "a parked waiter wakes with Cancelled");
        delete waiter;

        Instant timestamp = 0;
        EXPECT_TRUE(interrupt.dispatcher()->wait(&timestamp) == Status::Cancelled,
                    "a later wait answers Cancelled");
        KernelHandle<InterruptDispatcher> other;
        EXPECT_TRUE(make(&other) == Status::NoResource,
                    "a line marked for removal refuses an object");
        EXPECT_TRUE(irq::spurious_count(free_line()).is_some(), "though the line is still there");

        // The object's own destroy, which the last handle going makes, finds
        // the line gone from it already and waits for the removal to be done.
        EXPECT_TRUE(interrupt.dispatcher()->destroy() == Status::Ok,
                    "a destroy after the revoke answers Ok");
        EXPECT_TRUE(interrupt.dispatcher()->destroy() == Status::Ok, "and a second one");

        irq::unmark_dying_for_test(free_line());
        EXPECT_TRUE(make(&other) == Status::Ok, "once unmarked the line takes an object again");
        // Closing the revoked object's handle leaves the new owner the line.
        interrupt.reset();
        KernelHandle<InterruptDispatcher> third;
        EXPECT_TRUE(make(&third) == Status::AlreadyBound,
                    "and closing the revoked object's handle leaves the new owner the line");
        other.reset();
        EXPECT_TRUE(make(&third) == Status::Ok, "which goes when its last handle does");
        third.reset();
    }

    /// Where the removal below waits, in the middle of telling the object.
    struct HeldRemoval {
        std::atomic<InterruptDispatcher *> target{nullptr};
        std::atomic<bool> reached{false};
        std::atomic<bool> gate{false};
        /// The removal's last act before it lets go of the object.
        std::atomic<bool> is_over{false};
        std::atomic<bool> was_over_at_return{false};
        std::atomic<bool> destroy_returned{false};
        std::atomic<Status> destroy_status{Status::BadState};
    };
    HeldRemoval HELD_REMOVAL;

    auto hold_the_removal(InterruptDispatcher &interrupt,
                          InterruptDispatcher::InterleavePoint const point) -> void {
        if (point != InterruptDispatcher::InterleavePoint::LineRevoked ||
            HELD_REMOVAL.target.load(std::memory_order_acquire) != &interrupt) {
            return;
        }
        HELD_REMOVAL.reached.store(true, std::memory_order_release);
        auto const give_up = time::SteadyClock::now() + Seconds(5);
        while (!HELD_REMOVAL.gate.load(std::memory_order_acquire) &&
               time::SteadyClock::now() < give_up) {
            arch::spin_hint();
        }
        HELD_REMOVAL.is_over.store(true, std::memory_order_release);
    }

    /// The use after free that every destroy() waits for the line against, held still: the removal
    /// has told the object and is still inside it, with the line's lock held. The owner destroys
    /// the object meanwhile, on another CPU, and must not get back until the removal is done: if it
    /// did, it could free the object under the removal. Three CPUs: the removal and the destroy
    /// spin with interrupts off, so this thread cannot share one with either.
    auto check_destroy_waits_for_the_removal() -> void {
        auto const online = Cpu::online_mask();
        if (online.count() < 3) {
            log::info("interruptline: fewer than three CPUs, the destroy against a removal held "
                      "inside the object is skipped");
            return;
        }
        std::array<CpuNum, 3> cpus{};
        auto found = usize{0};
        online.for_each([&cpus, &found](CpuNum const cpu) {
            if (found < cpus.size()) {
                cpus[found] = cpu;
                found += 1;
            }
        });
        KernelHandle<InterruptDispatcher> interrupt;
        ASSERT_OK(make(&interrupt), "take the line for the held removal");

        auto *const self = Thread::Current::get();
        self->set_cpu_affinity_hard(CpuMask::of(cpus[0]));
        auto const undo = gktl::defer([self] {
            InterruptDispatcher::set_interleave_hook_for_test(nullptr);
            irq::unmark_dying_for_test(free_line());
            self->set_cpu_affinity_hard(cpu_possible_mask());
        });
        // A file-scope object, which the hook can reach, so an earlier run's answers are in it.
        for (auto *const answer:
             {&HELD_REMOVAL.reached, &HELD_REMOVAL.gate, &HELD_REMOVAL.is_over,
              &HELD_REMOVAL.was_over_at_return, &HELD_REMOVAL.destroy_returned}) {
            answer->store(false, std::memory_order_relaxed);
        }
        HELD_REMOVAL.destroy_status.store(Status::BadState, std::memory_order_relaxed);
        HELD_REMOVAL.target.store(interrupt.dispatcher().as_ptr_mut(), std::memory_order_release);
        InterruptDispatcher::set_interleave_hook_for_test(hold_the_removal);

        auto const start = [](char const *const name, Thread::StartRoutine const routine,
                              CpuNum const cpu) {
            auto *const thread = Thread::spawn(name, routine, nullptr, task::DEFAULT_PRIORITY);
            if (thread != nullptr) {
                thread->set_cpu_affinity_hard(CpuMask::of(cpu));
                auto _ = thread->resume();
            }
            return thread;
        };
        auto *const remover = start(
            "interruptline/revoke",
            [](void *) -> i32 {
                auto _ = irq::revoke_line_for_test(free_line());
                return 0;
            },
            cpus[1]);
        ASSERT_NONNULL(remover, "start the removal");
        auto const reached =
            poll_until([] { return HELD_REMOVAL.reached.load(std::memory_order_acquire); });
        EXPECT_TRUE(reached, "the removal tells the object");

        auto *const destroyer = start(
            "interruptline/destroy",
            [](void *) -> i32 {
                auto const status = HELD_REMOVAL.target.load(std::memory_order_acquire)->destroy();
                HELD_REMOVAL.was_over_at_return.store(
                    HELD_REMOVAL.is_over.load(std::memory_order_acquire),
                    std::memory_order_relaxed);
                HELD_REMOVAL.destroy_status.store(status, std::memory_order_relaxed);
                HELD_REMOVAL.destroy_returned.store(true, std::memory_order_release);
                return 0;
            },
            cpus[2]);

        // The gate is closed: a destroy that waits for the line cannot have
        // come back, however long it has had.
        auto _ = Thread::Current::sleep_for(Milliseconds(50), task::Interruptible::No);
        auto const returned_early = HELD_REMOVAL.destroy_returned.load(std::memory_order_acquire);
        HELD_REMOVAL.gate.store(true, std::memory_order_release);
        auto const all_joined = joined(remover) && destroyer != nullptr && joined(destroyer);

        EXPECT_FALSE(returned_early,
                     "a destroy of an object whose line is being taken away does not return while "
                     "the removal is inside it");
        EXPECT_TRUE(all_joined && HELD_REMOVAL.destroy_status.load() == Status::Ok &&
                        HELD_REMOVAL.was_over_at_return.load(),
                    "and returns Ok once the removal is done with the object");
    }

    /// Bound to a port, the object has a packet queued that the revoke takes
    /// back, as destroy() does, and says nothing more.
    auto check_revoked_bound() -> void {
        KernelHandle<InterruptDispatcher> interrupt;
        KernelHandle<PortDispatcher> port;
        auto rights = Rights::None;
        if (make(&interrupt) != Status::Ok ||
            PortDispatcher::create(PortCreateOptions::BindToInterrupt, &port, &rights) !=
                Status::Ok ||
            interrupt.dispatcher()->bind(port.dispatcher(), PACKET_KEY) != Status::Ok) {
            FAIL("take the line and bind it to a port for the revoke");
        }
        auto &object = *interrupt.dispatcher();
        auto &queue = *port.dispatcher();

        auto _ = fire();
        EXPECT_TRUE(irq::revoke_line_for_test(free_line()) == Status::Ok,
                    "the kernel takes the line away from a bound object with a packet queued");
        auto packet = PortPacket{};
        EXPECT_TRUE(queue.dequeue(time::Deadline::passed(), &packet) == Status::TimeOut,
                    "the queued packet is taken back from the port");
        EXPECT_TRUE(object.ack() == Status::Cancelled, "and an ack answers Cancelled");
        EXPECT_TRUE(object.destroy() == Status::Ok, "a destroy after the revoke answers Ok");

        irq::unmark_dying_for_test(free_line());
        interrupt.reset();
        KernelHandle<InterruptDispatcher> next;
        EXPECT_TRUE(make(&next) == Status::Ok, "the line is free once it is unmarked");
    }

    auto check_modes() -> void {
        auto mode_after = [](InterruptOptions const mode) -> ustl::Option<irq::TriggerMode> {
            KernelHandle<InterruptDispatcher> interrupt;
            if (make(&interrupt, mode) != Status::Ok) {
                return ustl::NONE;
            }
            auto const read = irq::trigger_mode(free_line());
            if (read.is_err()) {
                return ustl::NONE;
            }
            return *read;
        };
        auto const level = mode_after(InterruptOptions::ModeLevelHigh);
        auto const kept = mode_after(InterruptOptions::ModeDefault);
        // Back to how the platform programmed the line, edge and active high,
        // which is how irq.test expects to find it too.
        auto const edge = mode_after(InterruptOptions::ModeEdgeHigh);

        EXPECT_TRUE(level.is_some() && *level == irq::TriggerMode::Level,
                    "a level mode makes the line level-triggered");
        EXPECT_TRUE(kept.is_some() && *kept == irq::TriggerMode::Level,
                    "the default mode leaves it so");
        EXPECT_TRUE(edge.is_some() && *edge == irq::TriggerMode::Edge,
                    "an edge mode makes it edge-triggered again");
    }

    /// A level object, unbound: an interrupt masks its line before the wait
    /// takes it, and the line stays masked while the driver services the
    /// device, until its next wait, which is the ack, unmasks it -- unless an
    /// interrupt came since, which that wait takes, leaving the line masked.
    /// The next interrupt, with a wait parked, masks the line again and wakes
    /// it.
    auto check_level_mask_unbound() -> void {
        KernelHandle<InterruptDispatcher> interrupt;
        if (make(&interrupt, InterruptOptions::ModeLevelHigh) != Status::Ok) {
            FAIL("take the line in a level mode");
        }
        EXPECT_TRUE(line_unmasked(), "a level object's line is unmasked once it is created");

        auto _ = fire();
        EXPECT_TRUE(line_masked(), "a level interrupt masks the line");
        auto at = Instant{-1};
        auto const taken = interrupt.dispatcher()->wait(&at);
        EXPECT_TRUE(taken == Status::Ok && line_masked(),
                    "and the line stays masked once a wait has taken the interrupt");

        // One more before the ack: the next wait acks the last interrupt and
        // takes this one at once, and the object is owed an ack for it, so
        // nothing may unmask the line in between.
        auto _ = fire();
        auto const retaken = interrupt.dispatcher()->wait(&at);
        EXPECT_TRUE(retaken == Status::Ok && line_masked(),
                    "a wait that takes the interrupt since leaves the line masked");

        // The next wait finds nothing pending: it is the ack of the one the
        // last wait took, unmasks the line, and parks.
        Waiter *waiter = nullptr;
        auto *const thread = park_waiter(interrupt.dispatcher(), &waiter);
        if (thread == nullptr) {
            return;
        }
        EXPECT_TRUE(line_unmasked(), "the next wait acks it: it unmasks the line and parks");

        auto _ = fire();
        auto const ended = joined(thread);
        EXPECT_TRUE(ended && waiter->status == Status::Ok && line_masked(),
                    "an interrupt with that wait parked masks the line again and wakes it");
        if (!ended) {
            // A destroy ends the wait; then it is reaped or leaked.
            auto _ = interrupt.dispatcher()->destroy();
            auto _ = reap(thread, waiter);
            return;
        }
        delete waiter;
    }

    /// A level object bound to a port: an interrupt masks its line as its
    /// packet goes out, and the line stays masked until an ack finds nothing
    /// more to send. An interrupt raised through the interrupt entry, in
    /// interrupt context, masks it as a dispatch does, and the destroy masks
    /// the line it lets go.
    auto check_level_mask_bound() -> void {
        KernelHandle<InterruptDispatcher> interrupt;
        KernelHandle<PortDispatcher> port;
        auto rights = Rights::None;
        if (make(&interrupt, InterruptOptions::ModeLevelHigh) != Status::Ok ||
            PortDispatcher::create(PortCreateOptions::BindToInterrupt, &port, &rights) !=
                Status::Ok ||
            interrupt.dispatcher()->bind(port.dispatcher(), PACKET_KEY) != Status::Ok) {
            FAIL("take the line in a level mode and bind it to a port");
        }
        auto &object = *interrupt.dispatcher();
        auto &queue = *port.dispatcher();
        auto packet = PortPacket{};

        auto _ = fire();
        auto const sent = queue.dequeue(time::Deadline::passed(), &packet) == Status::Ok;
        EXPECT_TRUE(sent && line_masked(),
                    "bound, a level interrupt masks the line as its packet goes out");

        // One more before the ack: it waits for the ack, which sends it.
        auto _ = fire();
        auto const resent = object.ack() == Status::Ok &&
                            queue.dequeue(time::Deadline::passed(), &packet) == Status::Ok;
        EXPECT_TRUE(resent && line_masked(),
                    "an ack that sends the interrupt since leaves the line masked");
        EXPECT_TRUE(object.ack() == Status::Ok, "the next ack, with nothing to send");
        EXPECT_TRUE(line_unmasked(), "unmasks the line");

        // The mask is polled for, as the packet is. The line's flow masks the
        // line before the handler queues the packet, so the mask should be in
        // place by the time the packet is read; the poll keeps the check from
        // resting on how a reader on another CPU sees the two writes -- this
        // thread, moved off its CPU between sending the IPI and taking it,
        // would be such a reader.
        raise();
        auto const read = read_within(queue, &packet);
        auto const masked = read && poll_until([] { return line_masked(); });
        EXPECT_TRUE(masked, "an interrupt raised through the interrupt entry masks the line too");
        auto const acked = object.ack();
        EXPECT_TRUE(acked == Status::Ok && line_unmasked(), "and its ack unmasks it");

        // Unmasked here, so only the destroy can mask the line: nobody is on
        // it afterwards to service a device that holds it raised.
        auto const destroyed = object.destroy();
        EXPECT_TRUE(destroyed == Status::Ok && line_masked(),
                    "a destroy masks the level line it lets go");
    }

    std::atomic<InterruptDispatcher *> COMPLETION_TARGET{nullptr};

    auto interrupt_before_completion(InterruptDispatcher &interrupt,
                                     InterruptDispatcher::InterleavePoint const point) -> void {
        if (point != InterruptDispatcher::InterleavePoint::BeforeCompletion ||
            COMPLETION_TARGET.load(std::memory_order_acquire) != &interrupt) {
            return;
        }
        COMPLETION_TARGET.store(nullptr, std::memory_order_release);
        auto _ = fire(); // Establish newer work before the old completion takes L1.
    }

    auto check_completion_revalidation() -> void {
        {
            KernelHandle<InterruptDispatcher> interrupt;
            KernelHandle<PortDispatcher> port;
            auto rights = Rights::None;
            if (make(&interrupt, InterruptOptions::ModeLevelHigh) != Status::Ok ||
                PortDispatcher::create(PortCreateOptions::BindToInterrupt, &port, &rights) !=
                    Status::Ok ||
                interrupt.dispatcher()->bind(port.dispatcher(), PACKET_KEY) != Status::Ok) {
                FAIL("prepare the bound completion interleaving");
            }
            auto &object = *interrupt.dispatcher();
            auto &queue = *port.dispatcher();
            auto packet = PortPacket{};
            auto _ = fire();
            EXPECT_TRUE(queue.dequeue(time::Deadline::passed(), &packet) == Status::Ok &&
                            line_masked(),
                        "the first packet leaves the deferred line masked");

            COMPLETION_TARGET.store(&object, std::memory_order_release);
            InterruptDispatcher::set_interleave_hook_for_test(interrupt_before_completion);
            auto const acked = object.ack();
            InterruptDispatcher::set_interleave_hook_for_test(nullptr);
            COMPLETION_TARGET.store(nullptr, std::memory_order_release);
            EXPECT_TRUE(acked == Status::Ok &&
                            queue.dequeue(time::Deadline::passed(), &packet) == Status::Ok &&
                            line_masked(),
                        "an old ack cannot unmask newer work admitted before completion");
            EXPECT_TRUE(object.ack() == Status::Ok && line_unmasked(),
                        "the new packet's own ack reopens the line");
        }
        {
            KernelHandle<InterruptDispatcher> interrupt;
            if (make(&interrupt, InterruptOptions::ModeLevelHigh) != Status::Ok) {
                FAIL("prepare the wait completion interleaving");
            }
            auto &object = *interrupt.dispatcher();
            auto timestamp = Instant{0};
            auto _ = fire();
            EXPECT_TRUE(object.wait(&timestamp) == Status::Ok, "take the first interrupt");

            COMPLETION_TARGET.store(&object, std::memory_order_release);
            InterruptDispatcher::set_interleave_hook_for_test(interrupt_before_completion);
            auto const waited = object.wait(&timestamp);
            InterruptDispatcher::set_interleave_hook_for_test(nullptr);
            COMPLETION_TARGET.store(nullptr, std::memory_order_release);
            EXPECT_TRUE(waited == Status::Ok && line_masked(),
                        "wait-as-ack cannot unmask an interrupt injected before completion");
        }
    }

    /// An edge object: nothing it does masks its line, unbound or bound, until
    /// its destroy lets the line go. An edge is one event, so there is no level to hold the line raised while
    /// the device is serviced, and a masked edge line would lose the edges
    /// that come meanwhile. Creating it with an edge mode also puts the line
    /// back to how the platform programmed it, as irq.test expects to find
    /// it.
    auto check_edge_mask() -> void {
        auto never_masked = true;
        auto const look = [&never_masked](char const *const after) {
            if (!line_unmasked()) {
                log::error("interruptline:   the edge line is not unmasked after {}", after);
                never_masked = false;
            }
        };

        {
            KernelHandle<InterruptDispatcher> interrupt;
            if (make(&interrupt, InterruptOptions::ModeEdgeHigh) != Status::Ok) {
                FAIL("take the line in an edge mode");
            }
            look("its create");
            auto _ = fire();
            look("an interrupt");
            auto at = Instant{-1};
            auto _ = interrupt.dispatcher()->wait(&at);
            look("the wait that takes it");
            // The next wait acks that one and takes this one at once.
            auto _ = fire();
            auto _ = interrupt.dispatcher()->wait(&at);
            look("the wait that acks it and takes the next");
        }

        KernelHandle<InterruptDispatcher> interrupt;
        KernelHandle<PortDispatcher> port;
        auto rights = Rights::None;
        if (make(&interrupt, InterruptOptions::ModeEdgeHigh) != Status::Ok ||
            PortDispatcher::create(PortCreateOptions::BindToInterrupt, &port, &rights) !=
                Status::Ok ||
            interrupt.dispatcher()->bind(port.dispatcher(), PACKET_KEY) != Status::Ok) {
            FAIL("take the line in an edge mode and bind it to a port");
        }
        auto &object = *interrupt.dispatcher();
        auto &queue = *port.dispatcher();
        auto packet = PortPacket{};
        auto _ = fire();
        auto _ = queue.dequeue(time::Deadline::passed(), &packet);
        look("a bound interrupt's packet");
        auto _ = fire();
        auto _ = object.ack();
        auto _ = queue.dequeue(time::Deadline::passed(), &packet);
        look("an ack that sends the interrupt since");
        auto _ = object.ack();
        look("the ack with nothing to send");
        raise();
        auto _ = read_within(queue, &packet);
        look("an interrupt raised through the interrupt entry");
        auto _ = object.ack();
        look("its ack");

        EXPECT_TRUE(never_masked,
                    "an edge object's line is never masked: not by its create, an interrupt, a "
                    "wait, a packet or an ack");

        // Its destroy is the one thing that masks it, as it lets the line go.
        auto const destroyed = object.destroy();
        EXPECT_TRUE(destroyed == Status::Ok && line_masked(),
                    "a destroy masks the edge line it lets go");
    }

    auto mode_name(irq::TriggerMode const mode) -> char const * {
        if (mode == irq::TriggerMode::Level) {
            return "level";
        }
        return "edge";
    }

    struct ModeRace;

    /// One of the two threads racing to create an object on the free line,
    /// the mode it asks for, and what its create answered this round.
    struct Racer {
        ModeRace *race = nullptr;
        InterruptOptions mode = InterruptOptions::ModeDefault;
        irq::TriggerMode asked = irq::TriggerMode::Edge;
        /// Written by the racer before it counts itself finished, and read
        /// and emptied by the test thread once both have, before the next
        /// round starts.
        Status status = Status::Ok;
        KernelHandle<InterruptDispatcher> interrupt;
    };

    /// The two racers, and the rounds the test thread starts and judges. On
    /// the heap: a racer that never stops still points at it, so on that
    /// path it is leaked.
    struct ModeRace {
        /// The round the test thread has started, counted from 1. Each racer
        /// creates once every time it changes.
        std::atomic<usize> round{0};
        /// How many racers have finished the current round.
        std::atomic<usize> finished{0};
        std::atomic<bool> stop{false};
        std::array<Racer, 2> racers;
    };

    /// Creates once a round, as soon as the round starts. It spins for the
    /// start rather than sleeps, so that the two racers leave it as close
    /// together as their CPUs allow and their creates overlap: the race is
    /// over the few instructions between one create's mode step and its
    /// attach, which a wakeup's latency would step over.
    auto race_loop(void *const arg) -> i32 {
        auto &racer = *static_cast<Racer *>(arg);
        auto &race = *racer.race;
        auto seen = usize{0};
        for (;;) {
            auto round = race.round.load(std::memory_order_acquire);
            while (round == seen) {
                if (race.stop.load(std::memory_order_acquire)) {
                    return 0;
                }
                arch::spin_hint();
                round = race.round.load(std::memory_order_acquire);
            }
            seen = round;
            auto rights = Rights::None;
            racer.status = InterruptEventDispatcher::create(&racer.interrupt, &rights, free_line(),
                                                            racer.mode);
            race.finished.fetch_add(1, std::memory_order_acq_rel);
        }
    }

    /// Stops the racers that were started and reaps them; false, with
    /// |race| leaked, if one never ended.
    auto stop_racers(ModeRace *const race, std::array<Thread *, 2> const &threads) -> bool {
        race->stop.store(true, std::memory_order_release);
        auto all_joined = true;
        for (auto *const thread: threads) {
            if (thread != nullptr && !joined(thread)) {
                all_joined = false;
            }
        }
        if (!all_joined) {
            log::error("interruptline:   a racer did not stop; leaking the race");
            return false;
        }
        delete race;
        return true;
    }

    auto check_mode_race() -> void {
        auto const num_cpus = Cpu::num_online_cpus();
        if (num_cpus < 2) {
            log::warn("interruptline:   skipped the mode race: it needs two online CPUs, "
                      "have {}",
                      num_cpus);
            return;
        }
        auto *const race = new (mm::ALLOC_KERNEL) ModeRace{};
        if (race == nullptr) {
            FAIL("allocate the mode race");
        }
        race->racers[0].race = race;
        race->racers[0].mode = InterruptOptions::ModeEdgeHigh;
        race->racers[0].asked = irq::TriggerMode::Edge;
        race->racers[1].race = race;
        race->racers[1].mode = InterruptOptions::ModeLevelHigh;
        race->racers[1].asked = irq::TriggerMode::Level;

        // Two CPUs besides this one where there are, so that neither racer
        // shares its CPU with the test thread that starts the rounds.
        auto const here = Cpu::id();
        auto cpus = std::array<CpuNum, 2>{static_cast<CpuNum>((here + 1) % num_cpus),
                                          static_cast<CpuNum>((here + 2) % num_cpus)};
        if (num_cpus == 2) {
            cpus[1] = here;
        }
        auto threads = std::array<Thread *, 2>{};
        for (usize i = 0; i < threads.size(); ++i) {
            threads[i] = Thread::spawn("interruptline-race", race_loop, &race->racers[i],
                                       task::DEFAULT_PRIORITY);
            if (threads[i] == nullptr) {
                EXPECT_TRUE(false, "spawn the racers");
                auto _ = stop_racers(race, threads);
                return;
            }
            threads[i]->set_cpu_affinity_hard(CpuMask::of(cpus[i]));
            auto _ = threads[i]->resume();
        }

        auto judged = usize{0};
        auto not_one_winner = usize{0};
        auto wrong_mode = usize{0};
        auto wins = std::array<usize, 2>{};
        for (usize round = 1; round <= MODE_RACE_ROUNDS; ++round) {
            race->finished.store(0, std::memory_order_relaxed);
            race->round.store(round, std::memory_order_release);
            if (!poll_until(
                    [race] { return race->finished.load(std::memory_order_acquire) == 2; })) {
                log::error("interruptline:   round {} never finished", round);
                break;
            }
            judged += 1;

            auto &first = race->racers[0];
            auto &second = race->racers[1];
            auto const first_won =
                first.status == Status::Ok && second.status == Status::AlreadyBound;
            auto const second_won =
                second.status == Status::Ok && first.status == Status::AlreadyBound;
            if (!first_won && !second_won) {
                not_one_winner += 1;
                if (not_one_winner <= MODE_RACE_LOGGED) {
                    log::error("interruptline:   round {}: the {} create answered {}, the {} "
                               "create {}",
                               round, mode_name(first.asked), to_string(first.status),
                               mode_name(second.asked), to_string(second.status));
                }
            } else {
                auto winner = usize{0};
                if (second_won) {
                    winner = 1;
                }
                wins[winner] += 1;
                auto const asked = race->racers[winner].asked;
                auto const now_mode = irq::trigger_mode(free_line());
                if (now_mode.is_err() || *now_mode != asked) {
                    wrong_mode += 1;
                    if (wrong_mode <= MODE_RACE_LOGGED) {
                        auto now_name = "unreadable";
                        if (now_mode.is_ok()) {
                            now_name = mode_name(*now_mode);
                        }
                        log::error("interruptline:   round {}: the {} create took the line, "
                                   "which is {}",
                                   round, mode_name(asked), now_name);
                    }
                }
            }
            // The winner's last handle going destroys its object, which lets
            // the line go for the next round; the loser holds nothing.
            first.interrupt.reset();
            second.interrupt.reset();
        }

        if (!stop_racers(race, threads)) {
            EXPECT_TRUE(false, "the racers stop");
            return;
        }
        // Back to how the platform programmed the line, edge and active high,
        // which is how irq.test expects to find it.
        auto const edge_mode = [] {
            KernelHandle<InterruptDispatcher> restore;
            return make(&restore, InterruptOptions::ModeEdgeHigh) == Status::Ok;
        }();

        log::info("interruptline:   {} rounds of the mode race on CPUs {} and {}: edge took "
                  "the line {} times, level {}; {} left it in the other's mode, {} had no one "
                  "winner",
                  judged, cpus[0], cpus[1], wins[0], wins[1], wrong_mode, not_one_winner);
        EXPECT_EQ(judged, MODE_RACE_ROUNDS, "every round of the mode race finishes");
        EXPECT_EQ(not_one_winner, usize{0},
                  "each round, one create takes the line and the other answers AlreadyBound");
        EXPECT_EQ(wrong_mode, usize{0},
                  "and the line signals as the create that took it asked, never as the other");
        EXPECT_TRUE(edge_mode, "the line is put back to edge after the race");
    }

    auto check_refusals() -> void {
        KernelHandle<InterruptDispatcher> interrupt;
        auto rights = Rights::None;
        EXPECT_TRUE(InterruptEventDispatcher::create(&interrupt, &rights,
                                                     VIrqNum{platform::pc::ISA_IRQ_SERIAL2},
                                                     InterruptOptions::Virtual) == Status::InvArgs,
                    "a physical line refuses Virtual");
        EXPECT_TRUE(make(&interrupt, static_cast<InterruptOptions>(5U << 1)) == Status::InvArgs,
                    "and a mode that names none");
        // 0x1 was RemapIrq, retired: the bit is reserved and refused, and the
        // refusal comes before the line is looked at.
        EXPECT_TRUE(InterruptEventDispatcher::create(&interrupt, &rights, free_line(),
                                                     static_cast<InterruptOptions>(0x1)) ==
                        Status::InvArgs,
                    "the retired RemapIrq bit");
        EXPECT_TRUE(InterruptEventDispatcher::create(&interrupt, &rights, VIrqNum{NO_SUCH_LINE},
                                                     InterruptOptions::ModeDefault) ==
                        Status::NoResource,
                    "a number no line has answers NoResource");
        EXPECT_TRUE(InterruptEventDispatcher::create(&interrupt, &rights, VIrqNum{NO_SUCH_LINE},
                                                     InterruptOptions::ModeEdgeHigh) ==
                        Status::NoResource,
                    "with a mode as well");
    }

    /// The thread raising the line on another CPU, and the test thread
    /// destroying objects on it. On the heap: a raiser that never stops still
    /// points at it, so on that path it is leaked.
    struct Teardown {
        std::atomic<bool> stop{false};
        std::atomic<usize> raised{0};
    };

    auto raise_loop(void *const arg) -> i32 {
        auto &teardown = *static_cast<Teardown *>(arg);
        while (!teardown.stop.load(std::memory_order_acquire)) {
            raise();
            teardown.raised.fetch_add(1, std::memory_order_relaxed);
            arch::spin_hint();
        }
        return 0;
    }

    auto check_teardown() -> void {
        auto const num_cpus = Cpu::num_online_cpus();
        if (num_cpus < 2) {
            log::warn("interruptline:   skipped the teardown race: it needs two online CPUs, "
                      "have {}",
                      num_cpus);
            return;
        }
        auto *const teardown = new (mm::ALLOC_KERNEL) Teardown{};
        if (teardown == nullptr) {
            FAIL("allocate the teardown race");
        }
        auto *const raiser =
            Thread::spawn("interruptline-raise", raise_loop, teardown, task::DEFAULT_PRIORITY);
        if (raiser == nullptr) {
            EXPECT_TRUE(false, "spawn the raiser");
            delete teardown;
            return;
        }
        // Another CPU than this one, so that its interrupts race the destroys
        // rather than wait for them.
        raiser->set_cpu_affinity_hard(CpuMask::of(static_cast<CpuNum>((Cpu::id() + 1) % num_cpus)));
        auto _ = raiser->resume();

        auto made = usize{0};
        auto reached = usize{0};
        for (usize round = 0; round < TEARDOWN_ROUNDS; ++round) {
            KernelHandle<InterruptDispatcher> interrupt;
            if (make(&interrupt) != Status::Ok) {
                continue;
            }
            made += 1;
            // Let the raiser's interrupts reach the object, so the destroy
            // below has a handler to race; the wait takes one, parking until
            // one comes should none have yet.
            auto at = Instant{0};
            auto const raised = teardown->raised.load(std::memory_order_relaxed);
            if (poll_until([&] {
                    return teardown->raised.load(std::memory_order_relaxed) > raised + 1;
                }) &&
                interrupt.dispatcher()->wait(&at) == Status::Ok) {
                reached += 1;
            }
            // The handle goes at the end of the round: destroy(), with the
            // raiser's interrupts still coming in.
        }

        teardown->stop.store(true, std::memory_order_release);
        if (!joined(raiser)) {
            log::error("interruptline:   the raiser did not stop; leaking its state");
            EXPECT_TRUE(false, "the raiser stops");
            return;
        }
        log::info("interruptline:   {} rounds, {} objects reached by {} interrupts",
                  TEARDOWN_ROUNDS, reached, teardown->raised.load(std::memory_order_relaxed));
        delete teardown;
        EXPECT_EQ(made, TEARDOWN_ROUNDS, "every round's object takes the line the last one let go");
        EXPECT_EQ(reached, TEARDOWN_ROUNDS,
                  "another CPU's interrupts reach every one before it is destroyed");
    }

    KTEST(InterruptLine, CreateDeliveryMaskingAndTeardownOnAPhysicalLine) {
        check_timer_line();
        check_take_line();
        check_wakes_waiter(false, "a dispatch wakes a parked waiter");
        check_wakes_waiter(true, "an interrupt raised by IPI wakes a parked waiter");
        check_port();
        check_vector_without_line();
        check_destroy();
        check_revoked();
        check_destroy_waits_for_the_removal();
        check_revoked_bound();
        check_modes();
        check_level_mask_unbound();
        check_level_mask_bound();
        check_completion_revalidation();
        check_edge_mask();
        check_mode_race();
        check_refusals();
        check_teardown();

        // Whatever happened above, the line is free again: every object was
        // destroyed with its last handle.
        KernelHandle<InterruptDispatcher> last;
        EXPECT_TRUE(make(&last) == Status::Ok, "the line is free at the end");
    }
} // namespace
} // namespace ours
