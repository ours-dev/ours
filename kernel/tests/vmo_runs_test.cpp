/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
//
// VmoRuns: a physical VMO of several runs, the window that shows a program
// frames the kernel owns and that do not lie next to one another.
//
// Why an in-kernel test: what a run list promises is where each byte of the
// VMO lands in physical memory and how a mapping of it is cached, and a program
// can read neither a frame's address nor the cache attribute, which is a bit of
// the page-table entry. It is not a host test because frames and an address
// space only exist in a booted kernel.
//
// One block of four frames is taken from the allocator, and two runs are cut
// from it with the second frame left out, so the runs are not adjacent: run A
// is frame 0, run B is frames 2 and 3, and the VMO's bytes are A then B.
//
//   - ResolvesOffsetsAcrossRuns: a byte offset resolves to the frame of its
//     run; a range inside one run is Ok, a range that crosses from A into B is
//     BadState, because the two are not one run of memory; the bounds are the
//     sum of the runs.
//   - RefusesWhatIsNotARun: an empty list, an empty run, a run at address 0 and
//     a run that runs past the top of memory are refused, and one bad run among
//     good ones leaves no VMO; whether a run is whole pages is not asked.
//   - MapsEveryRunInOrder: a mapping installs every page at once, on the
//     frame of its run, in run order, and a mapping that starts at B's offset
//     holds B's frames, not A's.
//   - MapsCachedOnlyWhenTheCreatorSaysSo: a window maps uncached unless its
//     creator gave it the Cached flag, and then it maps cached; the kernel
//     does not look at what the memory is, so RAM without the option is
//     uncached and a device with it is cached.
#include <ours/arch/aspace_layout.hpp>
#include <ours/mm/alloc_flags.hpp>
#include <ours/mm/memmap.hpp>
#include <ours/mm/pmm.hpp>
#include <ours/mm/vm_aspace.hpp>
#include <ours/mm/vm_object_physical.hpp>
#include <ours/object/vma_dispatcher.hpp>
#include <ours/object/vmo_dispatcher.hpp>
#include <ours/platform/mmio.hpp>
#include <ours/vma.hpp>

#include <algorithm>
#include <array>
#include <span>

#include <ktest/ktest.hpp>
#include <logz4/log.hpp>
#include <ustl/mem/align.hpp>
#include <ustl/rc.hpp>

namespace ours {
namespace {
    constexpr auto OPTIONS = VmOptions::PermRead | VmOptions::CanMapRead;

    /// Four frames of one allocator block, given back when this goes. The
    /// runs of a test are cut from it, so the VMO under test borrows frames
    /// that are really RAM, and nothing it does can free them.
    class FourFrames final {
      public:
        FourFrames()
            : m_block(mm::alloc_frames(mm::ALLOC_KERNEL | mm::Gaf::Zero, 2).value_or(nullptr)) {}

        FourFrames(FourFrames const &) = delete;
        auto operator=(FourFrames const &) -> FourFrames & = delete;

        ~FourFrames() {
            if (m_block != nullptr) {
                mm::free_frames(m_block);
            }
        }

        [[nodiscard]]
        auto ok() const -> bool {
            return m_block != nullptr;
        }

        /// The address of frame |index| of the block.
        [[nodiscard]]
        auto phys(usize const index) const -> PhysAddr {
            return mm::frame_to_phys(m_block) + index * PAGE_SIZE;
        }

      private:
        mm::PmFrame *m_block;
    };

    /// The first page above all the RAM the kernel knows and every device it
    /// drives: memory that has no frame descriptor, so no RAM, and that
    /// nothing answers at, so it is never touched.
    auto page_above_ram() -> PhysAddr {
        auto top = PhysAddr{0};
        for (auto const &range: platform::kernel_ram()) {
            top = std::max<PhysAddr>(top, range.base + range.size);
        }
        for (auto const &range: platform::kernel_mmio()) {
            top = std::max<PhysAddr>(top, range.base + range.size);
        }
        return ustl::round_up(top, PAGE_SIZE);
    }

    /// What the page table holds for |va|.
    struct Entry {
        bool present = false;
        PhysAddr pa{};
        mm::MmuFlags flags{};
    };

    auto entry_at(mm::VmAspace &aspace, VirtAddr const va) -> Entry {
        Entry entry;
        entry.present = aspace.arch_aspace().query(va, &entry.pa, &entry.flags) == Status::Ok;
        return entry;
    }

