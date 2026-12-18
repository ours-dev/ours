#include <ours/mm/early_mem.hpp>
#include <ours/mm/memmap.hpp>
#include <ours/mm/pmm.hpp>
#include <ours/mm/vmm.hpp>
#include <ours/phys/handoff.hpp>

#include <algorithm>

#include <logz4/log.hpp>
#include <ustl/bit.hpp>
#include <ustl/mem/align.hpp>

namespace ours::mm {
INIT_CODE
auto EarlyMem::dump() -> void {
    log::trace("Memory information from BootMem");
    log::trace("|Domain | {:18} | {:18}", "Base", "Size");
    [[maybe_unused]]
    auto const status = visit_usable(min_address(), max_address(), bootmem::ANY_NODE,
                                     [](bootmem::MemoryRegion const region) {
                                         log::trace("|{:6x} | 0x{:16X} | 0x{:16X}", region.node,
                                                    region.range.base, region.range.size);
                                         return true;
                                     });
    DEBUG_ASSERT(status == Status::Ok, "Failed to enumerate boot memory");
}

INIT_CODE
auto EarlyMem::get_pfn_range_node(NodeId nid) -> gktl::Range<Pfn> {
    auto start = ustl::NumericLimits<Pfn>::max();
    auto end = Pfn{0};
    auto const status = visit_usable(min_address(), max_address(), nid,
                                     [&start, &end](bootmem::MemoryRegion const region) {
                                         start = std::min(start, phys_to_pfn(region.range.base));
                                         end = std::max(end, phys_to_pfn(region.range.end()));
                                         return true;
                                     });
    if (status != Status::Ok || start == ustl::NumericLimits<Pfn>::max()) {
        return {0, 0};
    }

    return {start, end};
}

INIT_CODE
auto EarlyMem::count_present_frames(Pfn start, Pfn end, NodeId const nid) -> usize {
    auto nr_presents = usize{0};
    [[maybe_unused]]
    auto const status =
        visit_usable(pfn_to_phys(start), pfn_to_phys(end), nid,
                     [&nr_presents](bootmem::MemoryRegion const region) {
                         if (region.range.size < PAGE_SIZE) {
                             return true;
                         }
                         auto const base = ustl::round_up(region.range.base, PAGE_SIZE);
                         auto const region_end = ustl::round_down(region.range.end(), PAGE_SIZE);
                         if (region_end <= base) {
                             return true;
                         }
                         nr_presents += (region_end - base) / PAGE_SIZE;
                         return true;
                     });
    DEBUG_ASSERT(status == Status::Ok, "Failed to count early-memory frames");

    return nr_presents;
}

/// Gives the whole frames inside [start, end) to the buddy, and returns how many. The start rounds
/// up and the end down: a free range can begin or end in the middle of a frame whose other part is
/// reserved (bootmem keeps reservations to the byte, and the boot image ends mid-page), and a
/// partial frame is not free. Deliberately not INIT_CODE: EarlyMem::reclaim_init_area() calls this
/// while freeing `.init.text`, so it must stay in plain text even if not inlined.
FORCE_INLINE
static auto free_frames_phys_range(PhysAddr start, PhysAddr end) -> usize {
    auto const start_pfn = phys_to_pfn(ustl::round_up(start, PAGE_SIZE));
    auto const end_pfn = std::min(phys_to_pfn(end), max_pfn());
    if (start_pfn >= end_pfn) {
        return 0;
    }
    // Every reserved frame was stamped before this runs (stamp_reserved_frames()), and none may
    // reach the buddy; the tail page of a reservation that ends mid-frame carries the stamp, since
    // the stamping rounds the end up.
    if constexpr (KERNEL_DEBUG_LEVEL > 0) {
        for (auto pfn = start_pfn; pfn < end_pfn; ++pfn) {
            DEBUG_ASSERT(!pfn_valid(pfn) || !(pfn_to_frame(pfn)->flags() & page::Flags::Reserved),
                         "frame {:#x} is reserved but inside a free range", pfn_to_phys(pfn));
        }
    }
    adopt_frames(start_pfn, end_pfn);
    return end_pfn - start_pfn;
}

INIT_CODE
static auto free_unused_memory() -> void {
    usize nr_regions = 0;
    usize nr_frames = 0;

    [[maybe_unused]]
    auto const status =
        EarlyMem::visit_free(EarlyMem::min_address(), EarlyMem::max_address(), bootmem::ANY_NODE,
                             [&](bootmem::MemoryRegion const region) {
                                 nr_regions += 1;
                                 nr_frames +=
                                     free_frames_phys_range(region.range.base, region.range.end());
                                 return true;
                             });
    DEBUG_ASSERT(status == Status::Ok, "Failed to release early memory");

    // The one line that says the buddy actually got something: everything after allocates from it,
    // and a zero here becomes a hang far away, the first caller retrying for ever for a reclaim
    // that cannot happen this early.
    log::info("Released {} regions, {} frames ({} MiB) to the buddy allocator", nr_regions,
              nr_frames, (nr_frames * PAGE_SIZE) >> 20);
}

/// Hands every range bootmem still calls free over to the page allocator on the books as well as in
/// fact, so bootmem has nothing left to give. free_unused_memory() above gives the buddy every
/// range bootmem still calls free but leaves bootmem's bitmap untouched, so both allocators think
/// they own the same frames and a frame is handed out twice (alloc_page_table() once ran in that
/// window and took page tables from here; see docs/changes/260925/mm.md). pmm_enabled() becomes
/// true on the line after do_handoff(), but "nobody asks any more" is a property of the callers:
/// this makes it a property of bootmem, since a reservation covering everything leaves find_free()
/// nothing, and a late allocate() returns null for its caller's null check to turn into a visible
/// failure.
///
/// One free range at a time, taken from the front, rather than a walk that reserves as it goes: a
/// reservation changes what the free view has left to show, so mutating inside the walk would skip
/// ranges. The type is MemoryType::Mmu and not a blanket reservation over [min_address,
/// max_address): a single range covering everything would overlap the phys image, the page tables
/// and the firmware's holes, already reserved as something else, and reserve() refuses to retype
/// another claim. Claiming only what was released also leaves each range saying who has it.
INIT_CODE
static auto retire_bootmem() -> void {
    for (;;) {
        auto first = bootmem::Range{};
        auto found = false;
        [[maybe_unused]]
        auto const status =
            EarlyMem::visit_free(EarlyMem::min_address(), EarlyMem::max_address(),
                                 bootmem::ANY_NODE, [&](bootmem::MemoryRegion const region) {
                                     first = region.range;
                                     found = true;
                                     // The first one is enough: reserving it makes the next call
                                     // see the one after.
                                     return false;
                                 });
        DEBUG_ASSERT(status == Status::Ok, "Failed to enumerate the released memory");
        if (!found) {
            return;
        }

        auto const reserved = EarlyMem::reserve(first.base, first.size, bootmem::MemoryType::Mmu);
        // A hard failure, not a log line: carrying on would leave bootmem willing to hand out
        // memory the buddy owns, and the loop would not terminate.
        ASSERT(Status::Ok == reserved, "Failed to retire the boot allocator: {}",
               static_cast<u32>(reserved));
    }
}

INIT_CODE
auto EarlyMem::do_handoff() -> void {
    free_unused_memory();
    retire_bootmem();
}

/// Deliberately NOT INIT_CODE, and neither is any frame still on the stack when this runs. It hands
/// the `.init*` sections to the buddy allocator, so anything living there is dead the moment a
/// later allocation reuses those frames, code included: marked INIT_CODE, this function would free
/// the instructions it is about to return through, and nothing faults at the free itself because
/// the mappings stay, so the damage lands later, silently, wherever the reused frames are written.
/// That is why `labour_routine()` in kernel/top/main.cpp is plain text as well. The rule: every
/// INIT_CODE frame has unwound before the reclaim, and whatever calls this is plain text itself.
auto EarlyMem::reclaim_init_area() -> void {
    // The `.init*` sections are the tail of the kernel image (kernel.ld), so handing them back
    // leaves physboot's single image allocation contiguous. Their addresses are image addresses,
    // which PhysMap::virt_to_phys() does not translate: it answers zero.
    auto const start =
        kernel_image_virt_to_phys(VirtAddr{reinterpret_cast<usize>(KERNEL_INIT_START)});
    auto const end = kernel_image_virt_to_phys(VirtAddr{reinterpret_cast<usize>(KERNEL_INIT_END)});

    if (end < start || end - start < PAGE_SIZE) {
        return;
    }

    // These frames are the kernel image's, stamped Reserved at boot (stamp_reserved_frames()) and
    // counted so on their node and zone: they go to the buddy only once off those books,
    // unwire_frame() clearing Reserved and the reserved counts first.
    auto const start_pfn = phys_to_pfn(ustl::round_up(start, PAGE_SIZE));
    auto const end_pfn = std::min(phys_to_pfn(end), max_pfn());
    for (auto pfn = start_pfn; pfn < end_pfn; ++pfn) {
        auto *const frame = pfn_to_frame(pfn);
        if (!!(frame->flags() & page::Flags::Reserved)) {
            unwire_frame(frame);
        }
    }

    // Detach the boot memory map before returning `.init.data` (where KERNEL_BOOTMEM and its arrays
    // live) to the buddy, so a late EarlyMem query sees nullptr rather than reused RAM.
    BOOTMEM = nullptr;

    free_frames_phys_range(start, end);
}

} // namespace ours::mm
