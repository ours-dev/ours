/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
///
/// Which node each CPU is working on: the node layer's own table, not the firmware's.
/// kernel/lib/numa holds what the firmware said (a distance matrix and the declared placement), and
/// this is where that lands once, at bring-up, plus whatever a run-time move has done since, so the
/// allocator asks "which node is this CPU on" in its own terms and never asks about NUMA on an
/// allocation path. It is mm's own table because mm must answer this before any of its per-CPU
/// state exists: PmNode's per-CPU pointer is filled by an init hook, while allocation asks for a
/// node long before (decision D2(a) of .agents/tasks/numa-out-of-mm/DESIGN.md).
#ifndef OURS_MM_CPU_NODE_MAP_HPP
#define OURS_MM_CPU_NODE_MAP_HPP 1

#include <ours/assert.hpp>
#include <ours/cpu_mask.hpp>
#include <ours/mm/cpu_local.hpp>
#include <ours/node_mask.hpp>
#include <ours/types.hpp>

#include <array>
#include <atomic>

namespace ours::mm {
class PmNode;

/// The running placement: one node id per CPU, plus the pointer that id resolves to, cached per
/// CPU. Every accessor is static because there is one machine, and the state is private so the
/// bounds check and the cache's invariant are the only way in. The table is the truth and the
/// pointer is strictly a function of it (find_node(node_of(cpu))), so it is a cache: local_node()
/// falls back to recomputing it, and a null slot is a miss, not a fault. The firmware placement in
/// kernel/lib/numa is the opposite, a second independent fact, and is never written from here. The
/// per-CPU cache is a private tag instantiation, `CpuLocal::Current<PmNode *, SlotTag>`, distinct
/// from any other `CpuLocal::Current<PmNode *>` and read in a single %gs instruction.
class CpuNodeMap final {
    using Self = CpuNodeMap;
    struct SlotTag {};
    using Slot = CpuLocal::Current<PmNode *, SlotTag>;

  public:
    /// The node |cpu| is working on, or MAX_NODES while nothing has placed it. MAX_NODES doubles as
    /// the "not placed yet" sentinel; it is not INVALID_NODE_ID (docs/changes/261028/mm.md, "The
    /// node vocabulary stops saying NUMA", files the two existing side by side).
    FORCE_INLINE
    static auto node_of(CpuNum const cpu) -> NodeId {
        DEBUG_ASSERT(cpu < MAX_CPU, "Invalid CPU Number");
        return std::atomic_ref<NodeId>{NODE_OF_CPU[cpu]}.load(std::memory_order_relaxed);
    }

    /// Seeds the table from what the firmware declared, and places anything the firmware did not on
    /// |fallback|. Called from PmNode's bring-up, after whatever reads the firmware has run and
    /// before the first allocation that cares, and again once the MADT has been parsed. A machine
    /// with no NUMA source leaves every entry unplaced, so every CPU lands on |fallback|, the
    /// single node such a machine has. |nodes| is the set of nodes that exist, those that own
    /// memory and so get a PmNode: the firmware places CPUs on proximity domains whether or not
    /// they own memory, and a CPU whose declared node is not in |nodes| lands on |fallback| as
    /// though the firmware had said nothing. Returns how many CPUs that happened to, so bring-up
    /// can say so.
    static auto seed_from_firmware(NodeId fallback, NodeMask const &nodes) -> usize;

    /// The calling CPU's node, answered even before the cache exists: the cached pointer when there
    /// is one, otherwise the table and the node it names. The slot is filled by publish_all(), an
    /// init hook at InitLevel::CpuLocal + 1, after CpuLocal::init() allocates the per-CPU units and
    /// the page tables that map them. Read before that, the slot answers null, which the allocation
    /// paths do not notice on their own: they walk into it and read a ZoneList out of low memory,
    /// so the wreck surfaces elsewhere (init_vmm_preheap()'s zero-page allocation, a #GP inside
    /// CpuLocal::init()); hence the miss path lives here. Null from here means no node has claimed
    /// this CPU, a caller error: bootstrap() claims the CPU it runs on before the first allocation,
    /// and claim_possible() the rest before any starts.
    static auto local_node() -> PmNode *;

    /// Makes |cpu|'s place in the table known to the node and to the cache:
    /// records it as working on the node the table puts it on, and points its
    /// slot at that node. Nothing for a CPU still on the MAX_NODES sentinel.
    static auto publish(CpuNum cpu) -> void;

    /// publish() for every CPU claimed so far. Run once, from an init hook,
    /// as soon as per-CPU storage exists; see the definition for why it is
    /// unconditional rather than going through move().
    static auto publish_all() -> void;

    /// Gives every CPU the firmware reported a node, and publishes it, before
    /// any of them starts. Run once, from an init hook after the MADT parse;
    /// see the definition for why node bring-up could not do this itself.
    static auto claim_possible() -> void;

    /// Moves |cpu| to node |nid|: out of its old node's CPU mask, into the new one's, and the table
    /// and its cache along with them. No caller yet; kept because it is the one place that knows
    /// what a move has to touch: two nodes' masks, each under its own lock, and the table.
    static auto move(CpuNum cpu, NodeId nid) -> void;

  private:
    /// Places |cpu| on |nid| in the table, and nothing else. Both the seed at
    /// bring-up and move() come through here; the nodes' own CPU masks are
    /// each node's, and publish() and move() update them around this call.
    FORCE_INLINE
    static auto set_node_of(CpuNum const cpu, NodeId const nid) -> void {
        DEBUG_ASSERT(cpu < MAX_CPU, "Invalid CPU Number");
        std::atomic_ref<NodeId>{NODE_OF_CPU[cpu]}.store(nid, std::memory_order_relaxed);
    }

    /// Points |cpu|'s slot at |node|, which must be the node the table places
    /// it on -- the cache is only ever a copy of that composition.
    ///
    /// Only after CpuLocal::init(): this writes through the per-CPU base, and
    /// there is nothing to ask whether the units exist yet. Every caller is an
    /// init hook at InitLevel::CpuLocal + 1 or later, or a run-time move.
    static auto cache_local_node(CpuNum cpu, PmNode *node) -> void;

    /// MAX_NODES from the first instruction (constinit), since this is read before any init hook
    /// could fill it. Read by every CPU with no lock, written at bring-up and by move(), which
    /// re-homes a CPU from another one: each entry is read and written whole, as a relaxed atomic.
    /// Nothing else is ordered by it: a reader that sees the old node or the new one has a valid
    /// place to start an allocation either way, and the nodes' masks are each node's own, under its
    /// lock. The per-CPU slot likewise: its own CPU reads it with one %gs-relative load, and
    /// another CPU writes it through a relaxed atomic (cache_local_node()).
    static std::array<NodeId, MAX_CPU> NODE_OF_CPU;
};

} // namespace ours::mm

#endif // #ifndef OURS_MM_CPU_NODE_MAP_HPP
