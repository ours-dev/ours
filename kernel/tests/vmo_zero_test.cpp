/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
//
// VmoZero: what VmObjectPaged::zero() leaves reading zero, and what it keeps.
//
// One test for each thing a slot of the range can be: a page of the node's own,
// a page an ancestor shows, a hole, a pinned page. A range off a page boundary
// zeroes those bytes and no others. A clone and its origin each keep reading
// what they read before when the other is zeroed.
//
// A pager's VMO is NotSupported; that is checked in pager_test.cpp, which has
// the pager.
#include <ours/arch/aspace_layout.hpp>
#include <ours/mm/alloc_flags.hpp>
#include <ours/mm/physmap.hpp>
#include <ours/mm/vm_area.hpp>
#include <ours/mm/vm_aspace.hpp>
#include <ours/mm/vm_fault.hpp>
#include <ours/mm/vm_mapping.hpp>
#include <ours/mm/vm_object_paged.hpp>

#include <algorithm>
#include <array>

#include <ktest/ktest.hpp>
#include <ustl/rc.hpp>

namespace ours {
namespace {
    constexpr usize P = PAGE_SIZE;
    constexpr usize CHUNK = 64;

    using Vmo = ustl::Arc<mm::VmObjectPaged>;

    auto fill(mm::VmObjectPaged &vmo, usize const offset, usize const len, u8 const value) -> bool {
        std::array<u8, CHUNK> bytes;
        bytes.fill(value);
        for (usize done = 0; done < len; done += CHUNK) {
            auto const n = std::min(CHUNK, len - done);
            if (vmo.write(bytes.data(), offset + done, n) != Status::Ok) {
                return false;
            }
        }
        return true;
    }

    /// Whether every byte of [offset, offset + len) reads |value|.
    auto all(mm::VmObjectPaged &vmo, usize const offset, usize const len, u8 const value) -> bool {
        std::array<u8, CHUNK> bytes;
        for (usize done = 0; done < len; done += CHUNK) {
            auto const n = std::min(CHUNK, len - done);
            if (vmo.read(bytes.data(), offset + done, n) != Status::Ok) {
                return false;
            }
            for (usize i = 0; i < n; ++i) {
                if (bytes[i] != value) {
                    return false;
                }
            }
        }
        return true;
    }

    /// A VMO of |num_pages| pages, each byte of them |value|.
    auto make_filled(usize const num_pages, u8 const value, Vmo *const out) -> bool {
        return mm::VmObjectPaged::create(mm::ALLOC_USER, num_pages * P, mm::VmoFlags::Lazy, out) ==
                   Status::Ok &&
               fill(**out, 0, num_pages * P, value);
    }

    /// An address space that maps the first pages of one VMO.
    class Mapping final {
      public:
        Mapping() = default;
        Mapping(Mapping const &) = delete;
        auto operator=(Mapping const &) -> Mapping & = delete;

        ~Mapping() {
            if (m_aspace) {
                auto _ = m_aspace->destroy();
            }
        }

        auto map(Vmo const &vmo, usize const num_pages) -> bool {
            if (mm::VmAspace::create(USER_ASPACE_BASE, USER_ASPACE_RESTRICTED_SIZE,
                                     mm::VmasKind::User, mm::VmasFlags::None, "vmo-zero",
                                     &m_aspace) != Status::Ok) {
                return false;
            }
            auto const rw = mm::MmuFlags::Readable | mm::MmuFlags::Writable | mm::MmuFlags::User;
            auto mapped = m_aspace->root_vma()->map_vmo(VirtAddr::Anywhere, num_pages * P, 0, rw,
                                                        mm::VmaFlags::PermMask, vmo,
                                                        mm::MapOptions::Lazy, "vmo-zero");
            if (mapped.is_err()) {
                return false;
            }
            m_base = mapped.unwrap()->base();
            return true;
        }

        auto read_fault(usize const page) -> bool {
            return m_aspace->soft_fault(m_base + page * P, mm::VmFault::Cause::User) == Status::Ok;
        }

        auto write_fault(usize const page) -> bool {
            return m_aspace->soft_fault(m_base + page * P,
                                        mm::VmFault::Cause::Write | mm::VmFault::Cause::User) ==
                   Status::Ok;
        }

        /// The bytes of the frame |page| is mapped to, if it is mapped.
        [[nodiscard]]
        auto frame(usize const page) -> ustl::Option<u8 *> {
            PhysAddr pa{};
            mm::MmuFlags flags{};
            if (m_aspace->arch_aspace().query(m_base + page * P, &pa, &flags) != Status::Ok) {
                return ustl::NONE;
            }
            return ustl::some(mm::PhysMap::phys_to_virt<u8>(pa));
        }

