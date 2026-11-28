/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#include <ours/mm/early_mem.hpp>
#include <ours/mm/memmap.hpp>
#include <ours/mm/memmap_init.hpp>
#include <ours/mm/pm_node.hpp>
#include <ours/mm/pm_zone.hpp>

#include <algorithm>

#include <logz4/log.hpp>
#include <ustl/mem/align.hpp>

namespace ours::mm {
namespace priv {
    /// Bring-up's door to a frame's Reserved flag (WireKey), for what it
    /// marks with no zone to count it in: a hole, and a reservation on a node
    /// with no zone of the frame's type. A present frame of a zone is wired
    /// through the zone (PmZone::wire()), which counts it as it marks it.
    class MemmapInit final {
      public:
        [[nodiscard]]
        static auto wire_key() -> WireKey {
            return WireKey{};
        }
    };
} // namespace priv

namespace {
    INIT_CODE
    auto init_memmap_range(Pfn start_pfn, Pfn end_pfn, ZoneType ztype, NodeId nid) -> void {
        for (auto pfn = start_pfn; pfn < end_pfn; ++pfn) {
            auto frame = pfn_to_frame(pfn);
            DEBUG_ASSERT(frame, "A usable pfn with no descriptor behind it");

            frame->init(ztype, pfn_to_secnum(pfn), nid);
        }
    }

    /// Descriptors for the overlap between [start, end) and `zone`.
    INIT_CODE
    auto init_memmap_zone(ZoneType const zone, Pfn const zone_start, Pfn const zone_end,
                          Pfn const start, Pfn const end, NodeId const nid) -> void {
        auto const first = std::clamp(start, zone_start, zone_end);
        auto const last = std::clamp(end, zone_start, zone_end);
        if (first < last) {
            init_memmap_range(first, last, zone, nid);
        }
    }

    /// Which node owns a hole at |pfn| in zone type |ztype|: prefers a zone
    /// whose span contains |pfn|, otherwise falls back to the highest node
    /// whose zone precedes |pfn| (or node 0).
    [[nodiscard]]
    INIT_CODE
    auto hole_node_for_pfn(Pfn const pfn, ZoneType const ztype) -> NodeId {
        NodeId fallback = 0;
        Pfn best_end = 0;
        for (NodeId nid = 0; nid < MAX_NODES; ++nid) {
            auto const *const zone = PmZone::at(nid, ztype);
            if (!zone) {
                continue;
            }
            if (zone->start_pfn() <= pfn && pfn < zone->end_pfn()) {
                return nid;
            }
            if (zone->end_pfn() <= pfn && zone->end_pfn() >= best_end) {
                best_end = zone->end_pfn();
                fallback = nid;
            }
        }
        return fallback;
    }

    /// What a frame inside a reservation of |type| is.
    ///
    /// Only PageTable has an owner in the mm vocabulary: the aspace that built
    /// it walks it, so its frames take Role::Mmu. The rest are memory the
    /// kernel or the boot chain simply holds -- an image, a blob, a descriptor
    /// array -- with no mm-side owner to name, so they keep Role::None and are
    /// described by the Reserved flag alone.
    [[nodiscard]]
    INIT_CODE
    auto role_of(bootmem::MemoryType const type) -> page::Role {
        if (type == bootmem::MemoryType::PageTable) {
            return page::Role::Mmu;
        }
        return page::Role::None;
    }

