/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
//
// Host-side tests for the table of CPU numbers and for the two ACPI tables it is filled from and
// read against. What they pin down is that the order of the entries means nothing: a CPU's node is
// the one its own APIC id is bound to, however sparse the ids are.
#include <initializer_list>
#include <string_view>
#include <vector>

#include <cstdlib>
#include <cstring>

#include <cpu_topology/acpi.hpp>
#include <cpu_topology/cpu_topology.hpp>
#include <gtest/gtest.h>
#include <numa/topology.hpp>

// The assertions of the headers under test end in ours::vpanic.
namespace ours {
auto vpanic(std::string_view) -> void {
    std::abort();
}
} // namespace ours

namespace {
using ours::CpuNum;
using ours::CpuTopology;
using ours::NodeId;
using ours::cpu_topology::count_cpus;
using ours::cpu_topology::place_cpus;

/// An ACPI table that entries are appended to, in the order the test says.
template <typename Table>
class TableImage {
  public:
    TableImage() : m_bytes(sizeof(Table)) {}

    template <typename Entry>
    auto add(Entry entry) -> TableImage & {
        entry.header.type = static_cast<u8>(Entry::TYPE);
        entry.header.length = sizeof(Entry);
        auto const at = m_bytes.size();
        m_bytes.resize(at + sizeof(Entry));
        std::memcpy(&m_bytes[at], &entry, sizeof(Entry));
        return *this;
    }

    auto seal() -> Table const & {
        auto &table = *reinterpret_cast<Table *>(m_bytes.data());
        table.header.length = static_cast<u32>(m_bytes.size());
        return table;
    }

