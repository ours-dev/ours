/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#include <ours/compiler.hpp>
#include <ours/cpu.hpp>
#include <ours/irq/mod.hpp>
#include <ours/irq/registration.hpp>
#include <ours/lockdep.hpp>
#include <ours/mm/cfg.hpp>
#include <ours/mm/cpu_local.hpp>
#include <ours/mm/physmap.hpp>
#include <ours/mm/vm_area.hpp>
#include <ours/mm/vm_aspace.hpp>
#include <ours/mm/vm_mapping.hpp>
#include <ours/phys/handoff.hpp>
#include <ours/platform/debug_console.hpp>
#include <ours/platform/mmio.hpp>
#include <ours/sync/event.hpp>
#include <ours/sync/mutex.hpp>
#include <ours/sync/spin_lock.hpp>
#include <ours/task/thread.hpp>
#include <ours/time/cfg.hpp>
#include <ours/time/timer.hpp>

#include <atomic>

#include <arch/interrupt.hpp>
#include <arch/spin_hint.hpp>
#include <arch/tick.hpp>
#if defined(ARCH_X86)
#include <arch/x86/io.hpp>
#endif
#include <gktl/init_hook.hpp>
#include <logz4/clock.hpp>
#include <logz4/log.hpp>
#include <ustl/chrono/duration.hpp>
#include <ustl/mem/align.hpp>

namespace ours::platform {
namespace {
    // 16550 register offsets.
    constexpr usize UART16550_DATA = 0; // RBR (read) / THR (write)
    constexpr usize UART16550_IER = 1;  // Interrupt Enable Register
    constexpr usize UART16550_MCR = 4;  // Modem Control Register
    constexpr usize UART16550_LSR = 5;  // Line Status Register

    constexpr u8 UART16550_IER_RECEIVED = 0x01;
    constexpr u8 UART16550_MCR_OUT2 = 0x08;
    constexpr u8 UART16550_LSR_RECEIVED = 0x01;
    constexpr u8 UART16550_LSR_TX_EMPTY = 0x20;

    // ARM PrimeCell PL011 register offsets and flags.
    constexpr usize PL011_DR = 0x00;
    constexpr usize PL011_FR = 0x18;
    constexpr usize PL011_IMSC = 0x38;
    constexpr usize PL011_ICR = 0x44;

    constexpr u32 PL011_FR_RXFE = 1u << 4;
    constexpr u32 PL011_FR_TXFF = 1u << 5;
    constexpr u32 PL011_INT_RX = (1u << 4) | (1u << 6); // RXIM/RXIC | RTIM/RTIC

    /// Bounded panic-mode wait for the TX lock, in hardware ticks.
    constexpr auto PANIC_LOCK_TICKS = usize{250'000'000};

    /// Polling interval when no RX interrupt line is available (or before
    /// InitLevel::IrqDevices).
    constexpr auto POLL_INTERVAL = ustl::chrono::Milliseconds(1);

    /// Capacity of the interrupt-fed software RX ring buffer (power of two).
    constexpr usize RX_RING_CAPACITY = 512;
    static_assert((RX_RING_CAPACITY & (RX_RING_CAPACITY - 1)) == 0);

    /// One CPU's account of its console TX writes, in hardware ticks: how often
    /// a write found the lock taken and how long it waited, and how long a
    /// write kept interrupts off from first to last.
    class WriteAccount final {
      public:
        struct Totals final {
            u64 writes;
            u64 waits;
            u64 wait_ticks;
            u64 longest_wait;
            u64 longest_off;
            u64 offs_over_tick;
            u64 ticks_past_tick;
        };

        auto add_wait(u64 const ticks) -> void {
            bump(m_waits, 1);
            bump(m_wait_ticks, ticks);
            raise(m_longest_wait, ticks);
        }

        auto add_write(u64 const ticks, u64 const tick_period) -> void {
            bump(m_writes, 1);
            raise(m_longest_off, ticks);
            if (tick_period != 0 && ticks > tick_period) {
                bump(m_offs_over_tick, 1);
                bump(m_ticks_past_tick, ticks - tick_period);
            }
        }

