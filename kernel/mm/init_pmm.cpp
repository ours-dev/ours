#include <ours/assert.hpp>
#include <ours/init.hpp>
#include <ours/mm/cpu_local.hpp>
#include <ours/mm/early_mem.hpp>
#include <ours/mm/init.hpp>
#include <ours/mm/memmap.hpp>
#include <ours/mm/memmap_init.hpp>
#include <ours/mm/object_cache.hpp>
#include <ours/mm/physmap.hpp>
#include <ours/mm/pm_node.hpp>
#include <ours/mm/pm_zone.hpp>
#include <ours/mm/pmm.hpp>
#include <ours/mm/vmm.hpp>
#include <ours/panic.hpp>
#include <ours/status.hpp>

#include <algorithm>

#include <heap/kmalloc.hpp>
#include <ktl/memory_resource.hpp>
#include <logz4/log.hpp>
#include <ustl/bit.hpp>
#include <ustl/lazy_init.hpp>
#include <ustl/limits.hpp>
#include <ustl/traits/is_invocable.hpp>
#include <ustl/views/span.hpp>
namespace ours::mm {
namespace priv {
    /// Declared `extern` in init_stage.hpp and moved forward by set_init_stage(); the one
    /// definition. Starts at BootStrap, where the kernel is before init_pmm() runs.
    InitStage INIT_STAGE = InitStage::BootStrap;
} // namespace priv

namespace {
    /// vmours never shares physload's live BootMem: it reads the flat memory map physload hands off
    /// once and rebuilds its own physical-memory bookkeeping from it, replaying the
    /// add_usable()/reserve() calls physload used to build that map. Capacity mirrors x86/phys's
    /// own BootMem storage (kernel/arch/x86/phys/memory.cpp).
    constexpr usize MAX_EARLY_MEMORY_REGIONS = 128;

