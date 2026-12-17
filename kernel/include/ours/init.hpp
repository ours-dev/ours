/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers

#ifndef OURS_INIT_HPP
#define OURS_INIT_HPP 1

#include <ours/compiler.hpp>

#define INIT_SECTION(name) LINK_SECTION(".init." name)

/// Code that runs once, at boot.
#define INIT_CODE INIT_SECTION("text")

/// Data used only at boot.
#define INIT_DATA INIT_SECTION("data")

/// Boot-time data that is only read: the section, and only the section. `const` belongs at the
/// declaration, since a macro can only prepend and a leading `const` would bind to a pointer's
/// pointee.
#define INIT_RODATA INIT_SECTION("rodata")

#ifdef CONFIG_MEM_HOTPLUG
#define MEM_INIT_CODE
#define MEM_INIT_DATA
#define MEM_INIT_RODATA
#else
#define MEM_INIT_CODE INIT_CODE
#define MEM_INIT_DATA INIT_DATA
#define MEM_INIT_RODATA INIT_RODATA
#endif // #ifdef CONFIG_MEM_HOTPLUG

/// The code and data a CPU runs through to start: init sections without CPU
/// hotplug, freed after boot; kept with it, for a CPU that comes back to
/// start through them again (the build argument cpu_hotplug).
#ifdef CONFIG_CPU_HOTPLUG
#define CPU_INIT_CODE
#define CPU_INIT_DATA
#else
#define CPU_INIT_CODE INIT_CODE
#define CPU_INIT_DATA INIT_DATA
#endif // #ifdef CONFIG_CPU_HOTPLUG

#endif // #ifndef OURS_INIT_HPP