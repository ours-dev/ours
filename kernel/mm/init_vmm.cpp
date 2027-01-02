#include <ours/arch/aspace_layout.hpp>
#include <ours/assert.hpp>
#include <ours/boot/handoff.hpp>
#include <ours/init.hpp>
#include <ours/mm/init.hpp>
#include <ours/mm/physmap.hpp>
#include <ours/mm/pm_frame.hpp>
#include <ours/mm/pmm.hpp>
#include <ours/mm/vm_area.hpp>
#include <ours/mm/vm_aspace.hpp>
#include <ours/mm/vm_object_paged.hpp>
#include <ours/mm/vmm.hpp>
#include <ours/panic.hpp>
#include <ours/status.hpp>

#include <algorithm>

#include <heap/vmalloc.hpp>
#include <logz4/log.hpp>
#include <ustl/lazy_init.hpp>
#include <ustl/limits.hpp>
#include <ustl/traits/is_invocable.hpp>
#include <ustl/views/span.hpp>

namespace ours::mm {
namespace {
    struct PhysVma {
        /// What already stands behind the range when the VMM comes up; decides how far
        /// enroll_preset_vma() goes: every entry claims its range, but only a Mapped one has page
        /// tables to stamp.
        enum class Backing {
            /// Mapped before the VMM existed -- by physboot, or by the PMM --
            /// and mapped for good. The VMA claims the range and rewrites the
            /// permissions of the mappings already there, which is how the
            /// image's text ends up read-only and its data non-executable.
            Mapped,

            /// Address space only. Another subsystem maps into the range on
            /// its own, one piece at a time, and stays the owner of those
            /// pages. The VMA exists so the VMM never hands the range out to
            /// anyone else; it has no business in the page tables behind it,
            /// and cannot even assume they are populated.
            AddressSpace,
        };

        char const *name;
        VirtAddr base;
        usize size;
        VmaFlags vmaf;
        Backing backing;
    };

    /// The `.init*` sections' addresses, all of them. In the tree for good, which keeps it alive;
    /// what is in it goes at the end of the boot (unmap_init_area()).
    constinit VmArea *INIT_AREA = nullptr;

    /// The ranges the VMM records that physboot's mapping list does not cover. Physboot reports
    /// what it actually mapped, KASLR offset and RELRO splits included, and
    /// enrol_handoff_mappings() below reads that; what is left here is the two ranges phys does not
    /// describe, for opposite reasons.
    INIT_RODATA
    PhysVma const PRESET_VMAS[] = {
        // The physmap. phys does map it, but its base and size are architectural constants out of
        // aspace_layout.hpp, the same header phys reads, so there is nothing to be told. If ASLR is
        // ever applied to it, this needs to fix up with get_kernel_virt_base().
        {.name = "k:physmap",
         .base = PhysMap::VIRT_BASE,
         .size = PhysMap::SIZE,
         .vmaf = VmaFlags::Read | VmaFlags::Write,
         .backing = PhysVma::Backing::Mapped},
        // The per-CPU window (ARCH_CPU_LOCAL_VIRT_BASE in aspace_layout.hpp). CpuLocal::Mapper
        // populates it itself, a chunk slot at a time and only as far as the CPUs need, so most of
        // it is never mapped and none of it is the VMM's to protect: hence AddressSpace, and the
        // full window rather than the part in use, so a later chunk does not land on something the
        // VMM has since given out. Not in phys's mapping list either: the units are placed per NUMA
        // node, and the topology is parsed in the kernel long after the handoff. The window begins
        // exactly where the physmap ends, which is bounded by its own VMA, so no guard page stands
        // between them: a read-only guard on chunk 0 would write-protect the page holding CPU 0's
        // per-CPU counters.
        {.name = "k:cpulocal",
         .base = VirtAddr(ARCH_CPU_LOCAL_VIRT_BASE),
         .size = usize(ARCH_CPU_LOCAL_SIZE),
         .vmaf = VmaFlags::Read | VmaFlags::Write,
         .backing = PhysVma::Backing::AddressSpace},
    };

