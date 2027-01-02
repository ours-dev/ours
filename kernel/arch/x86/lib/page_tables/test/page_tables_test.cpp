/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#include <page_tables/mmu_format.hpp>
#include <page_tables/page_tables.hpp>

#include <array>
#include <deque>
#include <map>
#include <vector>

#include <arch/paging.hpp>
#include <gtest/gtest.h>

namespace {
using arch::paging::MmuFlags;
using ours::Status;
using page_tables::HarvestRuns;
using page_tables::Mapping;
using page_tables::MmuFormat;
using page_tables::PageTableLevel;
using page_tables::PhysAddr;
using page_tables::PteVal;
using page_tables::RemapFlush;
using page_tables::VirtAddr;

constexpr usize KB = 1024;
constexpr usize MB = 1024 * KB;
constexpr usize GB = 1024 * MB;

constexpr auto RWX = MmuFlags::Readable | MmuFlags::Writable | MmuFlags::Executable;
constexpr auto USER_RWX = RWX | MmuFlags::User;

/// A table as the hardware sees it: 512 entries, page aligned.
struct alignas(4 * KB) Table {
    std::array<PteVal, X86_MAX_PTES> entries{};
};

/// Every table made for a test, so that a table's address stays valid for
/// as long as the test runs.
class Arena {
  public:
    auto make() -> PhysAddr {
        return PhysAddr{reinterpret_cast<usize>(m_tables.emplace_back().entries.data())};
    }

  private:
    std::deque<Table> m_tables;
};

/// Tables set aside for 2 MiB leaves, by the table that holds the leaf: the
/// arch::paging::TableDeposits the paging engine takes, and what HostTable's
/// deposit hooks forward to, so that the two can be run on the same tables.
class HostDeposits {
  public:
    explicit HostDeposits(Arena *arena) : m_arena(arena) {}

    auto reserve(PhysAddr const owner) -> bool {
        m_held[owner].push_back(m_arena->make());
        return true;
    }

    auto withdraw(PhysAddr const owner) -> PhysAddr {
        auto &held = m_held[owner];
        if (held.empty()) {
            ADD_FAILURE() << "no table set aside with " << std::hex << std::to_underlying(owner);
            return m_arena->make();
        }
        auto const table = held.back();
        held.pop_back();
        return table;
    }

    auto discard(PhysAddr const owner) -> void {
        auto _ = withdraw(owner);
    }

    auto discard_all(PhysAddr const owner) -> void {
        m_held.erase(owner);
    }

    [[nodiscard]]
    auto held() const -> usize {
        usize count = 0;
        for (auto const &[owner, tables]: m_held) {
            count += tables.size();
        }
        return count;
    }

  private:
    Arena *m_arena;
    std::map<PhysAddr, std::vector<PhysAddr>> m_held;
};
static_assert(arch::paging::TableDeposits<HostDeposits>);

/// A page table in host memory, whose physical addresses are the host's own:
/// a table's address is where it is. The walks' contract, filled in the
/// simplest way it can be, with the kernel's own entry format.
class HostTable final: public page_tables::X86PageTableImpl<HostTable> {
    friend class page_tables::X86PageTableImpl<HostTable>;

  public:
    explicit HostTable(bool const splits = false)
        : m_deposits(&m_arena), m_root(m_arena.make()), m_splits(splits) {}

    using X86PageTableImpl::free_tables;
    using X86PageTableImpl::harvest_accessed;
    using X86PageTableImpl::map;
    using X86PageTableImpl::map_frames;
    using X86PageTableImpl::protect;
    using X86PageTableImpl::prune_empty_path;
    using X86PageTableImpl::query;
    using X86PageTableImpl::remap_one;
    using X86PageTableImpl::second_level_empty;
    using X86PageTableImpl::try_harvest_single_pt;
    using X86PageTableImpl::try_unmap_single_pt;
    using X86PageTableImpl::unmap;

    /// Lets |count| more tables be allocated, and fails every one after.
    auto fail_allocations_after(usize const count) -> void {
        m_allocations_left = count;
    }

    /// What the paging engine's map takes as its allocator: the same tables,
    /// failing when this table's allocations do.
    [[nodiscard]]
    auto allocator() {
        return [this](usize, usize) { return allocate_table(); };
    }

    /// What the paging engine's free_tables() takes to give a table back.
    [[nodiscard]]
    auto deallocator() {
        return [this](PhysAddr const pa, usize) { free_table(pa); };
    }

    /// The tables given back so far.
    [[nodiscard]]
    auto freed() const -> usize {
        return m_freed;
    }

    /// The tables reclaimed by unmap() / prune_empty_path() / map() error undo so far.
    [[nodiscard]]
    auto reclaimed() const -> usize {
        return m_reclaimed;
    }

    /// Total tables allocated via allocate_table() or owner().
    [[nodiscard]]
    auto allocated() const -> usize {
        return m_allocated;
    }

    /// Live (allocated minus reclaimed/freed) tables below the root.
    [[nodiscard]]
    auto live_tables() const -> usize {
        return m_allocated - m_reclaimed - m_freed;
    }

    /// Optional observer invoked right before a new child table is published
    /// into a parent entry, allowing tests to verify split PTs are finalized
    /// before publication.
    using PublishObserver = void (*)(void *, PhysAddr child, page_tables::Pte const *entries);
    auto set_publish_observer(PublishObserver const fn, void *const ctx) -> void {
        m_publish_observer = fn;
        m_publish_ctx = ctx;
    }

    /// The root's entry at |at|.
    [[nodiscard]]
    auto root_entry(usize const at) const -> PteVal {
        return table(m_root)[at].value;
    }

    /// The table at |level| that |va| falls under, with a table made on the
    /// way down for every level above it that has none.
    auto owner(VirtAddr const va, PageTableLevel const level) -> PhysAddr {
        auto at = top_level();
        auto pa = m_root;
        while (at != level) {
            auto &slot = table(pa)[page_tables::index(at, va)].value;
            if (!page_tables::is_present(slot)) {
                auto const child = m_arena.make();
                m_allocated += 1;
                slot = MmuFormat::table_entry(child);
                if (at != top_level()) {
                    m_live[pa] += 1;
                }
            }
            pa = page_tables::address(slot);
            at = page_tables::lower(at);
        }
        return pa;
    }

    /// Writes a leaf at |level| mapping |va| to |pa| with |flags|, as a map
    /// would have: a 2 MiB one in a table that splits its large leaves with
    /// a table set aside for it.
    auto leaf(VirtAddr const va, PageTableLevel const level, PhysAddr const pa,
              MmuFlags const flags) -> void {
        auto const in = owner(va, level);
        auto &slot = table(in)[page_tables::index(level, va)].value;
        auto const was_present = page_tables::is_present(slot);
        slot = MmuFormat::leaf(pa, MmuFormat::leaf_bits(level, flags));
        if (!was_present && level != top_level()) {
            m_live[in] += 1;
        }
        if (level == PageTableLevel::PageDirectory && m_splits) {
            auto _ = m_deposits.reserve(in);
        }
    }

    /// 4 KiB leaves for |n| pages from |va|, to frames from |pa| on.
    auto small_leaves(VirtAddr const va, PhysAddr const pa, usize const n, MmuFlags const flags)
        -> void {
        for (usize i = 0; i < n; ++i) {
            leaf(va + i * PAGE_SIZE, PageTableLevel::PageTable, pa + i * PAGE_SIZE, flags);
        }
    }

    /// The raw entry of the leaf that maps |va|, or 0.
    [[nodiscard]]
    auto leaf_entry(VirtAddr const va) const -> PteVal {
        auto level = top_level();
        auto pa = m_root;
        for (;;) {
            auto const entry = table(pa)[page_tables::index(level, va)].value;
            if (!page_tables::is_present(entry)) {
                return 0;
            }
            if (page_tables::is_leaf(level, entry)) {
                return entry;
            }
            pa = page_tables::address(entry);
            level = page_tables::lower(level);
        }
    }

    [[nodiscard]]
    auto root_phys() const -> PhysAddr {
        return m_root;
    }

    [[nodiscard]]
    auto deposits() -> HostDeposits & {
        return m_deposits;
    }

  private:
    using Format = MmuFormat;

    static constexpr auto top_level() -> PageTableLevel {
        return PageTableLevel::PageMapLevel4;
    }

    [[nodiscard]]
    auto root() const -> PhysAddr {
        return m_root;
    }

    [[nodiscard]]
    static auto table(PhysAddr const pa) -> page_tables::Pte * {
        return reinterpret_cast<page_tables::Pte *>(pa);
    }

    [[nodiscard]]
    auto splits_large_leaves() const -> bool {
        return m_splits;
    }

