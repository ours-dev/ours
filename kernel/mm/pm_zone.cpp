#include <ours/assert.hpp>
#include <ours/cpu_hotplug_hook.hpp>
#include <ours/init.hpp>
#include <ours/lockdep.hpp>
#include <ours/mm/cpu_local.hpp>
#include <ours/mm/early_mem.hpp>
#include <ours/mm/memmap.hpp>
#include <ours/mm/pm_node.hpp>
#include <ours/mm/pm_zone.hpp>
#include <ours/panic.hpp>

#include <algorithm>
#include <array>
#include <utility>

#include <logz4/log.hpp>
#include <ustl/bit.hpp>
namespace ours::mm {
namespace {
    /// The zone lock is taken with interrupts off, on the allocation and the
    /// free path alike.
    ///
    /// It used to be `Guard guard{m_lock}`, and a Guard with no option saves no
    /// state: it neither disables interrupts nor holds off preemption
    /// (lockdep::Guard builds one saver per option, and there were none). So a
    /// thread could be preempted holding a zone lock, and the next thread on
    /// that CPU to free a frame in the zone found the lock "held by this CPU":
    /// the debug build asserted (SpinLock::acquire(), !is_held()), a release
    /// build would have spun until it was itself preempted. It surfaced once
    /// dead processes started giving their memory back from a DPC thread,
    /// which frees in bursts.
    ///
    /// IrqSave rather than PreemptDisable: the PMM is used before there are
    /// threads to hold preemption off for, and a frame freed from an interrupt
    /// must not meet the lock held underneath it either.
    using ZoneGuard = Guard<sync::SpinLock, IrqSave>;

    /// The gap between two of a zone's watermarks, as a fraction of the zone:
    /// WATERMARK_SCALE out of WATERMARK_SCALE_UNIT, so 0.1% by default.
    ///
    /// It is what decides how much room a reclaimer has to work in -- it is
    /// woken when the zone drops below High and has this much to go before
    /// allocations start being turned away at Low.
    constexpr auto WATERMARK_SCALE = usize(10);
    constexpr auto WATERMARK_SCALE_UNIT = usize(10000);

    /// floor(sqrt(value)), one bit of the answer at a time, highest first.
    ///
    /// Here because the machine-wide reserve grows with the square root of
    /// memory rather than in proportion to it. A fixed fraction that is right
    /// on a small machine holds back gigabytes on a large one, and how much
    /// has to stay free for the kernel to make progress simply does not grow
    /// linearly with how much there is.
    auto isqrt(usize value) -> usize {
        if (value <= 1) {
            return value;
        }

        // The highest even bit position at or below the top set bit: the
        // answer's top bit cannot sit higher than half of that.
        auto bit = usize{1} << ((ustl::bit_width(value) - 1) & ~usize{1});
        auto result = usize{0};
        while (bit != 0) {
            auto const probe = result + bit;
            result >>= 1;
            if (value >= probe) {
                value -= probe;
                result += bit;
            }
            bit >>= 2;
        }
        return result;
    }

