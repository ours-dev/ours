/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
//
// Logz4Ring.*: verifies that kernel logz4::ring installs an IRQ-disabling
// append guard across its bounded SlotState::Writing -> Committed copy window
// and that panic-mode bypass never deadlocks when a halted CPU holds
// SlotState::Writing.
#include <string_view>

#include <cstring>

#include <arch/interrupt.hpp>
#include <ktest/ktest.hpp>
#include <logz4/log.hpp>
#include <logz4/logger.hpp>
#include <logz4/ring.hpp>

namespace ours {
namespace {
    class ProbeLogger final: public logz4::Logger {
      public:
        auto write(char const *const s, usize const n) -> void override {
            ++writes;
            capture(s, n);
        }

        auto write_panic(char const *const s, usize const n) -> void override {
            ++panic_writes;
            capture(s, n);
        }

        usize writes = 0;
        usize panic_writes = 0;
        usize len = 0;
        char buf[logz4::ring::LINE_BYTES]{};

      private:
        auto capture(char const *const s, usize const n) -> void {
            auto const take = n < sizeof(buf) ? n : sizeof(buf);
            std::memcpy(buf, s, take);
            len = take;
        }
    };

    KTEST(Logz4Ring, AppendGuardDisablesIrqsAndPanicBypassAvoidsDeadlock) {
        ASSERT_FALSE(arch::irqs_disabled(), "test runs with local interrupts enabled");

        // 1. Verify the kernel installed IRQ-disabling append guard hooks.
        auto const hooks = logz4::ring::append_guard_for_test();
        ASSERT_TRUE(hooks.enter != nullptr && hooks.leave != nullptr,
                    "kernel installed logz4 ring append guard hooks");
        auto const guard_state = hooks.enter();
        auto const disabled_in_guard = arch::irqs_disabled();
        hooks.leave(guard_state);
        EXPECT_TRUE(disabled_in_guard, "append guard disables local interrupts during copy window");
        EXPECT_FALSE(arch::irqs_disabled(), "append guard restores local interrupts on exit");

        // 2. Verify normal try_append succeeds and leaves interrupts enabled.
        constexpr std::string_view SAMPLE = "[info] logz4 ring kernel probe\n";
        EXPECT_TRUE(logz4::ring::try_append(SAMPLE.data(), SAMPLE.size(), 0, 0, logz4::Level::Info,
                                            nullptr),
                    "try_append commits an unwedged slot");
        EXPECT_FALSE(arch::irqs_disabled(), "try_append leaves local interrupts enabled");

        // 3. Enter panic mode first so no other CPU can ever spin on a wedged
        // slot, then wedge a small window of upcoming slots to simulate a
        // halted CPU stuck in SlotState::Writing.
        constexpr usize WEDGE_WINDOW = 8;
        usize wedged[WEDGE_WINDOW]{};
        ProbeLogger probe;
        bool try_result = true;

        {
            auto const saved = arch::local_irq_save_state();
            logz4::enter_panic_mode();
            for (usize i = 0; i < WEDGE_WINDOW; ++i) {
                wedged[i] = logz4::ring::wedge_next_slot_for_test(i);
            }

            try_result = logz4::ring::try_append(SAMPLE.data(), SAMPLE.size(), 0, 0,
                                                 logz4::Level::Error, nullptr);

            auto const marker = 42;
            logz4::vlog(probe, logz4::Level::Error, ustl::views::StringView("panic bypass {}"),
                        ustl::fmt::make_format_args(marker));

            for (usize i = 0; i < WEDGE_WINDOW; ++i) {
                logz4::ring::unwedge_slot_for_test(wedged[i]);
            }
            logz4::reset_panic_mode_for_test();
            arch::local_irq_restore_state(saved);
        }

        EXPECT_FALSE(try_result, "try_append returns false immediately on wedged Writing slot");
        EXPECT_EQ(probe.panic_writes, usize{1}, "panic-mode vlog invoked write_panic directly");
        EXPECT_EQ(probe.writes, usize{0}, "panic-mode vlog bypassed normal write");
        auto const emitted = std::string_view(probe.buf, probe.len);
        EXPECT_TRUE(emitted.find("panic bypass 42") != std::string_view::npos,
                    "panic bypass emitted formatted line");
    }
} // namespace
} // namespace ours