        [[nodiscard]]
        auto totals() const -> Totals {
            return {
                .writes = m_writes.load(std::memory_order_relaxed),
                .waits = m_waits.load(std::memory_order_relaxed),
                .wait_ticks = m_wait_ticks.load(std::memory_order_relaxed),
                .longest_wait = m_longest_wait.load(std::memory_order_relaxed),
                .longest_off = m_longest_off.load(std::memory_order_relaxed),
                .offs_over_tick = m_offs_over_tick.load(std::memory_order_relaxed),
                .ticks_past_tick = m_ticks_past_tick.load(std::memory_order_relaxed),
            };
        }

      private:
        static auto bump(std::atomic<u64> &field, u64 const by) -> void {
            field.store(field.load(std::memory_order_relaxed) + by, std::memory_order_relaxed);
        }

        static auto raise(std::atomic<u64> &field, u64 const to) -> void {
            if (to > field.load(std::memory_order_relaxed)) {
                field.store(to, std::memory_order_relaxed);
            }
        }

        std::atomic<u64> m_writes{0};
        std::atomic<u64> m_waits{0};
        std::atomic<u64> m_wait_ticks{0};
        std::atomic<u64> m_longest_wait{0};
        std::atomic<u64> m_longest_off{0};
        std::atomic<u64> m_offs_over_tick{0};
        std::atomic<u64> m_ticks_past_tick{0};
    };

    /// Upper-case like every other CPU_LOCAL in the tree, hence the NOLINT.
    CPU_LOCAL
    WriteAccount WRITE_ACCOUNT; // NOLINT(readability-identifier-naming)

    auto this_cpu_account() -> WriteAccount * {
        if (logz4::cpu() == nullptr) {
            return nullptr;
        }
        return &ours::mm::CpuLocal::access(WRITE_ACCOUNT);
    }

    auto tick_period() -> u64 {
        return platform_console_tick_hz() / static_cast<u64>(ours::time::HZ);
    }

    auto normalize(char const byte) -> char {
        return byte == '\r' ? '\n' : byte;
    }

    /// Unified debug console UART driver seeded from Handoff::uart.
    ///
    /// Owns both serialized TX (logz4, kshell, syscall::debug_write, panic) and
    /// interrupt-driven RX feeding an internal software RX ring buffer (kshell
    /// and syscall::debug_read), eliminating competing direct-hardware writers
    /// and polling timers.
    class DebugConsole final {
        using Self = DebugConsole;

      public:
        DebugConsole()
            : m_registration({.handle = &Self::on_received}, this,
                             irq::RegistrationOptions::Permanent) {}

        auto configure(phys::UartHandoff const &uart) -> void {
            auto const irq = arch::local_irq_save_state();
            m_uart = uart;
            m_mmio_base = nullptr;
            if ((uart.kind == phys::UartKind::Mmio16550 || uart.kind == phys::UartKind::Pl011) &&
                uart.base >= static_cast<u64>(mm::PhysMap::PHYS_BASE)) {
                auto const offset = uart.base - static_cast<u64>(mm::PhysMap::PHYS_BASE);
                if (offset < mm::PhysMap::SIZE) {
                    m_mmio_base = mm::PhysMap::phys_to_virt<u8 volatile>(PhysAddr{uart.base});
                }
            }
            m_configured = true;
            arch::local_irq_restore_state(irq);
        }

        auto write(char const *const s, usize const n, bool const panic_path) -> void {
            if (n == 0) {
                return;
            }
            auto const irq = arch::local_irq_save_state();
            auto const off_since = arch::Tick::get().value;
            auto *const account = panic_path ? nullptr : this_cpu_account();
            auto const locked = acquire_tx(account, panic_path || logz4::in_panic_mode());

            write_hw_bytes(s, n);

            if (locked) {
                m_tx_lock.clear(std::memory_order_release);
            }
            if (account != nullptr) {
                account->add_write(arch::Tick::get().value - off_since, tick_period());
            }
            arch::local_irq_restore_state(irq);
        }