    /// Stamps every frame the boot chain claimed with what it holds.
    ///
    /// Until the reservations carried a type this was impossible: a reserved
    /// range was a bare address range, so a page table the CPU is walking, the
    /// kernel image and a hole the firmware declared were one fact, and the only
    /// thing the memmap could say about any of them was nothing at all -- frames
    /// inside a reservation came out of init_memmap_range() with Role::None and
    /// not even the Reserved flag, which init_memmap_reserved() gave only to
    /// holes. The single record that such a frame was taken was that the buddy
    /// never received it.
    ///
    /// This also gives PmZone::m_reserved_frames its first writer. The field has
    /// always been documented as `present_frames - managed_frames` and printed
    /// by PmNode::dump(), and has always read zero.
    ///
    /// Runs after the descriptors exist and before EarlyMem::do_handoff(), which
    /// is the only window where both halves are true: the frames have
    /// descriptors to stamp, and every reservation that will ever matter is
    /// already on the books -- the phys chain's, replayed by
    /// handoff_early_pmm(), and the kernel's own (node and zone descriptors, the
    /// memmap itself, the boot CPU's provisional per-CPU unit, the AP
    /// trampoline). The one type that appears later is Mmu, which do_handoff()
    /// creates for the ranges it gives the buddy; those frames are the buddy's
    /// and get their role from it.
    INIT_CODE
    auto stamp_reserved_frames() -> void {
        auto frames_by_type = std::array<usize, usize(bootmem::MemoryType::Count)>{};

        EarlyMem::visit_reservations([&](bootmem::Reservation const reservation) {
            // Transient is deliberately left alone. Those frames go back to the
            // buddy once their one user is done (CpuLocal::init() releases the
            // provisional unit, free_bootstrap16_buffer() the trampoline), so
            // counting them as reserved would make the tally wrong from the
            // moment they return -- and nothing clears the flag on the way out.
            if (reservation.type == bootmem::MemoryType::Transient) {
                return true;
            }

            auto const role = role_of(reservation.type);
            auto const start_pfn = phys_to_pfn(reservation.range.base);
            auto const end_pfn = phys_to_pfn(ustl::round_up(reservation.range.end(), PAGE_SIZE));

            for (auto pfn = start_pfn; pfn < end_pfn; ++pfn) {
                if (!pfn_valid(pfn)) {
                    // A reservation outside usable RAM -- a peripheral window, a
                    // firmware hole -- has no descriptor to stamp.
                    continue;
                }
                auto *const frame = pfn_to_frame(pfn);
                if (!(frame->flags() & page::Flags::Initialized)) {
                    // Inside a section, outside every zone: the walk above never
                    // reached it, so there is nothing consistent to add to.
                    continue;
                }
                if (!!(frame->flags() & page::Flags::Reserved)) {
                    // Already on the books, or never to be on them: a frame
                    // shared with an earlier reservation (two reservations
                    // meeting inside one page), or a hole, which
                    // init_memmap_reserved() marked and which is not a present
                    // frame. Counting either would make the reserved count
                    // exceed what is there.
                    //
                    // This used to happen by accident: mark_reserved()
                    // assigned the whole flag field, erasing Initialized, so
                    // the test above skipped both. Neither case occurs on the
                    // QEMU images today (none of their reservations shares a
                    // frame or covers a hole), but a firmware map is not ours
                    // to promise.
                    continue;
                }

                // Wired through its zone, which marks it and counts it in one
                // call; marked alone where there is no zone to count it in.
                auto *const node = find_node(frame->nid());
                PmZone *zone = nullptr;
                if (node != nullptr) {
                    zone = PmZone::at(frame->nid(), frame->zone());
                }
                if (zone != nullptr) {
                    zone->wire(*frame);
                } else {
                    frame->mark_reserved(priv::MemmapInit::wire_key());
                }
                if (role == page::Role::Mmu) {
                    frame->become<page::MmuBody>();
                }
                if (node == nullptr) {
                    continue;
                }
                frames_by_type[usize(reservation.type)] += 1;
            }
            return true;
        });

        // The line that makes the stamping checkable, next to
        // free_unused_memory()'s "Released N regions" and there for the same
        // reason: a total nobody can read is a total nobody can be wrong about.
        // One line per type that has frames, so the list says which kinds of
        // early memory this boot actually produced rather than a single number
        // that hides them.
        for (auto index = usize{0}; index < frames_by_type.size(); ++index) {
            if (frames_by_type[index] == 0) {
                continue;
            }
            log::info("Reserved {} frames ({} KiB) of {}", frames_by_type[index],
                      (frames_by_type[index] * PAGE_SIZE) >> 10,
                      bootmem::to_string(bootmem::MemoryType(index)));
        }
    }
} // namespace

INIT_CODE
auto build_memmap() -> Status {
    auto &model = MemMap::get();
    if (auto const status = model.init(); Status::Ok != status) {
        return status;
    }

    // Every usable range, in one pass. The boot allocator already stamps each
    // region with the node it belongs to, so `region.node` says everything the
    // node-by-node walk this used to do was asking PmNode for.
    //
    // Dropping that walk is what lets this run *before* PmNode exists, and that
    // ordering is the point: a PmZone binds its descriptor run while it is being
    // built, so the descriptors have to be there first.
    auto status = Status::Ok;
    auto const visit_status = EarlyMem::visit_usable(
        EarlyMem::min_address(), EarlyMem::max_address(), bootmem::ANY_NODE,
        [&](bootmem::MemoryRegion const region) {
            status = model.add_range(region.range.base, region.range.end(), region.node);
            return status == Status::Ok;
        });
    if (visit_status != Status::Ok && status == Status::Ok) {
        status = visit_status;
    }
    return status;
}

INIT_CODE
auto init_memmap() -> void {
    auto max_end_pfn = Pfn{0};

    // Pass 1: initialize every usable frame with its exact (zone, node).
    [[maybe_unused]]
    auto const status = EarlyMem::visit_usable(
        EarlyMem::min_address(), EarlyMem::max_address(), bootmem::ANY_NODE,
        [&](bootmem::MemoryRegion const region) {
            auto const *const node = find_node(region.node);
            DEBUG_ASSERT(node != nullptr, "usable region references unregistered node {}",
                         region.node);

            auto const start_pfn = phys_to_pfn(region.range.base);
            auto const end_pfn = phys_to_pfn(region.range.end());
            max_end_pfn = std::max(max_end_pfn, end_pfn);

            node->zone_list().for_each_local_zone([&](PmZone &zone) {
                init_memmap_zone(zone.zone_type(), zone.start_pfn(), zone.end_pfn(), start_pfn,
                                 end_pfn, region.node);
            });
            return true;
        });
    DEBUG_ASSERT(status == Status::Ok, "Failed to enumerate early memory");

    // Pass 2: every remaining uninitialized descriptor in any present memmap
    // chunk (leading, inter-region, cross-zone, or trailing padding) is a hole
    // and gets initialized as Reserved under the zone and node for its PFN.
    auto const chunk_limit = ustl::round_up(max_end_pfn, MemMap::FRAMES_PER_MEMMAP_CHUNK);
    for (auto chunk_start = Pfn{0}; chunk_start < chunk_limit;
         chunk_start += MemMap::FRAMES_PER_MEMMAP_CHUNK) {
        if (!pfn_valid(chunk_start)) {
            continue;
        }
        auto const chunk_end = chunk_start + MemMap::FRAMES_PER_MEMMAP_CHUNK;
        for (auto pfn = chunk_start; pfn < chunk_end; ++pfn) {
            auto *const frame = pfn_to_frame(pfn);
            if (!!(frame->flags() & page::Flags::Initialized)) {
                continue;
            }
            auto const ztype = PmZone::zone_type_for_pfn(pfn);
            auto const nid = hole_node_for_pfn(pfn, ztype);
            frame->init(ztype, pfn_to_secnum(pfn), nid);
            frame->mark_reserved(priv::MemmapInit::wire_key());
        }
    }

    // Pass 3: stamp boot reservations over the initialized descriptors.
    stamp_reserved_frames();
}

} // namespace ours::mm
