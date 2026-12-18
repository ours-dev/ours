/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef OURS_MM_CFG_HPP
#define OURS_MM_CFG_HPP 1

/// The build spells these switches MM_NUMA / MM_NUMA_EMULATION (GN booleans, which reach source as
/// the keywords `true`/`false`; see //kernel/products:memory), while everything below uses the
/// OURS_CONFIG_* names. One is derived from the other here, so the two spellings of one switch
/// cannot drift.
#ifndef OURS_CONFIG_NUMA
#if defined(MM_NUMA) && MM_NUMA
#define OURS_CONFIG_NUMA 1
#else
#define OURS_CONFIG_NUMA 0
#endif
#endif

#ifndef OURS_CONFIG_NUMA_EMULATION
#if defined(MM_NUMA_EMULATION) && MM_NUMA_EMULATION
#define OURS_CONFIG_NUMA_EMULATION 1
#else
#define OURS_CONFIG_NUMA_EMULATION 0
#endif
#endif

#ifndef OURS_CONFIG_MAX_PHYSADDR_BITS
#define OURS_CONFIG_MAX_PHYSADDR_BITS 52
#endif

#ifndef OURS_CONFIG_ZONE_DMA
#define OURS_CONFIG_ZONE_DMA 1
#endif

#ifndef OURS_CONFIG_ZONE_DMA32
#define OURS_CONFIG_ZONE_DMA32 1
#endif

#ifndef OURS_CONFIG_ZONE_MOVABLE
#define OURS_CONFIG_ZONE_MOVABLE 0
#endif

#ifndef OURS_CONFIG_ZONE_DYNAMIC
#define OURS_CONFIG_ZONE_DYNAMIC 0
#endif

/// The node count, its bit width and the not-a-node sentinel are in <ours/node_mask.hpp>, beside
/// MAX_CPU and CpuMask: how many nodes a machine can have is a property of the machine, and naming
/// a node should not require a memory-management header.

#define MAX_PHYSADDR_BITS OURS_CONFIG_MAX_PHYSADDR_BITS

/// [Node.MaxZoneNum]
#define MAX_ZONES (NR_ZONES_PER_NODE * MAX_NODES)

/// [Frame.Shift]
#ifndef OURS_CONFIG_PAGE_SHIFT
#define PAGE_SHIFT 12 // 4K page
#else
#define PAGE_SHIFT OURS_CONFIG_PAGE_SHIFT
#endif
#define PAGE_SIZE (1UL << PAGE_SHIFT)

#ifndef OURS_CONFIG_MAX_PAGE_SHIFT
#define MAX_PAGE_SHIFT PAGE_SHIFT
#else
#define MAX_PAGE_SHIFT OURS_CONFIG_MAX_PAGE_SHIFT
#endif
#define MAX_PAGE_SIZE (1UL << MAX_PAGE_SHIFT)

/// [Secion.Bits]
#ifndef OURS_CONFIG_SECTION_SIZE_BITS
#define SECTION_SIZE_BITS 27
#else
#define SECTION_SIZE_BITS OURS_CONFIG_SECTION_SIZE_BITS
#endif
#define SECTION_SHIFT SECTION_SIZE_BITS
#define SECTION_MASK ((1UL << SECTION_SHIFT) - 1)
#define PFN_SECTION_SHIFT (SECTION_SHIFT - PAGE_SHIFT)
#define PFN_SECTION_MASK ((1UL << PFN_SECTION_SHIFT) - 1)

/// [Frame.NrOrders]
#ifndef OURS_CONFIG_NR_FRAME_ORDERS
#define NR_FRAME_ORDERS 11
#else
#define NR_FRAME_ORDERS OURS_CONFIG_NR_FRAME_ORDERS
#endif
#define MAX_FRAME_ORDER (NR_FRAME_ORDERS - 1)

#endif // #ifndef OURS_MM_CFG_HPP