        auto hold_tx_lock_forever() -> void {
            arch::local_irq_disable();
            while (m_tx_lock.test_and_set(std::memory_order_acquire)) {
            }
        }

        auto init_irq() -> void {
            if (!m_configured || m_uart.kind == phys::UartKind::None) {
                return;
            }

            if (m_uart.kind == phys::UartKind::Mmio16550 || m_uart.kind == phys::UartKind::Pl011) {
                remap_mmio_uncached();
            }

            auto const line = platform_console_irq(m_uart);
            if (line == VIrqNum::Invalid) {
                log::warn("debug console: no receive interrupt route, falling back to polling");
                return;
            }
            if (auto const status = irq::attach(line, m_registration); status != Status::Ok) {
                log::warn("debug console: failed to attach RX interrupt ({}), falling back to "
                          "polling",
                          to_string(status));
                return;
            }

            auto drained = false;
            {
                Guard const rx_guard{m_rx_lock, IrqSave};
                hw_enable_rx_irq();
                drained = drain_hw_rx_locked();
                m_mode = Mode::Interrupt;
            }

            if (auto const status = irq::unmask(line); status != Status::Ok) {
                log::warn("debug console: failed to unmask RX interrupt ({}), falling back to "
                          "polling",
                          to_string(status));
                Guard const rx_guard{m_rx_lock, IrqSave};
                hw_disable_rx_irq();
                m_mode = Mode::Poll;
                return;
            }

            if (drained) {
                m_rx_event.signal();
            }
        }

        auto read(char *const buffer, usize const capacity, usize *const actual) -> Status {
            *actual = 0;
            if (!m_configured || m_uart.kind == phys::UartKind::None) {
                return Status::NotSupported;
            }
            if (capacity == 0) {
                return Status::Ok;
            }

            Guard const read_guard{m_read_lock};
            for (;;) {
                usize count = 0;
                Mode mode = Mode::Poll;
                {
                    Guard const rx_guard{m_rx_lock, IrqSave};
                    mode = m_mode;
                    if (mode == Mode::Poll || m_rx_head == m_rx_tail) {
                        auto _ = drain_hw_rx_locked();
                    }
                    while (count < capacity && m_rx_head != m_rx_tail) {
                        buffer[count++] = m_rx_ring[m_rx_head & (RX_RING_CAPACITY - 1)];
                        ++m_rx_head;
                    }
                }
                if (count > 0) {
                    *actual = count;
                    return Status::Ok;
                }

                Status waited = Status::Ok;
                if (mode == Mode::Poll) {
                    waited =
                        task::Thread::Current::sleep_for(POLL_INTERVAL, task::Interruptible::Yes);
                } else {
                    waited = m_rx_event.wait(time::Deadline::infinite());
                }
                if (waited != Status::Ok) {
                    return waited;
                }
            }
        }

        [[nodiscard]]
        auto poll_getc() -> ustl::Option<char> {
            if (!m_configured || m_uart.kind == phys::UartKind::None) {
                return ustl::none();
            }
            Guard const rx_guard{m_rx_lock, IrqSave};
            if (m_rx_head != m_rx_tail) {
                char const ch = m_rx_ring[m_rx_head & (RX_RING_CAPACITY - 1)];
                ++m_rx_head;
                return ustl::some(ch);
            }
            if (hw_rx_ready()) {
                return ustl::some(normalize(hw_rx_read()));
            }
            return ustl::none();
        }

      private:
        enum class Mode : u8 {
            Poll,
            Interrupt,
        };

