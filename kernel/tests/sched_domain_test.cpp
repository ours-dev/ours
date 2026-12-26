/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
//
// SchedDomains.MatchTheNodeTable: verifies that the in-kernel scheduling domain hierarchy built at
// InitLevel::Threading matches mm::CpuNodeMap across every possible CPU.
#include <ours/cpu.hpp>
#include <ours/cpu_mask.hpp>
#include <ours/mm/cpu_node_map.hpp>
#include <ours/task/scheduler.hpp>

#include <ktest/ktest.hpp>
#include <sched_domain/sched_domain.hpp>

namespace ours {
namespace {
    KTEST(SchedDomains, MatchTheNodeTable) {
        auto const possible = Cpu::possible_mask();
        ASSERT_TRUE(possible.any(), "the possible CPUs are known");

        possible.for_each([&](CpuNum const cpu) {
            auto const *leaf = task::Scheduler::of(cpu).sched_domain();
            auto const *llc = task::Scheduler::of(cpu).llc_domain();
            if (possible.count() <= 1) {
                EXPECT_TRUE(leaf == nullptr && llc == nullptr,
                            "a single-CPU machine builds no peer domains");
                return;
            }

            ASSERT_NONNULL(leaf, "multi-CPU machine gives every possible CPU a domain");
            auto const own_node = mm::CpuNodeMap::node_of(cpu);
            CpuMask same_node_mask{};
            possible.for_each([&](CpuNum const other) {
                if (mm::CpuNodeMap::node_of(other) == own_node) {
                    same_node_mask.set(other);
                }
            });

            if (same_node_mask.count() > 1) {
                EXPECT_TRUE(llc == leaf, "multi-CPU node exposes an Llc leaf domain");
                EXPECT_EQ(leaf->span(), same_node_mask, "Llc domain spans the CPU's node");
                EXPECT_FALSE(leaf->has_flag(sched_domain::DomainFlags::Numa),
                             "intra-node domain does not carry the Numa flag");
            } else {
                EXPECT_TRUE(llc == nullptr, "singleton node has no intra-node Llc domain");
            }

            sched_domain::SchedDomain const *prev = nullptr;
            for (auto const *sd = leaf; sd != nullptr; sd = sd->parent()) {
                EXPECT_TRUE(sd->child() == prev, "child pointer matches parent walk");
                EXPECT_TRUE(sd->span().test(cpu), "every domain includes its owning CPU");
                EXPECT_TRUE(sd->local_group().span.test(cpu),
                            "local_group always contains the owning CPU");

                CpuMask union_mask{};
                usize group_count = 0;
                for (auto const &group: sd->groups()) {
                    EXPECT_TRUE(group.span.any(), "no group is empty");
                    EXPECT_TRUE((union_mask & group.span).none(), "groups are pairwise disjoint");
                    union_mask |= group.span;
                    group_count += 1;
                }
                EXPECT_GE(group_count, 2u, "every surviving domain has at least two groups");
                EXPECT_EQ(union_mask, sd->span(), "groups partition the domain span");
                prev = sd;
            }
            EXPECT_EQ(prev->span(), possible, "outermost domain covers all possible CPUs");
        });
    }
} // namespace
} // namespace ours
