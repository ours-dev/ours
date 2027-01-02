/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef OURS_PLATFORM_INIT_HPP
#define OURS_PLATFORM_INIT_HPP 1

#include <ours/init.hpp>

namespace ours {
/// Gives the page allocator its memory, zoned the way the platform needs it.
INIT_CODE
auto platform_init_pmm() -> void;

/// What the platform brings up before there is a page allocator, and then the page allocator.
///
/// Behavior: the hooks of InitLevel::Acpi to InitLevel::Numa run first. They take their memory from
/// EarlyMem and describe the machine's memory and CPUs, which the page allocator is built on.
extern "C" INIT_CODE
auto init_platform_early() -> void;

/// Starts the other CPUs.
///
/// Pre:
///   - Called on a thread, which may sleep.
extern "C" INIT_CODE
auto init_platform() -> void;

} // namespace ours

#endif // #ifndef OURS_PLATFORM_INIT_HPP