        /// Whether |page| is mapped to a frame whose first byte is |value|.
        [[nodiscard]]
        auto maps(usize const page, u8 const value) -> bool {
            auto const bytes = frame(page);
            return bytes && **bytes == value;
        }

      private:
        ustl::Arc<mm::VmAspace> m_aspace;
        VirtAddr m_base{};
    };

    KTEST(VmoZero, WholePagesOfItsOwnAreFreed) {
        Vmo vmo;
        ASSERT_TRUE(make_filled(8, 0xa5, &vmo), "make a written VMO");

        EXPECT_TRUE(vmo->zero(2 * P, 3 * P) == Status::Ok, "zero three pages");
        EXPECT_TRUE(all(*vmo, 2 * P, 3 * P, 0), "they read zero");
        EXPECT_TRUE(all(*vmo, 0, 2 * P, 0xa5) && all(*vmo, 5 * P, 3 * P, 0xa5),
                    "and the pages around them what was written");
        EXPECT_TRUE(vmo->committed_pages(0, 8 * P) == 5, "their frames were given back");

        EXPECT_TRUE(vmo->zero(0, 8 * P) == Status::Ok, "zero all of it, holes included");
        EXPECT_TRUE(all(*vmo, 0, 8 * P, 0) && vmo->committed_pages(0, 8 * P) == 0,
                    "it reads zero and holds nothing");
    }

    KTEST(VmoZero, PartOfAPageKeepsTheRest) {
        Vmo vmo;
        ASSERT_TRUE(make_filled(4, 0xa5, &vmo), "make a written VMO");

        EXPECT_TRUE(vmo->zero(100, 50) == Status::Ok, "zero inside one page");
        EXPECT_TRUE(all(*vmo, 0, 100, 0xa5) && all(*vmo, 100, 50, 0) &&
                        all(*vmo, 150, P - 150, 0xa5),
                    "those bytes and no others");
        EXPECT_TRUE(vmo->committed_pages(0, 4 * P) == 4, "the page stays");

        EXPECT_TRUE(vmo->zero(P - 7, 2 * P + 20) == Status::Ok,
                    "zero from the end of one page into another, over two whole ones");
        EXPECT_TRUE(all(*vmo, 150, P - 157, 0xa5) && all(*vmo, P - 7, 2 * P + 20, 0) &&
                        all(*vmo, 3 * P + 13, P - 13, 0xa5),
                    "from the first byte to the last");
        EXPECT_TRUE(vmo->committed_pages(0, 4 * P) == 2, "only the two whole pages went");
    }

    KTEST(VmoZero, AHoleCommitsNothing) {
        Vmo vmo;
        ASSERT_TRUE(mm::VmObjectPaged::create(mm::ALLOC_USER, 8 * P, mm::VmoFlags::Lazy, &vmo) ==
                        Status::Ok,
                    "make an untouched VMO");

        EXPECT_TRUE(vmo->zero(10, 5 * P) == Status::Ok, "zero a range of it");
        EXPECT_TRUE(all(*vmo, 0, 8 * P, 0) && vmo->committed_pages(0, 8 * P) == 0,
                    "it reads zero and holds nothing");
    }

    KTEST(VmoZero, AClonedPageIsHiddenWithoutACopy) {
        Vmo origin;
        ASSERT_TRUE(make_filled(8, 0xa5, &origin), "make a written VMO");
        Vmo clone;
        ASSERT_TRUE(origin->create_clone(0, 8 * P, &clone) == Status::Ok, "clone it");

        EXPECT_TRUE(clone->zero(2 * P, 3 * P) == Status::Ok, "zero three pages of the clone");
        EXPECT_TRUE(all(*clone, 2 * P, 3 * P, 0), "the clone reads zero");
        EXPECT_TRUE(all(*clone, 0, 2 * P, 0xa5) && all(*clone, 5 * P, 3 * P, 0xa5),
                    "and the origin's content around them");
        EXPECT_TRUE(all(*origin, 0, 8 * P, 0xa5), "the origin reads what it did");
        EXPECT_TRUE(clone->committed_pages(0, 8 * P) == 0, "and nothing was copied to say zero");
        EXPECT_TRUE(clone->zero(2 * P, 3 * P) == Status::Ok && all(*clone, 2 * P, 3 * P, 0),
                    "again is Ok");

        EXPECT_TRUE(clone->zero(6 * P + 100, 50) == Status::Ok, "zero part of a shown page");
        EXPECT_TRUE(all(*clone, 6 * P, 100, 0xa5) && all(*clone, 6 * P + 100, 50, 0) &&
                        all(*clone, 6 * P + 150, P - 150, 0xa5),
                    "the clone's copy keeps the rest");
        EXPECT_TRUE(all(*origin, 6 * P, P, 0xa5), "the origin's page is as it was");
    }

