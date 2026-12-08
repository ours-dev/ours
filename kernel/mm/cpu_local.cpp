#include <ours/arch/aspace_layout.hpp>
#include <ours/lockdep.hpp>
#include <ours/mm/arch_vm_aspace.hpp>
#include <ours/mm/cfg.hpp>
#include <ours/mm/cpu_local.hpp>
#include <ours/mm/early_mem.hpp>
#include <ours/mm/init.hpp>
#include <ours/mm/pmm.hpp>
#include <ours/mm/vmas_flags.hpp>
#include <ours/sync/spin_lock.hpp>

#include <algorithm>
#include <array>
#include <atomic>

#include <logz4/log.hpp>
#include <ustl/bit.hpp>
#include <ustl/collections/intrusive/list.hpp>
#include <ustl/mem/align.hpp>
#include <ustl/option.hpp>
#include <ustl/views/span.hpp>

using ustl::round_up;

extern char const INITIAL_CPU_LOCAL_START[] LINK_NAME("__cpu_local_start");
extern char const INITIAL_CPU_LOCAL_END[] LINK_NAME("__cpu_local_end");

namespace ours::mm {
namespace {
    /// Allocation granularity of the dynamic area. Every reservation is a whole
    /// number of cells so the bitmap has one bit per cell.
    constexpr auto DYN_CELL_SIZE = usize(sizeof(usize));

    constexpr auto WORD_BITS = usize(sizeof(usize) * 8);

    /// Chunk 0's dynamic area is exactly `DYN_FIRST_CHUNK_SIZE` per CPU (see
    /// Mapper::unit_size), so its bitmap is a compile-time size and needs no
    /// allocator at all.
    constexpr auto DYN_CELLS = ArchCpuLocal::DYN_FIRST_CHUNK_SIZE / DYN_CELL_SIZE;
    constexpr auto DYN_WORDS = (DYN_CELLS + WORD_BITS - 1) / WORD_BITS;

    constexpr auto MAP_FLAGS = MmuFlags::Present | MmuFlags::Readable | MmuFlags::Writable;

    /// Dynamic chunk growth stays non-blocking so callers that allocate
    /// per-CPU storage before full reclaim/blocking paths are up never wait.
    constexpr auto ALLOC_GROW = Gaf::Zero;

    FORCE_INLINE
    auto initial_area_size() -> usize {
        return INITIAL_CPU_LOCAL_END - INITIAL_CPU_LOCAL_START;
    }

    /// The address the linker gave the template, and so the base of the range
    /// every handle lives in.
    ///
    /// Nothing is ever read or written through it after init_early(). It is the
    /// zero point that `access()` measures from, no more -- which matters,
    /// because the template itself lives in the `.init` area and is handed back
    /// to the allocator by reclaim_init_area().
    FORCE_INLINE
    auto canonical_base() -> VirtAddr {
        return VirtAddr{reinterpret_cast<usize>(INITIAL_CPU_LOCAL_START)};
    }

    FORCE_INLINE
    auto is_in_initial_area(VirtAddr va) -> bool {
        return va >= VirtAddr{reinterpret_cast<usize>(INITIAL_CPU_LOCAL_START)} &&
               va < VirtAddr{reinterpret_cast<usize>(INITIAL_CPU_LOCAL_END)};
    }

    /// Bytes the static half of a unit occupies, rounded so the dynamic area
    /// behind it starts on a page boundary.
    FORCE_INLINE
    auto static_span() -> usize {
        return round_up(initial_area_size(), ArchCpuLocal::UNIT_ALIGN);
    }
} // namespace

/// Places the per-CPU units and manages the virtual window used for dynamic
/// chunks (and for chunk 0 when the embedded layout cannot be used).
///
/// Chunk 0 prefers the embedded physmap layout so units ride the large physmap
/// mappings without allocating extra page tables. A max-distance guard checks
/// that the span from the lowest node group to the end of the highest fits in
/// one virtual chunk slot (`ARCH_CPU_LOCAL_CHUNK_SLOT`): if it does, every
/// later dynamic chunk reproduces the exact same `m_unit_offset` table inside
/// a virtual slot so `handle + CPU_OFFSETS[cpu]` resolves uniformly across all
/// chunks. If the embedded layout exceeds that distance or fails contiguous
/// allocation, chunk 0 falls back to page-table mapping in slot 0.
class CpuLocal::Mapper final {
    using Self = CpuLocal::Mapper;

  public:
    enum class Layout : u8 {
        Embedded,
        Paged,
    };

    /// How many chunks the reserved window can ever hold. Public because Dyn
    /// sizes its extent table by it.
    constexpr static auto NUM_SLOTS = usize(ARCH_CPU_LOCAL_SIZE) / usize(ARCH_CPU_LOCAL_CHUNK_SLOT);

