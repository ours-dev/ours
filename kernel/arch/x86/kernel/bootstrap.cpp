#include <ours/arch/mp.hpp>
#include <ours/arch/x86/bootstrap.hpp>
#include <ours/arch/x86/descriptor.hpp>
#include <ours/mm/early_mem.hpp>
#include <ours/mm/pmm.hpp>
#include <ours/mm/vm_aspace.hpp>
#include <ours/mm/vmm.hpp>

#include <limits>

#include <gktl/init_hook.hpp>
#include <logz4/log.hpp>

namespace ours {
extern "C" u8 const BOOTSTRAP_AREA_START[] LINK_NAME("__x86_bootstrap16_start");
extern "C" u8 const BOOTSTRAP_AREA_END[] LINK_NAME("__x86_bootstrap16_end");
extern "C" u8 const X86_AP_ENTER_LONG_MODE[] LINK_NAME("x86_ap_enter_long_mode");

extern "C" u8 const DEBUG_SYMBOL0[] LINK_NAME("__debug_symbol0");
extern "C" u8 const DEBUG_SYMBOL1[] LINK_NAME("__debug_symbol1");
extern "C" u8 const DEBUG_SYMBOL2[] LINK_NAME("__debug_symbol2");
extern "C" u8 const DEBUG_SYMBOL3[] LINK_NAME("__debug_symbol3");
extern "C" u8 const DEBUG_SYMBOL4[] LINK_NAME("__debug_symbol4");

static PhysAddr BOOTSTRAP16_BUFFER_BASE{};

#ifdef CONFIG_CPU_HOTPLUG
/// The data page of the trampoline, once make_bootstrap_area() has built it,
/// for a CPU started again after boot.
static BootstrapData *BOOTSTRAP_DATA = nullptr;
#endif // #ifdef CONFIG_CPU_HOTPLUG

namespace {
    constexpr auto GDT_SIZE = usize{X86_GDT_MAX_SELECTORS * X86_SEGMENT_SELECTOR_SIZE};
    constexpr auto MAX_BOOTSTRAP_PHYSICAL_ADDRESS =
        static_cast<PhysAddr>(std::numeric_limits<u32>::max());