    /// How the pages of a mapping are cached, all of them or a mix.
    enum class Cache : u8 {
        Missing,
        Cached,
        Uncached,
        Mixed,
    };

    /// Maps all of |window| read-only into |region| and says how its pages
    /// are cached; Missing for a page with no entry, or when the map failed.
    auto cache_of(mm::VmAspace &aspace, object::VmaDispatcher &region,
                  object::VmoDispatcher &window) -> Cache {
        auto const size = window.vmo()->size();
        auto const mapping = region.map(OPTIONS, 0, window, 0, size, "vmoruns.test");
        if (mapping.is_err()) {
            return Cache::Missing;
        }
        auto cached = usize{0};
        auto uncached = usize{0};
        for (auto offset = usize{0}; offset < size; offset += PAGE_SIZE) {
            auto const entry = entry_at(aspace, mapping->base() + offset);
            if (!entry.present) {
                return Cache::Missing;
            }
            if (!!(entry.flags & mm::MmuFlags::Discache)) {
                ++uncached;
            } else {
                ++cached;
            }
        }
        if (uncached == 0) {
            return Cache::Cached;
        }
        if (cached == 0) {
            return Cache::Uncached;
        }
        return Cache::Mixed;
    }

    /// Makes a VMO over |runs| into |out| with |flags|: a physical window is pinned, and Cached when
    /// its creator says the kernel maps its frames cached too.
    auto make(std::span<mm::PhysRun const> const runs,
              object::KernelHandle<object::VmoDispatcher> &out,
              mm::VmoFlags const flags = mm::VmoFlags::Pinned) -> Status {
        ustl::Arc<mm::VmObjectPhysical> vmo;
        if (auto const status = mm::VmObjectPhysical::create(runs, flags, &vmo);
            status != Status::Ok) {
            return status;
        }
        auto rights = Rights::None;
        return object::VmoDispatcher::create(ustl::move(vmo), out, rights);
    }

    KTEST(VmoRuns, ResolvesOffsetsAcrossRuns) {
        FourFrames frames;
        ASSERT_TRUE(frames.ok(), "four frames are allocated");
        auto const runs = std::array{
            mm::PhysRun{.base = frames.phys(0), .size = PAGE_SIZE},
            mm::PhysRun{.base = frames.phys(2), .size = 2 * PAGE_SIZE},
        };
        object::KernelHandle<object::VmoDispatcher> window;
        ASSERT_OK(make(runs, window), "a VMO of two runs is made");

        auto vmo = window.dispatcher()->vmo();
        EXPECT_EQ(3 * PAGE_SIZE, vmo->size(), "the size is the sum of the runs");

        PhysAddr found{};
        EXPECT_TRUE(vmo->lookup_contiguous(1, PAGE_SIZE - 1, &found) == Status::Ok &&
                        found == frames.phys(0) + 1,
                    "a range inside run A resolves to A's frame");
        EXPECT_TRUE(vmo->lookup_contiguous(PAGE_SIZE, 2 * PAGE_SIZE, &found) == Status::Ok &&
                        found == frames.phys(2),
                    "all of run B resolves to B's first frame");
        EXPECT_TRUE(vmo->lookup_contiguous(PAGE_SIZE + 5, PAGE_SIZE, &found) == Status::Ok &&
                        found == frames.phys(2) + 5,
                    "a byte offset into B resolves into B, not A");
        EXPECT_TRUE(vmo->lookup_contiguous(PAGE_SIZE - 1, 2, &found) == Status::BadState &&
                        vmo->lookup_contiguous(0, 3 * PAGE_SIZE, &found) == Status::BadState,
                    "a range from A into B is not one run of memory");
        EXPECT_TRUE(vmo->lookup_contiguous(0, 0, &found) == Status::InvArgs &&
                        vmo->lookup_contiguous(3 * PAGE_SIZE, 1, &found) == Status::OutOfRange &&
                        vmo->lookup_contiguous(2 * PAGE_SIZE, 2 * PAGE_SIZE, &found) ==
                            Status::OutOfRange,
                    "an empty range is InvArgs and one past the end of the last run OutOfRange");
        EXPECT_TRUE(vmo->commit_range(0, 3 * PAGE_SIZE) == Status::Ok &&
                        vmo->commit_range(3 * PAGE_SIZE, PAGE_SIZE) == Status::OutOfRange,
                    "committing checks the bounds of all the runs and allocates nothing");
    }

