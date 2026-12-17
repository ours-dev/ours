#include <ours/boot/options.hpp>
#include <ours/cpu.hpp>
#include <ours/ipi_service.hpp>
#include <ours/panic.hpp>
#include <ours/platform/power.hpp>

#include <atomic>

#include "crash_record.hpp"
#include <arch/auto_interrupt_disabler.hpp>
#include <arch/halt.hpp>
#include <logz4/log.hpp>
#include <logz4/ring.hpp>
#include <ustl/fmt/format_to.hpp>

namespace ours {
namespace {
    /// The first CPU to panic, which prints the report; INVALID_CPU_NUM until a CPU panics.
    ///
    /// Relaxed: one atomic's read-modify-writes are totally ordered, so exactly one
    /// compare-exchange succeeds, and nothing else is published through it. It holds a CPU number
    /// rather than a flag so a CPU can ask whether the panic under way is its own
    /// (this_cpu_in_panic()); the lockup detector's NMI must not park the CPU printing the report.
    std::atomic<CpuNum> PANIC_CPU{INVALID_CPU_NUM};

    /// True for the first panic only: the compare-exchange on `PANIC_CPU`
    /// elects the one CPU that reports.
    auto claim_report() -> bool {
        auto expected = INVALID_CPU_NUM;
        return PANIC_CPU.compare_exchange_strong(expected, Cpu::id(), std::memory_order_relaxed);
    }

    /// A sink that drops every line, for a line that belongs in the record
    /// ring and nowhere else.
    class RingOnly final: public logz4::Logger {
      public:
        auto write(char const *, usize) -> void override {}
    };

    /// Where every panic but the first ends: this CPU stops the way a suspended one does
    /// (x86_handle_ipi_suspend()). Its Online bit goes first, since it will never take the first
    /// CPU's suspend IPI, and the clear is a release paired with suspend_others()'s acquire, so
    /// what this CPU put in the ring is there when the first CPU replays it.
    [[noreturn]]
    auto stop_this_cpu() -> void {
        Cpu::set_state(Cpu::id(), Cpu::State::Online, false);
        while (1) {
            arch::halt();
        }
    }

    /// Stops the rest of the machine before this CPU prints anything, so the report is not
    /// interleaved with live output from other CPUs. Best effort, by design: see
    /// IpiService::suspend_others().
    auto quiesce_machine() -> void {
        IpiService::suspend_others();
    }

    /// The line a panic report starts with, fixed so tools reading the serial log
    /// (scripts/kshell_run.py) can tell a panic from other errors. The leading newline ends
    /// whatever line the console was in the middle of.
    constexpr auto BANNER = std::string_view("\nOURS KERNEL PANIC\n");

    /// Writes a report line of its own (the banner, the replay's markers) to the sink directly
    /// rather than logging it, since a log line also enters the record ring and the replay would
    /// print it twice.
    auto print_raw(std::string_view text) -> void {
        auto &logger = logz4::get_global_logger();
        if (logger.is_null()) {
            logz4::emergency_write(text.data(), text.size());
            return;
        }
        logger.write(text.data(), text.size());
    }

    auto print_banner() -> void {
        print_raw(BANNER);
    }

    /// How many of the ring's newest lines a panic replays once a logger is installed; TAIL_MARKER
    /// repeats the number.
    constexpr auto TAIL_LINES = usize{32};

    constexpr auto TAIL_MARKER = std::string_view(
        "--- recent log: the last 32 lines, most of them shown above already ---\n");
    constexpr auto FULL_MARKER =
        std::string_view("--- recent log: every line kept, from before any console ---\n");
    constexpr auto END_MARKER = std::string_view("--- end of recent log ---\n");
    constexpr auto REBOOT_MARKER =
        std::string_view("--- rebooting: kernel.panic.reboot is set ---\n");

    /// `kernel.panic.reboot`, read without the panic boot::options() raises before the options are
    /// parsed: an earlier panic halts.
    auto reboot_requested() -> bool {
        auto const *const options = boot::try_options();
        return options != nullptr && options->panic_reboot();
    }