    /// Points the trampoline at the GDT and the kernel's top-level page table,
    /// as 32-bit physical addresses. Returns the GDT's address.
    ///
    /// The GDT is always a copy, just past the data in the buffer's second
    /// page. `lgdtl` records its physical address before paging is on, and
    /// the far return after paging is on is the first thing to read the
    /// table, at that same address now taken as linear -- so its page has to
    /// be identity-mapped, and the buffer is the one place
    /// make_bootstrap_area() maps that way. The kernel's own GDT used to be
    /// used wherever it lay below 4 GiB, with an identity map of its own page,
    /// and copied only when it lay above: two paths, of which the copy ran on
    /// no machine until one had RAM above 4 GiB, and then failed at once,
    /// because its address is not page aligned and its page was already
    /// mapped. One path is one that every boot runs.
    ///
    /// The top-level page table is used where it is, or copied into the
    /// buffer's third page when it is above 4 GiB. That copy lasts only as
    /// long as the trampoline: x86_start_nonboot_cpu() moves each AP onto the
    /// kernel's own root as soon as it can (leave_trampoline_tables(), which
    /// names the one CPU left halted on it). A copy is a snapshot: at boot the
    /// one make_bootstrap_area() takes, after it has mapped the buffer,
    /// serves every AP, and prepare_bootstrap_area() takes both again
    /// each time a CPU is restarted through hotplug. Neither copy can have
    /// gone stale by then -- the kernel half is one top-level entry, which
    /// the copy shares, and the buffer's map is the only one the kernel makes
    /// in the lower half -- but taking them again costs nothing and keeps
    /// that true if either fact changes.
    CPU_INIT_CODE
    auto fill_bootstrap_tables(u8 *const area, BootstrapData *const data) -> PhysAddr {
        // `data + 1`, one structure on. This was `data + sizeof(*data)`,
        // which on a BootstrapData pointer steps sizeof(*data) structures --
        // 56 times 56 bytes, so the copy sat 0xC40 into the page instead of
        // 0x40, inside it only because the structure is small: at 64 bytes
        // it would have stepped a whole page and failed the ASSERT below.
        auto *const gdt_start =
            reinterpret_cast<u8 *>(ustl::round_up(VirtAddr{reinterpret_cast<usize>(data + 1)}, 16));
        ASSERT(gdt_start + GDT_SIZE <= area + PAGE_SIZE * 2);
        memcpy(gdt_start, x86_get_gdt(), GDT_SIZE);
        // Inside the buffer, which set_bootstrap16_buffer() keeps below
        // 64 KiB, so the 32-bit base below cannot truncate it.
        auto const gdt_base = BOOTSTRAP16_BUFFER_BASE + usize(gdt_start - area);
        data->gdtr_limit = static_cast<u16>(GDT_SIZE - 1);
        data->gdtr_base = static_cast<u32>(gdt_base);

        auto pgd = mm::VmAspace::kernel_aspace()->arch_aspace().pgd_phys();
        if (pgd > MAX_BOOTSTRAP_PHYSICAL_ADDRESS - (PAGE_SIZE - 1)) {
            // The third page leaves the trampoline data and any copied GDT intact.
            auto temporary_pgd = area + PAGE_SIZE * 2;
            memcpy(temporary_pgd, mm::PhysMap::phys_to_virt<u8>(pgd), PAGE_SIZE);
            pgd = BOOTSTRAP16_BUFFER_BASE + PAGE_SIZE * 2;
        }
        ASSERT(pgd <= MAX_BOOTSTRAP_PHYSICAL_ADDRESS - (PAGE_SIZE - 1));
        data->pgd = static_cast<u32>(pgd);
        return gdt_base;
    }
} // namespace

namespace {
    /// Maps the page of the buffer at |offset| at its own physical address.
    INIT_CODE
    auto map_identity(usize const offset, mm::MmuFlags const flags) -> void {
        auto const page = BOOTSTRAP16_BUFFER_BASE + offset;
        [[maybe_unused]]
        auto const status = mm::VmAspace::kernel_aspace()->arch_aspace().map(
            VirtAddr{std::to_underlying(page)}, page, 1, flags | mm::MmuFlags::Discache,
            mm::ArchMapOptions::ErrorIfExisting | mm::ArchMapOptions::UndoOnFailure, nullptr);
        ASSERT(Status::Ok == status);
    }
} // namespace

INIT_CODE
auto set_bootstrap16_buffer(PhysAddr base) -> void {
    using ustl::is_aligned;
    ASSERT(is_aligned(base, PAGE_SIZE));
    ASSERT(base <= PhysAddr{64_kb - MIN_BOOTSTRAP16_BUFFER_SIZE});

    BOOTSTRAP16_BUFFER_BASE = base;
}

INIT_CODE
auto make_bootstrap_area(BootstrapData **data) -> PhysAddr {
    DEBUG_ASSERT(data);
    DEBUG_ASSERT(BOOTSTRAP16_BUFFER_BASE != PhysAddr{}, "There is no a given bootstrap area");

    auto const area_size = BOOTSTRAP_AREA_END - BOOTSTRAP_AREA_START;
    ASSERT(area_size >= 0 && static_cast<usize>(area_size) <= PAGE_SIZE);

    auto bootstrap_area_start = mm::PhysMap::phys_to_virt<u8>(BOOTSTRAP16_BUFFER_BASE);
    memcpy(bootstrap_area_start, BOOTSTRAP_AREA_START, static_cast<usize>(area_size));

    // At here, the trampoline code has been copied fully.

    auto bootstrap_data = reinterpret_cast<BootstrapData *>(bootstrap_area_start + PAGE_SIZE);
    memset(bootstrap_data, 0, sizeof(*bootstrap_data));

    bootstrap_data->lond_mode_cs = X86_GDT_KERNEL_CODE64;
    auto const long_mode_phys_entry =
        BOOTSTRAP16_BUFFER_BASE + usize(X86_AP_ENTER_LONG_MODE - BOOTSTRAP_AREA_START);
    ASSERT(long_mode_phys_entry <= MAX_BOOTSTRAP_PHYSICAL_ADDRESS);
    bootstrap_data->long_mode_phys_entry = static_cast<u32>(long_mode_phys_entry);
    bootstrap_data->long_mode_virt_entry = VirtAddr{reinterpret_cast<usize>(x86_start_nonboot_cpu)};

    log::trace("Bootstrap long code phys base=0x{:X}", bootstrap_data->long_mode_phys_entry);
    log::trace("Bootstrap long mode code virt base=0x{:X}", bootstrap_data->long_mode_virt_entry);

    if constexpr (KERNEL_DEBUG_LEVEL) {
        log::trace("Debug symbol[0] offset={:X}", DEBUG_SYMBOL0 - BOOTSTRAP_AREA_START);
        log::trace("Debug symbol[1] offset={:X}", DEBUG_SYMBOL1 - BOOTSTRAP_AREA_START);
        log::trace("Debug symbol[2] offset={:X}", DEBUG_SYMBOL2 - BOOTSTRAP_AREA_START);
        log::trace("Debug symbol[3] offset={:X}", DEBUG_SYMBOL3 - BOOTSTRAP_AREA_START);
        log::trace("Debug symbol[4] offset={:X}", DEBUG_SYMBOL4 - BOOTSTRAP_AREA_START);
    }
    *data = bootstrap_data;
#ifdef CONFIG_CPU_HOTPLUG
    BOOTSTRAP_DATA = bootstrap_data;
#endif // #ifdef CONFIG_CPU_HOTPLUG

    log::trace("Bootstrap16 data at v:0x{:X}, p:0x{:X}",
               VirtAddr{reinterpret_cast<usize>(bootstrap_data)},
               mm::PhysMap::virt_to_phys(bootstrap_data));

    // What the trampoline reads once paging is on is mapped back where it lies: its code, and its
    // data with the GDT behind it. The page tables it starts on are only ever named physically, so
    // the third page has no map. The code is not writable and the data, whose GDT the CPU marks
    // as it loads a segment, cannot run.
    map_identity(0, mm::MmuFlags::Readable | mm::MmuFlags::Executable);
    map_identity(PAGE_SIZE, mm::MmuFlags::Readable | mm::MmuFlags::Writable);

    // After the map, not before it. Where the root is above 4 GiB the APs
    // started at boot run on a copy of it, taken here once, and the map
    // above is what gives the root its lower-half top-level entry -- the
    // one the trampoline's first fetch after paging is on goes through. A
    // copy taken before the map lacked that entry, and the first AP faulted
    // there with no IDT and reset the machine. The kernel half needs no such
    // care: it is one top-level entry, and the copy shares every table
    // beneath it.
    auto const gdt_base = fill_bootstrap_tables(bootstrap_area_start, bootstrap_data);
    log::trace("Bootstrap GDT at 0x{:X}", gdt_base);
    log::trace("Bootstrap PGD at 0x{:X}", bootstrap_data->pgd);

    return BOOTSTRAP16_BUFFER_BASE;
}

INIT_CODE
static auto init_bootstrap16_buffer() -> void {
    if (BOOTSTRAP16_BUFFER_BASE != PhysAddr{}) {
        return;
    }

    auto buffer =
        mm::EarlyMem::allocate(MIN_BOOTSTRAP16_BUFFER_SIZE, PAGE_SIZE, PhysAddr{}, PhysAddr{64_kb},
                               bootmem::ANY_NODE, bootmem::MemoryType::Transient);
    ASSERT(buffer, "Failed to allocate APs's bootstrap buffer");

    set_bootstrap16_buffer(mm::PhysMap::virt_to_phys(buffer));
}
GKTL_INIT_HOOK(InitBootstrap16Buffer, init_bootstrap16_buffer, gktl::InitLevel::EarlyMemory);

#ifdef CONFIG_CPU_HOTPLUG
CPU_INIT_CODE
auto prepare_bootstrap_area(CpuNum const cpu, VirtAddr const stack_top, VirtAddr const thread)
    -> PhysAddr {
    ASSERT(BOOTSTRAP_DATA != nullptr, "The trampoline was never built");
    auto *const area = mm::PhysMap::phys_to_virt<u8>(BOOTSTRAP16_BUFFER_BASE);
    auto _ = fill_bootstrap_tables(area, BOOTSTRAP_DATA);
    BOOTSTRAP_DATA->cpunum = cpu;
    BOOTSTRAP_DATA->stack_top = stack_top;
    BOOTSTRAP_DATA->thread = thread;
    return BOOTSTRAP16_BUFFER_BASE;
}
#else
/// Without CPU hotplug no CPU starts after boot, so the buffer goes back once every one has, and its
/// identity map before it. No CPU still runs from any of its pages: each that came online left the
/// page-table copy in the third for the kernel's own root in x86_start_nonboot_cpu(), and
/// x86_bring_aps() holds one it gave up on in INIT.
INIT_CODE
static auto free_bootstrap16_buffer() -> void {
    constexpr auto NUM_MAPPED_PAGES = usize{2};
    [[maybe_unused]]
    auto const status = mm::VmAspace::kernel_aspace()->arch_aspace().unmap(
        VirtAddr{std::to_underlying(BOOTSTRAP16_BUFFER_BASE)}, NUM_MAPPED_PAGES,
        mm::UnmapOptions::None, nullptr);
    ASSERT(Status::Ok == status);

    for (auto offset = usize{0}; offset < MIN_BOOTSTRAP16_BUFFER_SIZE; offset += PAGE_SIZE) {
        auto const frame = mm::phys_to_frame(BOOTSTRAP16_BUFFER_BASE + offset);
        mm::free_frames(frame);
    }
}
GKTL_INIT_HOOK(FreeBootstrap16Buffer, free_bootstrap16_buffer, gktl::InitLevel::Platform);
#endif // #ifdef CONFIG_CPU_HOTPLUG

} // namespace ours