    KTEST(VmoZero, TheCloneKeepsWhatTheOriginZeroes) {
        Vmo origin;
        ASSERT_TRUE(make_filled(8, 0xa5, &origin), "make a written VMO");
        Vmo clone;
        ASSERT_TRUE(origin->create_clone(0, 8 * P, &clone) == Status::Ok, "clone it");

        EXPECT_TRUE(origin->zero(0, 4 * P + 9) == Status::Ok, "zero the origin after the clone");
        EXPECT_TRUE(all(*origin, 0, 4 * P + 9, 0) && all(*origin, 4 * P + 9, P - 9, 0xa5),
                    "the origin reads zero");
        EXPECT_TRUE(all(*clone, 0, 8 * P, 0xa5), "the clone what it saw when it was made");

        // A page of the clone's own, over the origin's content: zeroed, it must
        // not show that content again.
        ASSERT_TRUE(fill(*clone, 7 * P, P, 0x5a), "write a page of the clone");
        EXPECT_TRUE(clone->zero(7 * P, P) == Status::Ok && all(*clone, 7 * P, P, 0),
                    "it reads zero, not what was under it");
        EXPECT_TRUE(all(*origin, 7 * P, P, 0xa5), "and the origin keeps its page");

        clone.reset();
        EXPECT_TRUE(origin->zero(0, 8 * P) == Status::Ok && all(*origin, 0, 8 * P, 0),
                    "with the clone gone the whole of it can go");
        EXPECT_TRUE(origin->committed_pages(0, 8 * P) == 0, "and nothing is left");
    }

    KTEST(VmoZero, PastTheParentsEndThereIsNothingToHide) {
        Vmo origin;
        ASSERT_TRUE(make_filled(4, 0xa5, &origin), "make a written VMO");
        Vmo clone;
        ASSERT_TRUE(origin->create_clone(0, 8 * P, &clone) == Status::Ok, "clone it twice as long");
        ASSERT_TRUE(fill(*clone, 6 * P, P, 0x5a), "write past the origin's end");

        EXPECT_TRUE(clone->zero(0, 8 * P) == Status::Ok, "zero all of the clone");
        EXPECT_TRUE(all(*clone, 0, 8 * P, 0) && clone->committed_pages(0, 8 * P) == 0,
                    "it reads zero and holds nothing");
        EXPECT_TRUE(all(*origin, 0, 4 * P, 0xa5), "the origin reads what it did");
    }

    KTEST(VmoZero, EntriesGoWithWhatTheyShowed) {
        Vmo origin;
        ASSERT_TRUE(make_filled(4, 0xa5, &origin), "make a written VMO");
        Vmo clone;
        ASSERT_TRUE(origin->create_clone(0, 4 * P, &clone) == Status::Ok, "clone it");
        Mapping of_origin;
        Mapping of_clone;
        ASSERT_TRUE(of_origin.map(origin, 4) && of_clone.map(clone, 4), "map both");
        ASSERT_TRUE(of_origin.read_fault(1) && of_clone.read_fault(1), "both map page 1");
        ASSERT_TRUE(of_clone.maps(1, 0xa5), "the clone maps the shared page");

        EXPECT_TRUE(clone->zero(P, P) == Status::Ok, "zero it in the clone");
        EXPECT_TRUE(!of_clone.frame(1), "the clone's entry went");
        EXPECT_TRUE(of_clone.read_fault(1) && of_clone.maps(1, 0), "a read now maps zero");
        EXPECT_TRUE(of_origin.read_fault(1) && of_origin.maps(1, 0xa5),
                    "the origin still maps its content");

        EXPECT_TRUE(origin->zero(P, P) == Status::Ok, "zero it in the origin");
        EXPECT_TRUE(of_origin.read_fault(1) && of_origin.maps(1, 0), "a read of it maps zero");
    }

    KTEST(VmoZero, APinnedPageKeepsItsFrame) {
        Vmo vmo;
        ASSERT_TRUE(make_filled(4, 0xa5, &vmo), "make a written VMO");
        Mapping mapping;
        ASSERT_TRUE(mapping.map(vmo, 4), "map it");
        ASSERT_TRUE(vmo->pin_range(P, P) == Status::Ok, "pin page 1");
        ASSERT_TRUE(mapping.write_fault(1), "map the pinned page");
        auto const frame = mapping.frame(1);
        ASSERT_TRUE(frame.is_some(), "it is mapped");

        EXPECT_TRUE(vmo->zero(0, 4 * P) == Status::Ok, "zero over a pinned page is Ok");
        EXPECT_TRUE(all(*vmo, 0, 4 * P, 0), "everything reads zero");
        auto const after = mapping.frame(1);
        EXPECT_TRUE(after && *after == *frame && **after == 0,
                    "the pinned page is the same frame, still mapped, holding zero");
        EXPECT_TRUE(vmo->committed_pages(0, 4 * P) == 1, "the others were given back");
        EXPECT_TRUE(vmo->unpin_range(P, P) == Status::Ok, "unpin it");
    }