    INIT_CODE
    auto enroll_preset_vma(PhysVma const &phys_vma, VmArea &parent) -> void {
        auto const range = resolve_page_range(phys_vma.base, phys_vma.size);
        DEBUG_ASSERT(range, "preset VMA {} has invalid range", phys_vma.name);
        auto const [base, size] = *range;
        log::trace("Reserve area {}: [{:X}, {:X})", phys_vma.name, base, base + size);

        ustl::Arc<VmArea> vma;
        [[maybe_unused]]
        // CanMapSpecific: reserve() below records the mapping at the area's
        // own base, a place chosen for it, which only such an area takes.
        auto status =
            parent.create_subvma(phys_vma.base, phys_vma.size,
                                 phys_vma.vmaf | VmaFlags::CanMapSpecific, phys_vma.name, &vma);
        DEBUG_ASSERT(Status::Ok == status);

        if (PhysVma::Backing::AddressSpace == phys_vma.backing) {
            // Claimed, and that is all: nothing below this VMA is ours to map
            // or protect. See PhysVma::Backing.
            return;
        }

        status = vma->reserve(vma->base(), phys_vma.size, extract_permissions(phys_vma.vmaf),
                              phys_vma.name);
        DEBUG_ASSERT(Status::Ok == status);
    }

    /// A name for a mapping, from what it permits. physboot's list carries permissions and no name:
    /// the `k:` vocabulary is the kernel's and follows from the permissions. The answers claim
    /// nothing about which section a range holds, since RELRO splits a mapping into runs no section
    /// boundary explains.
    [[nodiscard]]
    INIT_CODE
    auto name_of(phys::MappingPerms const perms) -> char const * {
        if (!!(perms & phys::MappingPerms::Exec)) {
            return "k:code";
        }
        if (!!(perms & phys::MappingPerms::Write)) {
            return "k:data";
        }
        return "k:rodata";
    }

    /// `.init.rodata` without the write permission physboot had to map it with. The section holds
    /// pointers (an init hook's function pointer, a discipline's &INSTANCE), so in this DYN image
    /// they carry dynamic relocations and clang marks the section writable. PT_GNU_RELRO would cure
    /// that, but lld applies it only to sections it recognises, and `.init.rodata` cannot join the
    /// merged `.data.rel.ro`, because it has to stay in the `.init*` tail that reclaim_init_area()
    /// hands back.
    ///
    /// RELRO is not what this needs anyway: it exists because a dynamic linker writes relocations
    /// through the mapping it is fixing up, while physboot relocates through the identity map of
    /// the image's physical pages (ElfImage::fix_mapping()'s contract) and builds the kernel
    /// mapping afterwards. Nothing writes these pages through this address, so the kernel drops
    /// Write. This is a decision about the kernel's own data, taken where the knowledge is; the
    /// handoff list truthfully reports what physboot mapped and is not second-guessed.
    [[nodiscard]]
    INIT_CODE
    auto tighten_init_rodata(phys::MappingPerms const perms, VirtAddr const base, usize const size)
        -> phys::MappingPerms {
        auto const first = VirtAddr{reinterpret_cast<usize>(KERNEL_INIT_RODATA_START)};
        auto const last = VirtAddr{reinterpret_cast<usize>(KERNEL_INIT_RODATA_END)};
        if (base >= last || first >= base + size) {
            return perms;
        }
        // Whole mappings only. Both ends of the range are page aligned by kernel.ld and physboot
        // maps whole pages, so a partial overlap means one of those stopped being true; dropping
        // Write from half a mapping is not something this can do.
        ASSERT(first <= base && base + size <= last,
               "a mapping straddles .init.rodata: [0x{:X}, 0x{:X}) vs [0x{:X}, 0x{:X})", base,
               base + size, first, last);
        return perms & ~phys::MappingPerms::Write;
    }

    [[nodiscard]]
    INIT_CODE
    auto vma_flags_of(phys::MappingPerms const perms) -> VmaFlags {
        auto flags = VmaFlags::None;
        if (!!(perms & phys::MappingPerms::Read)) {
            flags |= VmaFlags::Read;
        }
        if (!!(perms & phys::MappingPerms::Write)) {
            flags |= VmaFlags::Write;
        }
        if (!!(perms & phys::MappingPerms::Exec)) {
            flags |= VmaFlags::Exec;
        }
        return flags;
    }