    Mapper()
        : m_aspace(ARCH_CPU_LOCAL_VIRT_BASE, ARCH_CPU_LOCAL_SIZE, VmasKind::Kernel)
        , m_u2c()
        , m_g2n()
        , m_unit_group()
        , m_unit_offset()
        , m_group_num_units()
        , m_group_frames()
        , m_base{}
        , m_replica{}
        , m_chunk_span(0)
        , m_slot_mask(0)
        , m_num_units(0)
        , m_num_groups(0)
        , m_aspace_ready(false)
        , m_layout(Layout::Embedded) {}

    /// Bytes one CPU owns in a chunk.
    ///
    /// `static_span()` is a multiple of `UNIT_ALIGN` and `DYN_FIRST_CHUNK_SIZE`
    /// is a multiple of a page, so this is exactly
    /// `static_span() + DYN_FIRST_CHUNK_SIZE` -- which is what lets chunk 0's
    /// dynamic tail be a compile-time size.
    static auto unit_size() -> usize {
        return round_up(static_span() + ArchCpuLocal::DYN_FIRST_CHUNK_SIZE,
                        ArchCpuLocal::UNIT_ALIGN);
    }

    /// What a densely packed chunk spans: every unit, back to back.
    static auto dense_span() -> usize {
        return unit_size() * MAX_CPU;
    }

    /// The provisional unit, rounded to a whole buddy order.
    static auto replica_span() -> usize {
        auto const pages = round_up(unit_size(), PAGE_SIZE) / PAGE_SIZE;
        return (usize{1} << mm::get_order(pages)) * PAGE_SIZE;
    }

    /// Claims the boot CPU's provisional unit from the boot allocator.
    auto init_early() -> Status;

    /// Builds chunk 0 and the unit table.
    auto init() -> Status;

    [[nodiscard]]
    auto replica() const -> VirtAddr {
        return m_replica;
    }

    [[nodiscard]]
    auto num_units() const -> u32 {
        return m_num_units;
    }

    [[nodiscard]]
    auto unit_to_cpu(u32 unit) const -> CpuNum {
        return CpuNum(m_u2c[unit]);
    }

    [[nodiscard]]
    auto unit_base(u32 unit) const -> VirtAddr {
        return m_base + usize(m_unit_offset[unit]);
    }

    /// `CPU_OFFSETS[cpu]` for a unit -- what `access()` adds.
    [[nodiscard]]
    auto offset_of_unit(u32 unit) const -> isize {
        return isize(unit_base(unit) - canonical_base());
    }

    /// The handle naming an address at the base of some chunk.
    [[nodiscard]]
    auto handle_of_address(VirtAddr real) const -> VirtAddr {
        DEBUG_ASSERT(real >= m_base, "Chunk address precedes chunk 0 base");
        return canonical_base() + (real - m_base);
    }

    /// Offset at which every unit's dynamic area begins in chunk 0.
    static auto dyn_offset() -> usize {
        return static_span();
    }

    [[nodiscard]]
    auto slot_at(usize index) const -> VirtAddr {
        return ARCH_CPU_LOCAL_VIRT_BASE + index * usize(ARCH_CPU_LOCAL_CHUNK_SLOT);
    }

    /// Reserves a virtual chunk slot index for growth. Caller serializes via
    /// Dyn::m_lock so slot allocation is O(1) and never holds the lock across
    /// PMM or page-table work.
    [[nodiscard]]
    auto reserve_slot() -> ustl::Option<usize>;

    /// Returns a reserved slot index after a failed growth attempt.
    auto release_slot(usize index) -> void;

    /// Maps a previously reserved virtual slot, reproducing chunk 0's unit
    /// offsets. Rolls back every frame and mapping on partial failure.
    auto map_slot(usize index, Gaf alloc_flags) -> Status;

  private:
    static_assert(usize(ARCH_CPU_LOCAL_SIZE) % usize(ARCH_CPU_LOCAL_CHUNK_SLOT) == 0,
                  "The cpu local window must divide into whole slots");
    static_assert(NUM_SLOTS <= 64, "m_slot_mask tracks one bit per virtual chunk slot");

    auto build_map_info() -> void;
    auto build_embedded() -> Status;
    auto build_paged() -> Status;
    auto free_group_frames(u32 count) -> void;

    auto map_chunk(VirtAddr slot, Gaf alloc_flags) -> Status;
    auto unmap_chunk(VirtAddr slot, u32 end_unit, usize end_done) -> void;

    [[nodiscard]]
    auto node_of_unit(u32 unit) const -> NodeId {
        return NodeId(m_g2n[m_unit_group[unit]]);
    }

    /// Private rather than borrowed from VmAspace::kernel_aspace(): that one
    /// is built by init_vmm(), which needs the slab, which needs us. This one
    /// costs nothing to stand up because a kernel ArchVmAspace just adopts
    /// the PGD kernel.phys already installed.
    ArchVmAspace m_aspace;

    std::array<i32, MAX_CPU> m_u2c;        // unit  -> CPU
    std::array<i32, MAX_NODES> m_g2n;      // group -> node
    std::array<u32, MAX_CPU> m_unit_group; // unit  -> group
    std::array<isize, MAX_CPU> m_unit_offset;
    std::array<u32, MAX_NODES> m_group_num_units;
    std::array<PmFrame::List, MAX_NODES> m_group_frames;

