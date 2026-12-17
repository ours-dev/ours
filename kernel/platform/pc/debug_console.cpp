/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#include <ours/compiler.hpp>
#include <ours/irq/mod.hpp>
#include <ours/irq/registration.hpp>
#include <ours/lockdep.hpp>
#include <ours/platform/debug_console.hpp>
#include <ours/platform/isa.hpp>
#include <ours/sync/event.hpp>
#include <ours/sync/mutex.hpp>
#include <ours/task/thread.hpp>
#include <ours/time/timer.hpp>

#include <arch/x86/io.hpp>
#include <gktl/init_hook.hpp>
#include <logz4/log.hpp>
#include <ustl/chrono/duration.hpp>

namespace ours::platform {
namespace {
    constexpr u16 COM1_PORT = 0x3F8;

    /// Interrupt enable register, and the one bit of it used here: a byte has
    /// been received. With the FIFO on, the UART raises it when the FIFO
    /// reaches its trigger level, and also when a byte has sat in the FIFO for
    /// a few character times with nothing after it, so a single key press
    /// arrives without the trigger level having to be met.
    constexpr u16 COM1_IER = COM1_PORT + 1;
    constexpr u8 IER_RECEIVED = 0x01;

    /// Modem control register. A PC's UART drives its interrupt pin only
    /// while OUT2 is set.
    constexpr u16 COM1_MCR = COM1_PORT + 4;
    constexpr u8 MCR_OUT2 = 0x08;

    constexpr u16 COM1_LSR = COM1_PORT + 5;
    constexpr u8 LSR_RECEIVED = 0x01;

    /// How long a reader sleeps between looks at the UART when the line could
    /// not be attached.
    constexpr auto POLL_INTERVAL = ustl::chrono::Milliseconds(1);

    auto receive_ready() -> bool {
        return (arch::inb(COM1_LSR) & LSR_RECEIVED) != 0;
    }

    auto receive_byte() -> char {
        return static_cast<char>(arch::inb(COM1_PORT));
    }

    auto normalize(char const byte) -> char {
        if (byte == '\r') {
            return '\n';
        }
        return byte;
    }

    /// The console's receive side. A reader that finds the UART empty sleeps
    /// until the UART interrupts, and does not spin: on a machine with one
    /// CPU a thread that spins in the kernel until a key is pressed takes
    /// that CPU from every other thread for as long as it waits.
    ///
    /// The interrupt only wakes; the bytes stay in the UART's FIFO until a
    /// reader takes them, as they did when the read polled. The handler turns
    /// the receive interrupt off before it wakes the reader, so a byte nobody
    /// has read yet cannot raise the line again, on an edge or a level pin
    /// alike, and the reader turns it on again before it sleeps.
    ///
    /// One reader at a time, since a wake belongs to one reader: two readers
    /// asleep on the same wake would leave the second asleep with the
    /// interrupt off and bytes waiting.
    class ConsoleInput {
        using Self = ConsoleInput;

      public:
        ConsoleInput()
            : m_registration({.handle = &Self::on_received}, this,
                             irq::RegistrationOptions::Permanent) {}

        /// Takes the serial line, once, before any thread can read. The line
        /// is the kernel's for good, as the timer's is: no program can create
        /// an interrupt object on it. When it cannot be taken the readers
        /// poll instead, and the log says so.
        auto init() -> void;

        auto read(char *buffer, usize capacity, usize *actual) -> Status;

      private:
        /// How a reader finds out a byte has arrived.
        enum class Mode : u8 {
            /// The UART's interrupt wakes the reader.
            Interrupt,
            /// The line could not be attached, so the reader looks at the
            /// UART every POLL_INTERVAL.
            Poll,
        };

        /// Runs on the receive interrupt, under the line's lock with
        /// interrupts off.
        static auto on_received(VIrqNum line, void *context) -> irq::IrqReturn;

        /// Attaches the serial line and unmasks it. The UART's own interrupt
        /// stays off until a reader asks for it.
        auto attach_line() -> Status;

        /// Returns when a byte may be there. Ok is no promise of one: the
        /// wake can be a stale one, and the caller looks again.
        TA_REQUIRES(m_lock) auto wait_for_byte() -> Status;

        lockdep::Lock<sync::Mutex> m_lock{lockdep::lock_class<struct ConsoleInputLock>()};
        sync::Event m_received{sync::Event::Options::AutoUnsignal};
        irq::Registration m_registration;

        /// Written once by init(), before the first read, and only read after.
        Mode m_mode = Mode::Poll;
    };

    auto ConsoleInput::on_received(VIrqNum, void *const context) -> irq::IrqReturn {
        auto &self = *static_cast<Self *>(context);
        arch::outb(COM1_IER, 0);
        self.m_received.signal();
        return irq::IrqReturn::Handled;
    }

    auto ConsoleInput::attach_line() -> Status {
        auto const line = isa_irq_line(ISA_IRQ_SERIAL1);
        if (line == VIrqNum::Invalid) {
            return Status::NotFound;
        }
        if (auto const status = irq::attach(line, m_registration); status != Status::Ok) {
            return status;
        }
        arch::outb(COM1_MCR, static_cast<u8>(arch::inb(COM1_MCR) | MCR_OUT2));
        return irq::unmask(line);
    }

    auto ConsoleInput::init() -> void {
        auto const attached = attach_line();
        if (attached != Status::Ok) {
            log::warn("debug console: no receive interrupt ({}), polling the UART",
                      to_string(attached));
            return;
        }
        m_mode = Mode::Interrupt;
    }

    auto ConsoleInput::wait_for_byte() -> Status {
        if (m_mode == Mode::Poll) {
            return task::Thread::Current::sleep_for(POLL_INTERVAL, task::Interruptible::Yes);
        }

        // Turn the interrupt on first and look second: a byte that came in
        // before it was on is seen by the look, and one that comes in after
        // raises the interrupt, whose wake the wait below takes even if it
        // has not started yet (the event keeps one).
        arch::outb(COM1_IER, IER_RECEIVED);
        if (receive_ready()) {
            return Status::Ok;
        }
        return m_received.wait(time::Deadline::infinite());
    }

    auto ConsoleInput::read(char *const buffer, usize const capacity, usize *const actual)
        -> Status {
        *actual = 0;
        if (capacity == 0) {
            return Status::Ok;
        }

        Guard<sync::Mutex> guard{m_lock};
        while (!receive_ready()) {
            // An interrupted wait is the reader's thread being killed or
            // suspended; nothing was read.
            if (auto const waited = wait_for_byte(); waited != Status::Ok) {
                return waited;
            }
        }

        usize count = 0;
        while (count < capacity && receive_ready()) {
            buffer[count++] = normalize(receive_byte());
        }
        *actual = count;
        return Status::Ok;
    }

    ConsoleInput CONSOLE_INPUT;
} // namespace

auto debug_console_read(char *const buffer, usize const capacity, usize *const actual) -> Status {
    return CONSOLE_INPUT.read(buffer, capacity, actual);
}

namespace {
    auto platform_init_debug_console() -> void {
        CONSOLE_INPUT.init();
    }
    GKTL_INIT_HOOK(DebugConsoleInit, platform_init_debug_console, gktl::InitLevel::Irq + 1);
} // namespace
} // namespace ours::platform