    /// Claims and re-protects every range physboot mapped for the kernel. The list says what
    /// physboot established, KASLR bias and RELRO clipping included, which the linker symbols
    /// cannot. It is gapless over the loaded image: a page inside the image that no VMA claims is a
    /// page the VMM may hand out to something else while the image still occupies it.
    INIT_CODE
    auto enrol_handoff_mappings() -> void {
        auto const mappings = boot::handoff().mem.mappings;
        ASSERT(!mappings.empty(), "physboot handed over no kernel mappings");

        auto root = VmAspace::kernel_aspace()->root_vma();
        auto const init_base = VirtAddr{reinterpret_cast<usize>(KERNEL_INIT_START)};
        auto const init_end = VirtAddr{reinterpret_cast<usize>(KERNEL_INIT_END)};
        ustl::Arc<VmArea> init_area;
        [[maybe_unused]]
        auto const status = root->create_subvma(init_base, init_end - init_base,
                                                VmaFlags::Read | VmaFlags::Write | VmaFlags::Exec |
                                                    VmaFlags::CanMapSpecific,
                                                "k:init", &init_area);
        ASSERT(Status::Ok == status, "the .init* sections' addresses are taken");
        INIT_AREA = &*init_area;

        for (auto const &mapping: mappings) {
            // The permissions the VMA will carry and stamp into the page tables:
            // enroll_preset_vma() reserves with extract_permissions() of exactly these flags, so
            // tightening here keeps the VMA and the hardware saying the same thing.
            auto const perms = tighten_init_rodata(mapping.perms, mapping.base, mapping.size);
            auto const is_init = mapping.base >= init_base && mapping.base < init_end;
            enroll_preset_vma(
                {
                    .name = name_of(perms),
                    .base = mapping.base,
                    .size = mapping.size,
                    .vmaf = vma_flags_of(perms),
                    .backing = PhysVma::Backing::Mapped,
                },
                is_init ? *INIT_AREA : *root);
        }
    }

    INIT_CODE
    auto init_vmm_preheap() -> void {
        VmAspace::init_kernel_aspace();

        enrol_handoff_mappings();
        for (usize i = 0; i < std::size(PRESET_VMAS); ++i) {
            enroll_preset_vma(PRESET_VMAS[i], *VmAspace::kernel_aspace()->root_vma());
        }

        // Gaf::Zero is asked for by name: ALLOC_KERNEL does not imply it (only ALLOC_USER does),
        // and the buddy allocator hands back the frame as the previous owner left it. A page that
        // stands in for "nothing has been written here" must be zero, or a copy-on-write child
        // answering a read of a hole would return another owner's bytes.
        auto const frame = alloc_frames(ALLOC_KERNEL | Gaf::Zero);
        if (!frame) {
            panic("Failed to allocate the zero page");
        }
        // Claim it for the VMM: the frame comes straight from the buddy
        // allocator, so this is a role *declaration*, not a query.
        (*frame)->become<page::VmmBody>();
        ZERO_PAGE = *frame;

        // Checked rather than trusted, once; DEBUG_ASSERT, so the release image pays nothing.
        DEBUG_ASSERT(std::all_of(frame_to_virt<isize>(ZERO_PAGE),
                                 frame_to_virt<isize>(ZERO_PAGE) + PAGE_SIZE / sizeof(isize),
                                 [](isize const word) { return word == 0; }),
                     "the zero page is not zero");

        VmAspace::kernel_aspace()->root_vma()->dump();
    }

    /// vmalloc, the VMM's own allocator: virtually contiguous and physically scattered, so it
    /// cannot be built before the address space it carves from. Not the kernel object heap, which
    /// is mm::init_cache() several init levels earlier. init_vmm_preheap() above is the part that
    /// runs before this.
    INIT_CODE
    auto init_heap() -> void {
        // The window is not in PHYS_VMOS above: everything in that table is a range something else
        // already owns and the VMM merely records, while the vmalloc window is the VMM's own, and
        // vmalloc creates the sub-VMA itself so the area it maps into is the area it holds. It runs
        // after init_vmm_preheap() because there is no root VMA to carve from before that.
        heap::init_vmalloc();
    }
} // namespace

/// Requires:
///     1).
INIT_CODE
auto init_vmm() -> void {
    init_vmm_preheap();

    init_heap();
}

/// Not INIT_CODE: it unmaps that.
auto unmap_init_area() -> void {
    [[maybe_unused]]
    auto const status = INIT_AREA->unmap(INIT_AREA->base(), INIT_AREA->size());
    ASSERT(Status::Ok == status, "the .init* sections could not be unmapped: {}",
           to_string(status));
}
} // namespace ours::mm
