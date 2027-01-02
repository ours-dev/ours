/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef OURS_MM_INIT_HPP
#define OURS_MM_INIT_HPP 1

#include <ours/init.hpp>
#include <ours/mm/init_stage.hpp>
#include <ours/mm/types.hpp>
#include <ours/phys/handoff.hpp>
#include <ours/status.hpp>

#include <gktl/range.hpp>
#include <ustl/views/span.hpp>

namespace ours::mm {
INIT_CODE
auto handoff_early_pmm(phys::MemoryHandoff const &) -> Status;

/// Perform the initialization of physical memory manager. Call this function after
/// invoking the `setup_nodes`.
///
/// |max_zone_pfn| holds one bound for each zone type, at the type's index
/// (ZoneType): the first pfn past that type's memory, or 0 for a type the
/// platform has none of. The types are laid end to end from the lowest usable
/// pfn, each up to its bound.
INIT_CODE
auto init_pmm(ustl::views::Span<Pfn> max_zone_pfn = {}) -> void;

/// Initializes the object caches and kmalloc, the kernel object heap. Requires init_pmm() and
/// CpuLocal::init(), in that order. Not the VMM's own heap (vmalloc), set up much later in
/// init_vmm().
INIT_CODE
auto init_cache() -> void;

/// Perform the initialization of virtual memory manager.
INIT_CODE
auto init_vmm() -> void;

/// Takes the `.init*` sections out of the kernel's address space, on every CPU.
///
/// Behavior: their addresses stay claimed and name nothing from then on, so a pointer that was kept
/// into them faults where it is used.
///
/// Pre:
///   - No INIT_CODE function runs or will run, on any CPU.
auto unmap_init_area() -> void;

} // namespace ours::mm

#endif // #ifndef OURS_MM_INIT_HPP
