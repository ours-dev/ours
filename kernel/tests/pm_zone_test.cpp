/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
///
/// PmZone.FreedBlocksCoalesceAcrossSections: a max-order block freed back into
/// its zone one frame at a time comes back together as one max-order block,
/// whichever memmap section of the zone it lies in.
///
/// Why sections: the sparse memmap gives each section its own descriptor
/// array, allocated apart from the others, so a zone that spans several
/// sections has its descriptors in several arrays. The buddy finds a freed
/// block's partner from the descriptor in hand, never more than one max-order
/// block away, which a section always holds whole. It used to index every
/// descriptor of the zone off the zone's first one, as though they were one
/// array: in every section but the first the partner was never found, and a
/// block split there stayed split for good. Nothing at boot looks at
/// coalescing, so this test does.
///
/// Why an in-kernel test: which zones span several sections, and what their
/// free lists hold, are properties of the memory map the boot built on this
/// machine, so the check needs the booted kernel's zones. A host test has no
/// memmap and no section layout to span.
///
/// For each zone spanning more than one section it takes a max-order block
/// from the zone's first section, the control, and one from a later section,
/// frees each back frame by frame and checks that the zone gained exactly one
/// free max-order block and nothing at any lower order. To reach a later
/// section it may have to take every max-order block of the first; those go
/// back untouched at the end.
///
/// Each profile is read in one hold of the zone lock, but the two are not:
/// another CPU allocating from or freeing into the zone between them would
/// move the counts. Run it from an idle shell.
#include <ours/mm/memmap.hpp>
#include <ours/mm/pm_node.hpp>
#include <ours/mm/pm_zone.hpp>
#include <ours/mm/pmm.hpp>
#include <ours/mm/test/layer_keys.hpp>

#include <ktest/ktest.hpp>
#include <logz4/log.hpp>

namespace ours {
namespace {
    using mm::PmFrame;
    using mm::PmNode;
    using mm::PmZone;

    /// Frames in a max-order block.
    constexpr auto BLOCK_FRAMES = usize{1} << MAX_FRAME_ORDER;

    /// Max-order blocks in one section: the most a zone's first section can
    /// hand out before an allocation has to come from a later one.
    constexpr auto BLOCKS_PER_SECTION = usize{1} << (PFN_SECTION_SHIFT - MAX_FRAME_ORDER);

    /// Frees |block|, a max-order block taken from |zone|, one frame at a time
    /// and says whether the zone's profile gained one max-order block and
    /// nothing else. The lower half goes top down, so each frame freed
    /// finds its partner above it; the upper half bottom up, so each finds it
    /// below: the merge steps both ways from the descriptor in hand.
    auto frees_back_whole(PmZone &zone, PmFrame *const block, char const *const where) -> bool {
        auto const pfn = mm::frame_to_pfn(block);
        auto const before = zone.free_block_profile();

        // Straight into the zone, below the allocation pipeline: whether a
        // release brought the zone back above Low wakes nobody here. Split
        // first: a block is freed by its head, at the order the head records,
        // so each frame freed alone has to be a block of its own.
        mm::split_block(block);
        constexpr auto HALF = BLOCK_FRAMES / 2;
        for (auto i = HALF; i > 0; --i) {
            auto _ = zone.free_frames(block[i - 1], mm::test::LayerKeys::zone());
        }
        for (auto i = HALF; i < BLOCK_FRAMES; ++i) {
            auto _ = zone.free_frames(block[i], mm::test::LayerKeys::zone());
        }

        auto const after = zone.free_block_profile();
        auto const expected = before.with_block(MAX_FRAME_ORDER);
        auto const whole = after == expected;
        if (!whole) {
            for (usize order = 0; order < NR_FRAME_ORDERS; ++order) {
                if (after.blocks(order) != expected.blocks(order)) {
                    log::info("PmZone:     order {}: {} free block(s) expected, {} found", order,
                              expected.blocks(order), after.blocks(order));
                }
            }
            if (after.frames() != expected.frames()) {
                log::info("PmZone:     {} free frame(s) expected, {} counted", expected.frames(),
                          after.frames());
            }
        }
        auto outcome = "coalesced";
        if (!whole) {
            outcome = "did not coalesce";
        }
        log::info("PmZone:   {} zone, {}: block at pfn {:#x} (section {}) {}",
                  mm::to_string(zone.zone_type()), where, pfn, mm::pfn_to_secnum(pfn), outcome);
        return whole;
    }

    /// Whether |zone| spans more than one section, and so has descriptors in
    /// more than one array.
    auto spans_sections(PmZone const &zone) -> bool {
        return mm::pfn_to_secnum(zone.start_pfn()) != mm::pfn_to_secnum(zone.end_pfn() - 1);
    }

    /// The checks for one zone spanning several sections. Returns whether a
    /// block from a later section was found to check.
    auto check_zone(PmZone &zone) -> bool {
        auto const first_section = mm::pfn_to_secnum(zone.start_pfn());

        PmFrame *first = nullptr;
        PmFrame *later = nullptr;
        PmFrame::List spare;
        for (usize taken = 0; taken <= BLOCKS_PER_SECTION && !later; ++taken) {
            auto const taken_block =
                zone.alloc_frames(MAX_FRAME_ORDER, mm::test::LayerKeys::zone());
            if (!taken_block) {
                break;
            }
            auto *const block = &taken_block.value();
            if (mm::pfn_to_secnum(mm::frame_to_pfn(block)) != first_section) {
                later = block;
            } else if (!first) {
                first = block;
            } else {
                spare.push_back(*block);
            }
        }

        if (first) {
            EXPECT_TRUE(frees_back_whole(zone, first, "first section"),
                        "a block freed frame by frame in the zone's first section coalesces whole");
        }
        if (later) {
            EXPECT_TRUE(frees_back_whole(zone, later, "later section"),
                        "a block freed frame by frame in a later section coalesces whole");
        } else {
            log::info("PmZone:   {} zone: no free max-order block outside section {}",
                      mm::to_string(zone.zone_type()), first_section);
        }

        // Straight into the zone, as they were taken: no waiter to wake.
        spare.clear_and_dispose([&zone](PmFrame *frame) noexcept {
            auto _ = zone.free_frames(*frame, mm::test::LayerKeys::zone());
        });
        return later != nullptr;
    }

    KTEST(PmZone, FreedBlocksCoalesceAcrossSections) {
        usize spanning = 0;
        usize checked = 0;

        mm::for_each_node(mm::NodeState::Online, [&](PmNode &node) {
            node.zone_list().for_each_local_zone([&](PmZone &zone) {
                if (!spans_sections(zone)) {
                    return;
                }
                spanning += 1;
                if (check_zone(zone)) {
                    checked += 1;
                }
            });
        });

        if (spanning == 0) {
            log::info("PmZone:   no zone spans two sections; nothing to check");
        } else {
            EXPECT_TRUE(
                checked != 0,
                "some zone spanning two sections had a free max-order block past its first");
        }
    }

} // namespace
} // namespace ours