    KTEST(VmoZero, APinnedPageOfACloneKeepsItsFrame) {
        Vmo origin;
        ASSERT_TRUE(make_filled(4, 0xa5, &origin), "make a written VMO");
        Vmo clone;
        ASSERT_TRUE(origin->create_clone(0, 4 * P, &clone) == Status::Ok, "clone it");
        ASSERT_TRUE(clone->pin_range(P, P) == Status::Ok, "pin page 1 of the clone");

        EXPECT_TRUE(clone->zero(0, 4 * P) == Status::Ok, "zero all of the clone");
        EXPECT_TRUE(all(*clone, 0, 4 * P, 0), "it reads zero");
        EXPECT_TRUE(all(*origin, 0, 4 * P, 0xa5), "the origin reads what it did");
        EXPECT_TRUE(clone->committed_pages(0, 4 * P) == 1, "only the pinned page is held");
        EXPECT_TRUE(clone->unpin_range(P, P) == Status::Ok, "unpin it");
    }

    KTEST(VmoZero, AContiguousObjectKeepsItsFrames) {
        Vmo vmo;
        ASSERT_TRUE(mm::VmObjectPaged::create_contiguous(mm::ALLOC_USER, 4 * P, 0,
                                                         mm::VmoFlags::Pinned, &vmo) == Status::Ok,
                    "make a contiguous VMO");
        ASSERT_TRUE(fill(*vmo, 0, 4 * P, 0xa5), "write it");
        PhysAddr before{};
        ASSERT_TRUE(vmo->lookup_contiguous(0, 4 * P, &before) == Status::Ok, "find its frames");

        EXPECT_TRUE(vmo->zero(9, 3 * P) == Status::Ok, "zero a range of it");
        EXPECT_TRUE(all(*vmo, 0, 9, 0xa5) && all(*vmo, 9, 3 * P, 0) &&
                        all(*vmo, 3 * P + 9, P - 9, 0xa5),
                    "it reads zero there and as written elsewhere");
        PhysAddr after{};
        EXPECT_TRUE(vmo->lookup_contiguous(0, 4 * P, &after) == Status::Ok && after == before &&
                        vmo->committed_pages(0, 4 * P) == 4,
                    "and every frame is where it was");
    }

    KTEST(VmoZero, ASliceZeroesItsWindow) {
        Vmo vmo;
        ASSERT_TRUE(make_filled(8, 0xa5, &vmo), "make a written VMO");
        Vmo slice;
        ASSERT_TRUE(vmo->create_slice(2 * P, 4 * P, &slice) == Status::Ok, "slice pages 2 to 6");

        EXPECT_TRUE(slice->zero(5, P) == Status::Ok, "zero in the slice");
        EXPECT_TRUE(all(*vmo, 2 * P, 5, 0xa5) && all(*vmo, 2 * P + 5, P, 0) &&
                        all(*vmo, 3 * P + 5, P - 5, 0xa5),
                    "the parent reads zero at the window's offset");
        EXPECT_TRUE(slice->zero(3 * P, 2 * P) == Status::OutOfRange,
                    "a range that crosses the window's end is OutOfRange");
        EXPECT_TRUE(all(*vmo, 5 * P, 2 * P, 0xa5), "and zeroes nothing");
    }

    KTEST(VmoZero, ArgumentsAreChecked) {
        Vmo vmo;
        ASSERT_TRUE(make_filled(2, 0xa5, &vmo), "make a written VMO");

        EXPECT_TRUE(vmo->zero(2 * P, 1) == Status::OutOfRange, "a range past the end");
        EXPECT_TRUE(vmo->zero(0, 2 * P + 1) == Status::OutOfRange, "one that runs past it");
        EXPECT_TRUE(vmo->zero(1, ~usize{0}) == Status::OutOfRange, "one that would wrap");
        EXPECT_TRUE(vmo->zero(1, 0) == Status::Ok && vmo->zero(2 * P, 0) == Status::Ok,
                    "an empty range is Ok, at the end too");
        EXPECT_TRUE(all(*vmo, 0, 2 * P, 0xa5), "none of those zeroed anything");
    }
} // namespace
} // namespace ours