        auto acquire_tx(WriteAccount *const account, bool const panic_mode) -> bool {
            if (!panic_mode) {
                if (!m_tx_lock.test_and_set(std::memory_order_acquire)) {
                    return true;
                }
                auto const start = arch::Tick::get().value;
                while (m_tx_lock.test_and_set(std::memory_order_acquire)) {
                    arch::spin_hint();
                }
                if (account != nullptr) {
                    account->add_wait(arch::Tick::get().value - start);
                }
                return true;
            }
            if (m_tx_abandoned.load(std::memory_order_relaxed)) {
                return !m_tx_lock.test_and_set(std::memory_order_acquire);
            }

            auto const start = arch::Tick::get().value;
            while (m_tx_lock.test_and_set(std::memory_order_acquire)) {
                if (arch::Tick::get().value - start >= PANIC_LOCK_TICKS) {
                    m_tx_abandoned.store(true, std::memory_order_relaxed);
                    return false;
                }
                arch::spin_hint();
            }
            return true;
        }

        auto remap_mmio_uncached() -> void {
            if (m_uart.base == 0) {
                return;
            }
            auto const phys_page =
                PhysAddr{ustl::round_down(static_cast<usize>(m_uart.base), PAGE_SIZE)};
            auto const page_offset =
                static_cast<usize>(m_uart.base) - static_cast<usize>(phys_page);
            reserve_kernel_mmio(phys_page, PAGE_SIZE);

            auto mapped = mm::VmAspace::kernel_aspace()->root_vma()->map_phys(
                phys_page, VirtAddr::Anywhere, PAGE_SIZE,
                mm::MmuFlags::Readable | mm::MmuFlags::Writable, mm::CachePolicy::UncachedDevice,
                mm::MapOptions::Resident | mm::MapOptions::Sealed, "UART");
            if (!mapped) {
                log::warn("debug console: failed to map MMIO UART ({})",
                          to_string(mapped.unwrap_err()));
                return;
            }

            auto const irq = arch::local_irq_save_state();
            while (m_tx_lock.test_and_set(std::memory_order_acquire)) {
                arch::spin_hint();
            }
            {
                Guard const rx_guard{m_rx_lock, IrqSave};
                m_mmio_base = reinterpret_cast<u8 volatile *>(
                    static_cast<usize>((*mapped)->base()) + page_offset);
            }
            m_tx_lock.clear(std::memory_order_release);
            arch::local_irq_restore_state(irq);
        }

        [[nodiscard]]
        auto read_16550(usize const reg) const -> u8 {
            if (m_uart.kind == phys::UartKind::X86Pio16550) {
#if defined(ARCH_X86)
                return arch::inb(static_cast<u16>(m_uart.base + reg));
#else
                return 0;
#endif
            }
            if (m_mmio_base == nullptr) {
                return 0;
            }
            auto const offset = reg << m_uart.reg_shift;
            if (m_uart.reg_shift >= 2) {
                return static_cast<u8>(
                    *reinterpret_cast<u32 volatile const *>(m_mmio_base + offset));
            }
            return *(m_mmio_base + offset);
        }

        auto write_16550(usize const reg, u8 const value) const -> void {
            if (m_uart.kind == phys::UartKind::X86Pio16550) {
#if defined(ARCH_X86)
                arch::outb(static_cast<u16>(m_uart.base + reg), value);
#endif
                return;
            }
            if (m_mmio_base == nullptr) {
                return;
            }
            auto const offset = reg << m_uart.reg_shift;
            if (m_uart.reg_shift >= 2) {
                *reinterpret_cast<u32 volatile *>(m_mmio_base + offset) = value;
                return;
            }
            *(m_mmio_base + offset) = value;
        }

        [[nodiscard]]
        auto read_pl011(usize const offset) const -> u32 {
            if (m_mmio_base == nullptr) {
                return 0;
            }
            return *reinterpret_cast<u32 volatile const *>(m_mmio_base + offset);
        }

        auto write_pl011(usize const offset, u32 const value) const -> void {
            if (m_mmio_base == nullptr) {
                return;
            }
            *reinterpret_cast<u32 volatile *>(m_mmio_base + offset) = value;
        }

