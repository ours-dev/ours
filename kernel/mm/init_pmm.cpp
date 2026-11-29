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
    /// Declared `extern` in init_stage.hpp and moved forward by set_init_stage();
    /// this is the one definition of it. Starts at BootStrap, which is where
    /// the kernel is before init_pmm() runs.
    InitStage INIT_STAGE = InitStage::BootStrap;
} // namespace priv

namespace {
    /// vmours never shares physload's live BootMem: it reads the flat
    /// memory map physload hands off once and rebuilds its own
    /// physical-memory bookkeeping from it, replaying the same
    /// add_usable()/reserve() calls physload itself used to build that
    /// map in the first place.  Capacity mirrors x86/phys's own
    /// BootMem storage (see kernel/arch/x86/phys/memory.cpp).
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

    // Descriptors first, nodes second. build_memmap() only needs the boot
    // allocator's ranges. A PmZone once bound a run of descriptors as it was
    // constructed, which this order allowed; it now reads none -- its frame
    // set holds only the zone's span, and is handed each descriptor with its
    // pfn as the frame is freed -- so nothing here depends on the order any
    // more but init_memmap(), which needs both.
    ASSERT(Status::Ok == build_memmap(), "Failed to build the memmap");

    auto const bootstrap_status = PmNode::bootstrap(max_zone_pfn);
    ASSERT(bootstrap_status == Status::Ok);

    // Last, because it needs the zones: which zone a pfn falls in is what it
    // stamps into each descriptor.
    init_memmap();
    MemMap::get().dump();

    // The handover itself, and the stage that says so, in the same breath.
    //
    // do_handoff() gives the buddy every range bootmem still calls free without
    // marking those ranges used in bootmem, so from this line on EarlyMem and
    // the buddy would otherwise both believe they own the same frames. Anything
    // that still asked EarlyMem -- alloc_page_table(), for all of
    // CpuLocal::init() -- got memory the buddy was free to hand out again.
    // Announcing the stage here is what makes pmm_enabled() mean what its name
    // says; see InitStage::Pmm.
    EarlyMem::do_handoff();
    set_init_stage(InitStage::Pmm);

    // After the handoff, because a zone's watermarks are scaled by what the
    // buddy manages, and that is only everything-present-minus-reserved once
    // init_memmap() has counted the reservations above. Nothing consults them
    // before this point: they read as zero, and zero admits every allocation.
    //
    // Set once and not recomputed. Frames do come back later -- unwire_frame()
    // returns the `.init` sections and the boot image's pages -- so the managed
    // total these were scaled by is an under-estimate of the final one by that
    // much, which makes every watermark slightly lower than it will want to be.
    // Recomputing belongs with whatever first has a reason to care, and that is
    // the reclaimer.
    PmZone::setup_all_watermarks();
}

/// The object caches and kmalloc, on top of the page allocator init_pmm() left
/// running.
///
/// Split out of init_pmm() because neither is the physical memory manager, and
/// keeping them there hid a real ordering constraint inside a function whose
/// name did not mention it. CpuLocal::init() has to have run before this: every
/// MemCache::init() creates reaches CpuLocal::allocate<CpuCache>(). start_kernel
/// now drives that order in the open, one init level each.
///
/// Named for the cache rather than for the heap because the VMM has a heap of
/// its own -- vmalloc, init_vmm.cpp's init_heap() -- which comes much later,
/// after there is an address space to carve from.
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

    // The heap exists now, which is what SparseMemMap's non-early allocation
    // path waits for: it uses `new`, not a page allocation, so it needs this
    // stage rather than InitStage::Pmm. The two used to be the same value, and
    // that is the whole of the bug described on InitStage::Pmm -- one stage
    // cannot answer both "the buddy owns the frames" (true since
    // do_handoff(), well before this point) and "`new` works" (true only
    // here).
    set_init_stage(InitStage::Heap);
}

INIT_CODE
auto handoff_early_pmm(phys::MemoryHandoff const &mh) -> Status {
    // mh.ranges is split at every reservation boundary, so its own size
    // is not the right bound to check here -- add_usable()/reserve()
    // below coalesce adjacent same-node regions as they go, so what
    // actually has to fit USABLE_STORAGE/RESERVATION_STORAGE is the
    // number of *distinct* usable/reserved regions, which each call
    // reports for itself via its return status.
    auto *const bootmem = KERNEL_BOOTMEM.init(bootmem::PhysicalMemoryStorage{
        .usable = USABLE_STORAGE,
        .reservations = RESERVATION_STORAGE,
    });
    // Every entry -- free or not -- is RAM physload knew about, so it is all
    // usable(); a claimed entry is additionally reserved(), same as physload's
    // own construction from an OBI memory item (kernel/phys/memory.cpp's
    // register_range).
    //
    // entry.type carries the claim across verbatim: this is the only moment the
    // kernel can learn that a given range holds a page table it is about to
    // walk rather than a hole in RAM, because the phys program that knew is
    // gone. Reconstructing it later is not possible, which is why the type
    // travels with the range instead of being inferred from addresses here.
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