  private:
    std::vector<u8> m_bytes;
};

using Madt = TableImage<acpi::madt::Table>;
using Srat = TableImage<acpi::srat::Table>;

auto apic(u8 const id, acpi::madt::LocalApicFlag const flags = acpi::madt::LocalApicFlag::Enabled)
    -> acpi::madt::LocalApicEntry {
    auto entry = acpi::madt::LocalApicEntry{};
    entry.apic_id = id;
    entry.flags = flags;
    return entry;
}

auto x2apic(u32 const id) -> acpi::madt::LocalX2ApicEntry {
    auto entry = acpi::madt::LocalX2ApicEntry{};
    entry.x2apic_id = id;
    entry.flags = acpi::madt::LocalApicFlag::Enabled;
    return entry;
}

auto bind_apic(u8 const id, u8 const domain) -> acpi::srat::ProcessorAffinityEntry {
    auto entry = acpi::srat::ProcessorAffinityEntry{};
    entry.apic_id = id;
    entry.proximity_domain_low = domain;
    entry.flags = acpi::srat::Flag::Enabled;
    return entry;
}

auto bind_x2apic(u32 const id, u32 const domain) -> acpi::srat::ProcessorX2ApicAffinityEntry {
    auto entry = acpi::srat::ProcessorX2ApicAffinityEntry{};
    entry.x2apic_id = id;
    entry.proximity_domain = domain;
    entry.flags = acpi::srat::Flag::Enabled;
    return entry;
}

/// The node of each CPU is a global of the numa library, so every test starts from none.
class CpuTopologyTest: public testing::Test {
  protected:
    CpuTopologyTest() {
        for (auto cpu = CpuNum{0}; cpu < ours::MAX_CPU; ++cpu) {
            numa::Topology::set_firmware_node(cpu, NodeId(ours::MAX_NODES));
        }
    }
};

auto node_of_apic(CpuTopology const &topology, CpuTopology::ArchId const id) -> NodeId {
    auto const cpu = topology.cpu_for_arch_id(id);
    EXPECT_TRUE(cpu.is_some()) << "APIC id " << id << " has a number";
    if (cpu.is_none()) {
        return NodeId(ours::MAX_NODES);
    }
    return numa::Topology::firmware_node(*cpu);
}

// NOLINTBEGIN(modernize-use-trailing-return-type): gtest's macro writes the signature.
TEST_F(CpuTopologyTest, TheBootCpuIsZeroAndTheOthersFollowInOrder) {
    auto topology = CpuTopology{7};
    EXPECT_EQ(*topology.add(3), 1U);
    EXPECT_EQ(*topology.add(0x1'0000'0001), 2U);
    EXPECT_EQ(*topology.add(7), 0U);
    EXPECT_EQ(*topology.add(3), 1U);

    EXPECT_EQ(topology.count(), 3U);
    EXPECT_EQ(topology.arch_id_of(0), 7U);
    EXPECT_EQ(topology.arch_id_of(2), 0x1'0000'0001U);
    EXPECT_EQ(*topology.cpu_for_arch_id(0x1'0000'0001), 2U);
    EXPECT_TRUE(topology.cpu_for_arch_id(1).is_none());
}

TEST_F(CpuTopologyTest, AFullTableRefusesANewIdAndStillKnowsTheOldOnes) {
    auto topology = CpuTopology{0};
    for (auto id = u64{1}; id < ours::MAX_CPU; ++id) {
        ASSERT_TRUE(topology.add(id * 1000).is_some());
    }
    EXPECT_TRUE(topology.add(1).is_none());
    EXPECT_EQ(topology.count(), ours::MAX_CPU);
    EXPECT_EQ(*topology.add(1000), 1U);
}

TEST_F(CpuTopologyTest, ASratInAnotherOrderPutsEveryCpuOnItsOwnNode) {
    auto madt = Madt{};
    madt.add(apic(0)).add(apic(4)).add(apic(2)).add(x2apic(258)).add(x2apic(0x1'0004));
    auto srat = Srat{};
    srat.add(bind_x2apic(0x1'0004, 1))
        .add(bind_apic(2, 1))
        .add(bind_x2apic(258, 0))
        .add(bind_apic(4, 0))
        .add(bind_apic(0, 1));

    auto const census = count_cpus(madt.seal(), 0);
    EXPECT_EQ(census.topology.count(), 5U);
    EXPECT_EQ(census.num_left_out, 0U);
    EXPECT_FALSE(census.malformed);

    auto const placement = place_cpus(srat.seal(), census.topology);
    EXPECT_EQ(placement.num_placed, 5U);
    EXPECT_EQ(placement.num_unknown, 0U);
    EXPECT_FALSE(placement.malformed);

    EXPECT_EQ(node_of_apic(census.topology, 0), 1U);
    EXPECT_EQ(node_of_apic(census.topology, 4), 0U);
    EXPECT_EQ(node_of_apic(census.topology, 2), 1U);
    EXPECT_EQ(node_of_apic(census.topology, 258), 0U);
    EXPECT_EQ(node_of_apic(census.topology, 0x1'0004), 1U);
}

TEST_F(CpuTopologyTest, TheBootCpuIsZeroWhereverTheMadtListsIt) {
    auto madt = Madt{};
    madt.add(apic(0)).add(apic(1)).add(x2apic(258));

    auto const census = count_cpus(madt.seal(), 258);
    EXPECT_EQ(census.topology.count(), 3U);
    EXPECT_EQ(*census.topology.cpu_for_arch_id(258), 0U);
    EXPECT_EQ(*census.topology.cpu_for_arch_id(0), 1U);
    EXPECT_EQ(*census.topology.cpu_for_arch_id(1), 2U);
}

TEST_F(CpuTopologyTest, AnEmptySocketIsNoCpuAndASpareOneIs) {
    auto madt = Madt{};
    madt.add(apic(0))
        .add(apic(1, acpi::madt::LocalApicFlag{}))
        .add(apic(2, acpi::madt::LocalApicFlag::OnlineCapable));

    auto const census = count_cpus(madt.seal(), 0);
    EXPECT_EQ(census.topology.count(), 2U);
    EXPECT_TRUE(census.topology.cpu_for_arch_id(1).is_none());
    EXPECT_EQ(*census.topology.cpu_for_arch_id(2), 1U);
}

TEST_F(CpuTopologyTest, ACpuListedTwiceHasOneNumber) {
    auto madt = Madt{};
    madt.add(apic(0)).add(apic(5)).add(x2apic(0)).add(x2apic(5));
    EXPECT_EQ(count_cpus(madt.seal(), 0).topology.count(), 2U);
}

TEST_F(CpuTopologyTest, MoreCpusThanNumbersAreCountedAndLeftOut) {
    auto madt = Madt{};
    for (auto id = u32{0}; id < ours::MAX_CPU + 3; ++id) {
        madt.add(x2apic(id * 2));
    }
    auto const census = count_cpus(madt.seal(), 0);
    EXPECT_EQ(census.topology.count(), ours::MAX_CPU);
    EXPECT_EQ(census.num_left_out, 3U);
}

TEST_F(CpuTopologyTest, ABindingNobodyOwnsPlacesNobody) {
    auto madt = Madt{};
    madt.add(apic(0)).add(apic(1));
    auto srat = Srat{};
    srat.add(bind_apic(9, 1)).add(bind_x2apic(1, 4096)).add(bind_apic(0, 1));

    auto const census = count_cpus(madt.seal(), 0);
    auto const placement = place_cpus(srat.seal(), census.topology);
    EXPECT_EQ(placement.num_placed, 1U);
    EXPECT_EQ(placement.num_unknown, 1U);
    EXPECT_EQ(placement.num_homeless, 1U);
    EXPECT_EQ(numa::Topology::firmware_node(0), 1U);
    EXPECT_EQ(numa::Topology::firmware_node(1), NodeId(ours::MAX_NODES));
}

TEST_F(CpuTopologyTest, BroadcastApicIdsAreIgnored) {
    auto madt = Madt{};
    madt.add(apic(0))
        .add(apic(0xFF))
        .add(apic(2))
        .add(x2apic(0xFFFFFFFF))
        .add(x2apic(255))
        .add(x2apic(258));

    auto const census = count_cpus(madt.seal(), 0);
    EXPECT_EQ(census.topology.count(), 4U);
    EXPECT_EQ(census.num_left_out, 0U);
    EXPECT_FALSE(census.malformed);
    EXPECT_EQ(*census.topology.cpu_for_arch_id(0), 0U);
    EXPECT_EQ(*census.topology.cpu_for_arch_id(2), 1U);
    EXPECT_EQ(*census.topology.cpu_for_arch_id(255), 2U);
    EXPECT_EQ(*census.topology.cpu_for_arch_id(258), 3U);
    EXPECT_TRUE(census.topology.cpu_for_arch_id(0xFFFFFFFF).is_none());

    auto xapic_only = Madt{};
    xapic_only.add(apic(0)).add(apic(0xFF));
    auto const xapic_census = count_cpus(xapic_only.seal(), 0);
    EXPECT_EQ(xapic_census.topology.count(), 1U);
    EXPECT_EQ(xapic_census.num_left_out, 0U);
    EXPECT_TRUE(xapic_census.topology.cpu_for_arch_id(0xFF).is_none());
}
// NOLINTEND(modernize-use-trailing-return-type)
} // namespace