    VirtAddr m_base;
    VirtAddr m_replica;
    usize m_chunk_span;
    u64 m_slot_mask;
    u32 m_num_units;
    u32 m_num_groups;
    bool m_aspace_ready;
    Layout m_layout;
};

auto CpuLocal::Mapper::init_early() -> Status {
    auto const span = replica_span();
    auto *block =
        EarlyMem::allocate<u8>(span, span, bootmem::ANY_NODE, bootmem::MemoryType::Transient);
    if (!block) {
        return Status::OutOfMem;
    }

    m_replica = VirtAddr{reinterpret_cast<usize>(block)};
    return Status::Ok;
}

/// Builds the node groups and assigns every CPU slot a unit.
///
/// A unit is created for all `MAX_CPU` slots, not just the CPUs that are
/// currently possible: chunk 0 is built before the MADT is parsed, so
/// `possible_mask()` is not yet meaningful, and `allocate()` constructs on
/// every slot.
auto CpuLocal::Mapper::build_map_info() -> void {
    auto const &nodes = mm::node_possible_mask();

    m_num_groups = 0;
    for (auto nid = usize(0); nid < nodes.size() && m_num_groups < MAX_NODES; ++nid) {
        if (nodes.test(nid)) {
            m_g2n[m_num_groups] = i32(nid);
            ++m_num_groups;
        }
    }
    if (m_num_groups == 0) {
        m_g2n[0] = 0;
        m_num_groups = 1;
    }

    for (auto &count: m_group_num_units) {
        count = 0;
    }

    for (auto unit = u32(0); unit < MAX_CPU; ++unit) {
        auto const cpu = CpuNum(unit);
        m_u2c[unit] = i32(cpu);

        auto group = u32(unit % m_num_groups);
        for (auto g = u32(0); g < m_num_groups; ++g) {
            auto const *affinity = mm::node_hard_affinity(NodeId(m_g2n[g]));
            if (affinity && affinity->test(cpu)) {
                group = g;
                break;
            }
        }

        m_unit_group[unit] = group;
        ++m_group_num_units[group];
    }

    m_num_units = MAX_CPU;
}

auto CpuLocal::Mapper::free_group_frames(u32 const count) -> void {
    for (auto done = u32(0); done < count; ++done) {
        free_frames(&m_group_frames[done]);
    }
}

/// Rolls back units `[0, end_unit)` and `[0, end_done)` pages of `end_unit`
/// that `map_chunk()` mapped into `slot`, returning every physical block to
/// the buddy allocator.
auto CpuLocal::Mapper::unmap_chunk(VirtAddr const slot, u32 const end_unit, usize const end_done)
    -> void {
    auto const pages = round_up(unit_size(), PAGE_SIZE) / PAGE_SIZE;

    for (auto unit = u32(0); unit <= end_unit; ++unit) {
        auto limit = pages;
        if (unit == end_unit) {
            limit = end_done;
        }
        auto const va = slot + usize(m_unit_offset[unit]);
        for (auto done = usize(0); done < limit;) {
            auto const remaining = pages - done;
            auto const order =
                std::min(usize(ustl::bit_width(remaining)) - 1, usize(MAX_FRAME_ORDER));
            auto const n = usize{1} << order;

            PhysAddr pa{};
            MmuFlags flags{};
            auto const queried = m_aspace.query(va + done * PAGE_SIZE, &pa, &flags);
            DEBUG_ASSERT(Status::Ok == queried, "Rollback expected mapped cpu-local block");
            auto _ = m_aspace.unmap(va + done * PAGE_SIZE, n, UnmapOptions::None, nullptr);
            if (Status::Ok == queried) {
                free_frames(phys_to_frame(pa));
            }
            done += n;
        }
    }
}

/// Maps every unit into `slot` at its `m_unit_offset[unit]`, each backed by
/// frames from its own NUMA node. Rolls back completely on any failure so no
/// frames leak and the slot remains clean for reuse.
auto CpuLocal::Mapper::map_chunk(VirtAddr const slot, Gaf const alloc_flags) -> Status {
    auto const pages = round_up(unit_size(), PAGE_SIZE) / PAGE_SIZE;

    for (auto unit = u32(0); unit < MAX_CPU; ++unit) {
        auto const va = slot + usize(m_unit_offset[unit]);
        auto const nid = node_of_unit(unit);

        // Exactly `pages`, walked with descending power-of-two blocks:
        // rounding up to one order would map past the unit and collide with
        // the next, since unit_size need not be a power of two pages.
        for (auto done = usize(0); done < pages;) {
            auto const remaining = pages - done;
            auto const order =
                std::min(usize(ustl::bit_width(remaining)) - 1, usize(MAX_FRAME_ORDER));
            auto const n = usize{1} << order;

            auto const frame = alloc_frames(alloc_flags, order, nid);
            if (!frame) {
                unmap_chunk(slot, unit, done);
                return Status::OutOfMem;
            }

            auto mapped = usize(0);
            auto const status = m_aspace.map(
                va + done * PAGE_SIZE, frame_to_phys(*frame), n, MAP_FLAGS,
                ArchMapOptions::ErrorIfExisting | ArchMapOptions::UndoOnFailure, &mapped);
            if (Status::Ok != status) {
                free_frames(*frame);
                unmap_chunk(slot, unit, done);
                return status;
            }

            done += n;
        }
    }

    return Status::Ok;
}

/// One contiguous zeroed physmap block per node group, subject to the
/// max-distance guard so dynamic chunks can reproduce the exact same unit
/// offsets inside one virtual chunk slot.
auto CpuLocal::Mapper::build_embedded() -> Status {
    auto const size = unit_size();
    auto have_group = false;
    auto min_base = VirtAddr{0};
    auto max_end = VirtAddr{0};

    for (auto group = u32(0); group < m_num_groups; ++group) {
        auto const nr_units = m_group_num_units[group];
        if (nr_units == 0) {
            continue;
        }

        auto const nid = NodeId(m_g2n[group]);
        auto const group_bytes = size * nr_units;
        auto const order = mm::get_order(round_up(group_bytes, PAGE_SIZE) / PAGE_SIZE);
        if (order > MAX_FRAME_ORDER) {
            free_group_frames(group);
            return Status::OutOfRange;
        }

        // Zeroed, so a unit's dynamic area starts clean.
        auto const frame = alloc_frames(mm::ALLOC_KERNEL | mm::Gaf::Zero, order, nid);
        if (!frame) {
            free_group_frames(group);
            return Status::OutOfMem;
        }

        m_group_frames[group].push_back(**frame);
        auto const virt = frame_to_virt(*frame);
        auto const end = virt + group_bytes;
        if (!have_group) {
            min_base = virt;
            max_end = end;
            have_group = true;
        } else {
            min_base = std::min(min_base, virt);
            max_end = std::max(max_end, end);
        }
    }

    if (!have_group) {
        return Status::InvArgs;
    }

    auto const distance = max_end - min_base;
    if (m_aspace_ready && distance > usize(ARCH_CPU_LOCAL_CHUNK_SLOT)) {
        free_group_frames(m_num_groups);
        return Status::OutOfRange;
    }

    m_base = min_base;
    m_chunk_span = distance;
    for (auto group = u32(0); group < m_num_groups; ++group) {
        if (m_group_num_units[group] == 0) {
            continue;
        }

        auto const addr = frame_to_virt(&m_group_frames[group].front().value());
        auto slot = u32(0);
        for (auto unit = u32(0); unit < MAX_CPU; ++unit) {
            if (m_unit_group[unit] == group) {
                m_unit_offset[unit] = isize(addr + size * slot - m_base);
                ++slot;
            }
        }
    }

    m_slot_mask = 0;
    m_layout = Layout::Embedded;
    log::info("mm: cpu-local chunk 0 embedded in physmap ({} KiB span, {} groups)", distance / 1024,
              m_num_groups);
    return Status::Ok;
}

/// Fallback when the embedded layout exceeds `ARCH_CPU_LOCAL_CHUNK_SLOT` or
/// cannot claim contiguous group blocks: packs all units back-to-back in slot
/// 0 of the reserved virtual window.
auto CpuLocal::Mapper::build_paged() -> Status {
    if (!m_aspace_ready || dense_span() > usize(ARCH_CPU_LOCAL_CHUNK_SLOT)) {
        return Status::OutOfRange;
    }

    for (auto unit = u32(0); unit < MAX_CPU; ++unit) {
        m_unit_offset[unit] = isize(usize(unit) * unit_size());
    }
    m_chunk_span = dense_span();

    auto const slot = slot_at(0);
    if (auto const status = map_chunk(slot, mm::ALLOC_KERNEL | mm::Gaf::Zero);
        Status::Ok != status) {
        return status;
    }

    m_base = slot;
    m_slot_mask = u64{1};
    m_layout = Layout::Paged;
    log::info("mm: cpu-local chunk 0 paged in virtual window ({} KiB span)", m_chunk_span / 1024);
    return Status::Ok;
}

auto CpuLocal::Mapper::init() -> Status {
    build_map_info();
    if (m_num_units == 0) {
        return Status::InvArgs;
    }

    if constexpr (ArchCpuLocal::HAS_RESERVED_WINDOW) {
        m_aspace_ready = (Status::Ok == m_aspace.init());
    }

    if (Status::Ok == build_embedded()) {
        return Status::Ok;
    }

    if constexpr (ArchCpuLocal::HAS_RESERVED_WINDOW) {
        return build_paged();
    }

    return Status::OutOfMem;
}

auto CpuLocal::Mapper::reserve_slot() -> ustl::Option<usize> {
    if (!m_aspace_ready || m_chunk_span > usize(ARCH_CPU_LOCAL_CHUNK_SLOT)) {
        return ustl::NONE;
    }

    for (auto idx = usize(0); idx < NUM_SLOTS; ++idx) {
        auto const bit = u64{1} << idx;
        if ((m_slot_mask & bit) == 0) {
            m_slot_mask |= bit;
            return ustl::some(idx);
        }
    }

    return ustl::NONE;
}

auto CpuLocal::Mapper::release_slot(usize const index) -> void {
    DEBUG_ASSERT(index < NUM_SLOTS, "Invalid cpu-local slot index {}", index);
    auto const bit = u64{1} << index;
    DEBUG_ASSERT((m_slot_mask & bit) != 0, "Releasing an unreserved cpu-local slot {}", index);
    m_slot_mask &= ~bit;
}

auto CpuLocal::Mapper::map_slot(usize const index, Gaf const alloc_flags) -> Status {
    DEBUG_ASSERT(index < NUM_SLOTS, "Invalid cpu-local slot index {}", index);
    return map_chunk(slot_at(index), alloc_flags);
}

/// Runtime cpu local allocator.
///
/// Hands out handles, not pointers. One reservation covers all CPUs at once
/// -- it is the same slice of every unit -- so a single bitmap describes
/// them all and the allocator never needs to know how many CPUs there are.
class CpuLocal::Dyn final {
    using Self = CpuLocal::Dyn;