    KTEST(VmoRuns, RefusesWhatIsNotARun) {
        FourFrames frames;
        ASSERT_TRUE(frames.ok(), "four frames are allocated");
        object::KernelHandle<object::VmoDispatcher> window;

        EXPECT_TRUE(make({}, window) == Status::InvArgs, "no run at all is InvArgs");

        auto const good = mm::PhysRun{.base = frames.phys(0), .size = PAGE_SIZE};
        auto const refused = [&](mm::PhysRun const bad) -> Status {
            auto const runs = std::array{good, bad};
            object::KernelHandle<object::VmoDispatcher> none;
            return make(runs, none);
        };
        EXPECT_TRUE(refused({.base = frames.phys(2), .size = 0}) == Status::InvArgs,
                    "an empty run is InvArgs, though the run before it is good");
        EXPECT_TRUE(refused({.base = PhysAddr{}, .size = PAGE_SIZE}) == Status::InvArgs,
                    "a run at address 0 is InvArgs");
        auto const top = PhysAddr{~usize{0} & ~(PAGE_SIZE - 1)};
        EXPECT_TRUE(refused({.base = top, .size = 2 * PAGE_SIZE}) == Status::InvArgs,
                    "a run that runs past the top of memory is InvArgs");
        // Whether a run is whole pages is not the object's to ask: a window onto one run may begin
        // and end inside a page, and whoever maps one holds itself to whole pages.
        object::KernelHandle<object::VmoDispatcher> inside;
        auto const partial =
            std::array{good, mm::PhysRun{.base = frames.phys(2) + 1, .size = PAGE_SIZE + 1}};
        EXPECT_TRUE(make(partial, inside) == Status::Ok,
                    "a run that does not begin or end on a page is the creator's to answer for");
    }

    KTEST(VmoRuns, KeepsAtMostOneRunPerCpu) {
        FourFrames frames;
        ASSERT_TRUE(frames.ok(), "four frames are allocated");

        // Runs are not checked against one another, so one page can stand for all of them.
        auto runs = std::array<mm::PhysRun, mm::VmObjectPhysical::MAX_RUNS + 1>{};
        runs.fill({.base = frames.phys(0), .size = PAGE_SIZE});
        auto const fits = std::span<mm::PhysRun const>{runs}.first(mm::VmObjectPhysical::MAX_RUNS);

        object::KernelHandle<object::VmoDispatcher> window;
        EXPECT_TRUE(make(fits, window) == Status::Ok, "as many runs as the object keeps are made");
        ASSERT_TRUE(window.dispatcher() != nullptr, "the window is made");
        EXPECT_EQ(window.dispatcher()->vmo()->size(), mm::VmObjectPhysical::MAX_RUNS * PAGE_SIZE);

        object::KernelHandle<object::VmoDispatcher> none;
        EXPECT_TRUE(make(runs, none) == Status::InvArgs,
                    "one run more than the object keeps is InvArgs");
    }

    KTEST(VmoRuns, MapsEveryRunInOrder) {
        FourFrames frames;
        ASSERT_TRUE(frames.ok(), "four frames are allocated");

        ustl::Arc<mm::VmAspace> aspace;
        ASSERT_OK(mm::VmAspace::create(USER_ASPACE_BASE, USER_ASPACE_RESTRICTED_SIZE,
                                       mm::VmasKind::User, mm::VmasFlags::None, "vmoruns.test",
                                       &aspace),
                  "an address space is made");

        auto const runs = std::array{
            mm::PhysRun{.base = frames.phys(0), .size = PAGE_SIZE},
            mm::PhysRun{.base = frames.phys(2), .size = 2 * PAGE_SIZE},
        };
        object::KernelHandle<object::VmoDispatcher> window;
        object::KernelHandle<object::VmaDispatcher> region;
        auto region_rights = Rights::None;
        ASSERT_OK(make(runs, window), "a VMO of two runs is made");
        ASSERT_OK(object::VmaDispatcher::create(aspace->root_vma(), region, region_rights),
                  "a region is made");

        // No MapRange: a physical VMO is installed whole whatever is asked.
        auto const whole =
            region.dispatcher()->map(OPTIONS, 0, *window.dispatcher(), 0, 3 * PAGE_SIZE, "whole");
        ASSERT_TRUE(whole.is_ok(), "the whole VMO is mapped");
        auto const want = std::array{frames.phys(0), frames.phys(2), frames.phys(3)};
        auto in_order = true;
        for (auto page = usize{0}; page < want.size(); ++page) {
            auto const entry = entry_at(*aspace, whole->base() + page * PAGE_SIZE);
            in_order = in_order && entry.present && entry.pa == want[page] &&
                       !!(entry.flags & mm::MmuFlags::Readable) &&
                       !!(entry.flags & mm::MmuFlags::User) &&
                       !(entry.flags & mm::MmuFlags::Writable);
        }
        EXPECT_TRUE(in_order,
                    "each page is in the page tables at once, on the frame of its run, in run "
                    "order, readable, for the user and not writable");

        // From B's offset: B's frames, which a mapping that forgot where in
        // the VMO it starts would answer with A's.
        auto const tail = region.dispatcher()->map(OPTIONS, 0, *window.dispatcher(), PAGE_SIZE,
                                                   2 * PAGE_SIZE, "tail");
        ASSERT_TRUE(tail.is_ok(), "the second run alone is mapped");
        EXPECT_TRUE(entry_at(*aspace, tail->base()).pa == frames.phys(2) &&
                        entry_at(*aspace, tail->base() + PAGE_SIZE).pa == frames.phys(3),
                    "a mapping that starts at B's offset holds B's frames");

        EXPECT_TRUE(aspace->destroy() == Status::Ok, "the address space is destroyed");
    }