        auto write_hw_bytes(char const *const s, usize const n) const -> void {
            if (!m_configured) {
#if defined(ARCH_X86)
                // Ultra-early pre-handoff panic fallback before setup_handoff()
                // has verified Handoff::uart.
                constexpr u16 EARLY_COM1 = 0x3F8;
                for (usize i = 0; i < n; ++i) {
                    while ((arch::inb(EARLY_COM1 + 5) & UART16550_LSR_TX_EMPTY) == 0) {
                    }
                    arch::outb(EARLY_COM1, static_cast<u8>(s[i]));
                }
#endif
                return;
            }

            switch (m_uart.kind) {
                case phys::UartKind::None:
                    return;
                case phys::UartKind::X86Pio16550:
                case phys::UartKind::Mmio16550:
                    for (usize i = 0; i < n; ++i) {
                        while ((read_16550(UART16550_LSR) & UART16550_LSR_TX_EMPTY) == 0) {
                        }
                        write_16550(UART16550_DATA, static_cast<u8>(s[i]));
                    }
                    return;
                case phys::UartKind::Pl011:
                    for (usize i = 0; i < n; ++i) {
                        while ((read_pl011(PL011_FR) & PL011_FR_TXFF) != 0) {
                        }
                        write_pl011(PL011_DR, static_cast<u8>(s[i]));
                    }
                    return;
            }
        }

        [[nodiscard]]
        auto hw_rx_ready() const -> bool {
            switch (m_uart.kind) {
                case phys::UartKind::None:
                    return false;
                case phys::UartKind::X86Pio16550:
                case phys::UartKind::Mmio16550:
                    return (read_16550(UART16550_LSR) & UART16550_LSR_RECEIVED) != 0;
                case phys::UartKind::Pl011:
                    return (read_pl011(PL011_FR) & PL011_FR_RXFE) == 0;
            }
            return false;
        }

        [[nodiscard]]
        auto hw_rx_read() const -> char {
            switch (m_uart.kind) {
                case phys::UartKind::None:
                    return 0;
                case phys::UartKind::X86Pio16550:
                case phys::UartKind::Mmio16550:
                    return static_cast<char>(read_16550(UART16550_DATA));
                case phys::UartKind::Pl011:
                    return static_cast<char>(read_pl011(PL011_DR) & 0xFFu);
            }
            return 0;
        }

        auto hw_enable_rx_irq() const -> void {
            switch (m_uart.kind) {
                case phys::UartKind::None:
                    return;
                case phys::UartKind::X86Pio16550:
                case phys::UartKind::Mmio16550:
                    write_16550(UART16550_MCR,
                                static_cast<u8>(read_16550(UART16550_MCR) | UART16550_MCR_OUT2));
                    write_16550(UART16550_IER, UART16550_IER_RECEIVED);
                    return;
                case phys::UartKind::Pl011:
                    write_pl011(PL011_IMSC, read_pl011(PL011_IMSC) | PL011_INT_RX);
                    return;
            }
        }

        auto hw_disable_rx_irq() const -> void {
            switch (m_uart.kind) {
                case phys::UartKind::None:
                    return;
                case phys::UartKind::X86Pio16550:
                case phys::UartKind::Mmio16550:
                    write_16550(UART16550_IER, 0);
                    return;
                case phys::UartKind::Pl011:
                    write_pl011(PL011_IMSC, read_pl011(PL011_IMSC) & ~PL011_INT_RX);
                    return;
            }
        }

        TA_REQUIRES(m_rx_lock)
        auto drain_hw_rx_locked() -> bool {
            auto drained = false;
            while (hw_rx_ready()) {
                char const ch = normalize(hw_rx_read());
                if (m_rx_tail - m_rx_head < RX_RING_CAPACITY) {
                    m_rx_ring[m_rx_tail & (RX_RING_CAPACITY - 1)] = ch;
                    ++m_rx_tail;
                }
                drained = true;
            }
            if (m_uart.kind == phys::UartKind::Pl011) {
                write_pl011(PL011_ICR, PL011_INT_RX);
            }
            return drained;
        }