    [[nodiscard]]
    auto reclaims_empty_tables() const -> bool {
        return m_splits;
    }

    auto table_add_live(PhysAddr const pa, usize const delta) -> void {
        m_live[pa] += delta;
    }

    auto table_sub_live(PhysAddr const pa, usize const delta) -> usize {
        auto &count = m_live[pa];
        EXPECT_GE(count, delta);
        count -= delta;
        return count;
    }

    [[nodiscard]]
    auto table_live_count(PhysAddr const pa) const -> usize {
        auto const it = m_live.find(pa);
        return it == m_live.end() ? 0 : it->second;
    }

    auto table_set_live(PhysAddr const pa, usize const count) -> void {
        m_live[pa] = count;
    }

    auto on_table_reclaimed(PhysAddr const pa) -> void {
        EXPECT_EQ(table_live_count(pa), 0U);
        m_reclaimed += 1;
    }

    auto publish_table_entry(page_tables::Pte &entry, PhysAddr const child) -> void {
        if (m_publish_observer != nullptr) {
            m_publish_observer(m_publish_ctx, child, table(child));
        }
        std::atomic_ref<PteVal>(entry.value)
            .store(MmuFormat::table_entry(child), std::memory_order_release);
    }

    auto withdraw_table(PhysAddr const owner) -> PhysAddr {
        m_allocated += 1;
        return m_deposits.withdraw(owner);
    }

    auto discard_table(PhysAddr const owner) -> void {
        m_deposits.discard(owner);
    }

    auto reserve_table(PhysAddr const owner) -> bool {
        return m_deposits.reserve(owner);
    }

    auto discard_all_tables(PhysAddr const owner) -> void {
        m_deposits.discard_all(owner);
    }

    auto free_table(PhysAddr) -> void {
        m_freed += 1;
    }

    auto allocate_table() -> PhysAddr {
        if (m_allocations_left == 0) {
            return PhysAddr{0};
        }
        m_allocations_left -= 1;
        m_allocated += 1;
        return m_arena.make();
    }

