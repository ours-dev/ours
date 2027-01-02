/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#include <gktl/init_hook.hpp>

#include <ours/assert.hpp>

namespace gktl {
namespace {
    extern "C" InitHook const *INIT_HOOKS_START[] LINK_NAME("__init_hooks_start");
    extern "C" InitHook const *INIT_HOOKS_END[] LINK_NAME("__init_hooks_end");

    InitSequence BOOT_SEQUENCE{std::span{INIT_HOOKS_START, INIT_HOOKS_END}};
} // namespace

auto set_init_level(InitLevel const level) -> void {
    BOOT_SEQUENCE.advance_to(level);
    if (level == InitLevel::Complete) {
        DEBUG_ASSERT(BOOT_SEQUENCE.num_waiting() == 0,
                     "{} init hook(s) were left unrun at InitLevel::Complete",
                     BOOT_SEQUENCE.num_waiting());
    }
}

} // namespace gktl