  public:
    auto init(Mapper &mapper) -> void;

    auto allocate(usize size, usize align) -> VirtAddr;

    auto deallocate(VirtAddr handle, usize size) -> void;

    [[nodiscard]]
    auto owns(VirtAddr handle) const -> bool;

  private:
    struct DynChunk final: ustl::collections::intrusive::ListBaseHook<> {
        /// Handle naming the first byte this chunk manages.
        VirtAddr base{};
        usize size = 0;

        /// One bit per `DYN_CELL_SIZE` bytes; set means taken.
        ustl::views::Span<usize> bitmap{};

        usize num_cells = 0;
        usize num_cells_used = 0;
    };

    /// Allocates metadata and maps a previously reserved virtual slot outside
    /// `m_lock`. Returns nullptr on failure after rolling back all allocations.
    auto prepare_chunk(usize slot_idx) -> DynChunk *;

    TA_REQUIRES(m_lock)
    auto allocate_locked(usize cells, usize align_bytes) -> VirtAddr;

    static auto test(DynChunk const &chunk, usize cell) -> bool {
        return (chunk.bitmap[cell / WORD_BITS] & (usize(1) << (cell % WORD_BITS))) != 0;
    }

    static auto set(DynChunk &chunk, usize cell, bool value) -> void {
        auto const mask = usize(1) << (cell % WORD_BITS);
        if (value) {
            chunk.bitmap[cell / WORD_BITS] |= mask;
        } else {
            chunk.bitmap[cell / WORD_BITS] &= ~mask;
        }
    }