    KTEST(VmoRuns, MapsCachedOnlyWhenTheCreatorSaysSo) {
        FourFrames frames;
        ASSERT_TRUE(frames.ok(), "four frames are allocated");
        auto const above = page_above_ram();
        if (above == PhysAddr{0}) {
            KTEST_SKIP("no page above all RAM to stand for a device");
        }

        ustl::Arc<mm::VmAspace> aspace;
        ASSERT_OK(mm::VmAspace::create(USER_ASPACE_BASE, USER_ASPACE_RESTRICTED_SIZE,
                                       mm::VmasKind::User, mm::VmasFlags::None, "vmoruns.test",
                                       &aspace),
                  "an address space is made");
        object::KernelHandle<object::VmaDispatcher> region;
        auto region_rights = Rights::None;
        ASSERT_OK(object::VmaDispatcher::create(aspace->root_vma(), region, region_rights),
                  "a region is made");

        auto const ram = std::array{
            mm::PhysRun{.base = frames.phys(0), .size = PAGE_SIZE},
            mm::PhysRun{.base = frames.phys(2), .size = PAGE_SIZE},
        };
        auto const device = std::array{
            mm::PhysRun{.base = above, .size = PAGE_SIZE},
            mm::PhysRun{.base = above + 2 * PAGE_SIZE, .size = PAGE_SIZE},
        };

        constexpr auto CACHED = mm::VmoFlags::Pinned | mm::VmoFlags::Cached;
        constexpr auto PLAIN = mm::VmoFlags::Pinned;
        object::KernelHandle<object::VmoDispatcher> ram_cached;
        object::KernelHandle<object::VmoDispatcher> ram_plain;
        object::KernelHandle<object::VmoDispatcher> device_plain;
        object::KernelHandle<object::VmoDispatcher> device_cached;
        ASSERT_TRUE(make(ram, ram_cached, CACHED) == Status::Ok &&
                        make(ram, ram_plain, PLAIN) == Status::Ok &&
                        make(device, device_plain, PLAIN) == Status::Ok &&
                        make(device, device_cached, CACHED) == Status::Ok,
                    "windows of RAM and of device memory are made, with and without Cached");

        EXPECT_TRUE(cache_of(*aspace, *region.dispatcher(), *ram_cached.dispatcher()) ==
                        Cache::Cached,
                    "RAM given Cached maps cached, as the kernel maps those frames");
        EXPECT_TRUE(cache_of(*aspace, *region.dispatcher(), *ram_plain.dispatcher()) ==
                        Cache::Uncached,
                    "a window not given Cached maps uncached, RAM or not");
        EXPECT_TRUE(cache_of(*aspace, *region.dispatcher(), *device_plain.dispatcher()) ==
                        Cache::Uncached,
                    "device memory not given Cached maps uncached");
        EXPECT_TRUE(cache_of(*aspace, *region.dispatcher(), *device_cached.dispatcher()) ==
                        Cache::Cached,
                    "Cached is the creator's word, and the kernel does not second-guess it");

        EXPECT_TRUE(aspace->destroy() == Status::Ok, "the address space is destroyed");
    }
} // namespace
} // namespace ours
