/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
///
/// How many memory nodes there can be, and a set of them. Beside cpu_mask.hpp rather than under
/// ours/mm/, because a node count is a property of the machine, and kernel/lib/numa, which derives
/// the node ordering, cannot depend on the layer it feeds.
#ifndef OURS_NODE_MASK_HPP
#define OURS_NODE_MASK_HPP 1

#include <ours/types.hpp>

#include <ustl/bit.hpp>
#include <ustl/bitset.hpp>

namespace ours {
/// The ceiling on node ids, and the width in bits of a node id. Derived from the build's NUMA
/// switches (see //kernel/products:memory), which `#if` reads as 1 and 0: with neither on there is
/// exactly one node and every mask is one bit wide. MAX_NODES_BITS is computed from the count, so
/// the two cannot drift.
#if (defined(MM_NUMA) && MM_NUMA) || (defined(MM_NUMA_EMULATION) && MM_NUMA_EMULATION)
inline constexpr auto MAX_NODES = usize{32};
#else
inline constexpr auto MAX_NODES = usize{1};
#endif

inline constexpr auto MAX_NODES_BITS = usize{ustl::bit_width(MAX_NODES)};

/// Not a node: one past the ceiling, so it never collides with a real id. MAX_NODES itself also
/// serves as a "no node known yet" sentinel (NODE_OF_CPU is filled with it, and `nid >= MAX_NODES`
/// means "no preference"); see docs/changes/261028/mm.md.
inline constexpr auto INVALID_NODE_ID = NodeId{MAX_NODES + 1};

using NodeMask = ustl::BitSet<MAX_NODES, NodeId>;
} // namespace ours

#endif // OURS_NODE_MASK_HPP