    /// One chunk's handle range, published for lock-free reads.
    struct Extent {
        VirtAddr base;
        usize size;
    };

    /// Chunk 0 plus every slot the window can hold.
    constexpr static usize MAX_EXTENTS = Mapper::NUM_SLOTS + 1;

    /// Publishes `chunk`'s range so owns() can see it.
    ///
    /// Called with m_lock held, which is what lets the unlocked acquire load in
    /// owns() pair with this store: there is exactly one writer.
    TA_REQUIRES(m_lock)
    auto publish_locked(DynChunk const &chunk) -> void {
        auto const index = m_num_extents.load(std::memory_order_relaxed);
        DEBUG_ASSERT(index < MAX_EXTENTS, "More cpu local chunks than the window can hold");

        m_extents[index] = Extent{chunk.base, chunk.size};

        // Release, and stored after the entry: a reader that sees this count
        // must also see the entry it counts.
        m_num_extents.store(index + 1, std::memory_order_release);
    }

    mutable lockdep::Lock<sync::SpinLock> m_lock{lockdep::lock_class<struct CpuLocalDynLock>()};
    Mapper *m_mapper = nullptr;
    ustl::collections::intrusive::List<DynChunk> m_dynchunks TA_GUARDED(m_lock);
    DynChunk m_first_chunk;
    std::array<usize, DYN_WORDS> m_first_bitmap{};