        static auto on_received(VIrqNum, void *const context) -> irq::IrqReturn {
            auto &self = *static_cast<Self *>(context);
            auto drained = false;
            {
                Guard const rx_guard{self.m_rx_lock, IrqSave};
                drained = self.drain_hw_rx_locked();
            }
            if (drained) {
                self.m_rx_event.signal();
            }
            return irq::IrqReturn::Handled;
        }

        phys::UartHandoff m_uart{};
        u8 volatile *m_mmio_base = nullptr;
        bool m_configured = false;

        std::atomic_flag m_tx_lock = ATOMIC_FLAG_INIT;
        std::atomic<bool> m_tx_abandoned{false};

        lockdep::Lock<sync::Mutex> m_read_lock{lockdep::lock_class<struct ConsoleReadLock>};
        lockdep::Lock<sync::SpinLock> m_rx_lock{lockdep::lock_class<struct ConsoleRxRingLock>};
        char m_rx_ring[RX_RING_CAPACITY] TA_GUARDED(m_rx_lock){};
        usize m_rx_head TA_GUARDED(m_rx_lock) = 0;
        usize m_rx_tail TA_GUARDED(m_rx_lock) = 0;
        Mode m_mode TA_GUARDED(m_rx_lock) = Mode::Poll;

        sync::Event m_rx_event{sync::Event::Options::AutoUnsignal};
        irq::Registration m_registration;
    };

    [[clang::no_destroy]]
    DebugConsole CONSOLE;

    auto init_debug_console_irq() -> void {
        CONSOLE.init_irq();
    }
    GKTL_INIT_HOOK(DebugConsoleInit, init_debug_console_irq, gktl::InitLevel::IrqDevices);
} // namespace

WEAK_LINK
auto platform_console_irq(phys::UartHandoff const &) -> VIrqNum {
    return VIrqNum::Invalid;
}

WEAK_LINK
auto platform_console_tick_hz() -> u64 {
    return 0;
}

auto debug_console_init(phys::UartHandoff const &uart) -> void {
    CONSOLE.configure(uart);
}

auto debug_console_write(char const *const s, usize const n) -> void {
    CONSOLE.write(s, n, false);
}

auto debug_console_write_panic(char const *const s, usize const n) -> void {
    CONSOLE.write(s, n, true);
}

auto debug_console_read(char *const buffer, usize const capacity, usize *const actual) -> Status {
    return CONSOLE.read(buffer, capacity, actual);
}

auto debug_console_poll_getc() -> ustl::Option<char> {
    return CONSOLE.poll_getc();
}

auto debug_console_hold_lock_forever() -> void {
    CONSOLE.hold_tx_lock_forever();
}

auto debug_console_log_waits() -> void {
    auto const tick_hz = platform_console_tick_hz();
    auto const period = tick_period();
    if (period == 0) {
        log::info("console: the tick rate is not known yet, so no times can be given");
        return;
    }
    auto const us = [tick_hz](u64 const ticks) -> u64 { return ticks * 1'000'000 / tick_hz; };
    Cpu::online_mask().for_each([&us, period](CpuNum const cpu) {
        auto const totals = mm::CpuLocal::access(WRITE_ACCOUNT, cpu).totals();
        auto const waited = us(totals.wait_ticks);
        auto const longest_wait = us(totals.longest_wait);
        auto const longest_off = us(totals.longest_off);
        log::info("console: cpu{} wrote {} lines; {} found the lock taken and waited {}.{:03} ms "
                  "in all, the longest {}.{:03} ms; {} kept interrupts off for longer than a "
                  "tick, the longest {}.{:03} ms, which cost about {} ticks",
                  cpu, totals.writes, totals.waits, waited / 1000, waited % 1000,
                  longest_wait / 1000, longest_wait % 1000, totals.offs_over_tick,
                  longest_off / 1000, longest_off % 1000, totals.ticks_past_tick / period);
    });
}
} // namespace ours::platform
