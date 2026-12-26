/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
///
/// Runtime storage and boot-option initialization for work-stealing knobs.
#include <ours/assert.hpp>
#include <ours/boot/options.hpp>
#include <ours/task/steal_policy.hpp>

#include <array>
#include <atomic>
#include <string_view>
#include <utility>

#include <gktl/init_hook.hpp>
#include <logz4/log.hpp>

namespace ours::task {
namespace {
    /// The value of each knob, indexed by Knob. Zero from the first instruction,
    /// which for `enabled` is off, so a look for work before the hook below has run finds nothing.
    constinit std::array<std::atomic<usize>, NUM_KNOBS> KNOBS{};

    /// The boot options match the knobs one-for-one in enumerator order.
    constexpr auto options_match_knobs() -> bool {
        constexpr std::string_view PREFIX{"kernel.sched.steal."};
        if (boot::BootOptions::NUM_STEAL_OPTIONS != NUM_KNOBS) {
            return false;
        }
        for (usize i = 0; i < NUM_KNOBS; ++i) {
            auto const option = boot::BootOptions::STEAL_OPTIONS[i];
            auto const name = knob_info(static_cast<Knob>(i)).name;
            if (!option.starts_with(PREFIX) || option.substr(PREFIX.size()) != name) {
                return false;
            }
        }
        return true;
    }
    static_assert(options_match_knobs(),
                  "BootOptions::STEAL_OPTIONS must name the task::Knob entries, in their order");
    static_assert(std::to_underlying(Knob::Enabled) == 0, "the boolean option is the first");

    auto init_knobs() -> void {
        auto const &options = boot::options();
        for (usize i = 0; i < NUM_KNOBS; ++i) {
            auto const knob = static_cast<Knob>(i);
            auto const info = knob_info(knob);
            KNOBS[i].store(info.default_value, std::memory_order_relaxed);

            auto const given = options.steal_option(i);
            if (given.is_none()) {
                continue;
            }
            if (!StealPolicy::set(knob, given.value())) {
                log::error("boot: {}={} is not between {} and {}, keeping {}",
                           boot::BootOptions::STEAL_OPTIONS[i], given.value(), info.lowest,
                           info.highest, info.default_value);
            }
        }
    }

    GKTL_INIT_HOOK(InitStealPolicy, init_knobs, gktl::InitLevel::Threading);
} // namespace

auto StealPolicy::get(Knob const knob) -> usize {
    DEBUG_ASSERT(std::to_underlying(knob) < NUM_KNOBS, "not a knob");
    return KNOBS[std::to_underlying(knob)].load(std::memory_order_relaxed);
}

auto StealPolicy::set(Knob const knob, usize const value) -> bool {
    if (!knob_accepts(knob, value)) {
        return false;
    }
    KNOBS[std::to_underlying(knob)].store(value, std::memory_order_relaxed);
    return true;
}
} // namespace ours::task