    /// How many frames the whole machine holds back from allocation, which the
    /// zones then divide between them as their Min watermarks.
    ///
    /// Four times the square root of the memory in KiB, clamped at both ends,
    /// converted back into frames. The clamps are what make the curve usable
    /// rather than merely monotonic: without the lower one a small machine
    /// reserves so little that the kernel cannot allocate its way out of
    /// trouble, and without the upper one a very large machine reserves
    /// hundreds of megabytes it will never need at once.
    auto machine_reserve_frames(usize const managed_total) -> usize {
        constexpr auto KIB_PER_FRAME = usize(PAGE_SIZE / 1024);
        constexpr auto MIN_RESERVE_KIB = usize(128);
        constexpr auto MAX_RESERVE_KIB = usize(256 * 1024);

        auto const managed_kib = managed_total * KIB_PER_FRAME;
        auto const reserve_kib =
            std::clamp(isqrt(managed_kib * 16), MIN_RESERVE_KIB, MAX_RESERVE_KIB);
        return reserve_kib / KIB_PER_FRAME;
    }
} // namespace

PmZone::PmZone(NodeId nid, ZoneType type, Pfn start_pfn, Pfn end_pfn, usize present_frames)
    // Initializer order follows the member declaration order in pm-zone.hpp.
    : m_canary(this)
    , m_name(to_string(type))
    , m_nid(nid)
    , m_flags(Flags::Initialized)
    , m_type(type)
    , m_start_pfn(start_pfn)
    , m_present_frames(present_frames)
    // Zero because the buddy owns nothing yet: the handoff releases this
    // zone's frames into it afterwards, each release counting itself in.
    , m_free_frames(0)
    , m_spanned_frames(end_pfn - start_pfn)
    // Both were left out of this list although the comment above says it
    // follows the declaration order. std::atomic and std::array value-
    // initialise themselves, so the values were right by accident; being
    // explicit is what the rest of the list does.
    , m_reserved_frames(0)
    , m_watermarks()
    , m_scaled_frames(0)
    , m_lowmem_reserve()
    , m_frame_cache()
    , m_pcpu_ready(false)
    // Set up here, once, for every zone -- one the handoff frees nothing into
    // included. No CPU can see the zone yet: create_all() puts it in the
    // table only after this returns. So it needs no lock, and the
    // paths that use the set never have to ask whether it is ready -- which,
    // asked outside the zone lock on every allocation, was a race between two
    // CPUs meeting a fresh zone at once.
    //
    // The span is all it takes. It used to take the descriptor of the zone's
    // first pfn too, and find every other descriptor by offset from that one,
    // which reads the zone's descriptors as one array; the sparse memmap
    // allocates them a section at a time, apart.
    , m_buddy(start_pfn, end_pfn) {}

PmZone::~PmZone() {}

namespace {
    struct ZoneBound {
        Pfn lower = 0;
        Pfn upper = 0;
    };