    /// What led up to the panic: the record ring, replayed between two marker lines so a reader can
    /// tell where the live log stops and the replay begins.
    ///
    /// With a logger installed every ring line was already written to the console, so only the
    /// newest TAIL_LINES are replayed: they hold lines a stopped CPU recorded but never printed.
    /// With no logger installed the ring is the only record there is, so it is replayed whole.
    auto print_context() -> void {
        auto &logger = logz4::get_global_logger();
        if (logger.is_null()) {
            print_raw(FULL_MARKER);
            logz4::dump_recent();
        } else {
            print_raw(TAIL_MARKER);
            logz4::ring::dump_tail_to(logger, TAIL_LINES);
        }
        print_raw(END_MARKER);
    }
} // namespace

/// Renders the message the way panic() does into a bounded stack buffer and reports it through the
/// overload below, so the sequence has one body.
template <typename String, typename FormatArgs>
[[noreturn]]
auto vpanic(String fmt, FormatArgs const &args) -> void {
    char buffer[512];
    auto sink = PanicSink{buffer, buffer + sizeof(buffer)};
    // The direct-pointer form is the one bounded write that runs without an allocator: the
    // class-iterator path could grow its buffer and recurse into operator new, which panics, from
    // inside a panic.
    auto const written = ustl::fmt::vformat_to_n(sink.m_out, sink.m_end - sink.m_out, fmt, args);
    sink.m_out = written.out;
    vpanic(std::string_view(buffer, static_cast<usize>(sink.m_out - buffer)));
}

template auto vpanic(std::string_view, std::format_args const &) -> void;

/// Relaxed, like the claiming compare-exchange: it publishes nothing, it only says whether the
/// machine is going down.
auto panic_in_progress() -> bool {
    return PANIC_CPU.load(std::memory_order_relaxed) != INVALID_CPU_NUM;
}

/// Relaxed as well: a CPU that claimed the panic reads its own store in program order, an NMI in
/// its panic included; for any other CPU the answer is false either way.
auto this_cpu_in_panic() -> bool {
    return PANIC_CPU.load(std::memory_order_relaxed) == Cpu::id();
}

/// The report is the banner, then the message, then the context: whatever is printed first survives
/// a stall of the polled serial output, so the reason goes first.
///
/// The message arrives already rendered, so it is logged as an argument of a "{}" format string,
/// not as the format itself: braces in it must not be read as replacement fields. It is logged, not
/// written raw, to get the time and CPU prefix and the level tag boot checks look for, and it
/// enters the ring so the replay ends with it.
///
/// One report per machine, whoever panics: a CPU that panics while another's panic is under way, or
/// inside the panic path on the same CPU, only records its message in the ring, where the first
/// CPU's replay shows it in time order, and stops.
///
/// Panic mode comes first, before anything prints: the serial logger's lock may be held by a CPU
/// that will never release it, and in panic mode a write stops waiting for it after a bound
/// (logz4::enter_panic_mode()).
///
/// After the console report, the message and log tail go into the crash record (record_panic()),
/// and with `kernel.panic.reboot` the machine resets so the next boot can read it. The record comes
/// after the console so a fault while writing it cannot cost the report.
[[noreturn]]
auto vpanic(std::string_view message) -> void {
    arch::AutoInterruptDisabler local_irq_disabler{};
    if (!claim_report()) {
        RingOnly ring_only;
        log::vlog(ring_only, logz4::Level::Error,
                  std::string_view("panicked while another panic was under way: {}"),
                  std::make_format_args(message));
        stop_this_cpu();
    }
    logz4::enter_panic_mode();
    quiesce_machine();

    print_banner();
    log::vlog(logz4::get_global_logger(), logz4::Level::Error, std::string_view("{}"),
              std::make_format_args(message));
    print_context();

    record_panic(message, TAIL_LINES);
    if (reboot_requested()) {
        print_raw(REBOOT_MARKER);
        platform_reboot();
    }
    while (1) {
        arch::halt();
    }
}

} // namespace ours