    Arena m_arena;
    HostDeposits m_deposits;
    std::map<PhysAddr, usize> m_live;
    PhysAddr m_root;
    bool m_splits;
    usize m_allocations_left = ~usize{0};
    usize m_allocated = 0;
    usize m_freed = 0;
    usize m_reclaimed = 0;
    PublishObserver m_publish_observer = nullptr;
    void *m_publish_ctx = nullptr;
};

using Engine =
    arch::paging::Paging<arch::paging::PagingDispatcher<PageTableLevel::PageMapLevel4>::Type>;

auto identity(PhysAddr const pa) -> VirtAddr {
    return VirtAddr{std::to_underlying(pa)};
}

/// What the kernel's PageTable made of the engine's result.
template <typename T>
auto status_of(ustl::Result<T, arch::paging::MapError> const &result) -> Status {
    if (result.is_ok()) {
        return Status::Ok;
    }
    switch (result.error()) {
        case arch::paging::MapError::InvArgs:
            return Status::InvArgs;
        case arch::paging::MapError::Existent:
            return Status::AlreadyExists;
        case arch::paging::MapError::NoMem:
            return Status::NoMemory;
    }
    return Status::InternalError;
}

TEST(Query, NothingMappedIsNone) {
    HostTable table;
    EXPECT_TRUE(table.query(VirtAddr{0x40'0000}).is_none());
}

TEST(Query, AFourKibLeafTranslatesTheOffsetWithinIt) {
    HostTable table;
    table.leaf(VirtAddr{0x40'1000}, PageTableLevel::PageTable, PhysAddr{0x1234'5000}, USER_RWX);

    auto const found = table.query(VirtAddr{0x40'1abc});
    ASSERT_TRUE(found.is_some());
    EXPECT_EQ(found.value().phys, PhysAddr{0x1234'5abcU});
    EXPECT_EQ(found.value().size, 4 * KB);
    EXPECT_EQ(found.value().flags, MmuFlags::Present | USER_RWX);
}

TEST(Query, ANeighbourInTheSameTableIsNone) {
    HostTable table;
    table.leaf(VirtAddr{0x40'1000}, PageTableLevel::PageTable, PhysAddr{0x1234'5000}, USER_RWX);
    EXPECT_TRUE(table.query(VirtAddr{0x40'2000}).is_none());
}

TEST(Query, LargeLeavesTranslateTheOffsetWithinThem) {
    HostTable table;
    table.leaf(VirtAddr{0x20'0000}, PageTableLevel::PageDirectory, PhysAddr{0x8000'0000},
               MmuFlags::Readable);
    table.leaf(VirtAddr{0x80'0000'0000}, PageTableLevel::PageDirectoryPointerTable,
               PhysAddr{0x1'0000'0000}, RWX);

    auto const two_mib = table.query(VirtAddr{0x20'0000} + 0x1'2345);
    ASSERT_TRUE(two_mib.is_some());
    EXPECT_EQ(two_mib.value().phys, PhysAddr{0x8000'0000U + 0x1'2345});
    EXPECT_EQ(two_mib.value().size, 2 * MB);
    EXPECT_EQ(two_mib.value().flags, MmuFlags::Present | MmuFlags::Readable);

    auto const one_gib = table.query(VirtAddr{0x80'0000'0000 + 0x1234'5678});
    ASSERT_TRUE(one_gib.is_some());
    EXPECT_EQ(one_gib.value().phys, PhysAddr{0x1'0000'0000U + 0x1234'5678});
    EXPECT_EQ(one_gib.value().size, 1 * GB);
}

/// The same tables, read by the paging engine's query and by this one, give
/// the same answer at every address tried: what the kernel's query_mapping()
/// returned before it moved here is what it returns now.
TEST(Query, AgreesWithTheEngine) {
    HostTable table;
    table.leaf(VirtAddr{0x40'0000}, PageTableLevel::PageTable, PhysAddr{0x10'0000}, USER_RWX);
    table.leaf(VirtAddr{0x40'1000}, PageTableLevel::PageTable, PhysAddr{0x30'0000}, MmuFlags::User);
    table.leaf(VirtAddr{0x60'0000}, PageTableLevel::PageDirectory, PhysAddr{0x4000'0000}, RWX);
    table.leaf(VirtAddr{0xc0'0000'0000}, PageTableLevel::PageDirectoryPointerTable,
               PhysAddr{0x8000'0000}, {});

    for (auto const raw_va:
         {0x0UL, 0x40'0000UL, 0x40'0fffUL, 0x40'1800UL, 0x40'2000UL, 0x60'0000UL, 0x7f'ffffUL,
          0x80'0000UL, 0xc0'0000'0000UL, 0xc0'3fff'ffffUL, 0xc0'4000'0000UL}) {
        auto const va = VirtAddr{raw_va};
        auto const engine = Engine::query(table.root_phys(), identity, va);
        auto const ours = table.query(va);
        ASSERT_EQ(engine.is_some(), ours.is_some()) << std::hex << std::to_underlying(va);
        if (ours.is_some()) {
            EXPECT_EQ(engine.value().phys, ours.value().phys) << std::hex << std::to_underlying(va);
            EXPECT_EQ(engine.value().size, ours.value().size) << std::hex << std::to_underlying(va);
            EXPECT_EQ(engine.value().flags, ours.value().flags)
                << std::hex << std::to_underlying(va);
        }
    }
}

TEST(Unmap, ClearsTheRangeAndNothingElse) {
    HostTable table;
    table.small_leaves(VirtAddr{0x40'0000}, PhysAddr{0x10'0000}, 8, USER_RWX);

    EXPECT_EQ(table.unmap(VirtAddr{0x40'2000}, 4), Status::Ok);
    for (usize i = 0; i < 8; ++i) {
        auto const mapped = table.query(VirtAddr{0x40'0000 + i * PAGE_SIZE}).is_some();
        EXPECT_EQ(mapped, i < 2 || i >= 6) << i;
    }
}

TEST(Unmap, CrossesATableBoundary) {
    HostTable table;
    table.small_leaves(VirtAddr{0x1f'e000}, PhysAddr{0x10'0000}, 4, USER_RWX);

    EXPECT_EQ(table.unmap(VirtAddr{0x1f'f000}, 2), Status::Ok);
    EXPECT_TRUE(table.query(VirtAddr{0x1f'e000}).is_some());
    EXPECT_TRUE(table.query(VirtAddr{0x1f'f000}).is_none());
    EXPECT_TRUE(table.query(VirtAddr{0x20'0000}).is_none());
    EXPECT_TRUE(table.query(VirtAddr{0x20'1000}).is_some());
}

TEST(Unmap, AHoleIsPassedOver) {
    HostTable table;
    table.leaf(VirtAddr{0x7f'f000}, PageTableLevel::PageTable, PhysAddr{0x10'0000}, USER_RWX);
    EXPECT_EQ(table.unmap(VirtAddr{0}, 0x800), Status::Ok);
    EXPECT_TRUE(table.query(VirtAddr{0x7f'f000}).is_none());
}

TEST(Unmap, AWholeLargeLeafGivesItsTableBack) {
    HostTable table(true);
    table.leaf(VirtAddr{0x60'0000}, PageTableLevel::PageDirectory, PhysAddr{0x4000'0000}, USER_RWX);
    ASSERT_EQ(table.deposits().held(), 1U);

    EXPECT_EQ(table.unmap(VirtAddr{0x60'0000}, 512), Status::Ok);
    EXPECT_TRUE(table.query(VirtAddr{0x60'0000}).is_none());
    EXPECT_EQ(table.deposits().held(), 0U);
}

TEST(Unmap, PartOfALargeLeafSplitsItIntoItsTable) {
    HostTable table(true);
    table.leaf(VirtAddr{0x60'0000}, PageTableLevel::PageDirectory, PhysAddr{0x4000'0000}, USER_RWX);

    EXPECT_EQ(table.unmap(VirtAddr{0x60'1000}, 1), Status::Ok);
    EXPECT_EQ(table.deposits().held(), 0U);
    EXPECT_TRUE(table.query(VirtAddr{0x60'1000}).is_none());
    for (auto const raw_va: {0x60'0000UL, 0x60'2000UL, 0x7f'f000UL}) {
        auto const va = VirtAddr{raw_va};
        auto const found = table.query(va);
        ASSERT_TRUE(found.is_some()) << std::hex << std::to_underlying(va);
        EXPECT_EQ(found.value().phys, PhysAddr{0x4000'0000U + (va - VirtAddr{0x60'0000})});
        EXPECT_EQ(found.value().size, 4 * KB);
        EXPECT_EQ(found.value().flags, MmuFlags::Present | USER_RWX);
    }
}

TEST(Unmap, PartOfALargeLeafWithoutDepositsIsInvArgs) {
    HostTable table;
    table.leaf(VirtAddr{0x60'0000}, PageTableLevel::PageDirectory, PhysAddr{0x4000'0000}, RWX);

    EXPECT_EQ(table.unmap(VirtAddr{0x60'1000}, 1), Status::InvArgs);
    auto const found = table.query(VirtAddr{0x60'1000});
    ASSERT_TRUE(found.is_some());
    EXPECT_EQ(found.value().size, 2 * MB);
}

TEST(Unmap, ARangeThatIsNotAlignedOrWrapsIsInvArgs) {
    HostTable table;
    EXPECT_EQ(table.unmap(VirtAddr{0x40'0800}, 1), Status::InvArgs);
    EXPECT_EQ(table.unmap(VirtAddr{~0_usize} - 0xfff, 2), Status::InvArgs);
    EXPECT_EQ(table.unmap(VirtAddr{0x40'0000}, 0), Status::Ok);
}

TEST(Protect, TakesPermissionsAwayAndNeverGivesOne) {
    HostTable table;
    table.leaf(VirtAddr{0x40'0000}, PageTableLevel::PageTable, PhysAddr{0x10'0000}, USER_RWX);
    table.leaf(VirtAddr{0x40'1000}, PageTableLevel::PageTable, PhysAddr{0x11'0000},
               MmuFlags::User | MmuFlags::Readable);

    EXPECT_EQ(table.protect(VirtAddr{0x40'0000}, 2, MmuFlags::Readable | MmuFlags::Writable),
              Status::Ok);
    EXPECT_EQ(table.query(VirtAddr{0x40'0000}).value().flags,
              MmuFlags::Present | MmuFlags::User | MmuFlags::Readable | MmuFlags::Writable);
    EXPECT_EQ(table.query(VirtAddr{0x40'1000}).value().flags,
              MmuFlags::Present | MmuFlags::User | MmuFlags::Readable);
}

TEST(Protect, PartOfALargeLeafSplitsItAndNarrowsOnlyThatPart) {
    HostTable table(true);
    table.leaf(VirtAddr{0x60'0000}, PageTableLevel::PageDirectory, PhysAddr{0x4000'0000}, USER_RWX);

    EXPECT_EQ(table.protect(VirtAddr{0x7f'f000}, 1, MmuFlags::Readable), Status::Ok);
    EXPECT_EQ(table.query(VirtAddr{0x7f'f000}).value().flags,
              MmuFlags::Present | MmuFlags::User | MmuFlags::Readable);
    EXPECT_EQ(table.query(VirtAddr{0x7f'e000}).value().flags, MmuFlags::Present | USER_RWX);
    EXPECT_EQ(table.query(VirtAddr{0x7f'e000}).value().size, 4 * KB);
}

/// What a harvest asked about, in order.
struct Visited {
    PhysAddr phys;
    usize size;

    auto operator==(Visited const &) const -> bool = default;
};

TEST(HarvestAccessed, ClearsTheBitOfEveryLeafItIsToldToAndNoOtherBit) {
    HostTable table;
    table.small_leaves(VirtAddr{0x40'0000}, PhysAddr{0x10'0000}, 2, USER_RWX);
    auto const before = table.leaf_entry(VirtAddr{0x40'1000});
    ASSERT_NE(before & MmuFormat::ACCESSED, 0U);

    std::vector<Visited> visited;
    auto visit = [&visited](PhysAddr const phys, usize const size) {
        visited.push_back({phys, size});
        return phys == PhysAddr{0x10'1000};
    };
    usize cleared = 0;
    EXPECT_EQ(table.harvest_accessed(VirtAddr{0x40'0000}, 2, visit, &cleared), Status::Ok);
    EXPECT_EQ(cleared, 1U);
    EXPECT_EQ(visited,
              (std::vector<Visited>{{PhysAddr{0x10'0000}, 4 * KB}, {PhysAddr{0x10'1000}, 4 * KB}}));
    EXPECT_EQ(table.leaf_entry(VirtAddr{0x40'1000}), before & ~MmuFormat::ACCESSED);
    EXPECT_NE(table.leaf_entry(VirtAddr{0x40'0000}) & MmuFormat::ACCESSED, 0U);
}

TEST(HarvestAccessed, ALeafWithoutTheBitIsNotAskedAbout) {
    HostTable table;
    table.small_leaves(VirtAddr{0x40'0000}, PhysAddr{0x10'0000}, 2, USER_RWX);
    auto take_all = [](PhysAddr, usize) { return true; };
    usize cleared = 0;
    ASSERT_EQ(table.harvest_accessed(VirtAddr{0x40'0000}, 1, take_all, &cleared), Status::Ok);

    usize asked = 0;
    auto count = [&asked](PhysAddr, usize) {
        asked += 1;
        return true;
    };
    EXPECT_EQ(table.harvest_accessed(VirtAddr{0x40'0000}, 2, count, &cleared), Status::Ok);
    EXPECT_EQ(asked, 1U);
    EXPECT_EQ(cleared, 1U);
}

TEST(HarvestAccessed, ALargeLeafIsAskedAboutOnceWithItsSize) {
    HostTable table(true);
    table.leaf(VirtAddr{0x60'0000}, PageTableLevel::PageDirectory, PhysAddr{0x4000'0000}, USER_RWX);

    std::vector<Visited> visited;
    auto visit = [&visited](PhysAddr const phys, usize const size) {
        visited.push_back({phys, size});
        return true;
    };
    usize cleared = 0;
    EXPECT_EQ(table.harvest_accessed(VirtAddr{0x60'0000}, 512, visit, &cleared), Status::Ok);
    EXPECT_EQ(visited, (std::vector<Visited>{{PhysAddr{0x4000'0000}, 2 * MB}}));
    EXPECT_EQ(cleared, 1U);
    EXPECT_EQ(table.leaf_entry(VirtAddr{0x60'0000}) & MmuFormat::ACCESSED, 0U);
    EXPECT_EQ(table.query(VirtAddr{0x60'0000}).value().size, 2 * MB);
}

TEST(HarvestAccessed, RecordsExactClearedRunsCoalescesAndFlagsOverflow) {
    HostTable table(true);
    table.small_leaves(VirtAddr{0x40'0000}, PhysAddr{0x10'0000}, 12, USER_RWX);

    // Clear page 4 ahead of time so the main pass sees a leaf with ACCESSED == 0.
    auto take_all = [](PhysAddr, usize) { return true; };
    usize pre_cleared = 0;
    ASSERT_EQ(table.harvest_accessed(VirtAddr{0x40'4000}, 1, take_all, &pre_cleared), Status::Ok);
    ASSERT_EQ(pre_cleared, 1U);

    // Accept indices {1, 2}, {5}, and {8, 9, 10}; reject {0, 3, 6, 7, 11}.
    auto accept_selected = [](PhysAddr const phys, usize) {
        auto const idx = (phys - PhysAddr{0x10'0000}) / PAGE_SIZE;
        return idx == 1 || idx == 2 || idx == 5 || (idx >= 8 && idx <= 10);
    };
    usize cleared = 0;
    HarvestRuns runs{};
    auto const fast =
        table.try_harvest_single_pt(VirtAddr{0x40'0000}, 12, accept_selected, &cleared, &runs);
    ASSERT_TRUE(fast.is_some());
    EXPECT_EQ(*fast, Status::Ok);
    EXPECT_EQ(cleared, 6U);
    EXPECT_FALSE(runs.overflow);
    EXPECT_EQ(runs.total_pages, 6U);
    ASSERT_EQ(runs.count, 3U);
    EXPECT_EQ(runs.runs[0].va, VirtAddr{0x40'1000});
    EXPECT_EQ(runs.runs[0].pages, 2U);
    EXPECT_EQ(runs.runs[1].va, VirtAddr{0x40'5000});
    EXPECT_EQ(runs.runs[1].pages, 1U);
    EXPECT_EQ(runs.runs[2].va, VirtAddr{0x40'8000});
    EXPECT_EQ(runs.runs[2].pages, 3U);

    // Clearing 5 disjoint leaves exceeds MAX_RUNS (4) and sets overflow while
    // keeping total_pages accurate.
    table.small_leaves(VirtAddr{0x80'0000}, PhysAddr{0x20'0000}, 10, USER_RWX);
    auto accept_even = [](PhysAddr const phys, usize) {
        auto const idx = (phys - PhysAddr{0x20'0000}) / PAGE_SIZE;
        return (idx % 2) == 0;
    };
    EXPECT_EQ(table.harvest_accessed(VirtAddr{0x80'0000}, 10, accept_even, &cleared, &runs),
              Status::Ok);
    EXPECT_EQ(cleared, 5U);
    EXPECT_TRUE(runs.overflow);
    EXPECT_EQ(runs.total_pages, 5U);
    EXPECT_EQ(runs.count, HarvestRuns::MAX_RUNS);

    // A 2 MiB large leaf records one 512-page run at its base virtual address.
    table.leaf(VirtAddr{0x60'0000}, PageTableLevel::PageDirectory, PhysAddr{0x4000'0000}, USER_RWX);
    EXPECT_EQ(table.harvest_accessed(VirtAddr{0x60'0000}, 512, take_all, &cleared, &runs),
              Status::Ok);
    EXPECT_EQ(cleared, 1U);
    EXPECT_FALSE(runs.overflow);
    EXPECT_EQ(runs.total_pages, 512U);
    ASSERT_EQ(runs.count, 1U);
    EXPECT_EQ(runs.runs[0].va, VirtAddr{0x60'0000});
    EXPECT_EQ(runs.runs[0].pages, 512U);
}

/// The same tables and the same calls, one run by the paging engine and one
/// by the walks here, end the same: every page of the region maps the same
/// entry, bit for bit, the calls answer the same, and the same tables are
/// set aside. What the kernel's unmap and protect did before they moved here
/// is what they do now.
TEST(UnmapAndProtect, AgreeWithTheEngine) {
    for (bool const splits: {false, true}) {
        HostTable engine(splits);
        HostTable ours(splits);
        for (auto *table: {&engine, &ours}) {
            table->small_leaves(VirtAddr{0x40'0000}, PhysAddr{0x10'0000}, 32, USER_RWX);
            table->leaf(VirtAddr{0x60'0000}, PageTableLevel::PageDirectory, PhysAddr{0x4000'0000},
                        USER_RWX);
            table->leaf(VirtAddr{0x80'0000}, PageTableLevel::PageDirectory, PhysAddr{0x4020'0000},
                        RWX);
            table->leaf(VirtAddr{0xa0'0000}, PageTableLevel::PageDirectory, PhysAddr{0x4040'0000},
                        USER_RWX);
        }

        struct Call {
            bool unmap;
            VirtAddr va;
            usize n;
            MmuFlags flags;
        };
        auto const calls = std::array{
            Call{.unmap = true, .va = VirtAddr{0x40'3000}, .n = 4, .flags = {}},
            Call{
                .unmap = false, .va = VirtAddr{0x40'f000}, .n = 0x200, .flags = MmuFlags::Readable},
            Call{.unmap = true, .va = VirtAddr{0x80'1000}, .n = 2, .flags = {}},
            Call{.unmap = true, .va = VirtAddr{0xa0'0000}, .n = 512, .flags = {}},
            Call{.unmap = false,
                 .va = VirtAddr{0x7f'0000},
                 .n = 0x20,
                 .flags = MmuFlags::Executable},
            Call{.unmap = true, .va = VirtAddr{0x3f'f000}, .n = 0x300, .flags = {}},
        };
        for (auto const &call: calls) {
            auto const expected = [&] {
                if (call.unmap && splits) {
                    return status_of(Engine::unmap(engine.root_phys(), identity, engine.deposits(),
                                                   call.va, call.n));
                }
                if (call.unmap) {
                    return status_of(Engine::unmap(engine.root_phys(), identity, call.va, call.n));
                }
                if (splits) {
                    return status_of(Engine::protect(engine.root_phys(), identity,
                                                     engine.deposits(), call.va, call.n,
                                                     call.flags));
                }
                return status_of(
                    Engine::protect(engine.root_phys(), identity, call.va, call.n, call.flags));
            }();
            auto const actual = [&] {
                if (call.unmap) {
                    return ours.unmap(call.va, call.n);
                }
                return ours.protect(call.va, call.n, call.flags);
            }();
            EXPECT_EQ(expected, actual)
                << std::hex << std::to_underlying(call.va) << " splits " << splits;
        }

        for (VirtAddr va{0x3f'0000}; va < VirtAddr{0xc0'0000}; va += PAGE_SIZE) {
            ASSERT_EQ(engine.leaf_entry(va), ours.leaf_entry(va))
                << std::hex << std::to_underlying(va) << " splits " << splits;
        }
        EXPECT_EQ(engine.deposits().held(), ours.deposits().held()) << "splits " << splits;
    }
}

constexpr auto ERROR_UNDO =
    arch::paging::MapOptions::ErrorIfExisting | arch::paging::MapOptions::UndoOnFailure;
constexpr auto ERROR_KEEP =
    arch::paging::MapOptions::ErrorIfExisting | arch::paging::MapOptions::KeepOnFailure;
constexpr auto SKIP_UNDO =
    arch::paging::MapOptions::SkipIfExisting | arch::paging::MapOptions::UndoOnFailure;
constexpr auto OVERWRITE_UNDO =
    arch::paging::MapOptions::OverwriteIfExisting | arch::paging::MapOptions::UndoOnFailure;

/// The size of the leaf that maps |va|, or 0.
auto leaf_size(HostTable const &table, VirtAddr const va) -> usize {
    auto const found = table.query(va);
    if (found.is_none()) {
        return 0;
    }
    return found.value().size;
}

/// The physical address |va| translates to, or 0.
auto phys(HostTable const &table, VirtAddr const va) -> PhysAddr {
    auto const found = table.query(va);
    if (found.is_none()) {
        return PhysAddr{};
    }
    return found.value().phys;
}

TEST(Map, TakesTheLargestLeafEachStepAllows) {
    HostTable table;
    usize mapped = 0;
    // From a page before a 2 MiB boundary to a page after the next but one,
    // with the frames at the same offset from a 2 MiB boundary.
    EXPECT_EQ(table.map(VirtAddr{0x3f'f000}, PhysAddr{0x13f'f000}, 1 + 1024 + 1, USER_RWX,
                        ERROR_UNDO, &mapped),
              Status::Ok);
    EXPECT_EQ(mapped, 1026U);
    EXPECT_EQ(leaf_size(table, VirtAddr{0x3f'f000}), 4 * KB);
    EXPECT_EQ(leaf_size(table, VirtAddr{0x40'0000}), 2 * MB);
    EXPECT_EQ(leaf_size(table, VirtAddr{0x60'0000}), 2 * MB);
    EXPECT_EQ(leaf_size(table, VirtAddr{0x80'0000}), 4 * KB);
    EXPECT_EQ(phys(table, VirtAddr{0x61'2345}), PhysAddr{0x161'2345U});
    EXPECT_EQ(table.query(VirtAddr{0x80'0000}).value().flags, MmuFlags::Present | USER_RWX);
}

TEST(Map, AGibRangeIsOneLeafWithoutDepositsAndTwoMibLeavesWith) {
    HostTable plain;
    EXPECT_EQ(
        plain.map(VirtAddr{1 * GB}, PhysAddr{2 * GB}, GB / PAGE_SIZE, RWX, ERROR_UNDO, nullptr),
        Status::Ok);
    EXPECT_EQ(leaf_size(plain, VirtAddr{1 * GB + 5 * MB}), 1 * GB);

    HostTable splits(true);
    EXPECT_EQ(
        splits.map(VirtAddr{1 * GB}, PhysAddr{2 * GB}, GB / PAGE_SIZE, RWX, ERROR_UNDO, nullptr),
        Status::Ok);
    EXPECT_EQ(leaf_size(splits, VirtAddr{1 * GB + 5 * MB}), 2 * MB);
    EXPECT_EQ(splits.deposits().held(), 512U);
}

TEST(Map, ErrorIfExistingKeepSaysHowFarItGot) {
    HostTable table;
    table.leaf(VirtAddr{0x40'2000}, PageTableLevel::PageTable, PhysAddr{0x99'0000}, USER_RWX);
    usize mapped = 0;
    EXPECT_EQ(table.map(VirtAddr{0x40'0000}, PhysAddr{0x10'0000}, 4, USER_RWX, ERROR_KEEP, &mapped),
              Status::AlreadyExists);
    EXPECT_EQ(mapped, 2U);
    EXPECT_EQ(phys(table, VirtAddr{0x40'1000}), PhysAddr{0x10'1000U});
    EXPECT_EQ(phys(table, VirtAddr{0x40'2000}), PhysAddr{0x99'0000U});
    EXPECT_TRUE(table.query(VirtAddr{0x40'3000}).is_none());
}

TEST(Map, ErrorIfExistingUndoLeavesNothingOfTheCall) {
    HostTable table;
    table.leaf(VirtAddr{0x40'2000}, PageTableLevel::PageTable, PhysAddr{0x99'0000}, USER_RWX);
    usize mapped = 7;
    EXPECT_EQ(table.map(VirtAddr{0x40'0000}, PhysAddr{0x10'0000}, 4, USER_RWX, ERROR_UNDO, &mapped),
              Status::AlreadyExists);
    EXPECT_EQ(mapped, 0U);
    EXPECT_TRUE(table.query(VirtAddr{0x40'0000}).is_none());
    EXPECT_TRUE(table.query(VirtAddr{0x40'1000}).is_none());
    EXPECT_EQ(phys(table, VirtAddr{0x40'2000}), PhysAddr{0x99'0000U});
}

TEST(Map, SkipIfExistingMapsAroundWhatIsThere) {
    HostTable table;
    table.leaf(VirtAddr{0x40'2000}, PageTableLevel::PageTable, PhysAddr{0x99'0000}, USER_RWX);
    usize mapped = 0;
    EXPECT_EQ(table.map(VirtAddr{0x40'0000}, PhysAddr{0x10'0000}, 4, USER_RWX, SKIP_UNDO, &mapped),
              Status::Ok);
    EXPECT_EQ(mapped, 4U);
    EXPECT_EQ(phys(table, VirtAddr{0x40'2000}), PhysAddr{0x99'0000U});
    EXPECT_EQ(phys(table, VirtAddr{0x40'3000}), PhysAddr{0x10'3000U});
}

TEST(Map, OverwriteIfExistingWritesOver) {
    HostTable table;
    table.leaf(VirtAddr{0x40'2000}, PageTableLevel::PageTable, PhysAddr{0x99'0000},
               MmuFlags::Readable);
    EXPECT_EQ(
        table.map(VirtAddr{0x40'0000}, PhysAddr{0x10'0000}, 4, USER_RWX, OVERWRITE_UNDO, nullptr),
        Status::Ok);
    EXPECT_EQ(phys(table, VirtAddr{0x40'2000}), PhysAddr{0x10'2000U});
    EXPECT_EQ(table.query(VirtAddr{0x40'2000}).value().flags, MmuFlags::Present | USER_RWX);
}

TEST(Map, OverwriteSplitsALargeLeafItCoversInPart) {
    HostTable table(true);
    table.leaf(VirtAddr{0x60'0000}, PageTableLevel::PageDirectory, PhysAddr{0x4000'0000}, USER_RWX);
    EXPECT_EQ(table.map(VirtAddr{0x60'1000}, PhysAddr{0x10'0000}, 1, RWX, OVERWRITE_UNDO, nullptr),
              Status::Ok);
    EXPECT_EQ(table.deposits().held(), 0U);
    EXPECT_EQ(phys(table, VirtAddr{0x60'1000}), PhysAddr{0x10'0000U});
    EXPECT_EQ(phys(table, VirtAddr{0x60'2000}), PhysAddr{0x4000'2000U});
    EXPECT_EQ(leaf_size(table, VirtAddr{0x60'2000}), 4 * KB);
}

TEST(Map, NoMemoryPartWayIsUndoneOrKept) {
    // The first page needs three tables below the root; the second, past a
    // 2 MiB boundary, one more, which is not there.
    HostTable undo;
    undo.fail_allocations_after(3);
    usize mapped = 7;
    EXPECT_EQ(undo.map(VirtAddr{0x1f'f000}, PhysAddr{0x10'0000}, 2, RWX, ERROR_UNDO, &mapped),
              Status::NoMemory);
    EXPECT_EQ(mapped, 0U);
    EXPECT_TRUE(undo.query(VirtAddr{0x1f'f000}).is_none());

    HostTable keep;
    keep.fail_allocations_after(3);
    EXPECT_EQ(keep.map(VirtAddr{0x1f'f000}, PhysAddr{0x10'0000}, 2, RWX, ERROR_KEEP, &mapped),
              Status::NoMemory);
    EXPECT_EQ(mapped, 1U);
    EXPECT_EQ(phys(keep, VirtAddr{0x1f'f000}), PhysAddr{0x10'0000U});
}

TEST(Map, AskingForWhatCannotBeIsInvArgs) {
    HostTable table;
    auto const both = arch::paging::MapOptions::ErrorIfExisting |
                      arch::paging::MapOptions::SkipIfExisting |
                      arch::paging::MapOptions::UndoOnFailure;
    EXPECT_EQ(table.map(VirtAddr{0x40'0000}, PhysAddr{0x10'0000}, 1, RWX, both, nullptr),
              Status::InvArgs);
    EXPECT_EQ(table.map(VirtAddr{0x40'0800}, PhysAddr{0x10'0000}, 1, RWX, ERROR_UNDO, nullptr),
              Status::InvArgs);
    EXPECT_EQ(table.map(VirtAddr{0x40'0000}, PhysAddr{0x10'0800}, 1, RWX, ERROR_UNDO, nullptr),
              Status::InvArgs);
    EXPECT_EQ(table.map(VirtAddr{0x40'0000}, PhysAddr{1_usize << 52}, 1, RWX, ERROR_UNDO, nullptr),
              Status::InvArgs);
    EXPECT_EQ(table.map(VirtAddr{0x40'0000}, PhysAddr{0x10'0000}, 0, RWX, ERROR_UNDO, nullptr),
              Status::Ok);
}

TEST(MapFrames, MapsEachPageToItsOwnFrame) {
    HostTable table;
    auto const frames = std::array<PhysAddr, 4>{PhysAddr{0xa0'0000}, PhysAddr{0x50'0000},
                                                PhysAddr{0x30'0000}, PhysAddr{0x70'0000}};
    usize mapped = 0;
    EXPECT_EQ(
        table.map_frames(VirtAddr{0x1f'e000}, frames.data(), 4, USER_RWX, ERROR_UNDO, &mapped),
        Status::Ok);
    EXPECT_EQ(mapped, 4U);
    for (usize i = 0; i < 4; ++i) {
        EXPECT_EQ(phys(table, VirtAddr{0x1f'e000 + i * PAGE_SIZE}), frames[i]) << i;
        EXPECT_EQ(leaf_size(table, VirtAddr{0x1f'e000 + i * PAGE_SIZE}), 4 * KB) << i;
    }
}

TEST(MapFrames, SkipStepsOverALargeLeafAndItsFrames) {
    HostTable table;
    table.leaf(VirtAddr{0x60'0000}, PageTableLevel::PageDirectory, PhysAddr{0x4000'0000}, RWX);
    std::vector<PhysAddr> frames(514);
    for (usize i = 0; i < frames.size(); ++i) {
        frames[i] = PhysAddr{0x1'0000'0000 + i * 2 * PAGE_SIZE};
    }
    EXPECT_EQ(table.map_frames(VirtAddr{0x5f'f000}, frames.data(), 514, RWX, SKIP_UNDO, nullptr),
              Status::Ok);
    EXPECT_EQ(phys(table, VirtAddr{0x5f'f000}), frames[0]);
    EXPECT_EQ(phys(table, VirtAddr{0x60'0000}), PhysAddr{0x4000'0000U});
    EXPECT_EQ(phys(table, VirtAddr{0x80'0000}), frames[513]);
}

/// The same tables and the same maps, one run by the paging engine and one by
/// the walks here, end the same: what each call answered and said it mapped,
/// every page's entry, bit for bit, and the tables set aside.
TEST(Map, AgreesWithTheEngine) {
    for (bool const splits: {false, true}) {
        HostTable engine(splits);
        HostTable ours(splits);
        for (auto *table: {&engine, &ours}) {
            table->small_leaves(VirtAddr{0x40'4000}, PhysAddr{0x99'0000}, 2, MmuFlags::Readable);
            table->leaf(VirtAddr{0x80'0000}, PageTableLevel::PageDirectory, PhysAddr{0x4020'0000},
                        RWX);
        }
        std::vector<PhysAddr> frames(40);
        for (usize i = 0; i < frames.size(); ++i) {
            frames[i] = PhysAddr{0x7000'0000 + (frames.size() - i) * PAGE_SIZE};
        }

        struct Call {
            VirtAddr va;
            PhysAddr pa; // 0: the frames above
            usize n;
            arch::paging::MapOptions options;
        };
        auto const calls = std::array{
            Call{.va = VirtAddr{0x40'0000},
                 .pa = PhysAddr{0x10'0000},
                 .n = 8,
                 .options = ERROR_KEEP},
            Call{
                .va = VirtAddr{0x40'0000}, .pa = PhysAddr{0x10'0000}, .n = 8, .options = SKIP_UNDO},
            Call{.va = VirtAddr{0x40'2000},
                 .pa = PhysAddr{0x20'0000},
                 .n = 4,
                 .options = OVERWRITE_UNDO},
            Call{.va = VirtAddr{0x3f'f000},
                 .pa = PhysAddr{0x5ff'f000},
                 .n = 0x402,
                 .options = ERROR_UNDO},
            Call{.va = VirtAddr{0x7f'e000}, .pa = PhysAddr{}, .n = 40, .options = SKIP_UNDO},
            Call{.va = VirtAddr{0x80'4000},
                 .pa = PhysAddr{0x30'0000},
                 .n = 2,
                 .options = OVERWRITE_UNDO},
            Call{.va = VirtAddr{0x1'0000'0000},
                 .pa = PhysAddr{0x1'0000'0000},
                 .n = 0x40001,
                 .options = ERROR_UNDO},
            Call{.va = VirtAddr{0x7f'e000}, .pa = PhysAddr{}, .n = 40, .options = ERROR_UNDO},
        };
        auto const allocator = engine.allocator();
        for (auto const &call: calls) {
            usize engine_mapped = 0;
            auto const expected = [&] {
                auto const flags = USER_RWX;
                if (call.pa == PhysAddr{} && splits) {
                    return status_of(Engine::map_frames(
                        engine.root_phys(), identity, allocator, engine.deposits(), call.va,
                        frames.data(), call.n, flags, call.options, &engine_mapped));
                }
                if (call.pa == PhysAddr{}) {
                    return status_of(Engine::map_frames(
                        engine.root_phys(), identity, allocator, arch::paging::NoDeposits{},
                        call.va, frames.data(), call.n, flags, call.options, &engine_mapped));
                }
                if (splits) {
                    return status_of(Engine::map(engine.root_phys(), identity, allocator,
                                                 engine.deposits(), call.va, call.pa, call.n, flags,
                                                 call.options, &engine_mapped));
                }
                return status_of(Engine::map(engine.root_phys(), identity, allocator, call.va,
                                             call.pa, call.n, flags, call.options, &engine_mapped));
            }();
            usize ours_mapped = 0;
            auto const actual = [&] {
                if (call.pa == PhysAddr{}) {
                    return ours.map_frames(call.va, frames.data(), call.n, USER_RWX, call.options,
                                           &ours_mapped);
                }
                return ours.map(call.va, call.pa, call.n, USER_RWX, call.options, &ours_mapped);
            }();
            EXPECT_EQ(expected, actual)
                << std::hex << std::to_underlying(call.va) << " splits " << splits;
            EXPECT_EQ(engine_mapped, ours_mapped)
                << std::hex << std::to_underlying(call.va) << " splits " << splits;
        }

        for (VirtAddr va{0x3f'0000}; va < VirtAddr{0xc0'0000}; va += PAGE_SIZE) {
            ASSERT_EQ(engine.leaf_entry(va), ours.leaf_entry(va))
                << std::hex << std::to_underlying(va) << " splits " << splits;
        }
        for (VirtAddr va{0x1'0000'0000}; va < VirtAddr{0x1'4000'2000}; va += 2 * MB) {
            ASSERT_EQ(engine.leaf_entry(va), ours.leaf_entry(va))
                << std::hex << std::to_underlying(va) << " splits " << splits;
        }
        EXPECT_EQ(engine.deposits().held(), ours.deposits().held()) << "splits " << splits;
    }
}

TEST(SecondLevelEmpty, IsWhetherA2MibLeafCouldGoThere) {
    HostTable table(true);
    ASSERT_EQ(table.map(VirtAddr{0x40'0000}, PhysAddr{0x10'0000}, 1, RWX, ERROR_UNDO, nullptr),
              Status::Ok);
    ASSERT_EQ(table.map(VirtAddr{0x60'0000}, PhysAddr{0x4000'0000}, 512, RWX, ERROR_UNDO, nullptr),
              Status::Ok);
    table.leaf(VirtAddr{1 * GB}, PageTableLevel::PageDirectoryPointerTable, PhysAddr{2 * GB}, RWX);

    EXPECT_FALSE(table.second_level_empty(VirtAddr{0x41'0000})); // a table there
    EXPECT_FALSE(table.second_level_empty(VirtAddr{0x60'0000})); // a 2 MiB leaf
    EXPECT_TRUE(table.second_level_empty(VirtAddr{0x80'0000}));
    EXPECT_FALSE(table.second_level_empty(VirtAddr{1 * GB + 4 * MB})); // under a 1 GiB leaf
    EXPECT_TRUE(table.second_level_empty(VirtAddr{0x80'0000'0000}));   // no table at all

    // A table emptied by an unmap is reclaimed in a user (splitting) table, so
    // the second-level slot becomes empty again for future 2 MiB leaves.
    ASSERT_EQ(table.unmap(VirtAddr{0x40'0000}, 1), Status::Ok);
    EXPECT_TRUE(table.second_level_empty(VirtAddr{0x40'0000}));
}

TEST(SecondLevelEmpty, AgreesWithTheEngine) {
    HostTable table(true);
    ASSERT_EQ(table.map(VirtAddr{0x40'0000}, PhysAddr{0x10'0000}, 1, RWX, ERROR_UNDO, nullptr),
              Status::Ok);
    ASSERT_EQ(table.map(VirtAddr{0x60'0000}, PhysAddr{0x4000'0000}, 512, RWX, ERROR_UNDO, nullptr),
              Status::Ok);
    table.leaf(VirtAddr{1 * GB}, PageTableLevel::PageDirectoryPointerTable, PhysAddr{2 * GB}, RWX);
    for (VirtAddr va{}; va < VirtAddr{2 * GB}; va += 2 * MB) {
        EXPECT_EQ(Engine::second_level_empty(table.root_phys(), identity, va),
                  table.second_level_empty(va))
            << std::hex << std::to_underlying(va);
    }
}

/// Maps, into |table|, what the teardown tests free: 4 KiB leaves under three
/// tables of the last level, one 2 MiB leaf, and one leaf past 2 GiB.
auto fill_for_teardown(HostTable &table) -> void {
    ASSERT_EQ(table.map(VirtAddr{0x40'0000}, PhysAddr{0x10'0000}, 2, RWX, ERROR_UNDO, nullptr),
              Status::Ok);
    ASSERT_EQ(table.map(VirtAddr{0x60'0000}, PhysAddr{0x4000'0000}, 512, RWX, ERROR_UNDO, nullptr),
              Status::Ok);
    ASSERT_EQ(table.map(VirtAddr{0x80'1000}, PhysAddr{0x20'0000}, 1, RWX, ERROR_UNDO, nullptr),
              Status::Ok);
    ASSERT_EQ(table.map(VirtAddr{2 * GB}, PhysAddr{0x30'0000}, 1, RWX, ERROR_UNDO, nullptr),
              Status::Ok);
}

TEST(FreeTables, GivesEveryTableBackAndCountsTheLeaves) {
    HostTable table(true);
    fill_for_teardown(table);
    ASSERT_EQ(table.deposits().held(), 1U);

    auto const teardown = table.free_tables(0, 0);
    // Under the root's first entry: one table of 1 GiB entries, two of 2 MiB
    // entries (below 1 GiB and at 2 GiB), and three of 4 KiB entries.
    EXPECT_EQ(teardown.tables, 6U);
    EXPECT_EQ(teardown.leaves, 2U + 1U + 1U + 1U);
    EXPECT_EQ(table.freed(), 6U);
    EXPECT_EQ(table.deposits().held(), 0U);
    EXPECT_EQ(table.root_entry(0), 0U);
}

TEST(FreeTables, AgreesWithTheEngine) {
    for (bool const splits: {false, true}) {
        HostTable engine(splits);
        HostTable ours(splits);
        fill_for_teardown(engine);
        fill_for_teardown(ours);

        auto const expected = [&] {
            if (splits) {
                return Engine::free_tables(engine.root_phys(), identity, engine.deallocator(),
                                           engine.deposits(), 0, 0);
            }
            return Engine::free_tables(engine.root_phys(), identity, engine.deallocator(), 0, 0);
        }();
        auto const actual = ours.free_tables(0, 0);
        EXPECT_EQ(expected.tables, actual.tables) << "splits " << splits;
        EXPECT_EQ(expected.leaves, actual.leaves) << "splits " << splits;
        EXPECT_EQ(engine.freed(), ours.freed()) << "splits " << splits;
        EXPECT_EQ(engine.deposits().held(), ours.deposits().held()) << "splits " << splits;
        EXPECT_EQ(engine.root_entry(0), ours.root_entry(0)) << "splits " << splits;
    }
}

/// What taking permissions away did before it was done with two masks: from
/// the entry's bits to the neutral flags, ANDed with |flags|, and back. Kept
/// here as the definition the masks must agree with.
auto narrow_by_conversion(PteVal const entry, MmuFlags const flags) -> PteVal {
    using Conv = arch::paging::MmuFlagsConv<arch::paging::X86MmuFlags>;
    auto const current = MmuFormat::to_mmu_flags(entry, PageTableLevel::PageTable);
    auto const kept = (current & ~MmuFlags::PermMask) | (current & flags & MmuFlags::PermMask);
    return arch::paging::X86Pte<PageTableLevel::PageTable>{entry}
        .with_protection(Conv::to_arch(kept))
        .inner_;
}

/// Every combination of the entry bits that matter and of the flags a caller
/// may keep: the two masks give the entry the conversion gives.
TEST(Narrowing, AgreesWithConvertingEveryEntry) {
    constexpr PteVal ENTRY_BITS[] = {
        X86_MMUF_PRESENT,  X86_MMUF_WRITABLE,     X86_MMUF_USER,  X86_MMUF_WRITE_THROUGH,
        X86_MMUF_DISCACHE, X86_MMUF_ACCESSED,     X86_MMUF_DIRTY, X86_MMUF_PAGE_SIZE,
        X86_MMUF_GLOBAL,   X86_MMUF_NOEXECUTABLE,
    };
    constexpr MmuFlags FLAG_BITS[] = {
        MmuFlags::Present,    MmuFlags::Writable, MmuFlags::Readable,
        MmuFlags::Executable, MmuFlags::User,     MmuFlags::Discache,
    };
    usize checked = 0;
    usize different = 0;
    for (usize e = 0; e < (usize{1} << std::size(ENTRY_BITS)); ++e) {
        PteVal entry = 0x1234'5000;
        for (usize b = 0; b < std::size(ENTRY_BITS); ++b) {
            if ((e >> b) & 1) {
                entry |= ENTRY_BITS[b];
            }
        }
        for (usize f = 0; f < (usize{1} << std::size(FLAG_BITS)); ++f) {
            MmuFlags flags{};
            for (usize b = 0; b < std::size(FLAG_BITS); ++b) {
                if ((f >> b) & 1) {
                    flags |= FLAG_BITS[b];
                }
            }
            ++checked;
            if (MmuFormat::narrow(entry, MmuFormat::narrowing(flags)) !=
                narrow_by_conversion(entry, flags)) {
                ++different;
            }
        }
    }
    EXPECT_EQ(checked, 65536U);
    EXPECT_EQ(different, 0U);
}

TEST(Remap, ClassifiesAbsentWideningFrameChangeAndLargeLeafSplit) {
    constexpr auto USER_RO = MmuFlags::Readable | MmuFlags::User;
    constexpr auto USER_RW = MmuFlags::Readable | MmuFlags::Writable | MmuFlags::User;
    constexpr auto USER_RX = MmuFlags::Readable | MmuFlags::Executable | MmuFlags::User;

    HostTable table(true);
    RemapFlush flush = RemapFlush::Shootdown;

    // Absent slot -> installs the 4 KiB leaf with RemapFlush::None.
    EXPECT_EQ(table.remap_one(VirtAddr{0x40'0000}, PhysAddr{0x10'0000}, USER_RO, &flush),
              Status::Ok);
    EXPECT_EQ(flush, RemapFlush::None);
    EXPECT_EQ(phys(table, VirtAddr{0x40'0000}), PhysAddr{0x10'0000U});
    EXPECT_EQ(table.query(VirtAddr{0x40'0000}).value().flags, MmuFlags::Present | USER_RO);

    // Same frame, RO -> RW widening -> RemapFlush::LocalOnly.
    EXPECT_EQ(table.remap_one(VirtAddr{0x40'0000}, PhysAddr{0x10'0000}, USER_RW, &flush),
              Status::Ok);
    EXPECT_EQ(flush, RemapFlush::LocalOnly);
    EXPECT_EQ(table.query(VirtAddr{0x40'0000}).value().flags, MmuFlags::Present | USER_RW);

    // Same frame, RW -> RWX widening -> RemapFlush::LocalOnly.
    EXPECT_EQ(table.remap_one(VirtAddr{0x40'0000}, PhysAddr{0x10'0000}, USER_RWX, &flush),
              Status::Ok);
    EXPECT_EQ(flush, RemapFlush::LocalOnly);
    EXPECT_EQ(table.query(VirtAddr{0x40'0000}).value().flags, MmuFlags::Present | USER_RWX);

    // Same frame, idempotent RWX -> RWX -> RemapFlush::LocalOnly.
    EXPECT_EQ(table.remap_one(VirtAddr{0x40'0000}, PhysAddr{0x10'0000}, USER_RWX, &flush),
              Status::Ok);
    EXPECT_EQ(flush, RemapFlush::LocalOnly);

    // Same frame, RWX -> RX narrowing (Writable removed) -> RemapFlush::Shootdown.
    EXPECT_EQ(table.remap_one(VirtAddr{0x40'0000}, PhysAddr{0x10'0000}, USER_RX, &flush),
              Status::Ok);
    EXPECT_EQ(flush, RemapFlush::Shootdown);

    // Same frame, cache attribute change -> RemapFlush::Shootdown.
    EXPECT_EQ(table.remap_one(VirtAddr{0x40'0000}, PhysAddr{0x10'0000},
                              USER_RX | MmuFlags::Discache, &flush),
              Status::Ok);
    EXPECT_EQ(flush, RemapFlush::Shootdown);

    // Different physical frame (COW replacement) -> RemapFlush::Shootdown.
    EXPECT_EQ(table.remap_one(VirtAddr{0x40'0000}, PhysAddr{0x20'0000}, USER_RW, &flush),
              Status::Ok);
    EXPECT_EQ(flush, RemapFlush::Shootdown);
    EXPECT_EQ(phys(table, VirtAddr{0x40'0000}), PhysAddr{0x20'0000U});

    // Overwriting one 4 KiB page inside a 2 MiB leaf splits the leaf -> RemapFlush::Shootdown.
    table.leaf(VirtAddr{0x60'0000}, PageTableLevel::PageDirectory, PhysAddr{0x4000'0000}, USER_RO);
    EXPECT_EQ(table.remap_one(VirtAddr{0x60'1000}, PhysAddr{0x30'0000}, USER_RW, &flush),
              Status::Ok);
    EXPECT_EQ(flush, RemapFlush::Shootdown);
    EXPECT_EQ(phys(table, VirtAddr{0x60'1000}), PhysAddr{0x30'0000U});
    EXPECT_EQ(phys(table, VirtAddr{0x60'2000}), PhysAddr{0x4000'2000U});
    EXPECT_EQ(leaf_size(table, VirtAddr{0x60'2000}), 4 * KB);
}

// NOLINTBEGIN(modernize-use-trailing-return-type): TEST expands to a definition without a trailing return type.
TEST(SplitPublication, AppliesUnmapProtectAndOverwriteBeforePublishingPde) {
    // 1. Unmap of page 3 inside a 2 MiB leaf: the split PT already has slot 3
    //    cleared at the exact moment its physical address is stored into the PDE.
    {
        HostTable table(true);
        table.leaf(VirtAddr{0x60'0000}, PageTableLevel::PageDirectory, PhysAddr{0x4000'0000},
                   USER_RWX);
        struct Obs {
            usize publishes = 0;
            bool slot3_absent = false;
            bool slot0_present = false;
        } obs;
        table.set_publish_observer(
            [](void *const raw, PhysAddr, page_tables::Pte const *const entries) {
                auto &o = *static_cast<Obs *>(raw);
                o.publishes += 1;
                o.slot3_absent = !page_tables::is_present(entries[3].value);
                o.slot0_present = page_tables::is_present(entries[0].value);
            },
            &obs);
        EXPECT_EQ(table.unmap(VirtAddr{0x60'3000}, 1), Status::Ok);
        EXPECT_EQ(obs.publishes, 1U);
        EXPECT_TRUE(obs.slot3_absent);
        EXPECT_TRUE(obs.slot0_present);
    }

    // 2. Protect narrowing page 5 inside a 2 MiB leaf: the split PT already has
    //    slot 5 narrowed to read-only before PDE publication.
    {
        HostTable table(true);
        table.leaf(VirtAddr{0x60'0000}, PageTableLevel::PageDirectory, PhysAddr{0x4000'0000},
                   USER_RWX);
        struct Obs {
            usize publishes = 0;
            bool slot5_ro = false;
            bool slot4_rw = false;
        } obs;
        table.set_publish_observer(
            [](void *const raw, PhysAddr, page_tables::Pte const *const entries) {
                auto &o = *static_cast<Obs *>(raw);
                o.publishes += 1;
                auto const f5 =
                    MmuFormat::to_mmu_flags(entries[5].value, PageTableLevel::PageTable);
                auto const f4 =
                    MmuFormat::to_mmu_flags(entries[4].value, PageTableLevel::PageTable);
                o.slot5_ro = !(f5 & MmuFlags::Writable) && !(f5 & MmuFlags::Executable);
                o.slot4_rw = !!(f4 & MmuFlags::Writable) && !!(f4 & MmuFlags::Executable);
            },
            &obs);
        EXPECT_EQ(table.protect(VirtAddr{0x60'5000}, 1, MmuFlags::Readable), Status::Ok);
        EXPECT_EQ(obs.publishes, 1U);
        EXPECT_TRUE(obs.slot5_ro);
        EXPECT_TRUE(obs.slot4_rw);
    }

    // 3. Overwrite of page 1 inside a 2 MiB leaf: the split PT already maps
    //    slot 1 to the new frame before PDE publication.
    {
        HostTable table(true);
        table.leaf(VirtAddr{0x60'0000}, PageTableLevel::PageDirectory, PhysAddr{0x4000'0000},
                   USER_RWX);
        struct Obs {
            usize publishes = 0;
            PhysAddr slot1_pa{};
            PhysAddr slot2_pa{};
        } obs;
        table.set_publish_observer(
            [](void *const raw, PhysAddr, page_tables::Pte const *const entries) {
                auto &o = *static_cast<Obs *>(raw);
                o.publishes += 1;
                o.slot1_pa = page_tables::address(entries[1].value);
                o.slot2_pa = page_tables::address(entries[2].value);
            },
            &obs);
        EXPECT_EQ(table.map(VirtAddr{0x60'1000}, PhysAddr{0x1230'0000}, 1, USER_RWX, OVERWRITE_UNDO,
                            nullptr),
                  Status::Ok);
        EXPECT_EQ(obs.publishes, 1U);
        EXPECT_EQ(obs.slot1_pa, PhysAddr{0x1230'0000U});
        EXPECT_EQ(obs.slot2_pa, PhysAddr{0x4000'2000U});
    }
}

TEST(ReclaimEmptyTables, UnmapReclaimsLeafAndIntermediateTables) {
    HostTable table(true);

    // Map two pages in two different 2 MiB slots under the same 1 GiB PD.
    ASSERT_EQ(table.map(VirtAddr{0x40'0000}, PhysAddr{0x10'0000}, 1, USER_RWX, ERROR_UNDO, nullptr),
              Status::Ok);
    ASSERT_EQ(table.map(VirtAddr{0x60'0000}, PhysAddr{0x20'0000}, 1, USER_RWX, ERROR_UNDO, nullptr),
              Status::Ok);
    // PDPT + PD + 2 PTs = 4 tables live.
    EXPECT_EQ(table.live_tables(), 4U);

    // Unmapping the first page reclaims its PT only; PD and PDPT stay alive.
    EXPECT_EQ(table.unmap(VirtAddr{0x40'0000}, 1), Status::Ok);
    EXPECT_EQ(table.reclaimed(), 1U);
    EXPECT_EQ(table.live_tables(), 3U);
    EXPECT_TRUE(table.second_level_empty(VirtAddr{0x40'0000}));

    // Unmapping the second page via the single-PT fast path flags needs_prune;
    // prune_empty_path() reclaims the PT, PD, and PDPT.
    bool needs_prune = false;
    auto const fast = table.try_unmap_single_pt(VirtAddr{0x60'0000}, 1, &needs_prune);
    ASSERT_TRUE(fast.is_some());
    EXPECT_EQ(*fast, Status::Ok);
    EXPECT_TRUE(needs_prune);
    table.prune_empty_path(VirtAddr{0x60'0000});
    EXPECT_EQ(table.reclaimed(), 4U);
    EXPECT_EQ(table.live_tables(), 0U);
    EXPECT_EQ(table.root_entry(0), 0U);
}

TEST(ReclaimEmptyTables, SplitLargeLeafThenUnmapAllReclaimsAllTables) {
    HostTable table(true);
    ASSERT_EQ(
        table.map(VirtAddr{0x60'0000}, PhysAddr{0x4000'0000}, 512, USER_RWX, ERROR_UNDO, nullptr),
        Status::Ok);
    EXPECT_EQ(table.live_tables(), 2U); // PDPT + PD (plus 1 deposit)
    EXPECT_EQ(table.deposits().held(), 1U);

    // Unmap 1 page -> splits into deposited PT (live tables = PDPT + PD + PT = 3).
    ASSERT_EQ(table.unmap(VirtAddr{0x60'0000}, 1), Status::Ok);
    EXPECT_EQ(table.deposits().held(), 0U);
    EXPECT_EQ(table.live_tables(), 3U);

    // Unmap the remaining 511 pages -> PT, PD, and PDPT are all reclaimed.
    ASSERT_EQ(table.unmap(VirtAddr{0x60'1000}, 511), Status::Ok);
    EXPECT_EQ(table.live_tables(), 0U);
    EXPECT_TRUE(table.second_level_empty(VirtAddr{0x60'0000}));
    EXPECT_EQ(table.root_entry(0), 0U);
}

TEST(ReclaimEmptyTables, RepeatedSparseOneGibMapUnmapHasZeroSteadyStateGrowth) {
    HostTable table(true);
    for (usize round = 0; round < 32; ++round) {
        auto const va = VirtAddr{(round + 1) * GB + 0x20'0000};
        ASSERT_EQ(table.map(va, PhysAddr{0x10'0000}, 1, USER_RWX, ERROR_UNDO, nullptr), Status::Ok);
        EXPECT_GT(table.live_tables(), 0U);
        ASSERT_EQ(table.unmap(va, 1), Status::Ok);
        EXPECT_EQ(table.live_tables(), 0U) << "round " << round;
    }
    auto const teardown = table.free_tables(0, 255);
    EXPECT_EQ(teardown.tables, 0U);
    EXPECT_EQ(teardown.leaves, 0U);
}

TEST(ReclaimEmptyTables, FailedMapAllocationLeavesNoEmptyTables) {
    HostTable table(true);
    // Allow PDPT and PD, fail on PT allocation.
    table.fail_allocations_after(2);
    EXPECT_EQ(table.map(VirtAddr{0x40'0000}, PhysAddr{0x10'0000}, 1, USER_RWX, ERROR_UNDO, nullptr),
              Status::NoMemory);
    EXPECT_EQ(table.live_tables(), 0U);
    EXPECT_EQ(table.root_entry(0), 0U);
}
// NOLINTEND(modernize-use-trailing-return-type)

} // namespace
