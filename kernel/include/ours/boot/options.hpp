/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef OURS_BOOT_OPTIONS_HPP
#define OURS_BOOT_OPTIONS_HPP 1

#include <array>
#include <string_view>

#include <obi/command_line_view.hpp>
#include <ustl/option.hpp>
#include <ustl/util/enum_bits.hpp>

namespace ours::boot {
/// The boot options vmours itself consumes, parsed once from the image's command line (the OBI
/// Config item) and read by whichever subsystem each one steers. Each option's name, default and
/// grammar live here. phys::BootOptions is the phys half; the bootloader's command line steers phys
/// alone.
class BootOptions final {
  public:
    /// Which build of the userboot program the first user process runs, as a
    /// file in the kernel package; see userboot() for what it does and does
    /// not choose.
    static constexpr std::string_view USERBOOT_OPTION{"kernel.select.userboot"};

    /// Whether the kernel shell starts; see shell().
    static constexpr std::string_view SHELL_OPTION{"kernel.shell"};

    /// Whether userspace may read from the serial debug console.
    static constexpr std::string_view DEBUG_READ_OPTION{"kernel.debug_read"};

    /// The kernel's own directory in the kernel package, by the option phys
    /// boots it by; see kernel_name().
    static constexpr std::string_view KERNEL_NAME_OPTION{"kernel.name"};

    /// Whether a panic resets the machine once its report is out; see
    /// panic_reboot().
    static constexpr std::string_view PANIC_REBOOT_OPTION{"kernel.panic.reboot"};

    /// How long a CPU may go without a tick before the lockup detector
    /// reports it; see lockup_threshold().
    static constexpr std::string_view LOCKUP_THRESHOLD_OPTION{"kernel.lockup.threshold"};

    /// lockup_threshold() when the option is absent.
    static constexpr u32 DEFAULT_LOCKUP_THRESHOLD{10};

    /// Whether each CPU's tick device runs one-shot from the moment its
    /// timer device comes up; see time_oneshot().
    static constexpr std::string_view TIME_ONESHOT_OPTION{"kernel.time.oneshot"};

    /// The memory watchdog's levels, in MiB of free memory, and how it
    /// smooths them; see oom_out_of_memory_mb() and the ones after it.
    static constexpr std::string_view OOM_OUT_OF_MEMORY_OPTION{"kernel.oom.outofmemory-mb"};
    static constexpr std::string_view OOM_CRITICAL_OPTION{"kernel.oom.critical-mb"};
    static constexpr std::string_view OOM_WARNING_OPTION{"kernel.oom.warning-mb"};
    static constexpr std::string_view OOM_DEBOUNCE_OPTION{"kernel.oom.debounce-mb"};
    static constexpr std::string_view OOM_HYSTERESIS_OPTION{"kernel.oom.hysteresis-seconds"};

    /// How often each node's page queues age; see page_aging_seconds().
    static constexpr std::string_view PAGE_AGING_OPTION{"kernel.mm.page-aging-seconds"};
    static constexpr u32 DEFAULT_PAGE_AGING_SECONDS{5};

    /// The knobs of work stealing, `kernel.sched.steal.<name>`, in the order
    /// of sched_domain::Knob, which names them, gives each its default and says
    /// what it may be; see steal_option().
    static constexpr usize NUM_STEAL_OPTIONS{6};
    static constexpr std::array<std::string_view, NUM_STEAL_OPTIONS> STEAL_OPTIONS{
        "kernel.sched.steal.enabled",
        "kernel.sched.steal.min-runnable-same-node",
        "kernel.sched.steal.min-runnable-other-node",
        "kernel.sched.steal.max-batch-same-node",
        "kernel.sched.steal.max-batch-other-node",
        "kernel.sched.steal.balance-period-ms",
    };

    /// What each of them is when absent.
    static constexpr u32 DEFAULT_OOM_OUT_OF_MEMORY_MB{50};
    static constexpr u32 DEFAULT_OOM_CRITICAL_MB{150};
    static constexpr u32 DEFAULT_OOM_WARNING_MB{300};
    static constexpr u32 DEFAULT_OOM_DEBOUNCE_MB{1};
    static constexpr u32 DEFAULT_OOM_HYSTERESIS_SECONDS{10};

    /// Applies the options `cmdline` names and leaves the rest at their defaults. A value an option
    /// cannot take is logged and ignored, since the default is always a kernel that boots.
    auto apply(obi::CommandLineView const &cmdline) -> void;