    /// PFN bounds for each zone type, installed once by PmZone::create_all().
    std::array<ZoneBound, NR_ZONES_PER_NODE> ZONE_BOUNDS{};
} // namespace

INIT_CODE
auto PmZone::create_all(ustl::views::Span<Pfn> const max_zone_pfn, NodeMask const &nodes) -> void {
    ASSERT(max_zone_pfn.size() == NR_ZONES_PER_NODE,
           "{} zone bounds for {} zone types: one is needed for each, by type", max_zone_pfn.size(),
           NR_ZONES_PER_NODE);

    // The types end to end from the lowest usable PFN, each up to its bound. A
    // type whose bound is 0, or below where the types before it end, comes out
    // empty there.
    auto start_pfn = phys_to_pfn(EarlyMem::min_address());
    for (usize i = 0; i < NR_ZONES_PER_NODE; ++i) {
        auto const end_pfn = std::max(max_zone_pfn[i], start_pfn);
        ZONE_BOUNDS[i] = ZoneBound{.lower = start_pfn, .upper = end_pfn};
        start_pfn = end_pfn;
    }

    nodes.for_each([](NodeId const nid) {
        auto const [node_start_pfn, node_end_pfn] = EarlyMem::get_pfn_range_node(nid);
        for (usize i = 0; i < NR_ZONES_PER_NODE; ++i) {
            auto const ztype = ZoneType(i);
            auto const zone_start_pfn =
                std::clamp(node_start_pfn, ZONE_BOUNDS[i].lower, ZONE_BOUNDS[i].upper);
            auto const zone_end_pfn =
                std::clamp(node_end_pfn, ZONE_BOUNDS[i].lower, ZONE_BOUNDS[i].upper);
            if (zone_end_pfn <= zone_start_pfn) {
                continue;
            }

            // A span that is all holes is no zone: its cell stays null, as for
            // a type the node has no memory of, which every reader of the
            // table already allows for.
            auto const num_present_frames =
                EarlyMem::count_present_frames(zone_start_pfn, zone_end_pfn, nid);
            if (num_present_frames == 0) {
                continue;
            }
            ASSERT(num_present_frames > 0);

            // From the node's own memory: the boot allocator searches only the
            // node it is given.
            auto *const zone = EarlyMem::allocate<PmZone>(1, nid, bootmem::MemoryType::KernelData);
            if (!zone) {
                panic("No enough memory to place node[{}].zone[{}]", nid, to_string(ztype));
            }

            new (zone) PmZone(nid, ztype, zone_start_pfn, zone_end_pfn, num_present_frames);
            TABLE[nid][i] = zone;
        }
    });
}

auto PmZone::zone_type_for_pfn(Pfn const pfn) -> ZoneType {
    auto fallback = ZoneType::Dma;
    for (usize i = 0; i < NR_ZONES_PER_NODE; ++i) {
        auto const &bound = ZONE_BOUNDS[i];
        if (bound.lower >= bound.upper) {
            continue;
        }
        fallback = ZoneType(i);
        if (pfn < bound.upper) {
            return fallback;
        }
    }
    return fallback;
}

auto PmZone::setup_all_watermarks() -> void {
    // Every zone's managed total, summed, is the denominator each zone's share
    // is taken out of.
    usize managed_total = 0;
    PmZone::for_each([&managed_total](PmZone &zone) { managed_total += zone.managed_frames(); });

    if (managed_total == 0) {
        // The division in setup_watermarks() would be by zero. PmNode::bootstrap()
        // already refuses a machine whose nodes own no usable memory, so this
        // is the second belt rather than the first.
        return;
    }

    auto const reserve_frames = machine_reserve_frames(managed_total);
    PmZone::for_each([reserve_frames, managed_total](PmZone &zone) {
        zone.setup_watermarks(reserve_frames, managed_total);
    });
    // After every zone's watermarks, though it reads only managed counts:
    // those are final once the reservations are counted, which is what this
    // function already waits for.
    PmZone::for_each([](PmZone &zone) { zone.setup_lowmem_reserve(); });
}

auto PmZone::setup_watermarks(usize const reserve_frames, usize const managed_total) -> void {
    DEBUG_ASSERT(managed_total != 0, "no zone manages a single frame");

    auto const managed = managed_frames();
    m_scaled_frames = managed;

    // This zone's share of the reserve, in proportion to the memory it
    // manages: a zone holding a tenth of the machine's frames holds back a
    // tenth of the reserve. Proportional rather than equal, so that the floor
    // costs every zone the same fraction of itself instead of costing a small
    // zone most of what it has -- a 16 MiB Dma zone and a 500 MiB Normal zone
    // cannot afford the same number of frames.
    auto const min = reserve_frames * managed / managed_total;

    // A quarter of this zone's floor, or WATERMARK_SCALE of the zone, whichever
    // is larger. The floor grows with the square root of memory, so on a large
    // machine a quarter of it is too narrow a band to reclaim in: by the time
    // a reclaimer woken at High had run, allocations would already be hitting
    // Low. The fraction of the zone is what keeps the band usable there.
    auto const delta = std::max(min >> 2, managed * WATERMARK_SCALE / WATERMARK_SCALE_UNIT);

    m_watermarks = Watermarks{.min = min, .low = min + delta, .high = min + delta + delta};

    // One line, and a short one on purpose. logz4 hands std::vformat_to a
    // bounded output iterator, and libc++ gives up on its own 256-byte buffer
    // for a body longer than that and retargets to an allocating one -- which
    // reaches the plain operator new the kernel defines as a panic. A log line
    // is therefore a fixed-size resource, and the limit is silent until it
    // panics naming operator new.
    log::info("Zone[{}]: managed {} frames, watermarks {}/{}/{}", m_name, managed, min, min + delta,
              min + delta + delta);
}

auto PmZone::setup_lowmem_reserve() -> void {
    // The node's managed frames by type: the input mm::lowmem_reserve() wants.
    std::array<usize, NR_ZONES_PER_NODE> managed{};
    auto const row = PmZone::row(m_nid);
    for (usize type = 0; type < NR_ZONES_PER_NODE; ++type) {
        if (auto const *const zone = row[type]) {
            managed[type] = zone->scaled_frames();
        }
    }

    auto const own = std::to_underlying(m_type);
    for (usize highest = 0; highest < NR_ZONES_PER_NODE; ++highest) {
        m_lowmem_reserve[highest] =
            mm::lowmem_reserve(managed.data(), managed.size(), own, highest, LOWMEM_RESERVE_RATIO);
    }

    // One short line, for the reason setup_watermarks() gives: the reserve
    // against a request that allows every zone up to Normal, the one every
    // allocation makes today.
    log::info("Zone[{}]: keeps {} frames from requests that allow Normal", m_name,
              m_lowmem_reserve[std::to_underlying(ZoneType::Normal)]);
}

auto PmZone::init_pcpu_cache() -> Status {
    auto cache = CpuLocal::allocate<PcpuCache>(1, alignof(PcpuCache));
    if (!cache) {
        return Status::OutOfMem;
    }
    cache.for_each([](CpuNum, PcpuCache &slot) { new (&slot) PcpuCache(); });
    m_frame_cache = ustl::move(cache);
    m_pcpu_ready.store(true, std::memory_order_release);
    return Status::Ok;
}

INIT_CODE
auto PmZone::init_all_pcpu_caches() -> Status {
    auto status = Status::Ok;
    PmZone::for_each([&status](PmZone &zone) {
        if (status != Status::Ok) {
            return;
        }
        status = zone.init_pcpu_cache();
    });
    return status;
}

auto PmZone::drain_pcpu_locked(PcpuCache &pcpu) -> usize {
    usize drained_frames = 0;
    for (usize order = 0; order < NUM_PCPU_ORDERS; ++order) {
        auto const block_frames = usize{1} << order;
        while (auto frame = pcpu.pop_back(order)) {
            auto *const ptr = &frame.value();
            auto const pfn = frame_to_pfn(ptr);
            m_buddy.release(ptr, pfn, order);
            drained_frames += block_frames;
        }
    }
    return drained_frames;
}

auto PmZone::drain_local_pcpu() -> bool {
    if (!m_pcpu_ready.load(std::memory_order_acquire)) {
        return false;
    }

    CpuLocal::Pinned<PcpuCache, IrqSave> pcpu{m_frame_cache};
    if (pcpu->cached_frames() == 0) {
        return false;
    }

    auto const [before, drained] = [&] -> std::pair<usize, usize> {
        ZoneGuard guard{m_lock};
        auto const frames = drain_pcpu_locked(*pcpu);
        if (frames == 0) {
            return {0, 0};
        }
        return {m_free_frames.fetch_add(frames), frames};
    }();
    if (drained == 0) {
        return false;
    }

    auto const floor = normal_low_floor();
    return !mm::admits(before, 0, floor) && mm::admits(before + drained, 0, floor);
}

auto PmZone::drain_local_all_zones() -> void {
    PmZone::for_each([](PmZone &zone) { auto _ = zone.drain_local_pcpu(); });
}

auto PmZone::alloc_frames(usize order) -> ustl::Option<PmFrame &> {
    // Low-order fast path: serve from this CPU's LIFO cache under local IRQ
    // disable without touching m_lock or shared counters.
    if (order <= MAX_PCPU_CACHE_ORDER && m_pcpu_ready.load(std::memory_order_acquire)) {
        CpuLocal::Pinned<PcpuCache, IrqSave> pcpu{m_frame_cache};
        if (auto taken = pcpu->pop_front(order)) {
            return taken;
        }

        auto const block_frames = usize{1} << order;
        auto const batch = pcpu_batch_blocks(order);
        auto const floor = normal_low_floor();

        ZoneGuard guard{m_lock};
        auto taken = m_buddy.allocate(order);
        if (!taken && pcpu->cached_frames() != 0) {
            if (auto const drained = drain_pcpu_locked(*pcpu); drained != 0) {
                m_free_frames.fetch_add(drained);
            }
            taken = m_buddy.allocate(order);
        }
        if (!taken) {
            return ustl::NONE;
        }

        usize total_taken = block_frames;
        // Refill up to batch - 1 extra blocks into the local cache only while
        // the zone remains comfortably above normal_low_floor().
        auto free_now = m_free_frames.load(std::memory_order_relaxed);
        for (usize i = 1; i < batch; ++i) {
            if (free_now <= floor + total_taken + block_frames) {
                break;
            }
            auto extra = m_buddy.allocate(order);
            if (!extra) {
                break;
            }
            pcpu->push_front(order, extra.value());
            total_taken += block_frames;
        }
        m_free_frames.fetch_sub(total_taken);
        return taken;
    }

    // Higher-order or pre-CpuLocal path: allocate directly from buddy; on
    // failure, drain this CPU's local cache so cached lower-order blocks can
    // coalesce, then retry once.
    {
        ZoneGuard guard{m_lock};
        auto const taken = m_buddy.allocate(order);
        if (taken) {
            m_free_frames.fetch_sub(usize{1} << order);
            return taken;
        }
    }

    if (m_pcpu_ready.load(std::memory_order_acquire) && drain_local_pcpu()) {
        // Fall through to retry regardless of whether Low floor was crossed.
    }
    if (m_pcpu_ready.load(std::memory_order_acquire)) {
        ZoneGuard guard{m_lock};
        auto const taken = m_buddy.allocate(order);
        if (taken) {
            m_free_frames.fetch_sub(usize{1} << order);
            return taken;
        }
    }
    return ustl::NONE;
}

auto PmZone::num_pcpu_cached_frames() -> usize {
    if (!m_pcpu_ready.load(std::memory_order_acquire)) {
        return 0;
    }
    usize total = 0;
    m_frame_cache.for_each(
        [&total](CpuNum, PcpuCache const &slot) { total += slot.cached_frames(); });
    return total;
}

auto PmZone::count_free_frames() -> usize {
    // Drain the calling CPU's local cache first so quiet-machine checks see
    // coalesced buddy counts, then add any frames cached on remote CPUs so the
    // total stays globally exact without an IPI.
    auto _ = drain_local_pcpu();
    usize total = 0;
    {
        ZoneGuard guard{m_lock};
        for (usize order = 0; order < FrameBuddy::NUM_ORDERS; ++order) {
            total += m_buddy.free_count(order) << order;
        }
    }
    total += num_pcpu_cached_frames();
    return total;
}

auto PmZone::FreeBlockProfile::with_block(usize const order) const -> FreeBlockProfile {
    DEBUG_ASSERT(order < FrameBuddy::NUM_ORDERS, "no block has order {}", order);
    auto profile = *this;
    profile.m_blocks[order] += 1;
    profile.m_frames += usize{1} << order;
    return profile;
}

auto PmZone::free_block_profile() -> FreeBlockProfile {
    auto _ = drain_local_pcpu();
    FreeBlockProfile profile;
    ZoneGuard guard{m_lock};
    for (FrameBuddy::Order order = 0; order < FrameBuddy::NUM_ORDERS; ++order) {
        profile.m_blocks[order] = m_buddy.free_count(order);
    }
    // Moved under the zone lock, by the buddy's transfers, so it is of the
    // same moment as the lists.
    profile.m_frames = num_free_frames();
    return profile;
}

auto PmZone::contains(usize order) -> bool {
    if (order <= MAX_PCPU_CACHE_ORDER && m_pcpu_ready.load(std::memory_order_acquire)) {
        CpuLocal::Pinned<PcpuCache, IrqSave> pcpu{m_frame_cache};
        if (pcpu->count(order) > 0) {
            return true;
        }
    }
    ZoneGuard guard{m_lock};
    // Some free block of at least |order|, which is at most one emptiness
    // test per order above it.
    for (auto o = order; o < FrameBuddy::NUM_ORDERS; ++o) {
        if (!m_buddy.empty(o)) {
            return true;
        }
    }
    return false;
}

auto PmZone::free_frames(PmFrame &frame) -> bool {
    auto const order = frame.order();
    auto const count = usize{1} << order;
    auto const floor = normal_low_floor();

    // Cache low-order frees on this CPU only while the zone is above
    // normal_low_floor(). When at or below the floor, return straight to buddy
    // so every single freed frame advances m_free_frames and wakes waiters.
    if (order <= MAX_PCPU_CACHE_ORDER && m_pcpu_ready.load(std::memory_order_acquire) &&
        m_free_frames.load(std::memory_order_relaxed) > floor) {
        if (frame.role() != page::Role::None) {
            frame.clear_role();
        }
        CpuLocal::Pinned<PcpuCache, IrqSave> pcpu{m_frame_cache};
        pcpu->push_front(order, frame);
        if (pcpu->count(order) <= pcpu_high_blocks(order)) {
            return false;
        }

        // Excess above high watermark: drain one batch of coldest blocks from
        // the tail back to the buddy under a single zone lock hold.
        auto const batch = pcpu_batch_blocks(order);
        auto const [before, drained] = [&] -> std::pair<usize, usize> {
            ZoneGuard guard{m_lock};
            usize freed_frames = 0;
            for (usize i = 0; i < batch; ++i) {
                auto popped = pcpu->pop_back(order);
                if (!popped) {
                    break;
                }
                auto *const ptr = &popped.value();
                auto const pfn = frame_to_pfn(ptr);
                m_buddy.release(ptr, pfn, order);
                freed_frames += count;
            }
            if (freed_frames == 0) {
                return {0, 0};
            }
            return {m_free_frames.fetch_add(freed_frames), freed_frames};
        }();
        if (drained == 0) {
            return false;
        }
        return !mm::admits(before, 0, floor) && mm::admits(before + drained, 0, floor);
    }

    // The count this release's own increment found. An atomic read-modify-
    // write, so the increments and the allocations' decrements fall in one
    // order: every time the count climbs over a line, exactly one increment
    // is the one that took it over, and it is the only one that sees so.
    // Reading the counter before and after the release instead lets two
    // releases with an allocation between them both see no crossing.
    auto const before = [&] {
        auto const pfn = frame_to_pfn(&frame);
        ZoneGuard guard{m_lock};
        m_buddy.release(&frame, pfn, order);
        return m_free_frames.fetch_add(count);
    }();

    return !mm::admits(before, 0, floor) && mm::admits(before + count, 0, floor);
}

auto PmZone::adopt(Pfn start, Pfn const end) -> usize {
    DEBUG_ASSERT(start_pfn() <= start && start <= end && end <= end_pfn(),
                 "[{:#x}, {:#x}) is not within zone {}'s span [{:#x}, {:#x})", start, end, m_name,
                 start_pfn(), end_pfn());

    auto const floor = normal_low_floor();
    usize crossings = 0;
    while (start < end) {
        // Two separate limits, and the alignment one is not optional. A buddy
        // block of order N is identified by its lowest pfn and finds its
        // partner at `pfn ^ (1 << N)`; that identity only holds if the block
        // is aligned to 2^N pages. A misaligned block would send the merge
        // walk to a "buddy" that belongs to some other block entirely, and
        // remove a live frame from its list, which is why release() asserts
        // the alignment in every build. A range that starts anywhere but on a
        // MAX_FRAME_ORDER boundary is the normal case, so this is not a
        // corner.
        //
        // countr_zero(start) is the largest power of two |start| is aligned
        // to; the second limit shrinks that to what is left of the range.
        auto order = std::min(usize(MAX_FRAME_ORDER), usize(ustl::countr_zero(start)));
        while (start + (usize{1} << order) > end) {
            order -= 1;
        }
        auto const count = usize{1} << order;
        auto *const frame = pfn_to_frame(start);
        // What prepare_free() checks of a block going back, for a block that
        // was never one: not reserved, held by no pin, the head of nothing,
        // and this zone's.
        DEBUG_ASSERT(!(frame->flags() & page::Flags::Reserved),
                     "frame {:#x} is reserved; unwire it before the zone adopts it",
                     frame_to_phys(frame));
        DEBUG_ASSERT(frame->pin_count() == 0 && frame->is_head(),
                     "frame {:#x} is adopted pinned or inside a block", frame_to_phys(frame));
        DEBUG_ASSERT(frame->nid() == m_nid && frame->zone() == m_type,
                     "frame {:#x} of node {} is not zone {} of node {}'s", frame_to_phys(frame),
                     frame->nid(), m_name, m_nid);

        // One block at a time under the lock, so interrupts are never held
        // off for a whole range; the count as free_frames() keeps it.
        auto const before = [&] {
            ZoneGuard guard{m_lock};
            m_buddy.release(frame, start, order);
            return m_free_frames.fetch_add(count);
        }();
        if (!mm::admits(before, 0, floor) && mm::admits(before + count, 0, floor)) {
            crossings += 1;
        }
        start += count;
    }
    return crossings;
}

CPU_HOTPLUG_HOOK(PmZonePcpuCache, ::ours::CpuHotplugLevel::Tick, &PmZone::drain_local_all_zones,
                 nullptr);
} // namespace ours::mm