    /// Read without m_lock; written only under m_lock in publish_locked().
    std::array<Extent, MAX_EXTENTS> m_extents{};
    std::atomic<usize> m_num_extents{0};
};

auto CpuLocal::Dyn::init(Mapper &mapper) -> void {
    Guard<sync::SpinLock, IrqSave> guard{m_lock};
    m_mapper = &mapper;

    for (auto &word: m_first_bitmap) {
        word = 0;
    }

    // Chunk 0 is the one whose unit carries the static copy, so its dynamic
    // part is what is left over -- exactly DYN_FIRST_CHUNK_SIZE, since
    // static_span() is already a multiple of UNIT_ALIGN.
    m_first_chunk.base = canonical_base() + Mapper::dyn_offset();
    m_first_chunk.size = ArchCpuLocal::DYN_FIRST_CHUNK_SIZE;
    m_first_chunk.bitmap = ustl::views::make_span(m_first_bitmap.data(), DYN_WORDS);
    m_first_chunk.num_cells = DYN_CELLS;
    m_first_chunk.num_cells_used = 0;

    m_dynchunks.push_back(m_first_chunk);
    publish_locked(m_first_chunk);
}

/// Allocates the metadata page first, then maps the reserved virtual slot.
///
/// Later chunks carry no static copy, so the whole unit is dynamic. The chunk
/// header and its bitmap share one buddy page rather than coming from the
/// slab: CpuLocal must not depend on an allocator it is a prerequisite of.
/// Runs completely outside `m_lock` so PMM allocation, page-table mapping, and
/// rollback TLB shootdowns never execute with IRQs disabled under Dyn's lock.
auto CpuLocal::Dyn::prepare_chunk(usize const slot_idx) -> DynChunk * {
    auto const frame = alloc_frames(ALLOC_GROW);
    if (!frame) {
        return nullptr;
    }

    if (Status::Ok != m_mapper->map_slot(slot_idx, ALLOC_GROW)) {
        free_frames(*frame);
        return nullptr;
    }

    auto *page = reinterpret_cast<u8 *>(frame_to_virt(*frame));
    auto const header = round_up(sizeof(DynChunk), alignof(usize));
    auto const words = (PAGE_SIZE - header) / sizeof(usize);

    auto *chunk = new (static_cast<void *>(page)) DynChunk();
    auto *bits = reinterpret_cast<usize *>(page + header);

    chunk->base = m_mapper->handle_of_address(m_mapper->slot_at(slot_idx));
    chunk->size = Mapper::unit_size();
    chunk->num_cells = chunk->size / DYN_CELL_SIZE;
    chunk->num_cells_used = 0;

    // A unit whose bitmap would not fit in the page it shares is a
    // misconfiguration, not a runtime condition.
    DEBUG_ASSERT(chunk->num_cells <= words * WORD_BITS, "Unit size outruns its bitmap");
    chunk->bitmap = ustl::views::make_span(bits, words);
    return chunk;
}

/// Deliberately lock-free.
///
/// This answers resolve()'s debug assert, which sits under every per-CPU
/// access. No lock is needed because a chunk is only ever appended and an
/// entry's base and size never change once published. Reading the count with
/// acquire guarantees every entry below it is finished and immutable.
auto CpuLocal::Dyn::owns(VirtAddr handle) const -> bool {
    auto const num_extents = m_num_extents.load(std::memory_order_acquire);
    for (auto i = usize(0); i < num_extents; ++i) {
        auto const &extent = m_extents[i];
        if (handle >= extent.base && handle < extent.base + extent.size) {
            return true;
        }
    }
    return false;
}

auto CpuLocal::Dyn::allocate_locked(usize cells, usize align_bytes) -> VirtAddr {
    auto const step = align_bytes / DYN_CELL_SIZE;

    for (auto &chunk: m_dynchunks) {
        if (cells > chunk.num_cells - chunk.num_cells_used) {
            continue;
        }

        // Alignment is a property of the address, not of the cell index, so
        // anchor the scan on the first cell whose address qualifies and step
        // in whole multiples of the alignment from there.
        auto const first = (round_up(chunk.base, align_bytes) - chunk.base) / DYN_CELL_SIZE;

        for (auto start = first; start + cells <= chunk.num_cells; start += step) {
            auto taken = false;
            for (auto i = usize(0); i < cells; ++i) {
                if (test(chunk, start + i)) {
                    taken = true;
                    // Resume past the blocking cell, keeping the alignment
                    // residue established by `first`.
                    start = first + round_up(start + i + 1 - first, step) - step;
                    break;
                }
            }
            if (taken) {
                continue;
            }

            for (auto i = usize(0); i < cells; ++i) {
                set(chunk, start + i, true);
            }
            chunk.num_cells_used += cells;
            return chunk.base + start * DYN_CELL_SIZE;
        }
    }

    return NOWHERE;
}

auto CpuLocal::Dyn::allocate(usize size, usize align) -> VirtAddr {
    if (size == 0 || size > ~usize{0} - (DYN_CELL_SIZE - 1)) {
        return NOWHERE;
    }

    auto const cells = round_up(size, DYN_CELL_SIZE) / DYN_CELL_SIZE;
    auto const align_bytes = std::max(align, DYN_CELL_SIZE);
    if ((align_bytes & (align_bytes - 1)) != 0 || align_bytes > ArchCpuLocal::UNIT_ALIGN) {
        DEBUG_ASSERT(false, "Invalid alignment {} for cpu local allocation", align_bytes);
        return NOWHERE;
    }

    for (;;) {
        usize slot_idx = 0;
        {
            Guard<sync::SpinLock, IrqSave> guard{m_lock};
            if (auto const found = allocate_locked(cells, align_bytes); found != NOWHERE) {
                return found;
            }
            if (cells > Mapper::unit_size() / DYN_CELL_SIZE) {
                return NOWHERE;
            }
            auto const reserved = m_mapper->reserve_slot();
            if (!reserved) {
                return NOWHERE;
            }
            slot_idx = *reserved;
        }

        auto *const chunk = prepare_chunk(slot_idx);
        if (chunk == nullptr) {
            Guard<sync::SpinLock, IrqSave> guard{m_lock};
            m_mapper->release_slot(slot_idx);
            return allocate_locked(cells, align_bytes);
        }

        Guard<sync::SpinLock, IrqSave> guard{m_lock};
        m_dynchunks.push_back(*chunk);
        publish_locked(*chunk);
        if (auto const found = allocate_locked(cells, align_bytes); found != NOWHERE) {
            return found;
        }
    }
}

auto CpuLocal::Dyn::deallocate(VirtAddr handle, usize size) -> void {
    if (handle == NOWHERE || size == 0) {
        return;
    }

    auto const cells = round_up(size, DYN_CELL_SIZE) / DYN_CELL_SIZE;

    Guard<sync::SpinLock, IrqSave> guard{m_lock};

    for (auto &chunk: m_dynchunks) {
        if (handle < chunk.base || handle >= chunk.base + chunk.size) {
            continue;
        }

        auto const start = (handle - chunk.base) / DYN_CELL_SIZE;
        DEBUG_ASSERT(start + cells <= chunk.num_cells, "Freeing past the end of a chunk");
        for (auto i = usize(0); i < cells; ++i) {
            DEBUG_ASSERT(test(chunk, start + i), "Double free of cpu local storage");
            set(chunk, start + i, false);
        }
        chunk.num_cells_used -= cells;
        return;
    }

    DEBUG_ASSERT(false, "Freeing an address that is not cpu local storage");
}

decltype(CpuLocal::ONLINE_UNITS) CpuLocal::ONLINE_UNITS{};
decltype(CpuLocal::CPU_OFFSETS) CpuLocal::CPU_OFFSETS;

/// Zero rather than INVALID_CPU_NUM: the template is what CPU 0 reads until
/// init_early() moves it onto a real unit, and the boot CPU is CPU 0.
CPU_LOCAL
decltype(CpuLocal::CURRENT_CPUNUM) CpuLocal::CURRENT_CPUNUM = 0;

CPU_LOCAL
decltype(CpuLocal::CURRENT_CPU_OFFSET) CpuLocal::CURRENT_CPU_OFFSET = 0;

/// Static, because the slab cannot be used to build what the slab depends on.
namespace {
    CpuLocal::Mapper MAPPER_STORAGE;
    CpuLocal::Dyn DYN_STORAGE;
} // namespace

CpuLocal::Mapper *CpuLocal::MAPPER;
CpuLocal::Dyn *CpuLocal::DYN;

auto CpuLocal::mark_unit_online(CpuNum const cpu) -> void {
    DEBUG_ASSERT(cpu < MAX_CPU, "Invalid CPU Number");
    auto expected = ONLINE_UNITS.load(std::memory_order_relaxed);
    for (;;) {
        auto desired = expected;
        desired.set(cpu);
        if (ONLINE_UNITS.compare_exchange_weak(expected, desired, std::memory_order_acq_rel,
                                               std::memory_order_relaxed)) {
            return;
        }
    }
}

/// Order matters: the base register has to be live before any `read`/`write`
/// can reach the unit, so it is installed first and the bookkeeping written
/// through it afterwards. Writing first would land in the template, which is
/// exactly what must not be written.
auto CpuLocal::attach_to_unit(CpuNum cpunum, isize offset) -> void {
    // %gs holds `base(cpu) - origin()`, so every %gs displacement -- in C++
    // and in assembly -- is the object's own address, and the segment base
    // supplies the rest.
    ArchCpuLocal::install(offset);
    Self::write(CURRENT_CPU_OFFSET, offset);
    Self::write(CURRENT_CPUNUM, cpunum);
}

/// Gets the boot CPU onto storage of its own, as early as possible.
///
/// It cannot run on the linker template. That is a read-only image of the
/// defaults, and it lives in the `.init` area that reclaim_init_area() hands
/// back to the allocator -- it is a source to copy from, never storage. So a
/// provisional unit is taken from the boot allocator here, seeded, and moved
/// onto immediately.
///
/// Only CPU 0; no other CPU is even enumerated yet.
auto CpuLocal::init_early() -> void {
    MAPPER = &MAPPER_STORAGE;
    ASSERT(Status::Ok == MAPPER->init_early(), "Failed to claim the boot cpu local unit");

    for (auto &offset: CPU_OFFSETS) {
        offset = 0;
    }

    // The boot CPU is CPU 0 by construction, so there is nothing to look up
    // -- which also avoids asking Cpu::id(), whose answer lives in the very
    // storage being set up here.
    auto const boot = CpuNum(0);
    auto const replica = MAPPER->replica();
    auto const offset = isize(replica - canonical_base());

    std::copy_n(INITIAL_CPU_LOCAL_START, initial_area_size(), reinterpret_cast<char *>(replica));

    CPU_OFFSETS[boot] = offset;
    attach_to_unit(boot, offset);
    ONLINE_UNITS.store(CpuMask::of(boot), std::memory_order_release);

    // The first dynamic chunk lives in the tail of this unit. It is recorded
    // as a handle, so it survives the migration in init() untouched -- the
    // same handle simply resolves against a different unit base.
    DYN = &DYN_STORAGE;
    DYN->init(*MAPPER);
}

/// Builds the real per-CPU areas, once the PMM exists.
///
/// This has to run *before* the slab is initialised, and must not allocate
/// through it, because the slab is one of its users: MemCache::init() ->
/// CpuCache::on_mem_cache_init() -> CpuLocal::allocate<CpuCache>(). Taking
/// even one kmalloc() here would close the loop.
auto CpuLocal::init() -> void {
    DEBUG_ASSERT(MAPPER && MAPPER->replica() != VirtAddr{}, "CpuLocal::init_early() has not run");

    ASSERT(Status::Ok == MAPPER->init(), "Failed to lay out cpu local units");

    auto const replica = MAPPER->replica();
    auto const nr_units = MAPPER->num_units();

    for (auto unit = u32(0); unit < nr_units; ++unit) {
        auto const cpu = MAPPER->unit_to_cpu(unit);
        auto const offset = MAPPER->offset_of_unit(unit);
        auto *base = reinterpret_cast<u8 *>(MAPPER->unit_base(unit));

        if (cpu == 0) {
            // CPU 0 has been running on the provisional unit since
            // init_early(); carry what it accumulated across, dynamic tail
            // included, rather than resetting it to the defaults.
            std::copy_n(reinterpret_cast<u8 const *>(replica), Mapper::unit_size(), base);
        } else {
            // Everyone else starts from the template. Copying CPU 0's unit
            // here instead would hand every CPU CPU 0's cached PmNode and
            // apic_id.
            std::copy_n(INITIAL_CPU_LOCAL_START, initial_area_size(),
                        reinterpret_cast<char *>(base));
        }

        CPU_OFFSETS[cpu] = offset;
    }

    // Only now that every offset is published can access() reach a unit from
    // the outside; fix each one's own bookkeeping so it is self-describing
    // before its CPU attaches.
    for (auto unit = u32(0); unit < nr_units; ++unit) {
        auto const cpu = MAPPER->unit_to_cpu(unit);
        Self::access(CURRENT_CPU_OFFSET, cpu) = CPU_OFFSETS[cpu];
        Self::access(CURRENT_CPUNUM, cpu) = cpu;
    }

    // Move CPU 0 onto its real unit and give the provisional one to the buddy.
    attach_to_unit(0, CPU_OFFSETS[0]);
    auto const replica_pfn = frame_to_pfn(virt_to_frame(replica));
    adopt_frames(replica_pfn, replica_pfn + Mapper::replica_span() / PAGE_SIZE);

    mark_unit_online(0);
}

auto CpuLocal::init_percpu(CpuNum cpu) -> void {
    DEBUG_ASSERT(cpu < MAX_CPU, "Invalid CPU Number");
    DEBUG_ASSERT(DYN, "Bringing up a CPU before CpuLocal::init()");

    attach_to_unit(cpu, CPU_OFFSETS[cpu]);
    mark_unit_online(cpu);
}

auto CpuLocal::origin() -> VirtAddr {
    return canonical_base();
}

auto CpuLocal::base(CpuNum cpu) -> VirtAddr {
    DEBUG_ASSERT(cpu < MAX_CPU, "Invalid CPU Number");
    return canonical_base() + usize(CPU_OFFSETS[cpu]);
}

/// The contract `resolve()` rests on: a handle names either a byte of the
/// static block or a byte of some live dynamic chunk, and nothing else.
auto CpuLocal::holds(VirtAddr handle) -> bool {
    if (is_in_initial_area(handle)) {
        return true;
    }
    return DYN && DYN->owns(handle);
}

auto CpuLocal::allocate_raw(usize size, usize align) -> VirtAddr {
    if (!DYN) {
        return NOWHERE;
    }
    return DYN->allocate(size, align);
}

auto CpuLocal::free_raw(VirtAddr handle, usize size) -> void {
    if (!DYN) {
        return;
    }
    return DYN->deallocate(handle, size);
}

namespace {
    /// Current<T>::get() answers a value for a pointer and a reference for an
    /// object, however small the object is. Asked of IS_VALUE rather than of
    /// get()'s type, which would instantiate get() and with it a CPU_LOCAL
    /// instance of each type, in every CPU's unit.
    struct SmallObject {
        u32 field;
    };
    static_assert(CpuLocal::Current<SmallObject *>::IS_VALUE);
    static_assert(!CpuLocal::Current<SmallObject>::IS_VALUE);
} // namespace

} // namespace ours::mm