    /// `kernel.select.userboot=<name>`; "userboot" when absent. The first user process is always a
    /// userboot program; this picks which build. What userboot starts next is `userboot.next`,
    /// which the kernel forwards with every `userboot.*` token to the program as a processargs
    /// environment string. Phys does not resolve this option: userabi::userboot_init() looks the
    /// name up in the kernel package. The default is "userboot", not "userboot/image.elf", because
    /// a patch-less kernel_elf_binary installs as one bare file.
    [[nodiscard]]
    auto userboot() const -> std::string_view {
        return m_userboot;
    }

    /// `kernel.shell`, `kernel.shell=true`: start the kernel shell on COM1; false when absent. Off
    /// by default because the shell is a ring-0 thread running whatever command a serial line
    /// names. It decides only whether the shell starts; whether it is built in is the build
    /// argument kernel_shell_enabled.
    [[nodiscard]]
    auto shell() const -> bool {
        return !!(m_flags & Flags::Shell);
    }

    /// `kernel.debug_read`, `kernel.debug_read=true`: permit debug_read when
    /// the caller also holds the System Debug resource. False when absent.
    [[nodiscard]]
    auto debug_read() const -> bool {
        return !!(m_flags & Flags::DebugRead);
    }

    /// `kernel.name=<dir>`; "vmours" when absent, as in phys::BootOptions, since both must name the
    /// same directory. The directory of the kernel package holding this kernel's own files
    /// (IMAGE_ELF, CODE_PATCHES); phys reads it to find the image it loads, and vmours has no
    /// reader. This copy can disagree with phys's, which also sees the bootloader's command line: a
    /// new use should take the directory from the handoff.
    [[nodiscard]]
    auto kernel_name() const -> std::string_view {
        return m_kernel_name;
    }

    /// `kernel.panic.reboot`, `kernel.panic.reboot=true`: after a panic has printed its report and
    /// left its crash record, reset the machine rather than halt. False when absent, so a panic
    /// stays on screen and a kernel that panics on every boot does not loop.
    [[nodiscard]]
    auto panic_reboot() const -> bool {
        return !!(m_flags & Flags::PanicReboot);
    }

    /// `kernel.lockup.threshold=<seconds>`: a CPU that takes no tick for this many seconds is stuck
    /// with interrupts off, and the lockup detector reports every CPU's state and panics
    /// (//kernel/lib/lockup_detector). 0 turns the checks off; an NMI still asks for a dump.
    /// DEFAULT_LOCKUP_THRESHOLD when absent. The seconds are the checking CPU's own ticks, so a
    /// pause of the whole machine does not count.
    [[nodiscard]]
    auto lockup_threshold() const -> u32 {
        return m_lockup_threshold;
    }

    /// `kernel.time.oneshot`, `kernel.time.oneshot=true`: a CPU whose timer device can be armed for
    /// one instant uses it that way from the moment it comes up, interrupting at the earliest
    /// deadline in its timer queue, with the tick a timer in that queue. False when absent: the
    /// device fires every 1/HZ. The dev images set it through the build argument time_oneshot.
    [[nodiscard]]
    auto time_oneshot() const -> bool {
        return !!(m_flags & Flags::TimeOneshot);
    }

    /// `kernel.oom.outofmemory-mb=<MiB>`: below this much free memory the
    /// memory watchdog declares OutOfMemory, and an allocation that could
    /// wait (Gaf::CanWait) is refused instead (//kernel/mm,
    /// memory_watchdog.hpp). DEFAULT_OOM_OUT_OF_MEMORY_MB when absent.
    [[nodiscard]]
    auto oom_out_of_memory_mb() const -> u32 {
        return m_oom_out_of_memory_mb;
    }

    /// `kernel.oom.critical-mb=<MiB>`: below this, Critical.
    [[nodiscard]]
    auto oom_critical_mb() const -> u32 {
        return m_oom_critical_mb;
    }

    /// `kernel.oom.warning-mb=<MiB>`: below this, Warning; above it, Normal.
    [[nodiscard]]
    auto oom_warning_mb() const -> u32 {
        return m_oom_warning_mb;
    }

    /// `kernel.oom.debounce-mb=<MiB>`: how far past a level free memory must
    /// go before the watchdog looks, so that free memory moving to and fro
    /// across a level does not wake it each time.
    [[nodiscard]]
    auto oom_debounce_mb() const -> u32 {
        return m_oom_debounce_mb;
    }

