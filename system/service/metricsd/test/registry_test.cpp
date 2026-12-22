/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#include <array>

#include <gtest/gtest.h>
#include <metricsd/registry.hpp>

namespace {
using metricsd::ProducerRegistry;
using metricsd::Registration;
using ours::Status;
using ours::Uandle;
using prot::metrics::Namespace;
using prot::metrics::ProducerInfo;
using prot::metrics::VmoPair;

auto make_reg(std::string_view const ns, u32 const gen, u32 const count, u32 const s, u32 const d)
    -> Registration {
    return Registration{
        .ns = Namespace::from(ns),
        .vmos = VmoPair{.schema_vmo = static_cast<Uandle>(s), .data_vmo = static_cast<Uandle>(d)},
        .generation = gen,
        .metric_count = count,
    };
}

TEST(ProducerRegistryTest, RegistersListsSubscribesAndReleases) {
    static int released = 0;
    released = 0;
    auto on_release = [](VmoPair) { ++released; };

    ProducerRegistry<4> registry(on_release);
    auto const kernel = registry.register_producer(make_reg("kernel", 1, 50, 10, 11));
    auto const net = registry.register_producer(make_reg("net.virtio", 2, 12, 20, 21));
    ASSERT_TRUE(kernel.is_ok());
    ASSERT_TRUE(net.is_ok());
    EXPECT_EQ(registry.count(), 2u);

    // Duplicate namespace and incomplete VMO pairs are rejected.
    EXPECT_EQ(registry.register_producer(make_reg("kernel", 2, 50, 30, 31)).unwrap_err(),
              Status::AlreadyExists);
    EXPECT_EQ(registry.register_producer(Registration{.ns = Namespace::from("fs")}).unwrap_err(),
              Status::InvArgs);

    std::array<ProducerInfo, 4> buf{};
    auto const all = registry.list("", buf);
    EXPECT_EQ(all.size(), 2u);
    auto const only_net = registry.list("net.", buf);
    ASSERT_EQ(only_net.size(), 1u);
    EXPECT_EQ(only_net[0].id, net.unwrap());
    EXPECT_EQ(only_net[0].metric_count, 12u);

    auto const sub = registry.lookup(kernel.unwrap());
    ASSERT_TRUE(sub.is_some());
    EXPECT_EQ(sub->generation, 1u);
    EXPECT_EQ(sub->vmos.schema_vmo, static_cast<Uandle>(10));

    EXPECT_EQ(registry.unregister_producer(kernel.unwrap()), Status::Ok);
    EXPECT_EQ(registry.unregister_producer(kernel.unwrap()), Status::NotFound);
    EXPECT_EQ(released, 1);
    EXPECT_EQ(registry.count(), 1u);
    EXPECT_TRUE(registry.lookup(kernel.unwrap()).is_none());
}

TEST(ProducerRegistryTest, EnforcesCapacityLimit) {
    ProducerRegistry<2> registry;
    EXPECT_TRUE(registry.register_producer(make_reg("a", 1, 1, 1, 2)).is_ok());
    EXPECT_TRUE(registry.register_producer(make_reg("b", 1, 1, 3, 4)).is_ok());
    EXPECT_EQ(registry.register_producer(make_reg("c", 1, 1, 5, 6)).unwrap_err(),
              Status::NoResource);
}
} // namespace
