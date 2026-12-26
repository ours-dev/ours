/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#include <sched_domain/sched_domain.hpp>

#include <array>
#include <vector>

#include <gtest/gtest.h>

namespace {
using sched_domain::build_node_topology;
using sched_domain::build_topology;
using sched_domain::CpuMask;
using sched_domain::CpuNum;
using sched_domain::DomainFlags;
using sched_domain::DomainLevel;
using sched_domain::has_flag;
using sched_domain::SchedDomain;
using sched_domain::SchedGroup;
using sched_domain::TopologyRelations;
using sched_domain::TopologyStorage;

static_assert(ours::MAX_CPU >= 16, "four-level topology test uses sixteen CPUs");

auto mask_of(std::initializer_list<CpuNum> const cpus) -> CpuMask {
    CpuMask mask;
    for (auto const cpu: cpus) {
        mask.set(cpu);
    }
    return mask;
}

auto possible_for(usize const count) -> CpuMask {
    CpuMask mask;
    for (CpuNum cpu = 0; cpu < count; ++cpu) {
        mask.set(cpu);
    }
    return mask;
}

auto collect_groups(SchedDomain const &domain) -> std::vector<CpuMask> {
    std::vector<CpuMask> spans;
    for (auto const &group: domain.groups()) {
        spans.push_back(group.span);
    }
    return spans;
}

auto collect_peers(SchedDomain const &domain) -> std::vector<CpuMask> {
    std::vector<CpuMask> spans;
    for (auto const &group: domain.peer_groups()) {
        spans.push_back(group.span);
    }
    return spans;
}

// NOLINTBEGIN(modernize-use-trailing-return-type): TEST expands to a definition without a trailing return type.
TEST(SchedDomain, SingleCpuCollapsesAllDomains) {
    TopologyStorage topology;
    build_node_topology(topology, possible_for(1), [](CpuNum) { return 0; });

    EXPECT_EQ(topology.sched_domain(0), nullptr);
    EXPECT_EQ(topology.llc_domain(0), nullptr);
}

TEST(SchedDomain, SingleNodeHasOneLlcDomainWithCircularSingleCpuGroups) {
    TopologyStorage topology;
    build_node_topology(topology, possible_for(4), [](CpuNum) { return 0; });

    for (CpuNum cpu = 0; cpu < 4; ++cpu) {
        auto const *sd = topology.sched_domain(cpu);
        ASSERT_NE(sd, nullptr);
        EXPECT_EQ(sd->parent(), nullptr);
        EXPECT_EQ(sd->child(), nullptr);
        EXPECT_EQ(sd->level(), DomainLevel::Llc);
        EXPECT_TRUE(has_flag(sd->flags(), DomainFlags::ShareLlc));
        EXPECT_TRUE(has_flag(sd->flags(), DomainFlags::SharePkgResources));
        EXPECT_FALSE(has_flag(sd->flags(), DomainFlags::Numa));
        EXPECT_EQ(sd->span(), mask_of({0, 1, 2, 3}));
        EXPECT_EQ(sd->local_group().span, mask_of({cpu}));
        EXPECT_EQ(topology.llc_domain(cpu), sd);

        auto const groups = collect_groups(*sd);
        ASSERT_EQ(groups.size(), 4u);
        EXPECT_EQ(groups[0], mask_of({cpu}));

        CpuMask union_mask;
        for (auto const &g: groups) {
            EXPECT_EQ(g.count(), 1u);
            EXPECT_TRUE((union_mask & g).none());
            union_mask |= g;
        }
        EXPECT_EQ(union_mask, sd->span());
    }

    // All CPUs in the same domain share the same physical SchedGroup ring nodes.
    EXPECT_EQ(topology.sched_domain(0)->local_group().next,
              &topology.sched_domain(1)->local_group());
}

TEST(SchedDomain, TwoSymmetricNodesBuildLlcChildAndNumaParent) {
    std::array<int, 4> const nodes = {0, 0, 1, 1};
    TopologyStorage topology;
    build_node_topology(topology, possible_for(4), [&nodes](CpuNum const c) { return nodes[c]; });

    auto const *sd0 = topology.sched_domain(0);
    ASSERT_NE(sd0, nullptr);
    EXPECT_EQ(sd0->level(), DomainLevel::Llc);
    EXPECT_EQ(sd0->span(), mask_of({0, 1}));
    EXPECT_EQ(collect_groups(*sd0), (std::vector<CpuMask>{mask_of({0}), mask_of({1})}));
    EXPECT_EQ(collect_peers(*sd0), (std::vector<CpuMask>{mask_of({1})}));
    EXPECT_EQ(topology.llc_domain(0), sd0);

    auto const *numa0 = sd0->parent();
    ASSERT_NE(numa0, nullptr);
    EXPECT_EQ(numa0->child(), sd0);
    EXPECT_EQ(numa0->parent(), nullptr);
    EXPECT_EQ(numa0->level(), DomainLevel::Numa);
    EXPECT_TRUE(has_flag(numa0->flags(), DomainFlags::Numa));
    EXPECT_FALSE(has_flag(numa0->flags(), DomainFlags::ShareLlc));
    EXPECT_EQ(numa0->span(), mask_of({0, 1, 2, 3}));
    EXPECT_EQ(collect_groups(*numa0), (std::vector<CpuMask>{mask_of({0, 1}), mask_of({2, 3})}));
    EXPECT_EQ(collect_peers(*numa0), (std::vector<CpuMask>{mask_of({2, 3})}));

    auto const *numa2 = topology.sched_domain(2)->parent();
    ASSERT_NE(numa2, nullptr);
    EXPECT_EQ(collect_groups(*numa2), (std::vector<CpuMask>{mask_of({2, 3}), mask_of({0, 1})}));
    // Shared ring across nodes at the Numa level.
    EXPECT_EQ(numa0->local_group().next, &numa2->local_group());
    EXPECT_EQ(numa2->local_group().next, &numa0->local_group());
}

TEST(SchedDomain, AsymmetricSingletonNodeCollapsesLocalDomainOnlyForSingletonCpu) {
    std::array<int, 4> const nodes = {0, 1, 1, 1};
    TopologyStorage topology;
    build_node_topology(topology, possible_for(4), [&nodes](CpuNum const c) { return nodes[c]; });

    // CPU 0 is alone on node 0: no intra-node domain, straight to Numa.
    auto const *sd0 = topology.sched_domain(0);
    ASSERT_NE(sd0, nullptr);
    EXPECT_EQ(sd0->level(), DomainLevel::Numa);
    EXPECT_EQ(sd0->parent(), nullptr);
    EXPECT_EQ(topology.llc_domain(0), nullptr);
    EXPECT_EQ(collect_groups(*sd0), (std::vector<CpuMask>{mask_of({0}), mask_of({1, 2, 3})}));

    // CPU 2 shares node 1 with CPUs 1 and 3: has both Llc and Numa, sharing the Numa group ring.
    auto const *sd2 = topology.sched_domain(2);
    ASSERT_NE(sd2, nullptr);
    EXPECT_EQ(sd2->level(), DomainLevel::Llc);
    EXPECT_EQ(sd2->span(), mask_of({1, 2, 3}));
    EXPECT_EQ(topology.llc_domain(2), sd2);
    ASSERT_NE(sd2->parent(), nullptr);
    EXPECT_EQ(sd2->parent()->level(), DomainLevel::Numa);
    EXPECT_EQ(sd0->local_group().next, &sd2->parent()->local_group());
}

TEST(SchedDomain, SparsePossibleMaskExcludesImpossibleCpus) {
    CpuMask const possible = mask_of({0, 2});
    std::array<int, 3> const nodes = {0, 0, 1};
    TopologyStorage topology;
    build_node_topology(topology, possible, [&nodes](CpuNum const c) { return nodes[c]; });

    EXPECT_EQ(topology.sched_domain(1), nullptr);
    auto const *sd0 = topology.sched_domain(0);
    ASSERT_NE(sd0, nullptr);
    EXPECT_EQ(sd0->level(), DomainLevel::Numa);
    EXPECT_EQ(sd0->span(), mask_of({0, 2}));
    EXPECT_EQ(collect_groups(*sd0), (std::vector<CpuMask>{mask_of({0}), mask_of({2})}));
}

TEST(SchedDomain, FourLevelHierarchyBuildsSmtLlcPackageAndNuma) {
    // 16 CPUs:
    // - 2 NUMA nodes: {0..7}, {8..15}
    // - 1 package per node (8 CPUs), 2 LLCs per package (4 CPUs each: {0..3}, {4..7}, {8..11}, {12..15})
    // - 2 cores per LLC (2 SMT threads each: {0,1}, {2,3}, ...)
    // Notice core and LLC IDs intentionally repeat per package/node to verify top-down scoping.
    TopologyStorage topology;
    build_topology(
        topology, possible_for(16),
        TopologyRelations{
            .same_core = [](CpuNum const a, CpuNum const b) { return (a / 2) % 2 == (b / 2) % 2; },
            .same_llc = [](CpuNum const a, CpuNum const b) { return (a / 4) % 2 == (b / 4) % 2; },
            .same_package = [](CpuNum const a, CpuNum const b) { return (a / 8) == (b / 8); },
            .same_node = [](CpuNum const a, CpuNum const b) { return (a / 8) == (b / 8); },
        });

    // Here Package == Node ({0..7} vs {8..15}), so Smt -> Llc -> Package (3 domains) + Numa (4th)!
    auto const *smt = topology.sched_domain(5);
    ASSERT_NE(smt, nullptr);
    EXPECT_EQ(smt->level(), DomainLevel::Smt);
    EXPECT_TRUE(has_flag(smt->flags(), DomainFlags::ShareCpuCapacity));
    EXPECT_TRUE(has_flag(smt->flags(), DomainFlags::ShareLlc));
    EXPECT_EQ(smt->span(), mask_of({4, 5}));
    EXPECT_EQ(collect_groups(*smt), (std::vector<CpuMask>{mask_of({5}), mask_of({4})}));

    auto const *llc = smt->parent();
    ASSERT_NE(llc, nullptr);
    EXPECT_EQ(llc->level(), DomainLevel::Llc);
    EXPECT_FALSE(has_flag(llc->flags(), DomainFlags::ShareCpuCapacity));
    EXPECT_TRUE(has_flag(llc->flags(), DomainFlags::ShareLlc));
    EXPECT_EQ(llc->span(), mask_of({4, 5, 6, 7}));
    EXPECT_EQ(collect_groups(*llc), (std::vector<CpuMask>{mask_of({4, 5}), mask_of({6, 7})}));
    EXPECT_EQ(topology.llc_domain(5), llc);

    auto const *pkg = llc->parent();
    ASSERT_NE(pkg, nullptr);
    EXPECT_EQ(pkg->level(), DomainLevel::Package);
    EXPECT_FALSE(has_flag(pkg->flags(), DomainFlags::ShareLlc));
    EXPECT_TRUE(has_flag(pkg->flags(), DomainFlags::SharePkgResources));
    EXPECT_EQ(pkg->span(), mask_of({0, 1, 2, 3, 4, 5, 6, 7}));
    EXPECT_EQ(collect_groups(*pkg),
              (std::vector<CpuMask>{mask_of({4, 5, 6, 7}), mask_of({0, 1, 2, 3})}));

    auto const *numa = pkg->parent();
    ASSERT_NE(numa, nullptr);
    EXPECT_EQ(numa->level(), DomainLevel::Numa);
    EXPECT_TRUE(has_flag(numa->flags(), DomainFlags::Numa));
    EXPECT_EQ(numa->span(), possible_for(16));
    EXPECT_EQ(numa->local_group().span, mask_of({0, 1, 2, 3, 4, 5, 6, 7}));
    EXPECT_EQ(collect_peers(*numa),
              (std::vector<CpuMask>{mask_of({8, 9, 10, 11, 12, 13, 14, 15})}));
    EXPECT_EQ(numa->parent(), nullptr);
}

TEST(SchedDomain, GroupsPartitionEveryDomainAcrossArbitraryNodeShapes) {
    std::vector<std::vector<int>> const shapes = {
        {0},          {0, 0},          {0, 1},
        {0, 0, 1, 1}, {0, 1, 0, 1},    {0, 1, 2, 3},
        {0, 0, 0, 1}, {1, 0, 0, 0, 0}, {2, 2, 0, 0, 1, 1, 0, 2},
    };
    for (auto const &nodes: shapes) {
        TopologyStorage topology;
        auto const possible = possible_for(nodes.size());
        build_node_topology(topology, possible, [&nodes](CpuNum const c) { return nodes[c]; });

        for (CpuNum owner = 0; owner < nodes.size(); ++owner) {
            auto const *sd = topology.sched_domain(owner);
            if (nodes.size() == 1) {
                EXPECT_EQ(sd, nullptr);
                continue;
            }
            ASSERT_NE(sd, nullptr);
            SchedDomain const *last = nullptr;
            for (auto const *cur = sd; cur != nullptr; cur = cur->parent()) {
                EXPECT_EQ(cur->child(), last);
                EXPECT_TRUE(cur->span().test(owner));
                EXPECT_TRUE(cur->local_group().span.test(owner));

                auto const groups = collect_groups(*cur);
                EXPECT_GE(groups.size(), 2u);
                CpuMask seen;
                for (auto const &g: groups) {
                    EXPECT_TRUE(g.any());
                    EXPECT_TRUE((seen & g).none());
                    seen |= g;
                }
                EXPECT_EQ(seen, cur->span());
                if (last != nullptr) {
                    EXPECT_EQ(last->span(), cur->local_group().span);
                }
                last = cur;
            }
            EXPECT_EQ(last->span(), possible);
        }
    }
}
// NOLINTEND(modernize-use-trailing-return-type)

} // namespace
