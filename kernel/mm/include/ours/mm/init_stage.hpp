/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef OURS_MM_INIT_STAGE_HPP
#define OURS_MM_INIT_STAGE_HPP 1

#include <ours/assert.hpp>
#include <ours/compiler.hpp>
#include <ours/types.hpp>

/// How far memory-management bring-up has got.
///
/// Split out of <ours/mm/init.hpp> because that header pulls in
/// <ours/phys/handoff.hpp> for the handoff declarations, and the stage alone
/// has no business dragging the phys headers into everything that asks. pmm.hpp
/// derives pmm_enabled() and heap_enabled() from this, and pmm.hpp is included
/// nearly everywhere.
namespace ours::mm {
enum class InitStage : u8 {
    BootStrap,

    /// The buddy allocator owns physical memory: EarlyMem::do_handoff() has
    /// given it every range bootmem still called free.
    Pmm,

    /// The object caches, kmalloc and ktl's memory resource exist, so `new`
    /// works. Strictly after Pmm: the heap is built on the page allocator.
    Heap,
};

namespace priv {
    extern InitStage INIT_STAGE;
} // namespace priv

[[nodiscard]]
FORCE_INLINE
inline auto get_init_stage() -> InitStage {
    return priv::INIT_STAGE;
}

FORCE_INLINE
inline auto set_init_stage(InitStage const stage) -> void {
    DEBUG_ASSERT(stage > priv::INIT_STAGE, "InitStage must advance monotonically");
    priv::INIT_STAGE = stage;
}

} // namespace ours::mm

#endif // #ifndef OURS_MM_INIT_STAGE_HPP