    INIT_DATA
    bootmem::MemoryRegion USABLE_STORAGE[MAX_EARLY_MEMORY_REGIONS];
    INIT_DATA
    bootmem::Reservation RESERVATION_STORAGE[MAX_EARLY_MEMORY_REGIONS];
    INIT_DATA
    ustl::LazyInit<bootmem::PhysicalMemory> KERNEL_BOOTMEM;
} // namespace

INIT_CODE
auto init_pmm(ustl::views::Span<Pfn> max_zone_pfn) -> void {
    ASSERT(!max_zone_pfn.empty());

    log::debug("Available regions in BootMem");
    auto const visit_status =
        EarlyMem::visit_free(EarlyMem::min_address(), EarlyMem::max_address(), bootmem::ANY_NODE,
                             [](bootmem::MemoryRegion const region) {
                                 log::debug("    Node-{}| [0x{:X}, 0x{:X})", region.node,
                                            region.range.base, region.range.end());
                                 return true;
                             });
    ASSERT(visit_status == Status::Ok);

    // Descriptors first, nodes second: build_memmap() needs only the boot allocator's ranges, and
    // init_memmap(), which needs both, comes last.
    ASSERT(Status::Ok == build_memmap(), "Failed to build the memmap");

    auto const bootstrap_status = PmNode::bootstrap(max_zone_pfn);
    ASSERT(bootstrap_status == Status::Ok);

    // Last, because it needs the zones: which zone a pfn falls in is what it
    // stamps into each descriptor.
    init_memmap();
    MemMap::get().dump();

    // The handover itself, and the stage that says so, in the same breath. do_handoff() gives the
    // buddy every range bootmem still calls free without marking those ranges used in bootmem, so
    // EarlyMem and the buddy would otherwise both believe they own the same frames; announcing the
    // stage here is what makes pmm_enabled() mean what its name says (see InitStage::Pmm).
    EarlyMem::do_handoff();
    set_init_stage(InitStage::Pmm);

    // After the handoff, because a zone's watermarks are scaled by what the buddy manages, which is
    // everything-present-minus-reserved only once init_memmap() has counted the reservations above.
    // Nothing consults them before this point: they read as zero, and zero admits every allocation.
    // Set once and not recomputed: frames that come back later (unwire_frame() returns the `.init`
    // sections and the boot image's pages) leave the managed total this was scaled by slightly
    // under the final one, so every watermark is slightly lower than it will want to be.
    PmZone::setup_all_watermarks();
}

/// The object caches and kmalloc, on top of the page allocator init_pmm() left running. Separate
/// from init_pmm() because neither is the physical memory manager, and the ordering constraint
/// stays visible: CpuLocal::init() has to have run before this, since every MemCache::init()
/// reaches CpuLocal::allocate<CpuCache>(). Named for the cache rather than the heap because the VMM
/// has a heap of its own, vmalloc (init_vmm.cpp's init_heap()), which comes later, once there is an
/// address space to carve from.
INIT_CODE
auto init_cache() -> void {
    // Enable each zone's per-CPU frame cache now that CpuLocal is live, before
    // slab caches start allocating frames.
    if (auto const status = PmZone::init_all_pcpu_caches(); status != Status::Ok) {
        panic("mm: zone per-CPU frame caches could not be allocated: {}", to_string(status));
    }

    // Every object cache is built on these two; without them no allocation
    // after this point can work, so there is nothing to fall back to.
    if (auto const status = MemCache::init(); status != Status::Ok) {
        panic("mm: the object caches' own caches could not be made: {}", to_string(status));
    }

    heap::init_kmalloc();
    // The allocator-aware containers in `ustl::collections` default to a
    // hosted new/delete resource that does not exist here; point them at the
    // kernel heap now that it is up.
    ktl::init_memory_resource();

    // The heap exists now, which is what SparseMemMap's non-early allocation path waits for: it
    // uses `new`, not a page allocation, so it needs this stage rather than InitStage::Pmm. One
    // stage cannot answer both "the buddy owns the frames" (true since do_handoff()) and "`new`
    // works" (true only here).
    set_init_stage(InitStage::Heap);
}

INIT_CODE
auto handoff_early_pmm(phys::MemoryHandoff const &mh) -> Status {
    // mh.ranges is split at every reservation boundary, so its own size is not the bound to check:
    // add_usable()/reserve() below coalesce adjacent same-node regions, so what has to fit
    // USABLE_STORAGE/RESERVATION_STORAGE is the number of distinct usable/reserved regions, which
    // each call reports through its return status.
    auto *const bootmem = KERNEL_BOOTMEM.init(bootmem::PhysicalMemoryStorage{
        .usable = USABLE_STORAGE,
        .reservations = RESERVATION_STORAGE,
    });
    // Every entry, free or not, is RAM physload knew about, so it is all usable(); a claimed entry
    // is additionally reserved(), as in physload's own construction from an OBI memory item
    // (kernel/phys/memory.cpp's register_range). entry.type carries the claim across verbatim: this
    // is the only moment the kernel can learn that a range holds a page table it is about to walk
    // rather than a hole in RAM, since the phys program that knew is gone.
    for (auto const &entry: mh.ranges) {
        if (bootmem->add_usable(entry.range, 0) != Status::Ok) {
            return Status::BadState;
        }
        if (entry.used() && bootmem->reserve(entry.range, entry.type) != Status::Ok) {
            return Status::BadState;
        }
    }

    EarlyMem::attach(bootmem);
    mm::KERNEL_PHYS_BASE = mh.kernel_load_addr;
    // Where the image actually landed after KASLR: physboot relocated it, so
    // the linker symbol already carries the runtime address.
    mm::KERNEL_VIRT_BASE = VirtAddr{reinterpret_cast<usize>(IMAGE_START)};

    mm::priv::MAX_PHYS_ADDR = bootmem->max_address();

    return Status::Ok;
}

} // namespace ours::mm