    /// `kernel.oom.hysteresis-seconds=<seconds>`: how long the watchdog
    /// waits after a change before it declares the pressure lower again. A
    /// higher pressure is declared at once.
    [[nodiscard]]
    auto oom_hysteresis_seconds() const -> u32 {
        return m_oom_hysteresis_seconds;
    }

    /// `kernel.mm.page-aging-seconds=<seconds>`: every this many seconds each
    /// node's reclaimable pages age by one generation (//kernel/mm,
    /// page_queues.hpp). DEFAULT_PAGE_AGING_SECONDS when absent; 0 is taken
    /// as 1, since a period of nothing would rotate without pause.
    [[nodiscard]]
    auto page_aging_seconds() const -> u32 {
        if (0 == m_page_aging_seconds) {
            return 1;
        }
        return m_page_aging_seconds;
    }

    /// What the image's command line said of the |index|-th work-stealing knob (STEAL_OPTIONS), or
    /// none if it said nothing or something the option does not take. The first is a boolean, the
    /// others counts. The value is not checked against what the knob accepts: that is
    /// sched_domain::knob_accepts().
    [[nodiscard]]
    auto steal_option(usize const index) const -> ustl::Option<u32> {
        if (index >= NUM_STEAL_OPTIONS || STEAL_UNSET == m_steal[index]) {
            return ustl::NONE;
        }
        return ustl::Option<u32>(m_steal[index]);
    }

  private:
    /// A steal option that the command line did not give.
    static constexpr u32 STEAL_UNSET{0xFFFFFFFF};

    /// The yes/no options, as one word. Written only by apply(), which
    /// setup_options() runs once on the boot CPU before anything reads them;
    /// read-only after.
    enum class Flags : u8 {
        None,
        Shell = 0_bit,
        DebugRead = 1_bit,
        PanicReboot = 2_bit,
        TimeOneshot = 3_bit,
    };
    USTL_ENABLE_INNER_ENUM_BITMASK(Flags);

    /// Applies the boolean option |option| to |flag| in m_flags: the bare key
    /// sets it, `key=<value>` takes CommandLineView::parse_bool()'s grammar,
    /// and a value outside it keeps what was there.
    auto apply_flag(obi::CommandLineView const &cmdline, std::string_view option, Flags flag)
        -> void;

    Flags m_flags = Flags::None;

    /// A NUL-terminated copy, not a view into the command line, so this object does not tie itself
    /// to the package mapping; 64 bytes, as phys::BootOptions keeps.
    char m_userboot[64]{"userboot"};

    /// Same size as phys::BootOptions' copy of this option, so any name phys
    /// accepts fits here too.
    char m_kernel_name[64]{"vmours"};

    u32 m_lockup_threshold{DEFAULT_LOCKUP_THRESHOLD};

    u32 m_oom_out_of_memory_mb{DEFAULT_OOM_OUT_OF_MEMORY_MB};
    u32 m_oom_critical_mb{DEFAULT_OOM_CRITICAL_MB};
    u32 m_oom_warning_mb{DEFAULT_OOM_WARNING_MB};
    u32 m_oom_debounce_mb{DEFAULT_OOM_DEBOUNCE_MB};
    u32 m_oom_hysteresis_seconds{DEFAULT_OOM_HYSTERESIS_SECONDS};
    u32 m_page_aging_seconds{DEFAULT_PAGE_AGING_SECONDS};

    std::array<u32, NUM_STEAL_OPTIONS> m_steal{STEAL_UNSET, STEAL_UNSET, STEAL_UNSET,
                                               STEAL_UNSET, STEAL_UNSET, STEAL_UNSET};
};

/// Parses the image's command line into the options options() returns. Runs once, right after
/// setup_handoff(), which locates the package that holds the command line.
auto setup_options() -> void;

/// The options this kernel was booted with. Panics before setup_options() has run, so an early
/// reader cannot mistake the defaults for a boot that asked for them.
[[nodiscard]]
auto options() -> BootOptions const &;

/// The same, or null before setup_options() has run; for the panic path, which must not panic over
/// their absence.
[[nodiscard]]
auto try_options() -> BootOptions const *;
} // namespace ours::boot

#endif // OURS_BOOT_OPTIONS_HPP
