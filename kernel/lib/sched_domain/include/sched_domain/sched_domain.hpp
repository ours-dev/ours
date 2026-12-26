/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
///
/// Hierarchical CPU scheduling domains and circular peer-group rings.
///
/// Pure and header-only so topology construction can be tested on the host across arbitrary
/// multi-socket, cache, SMT, and asymmetric NUMA shapes. Contains only machine topology facts and
/// group partitions; policy thresholds and load-balancing budgets live in the task subsystem.
#ifndef SCHED_DOMAIN_SCHED_DOMAIN_HPP
#define SCHED_DOMAIN_SCHED_DOMAIN_HPP 1

#include <array>
#include <concepts>
#include <iterator>
#include <utility>

#include <cstddef>

#include <ours/cpu_mask.hpp>
#include <ours/types.hpp>

namespace sched_domain {
using ours::CpuMask;
using ours::CpuNum;
using ours::MAX_CPU;

/// Hardware distance levels ordered from innermost to outermost.
enum class DomainLevel : u8 {
    /// Sibling hardware threads sharing one physical core.
    Smt = 0,
    /// Cores sharing a last-level cache within a package.
    Llc = 1,
    /// Cores or cache complexes within one socket or node-local die.
    Package = 2,
    /// CPUs spanning multiple NUMA proximity domains.
    Numa = 3,
};

/// Maximum number of levels in a CPU's domain chain.
inline constexpr usize NUM_DOMAIN_LEVELS = 4;

/// Hardware-sharing attributes of a scheduling domain.
enum class DomainFlags : u32 {
    None = 0,
    /// CPUs in this domain compete for one physical core's execution capacity.
    ShareCpuCapacity = 1u << 0,
    /// CPUs in this domain share a last-level cache.
    ShareLlc = 1u << 1,
    /// CPUs in this domain share package-level interconnect and memory controllers.
    SharePkgResources = 1u << 2,
    /// Crossing groups in this domain crosses a NUMA node boundary.
    Numa = 1u << 3,
};

[[nodiscard]]
constexpr auto operator|(DomainFlags const a, DomainFlags const b) -> DomainFlags {
    return static_cast<DomainFlags>(std::to_underlying(a) | std::to_underlying(b));
}

[[nodiscard]]
constexpr auto operator&(DomainFlags const a, DomainFlags const b) -> DomainFlags {
    return static_cast<DomainFlags>(std::to_underlying(a) & std::to_underlying(b));
}

constexpr auto operator|=(DomainFlags &a, DomainFlags const b) -> DomainFlags & {
    a = a | b;
    return a;
}

/// Whether |flags| contains every bit in |test|.
[[nodiscard]]
constexpr auto has_flag(DomainFlags const flags, DomainFlags const test) -> bool {
    return (flags & test) == test && test != DomainFlags::None;
}

/// Default sharing attributes implied by |level|.
[[nodiscard]]
constexpr auto default_flags(DomainLevel const level) -> DomainFlags {
    switch (level) {
        case DomainLevel::Smt:
            return DomainFlags::ShareCpuCapacity | DomainFlags::ShareLlc |
                   DomainFlags::SharePkgResources;
        case DomainLevel::Llc:
            return DomainFlags::ShareLlc | DomainFlags::SharePkgResources;
        case DomainLevel::Package:
            return DomainFlags::SharePkgResources;
        case DomainLevel::Numa:
            return DomainFlags::Numa;
    }
    return DomainFlags::None;
}

/// One equivalence group of CPUs inside a scheduling domain, linked into a level-wide circular ring.
struct SchedGroup {
    /// Possible CPUs belonging to this group.
    CpuMask span{};
    /// Next group in the circular ring of the enclosing domain.
    SchedGroup const *next = nullptr;
};

/// Forward view over a circular SchedGroup ring, visiting each group at most once.
class GroupRingView {
  public:
    class Iterator {
      public:
        using iterator_category = std::forward_iterator_tag;
        using value_type = SchedGroup const;
        using difference_type = std::ptrdiff_t;
        using pointer = SchedGroup const *;
        using reference = SchedGroup const &;

        constexpr Iterator() = default;
        constexpr Iterator(SchedGroup const *const curr, SchedGroup const *const stop,
                           bool const at_end)
            : m_curr(curr), m_stop(stop), m_at_end(at_end) {}

        [[nodiscard]]
        constexpr auto operator*() const -> reference {
            return *m_curr;
        }

        [[nodiscard]]
        constexpr auto operator->() const -> pointer {
            return m_curr;
        }

        constexpr auto operator++() -> Iterator & {
            m_curr = m_curr->next;
            if (m_curr == nullptr || m_curr == m_stop) {
                m_at_end = true;
            }
            return *this;
        }

        constexpr auto operator++(int) -> Iterator {
            auto copy = *this;
            ++(*this);
            return copy;
        }

        [[nodiscard]]
        constexpr auto operator==(Iterator const &other) const -> bool {
            if (m_at_end && other.m_at_end) {
                return true;
            }
            return m_at_end == other.m_at_end && m_curr == other.m_curr;
        }

      private:
        SchedGroup const *m_curr = nullptr;
        SchedGroup const *m_stop = nullptr;
        bool m_at_end = true;
    };

    constexpr GroupRingView() = default;
    constexpr GroupRingView(SchedGroup const *const first, SchedGroup const *const stop)
        : m_first(first), m_stop(stop), m_empty(first == nullptr) {}

    [[nodiscard]]
    constexpr auto begin() const -> Iterator {
        return Iterator{m_first, m_stop, m_empty};
    }

    [[nodiscard]]
    constexpr auto end() const -> Iterator {
        return Iterator{m_stop, m_stop, true};
    }

    /// Whether the view holds no groups.
    [[nodiscard]]
    constexpr auto empty() const -> bool {
        return m_empty;
    }

  private:
    SchedGroup const *m_first = nullptr;
    SchedGroup const *m_stop = nullptr;
    bool m_empty = true;
};

class TopologyStorage;

/// One level in a CPU's bottom-up scheduling topology hierarchy.
class SchedDomain {
    friend class TopologyStorage;

  public:
    constexpr SchedDomain() = default;

    /// The hardware distance level this domain represents.
    [[nodiscard]]
    constexpr auto level() const -> DomainLevel {
        return m_level;
    }

    /// The sharing attributes of this domain.
    [[nodiscard]]
    constexpr auto flags() const -> DomainFlags {
        return m_flags;
    }

    /// Whether this domain carries |flag|.
    [[nodiscard]]
    constexpr auto has_flag(DomainFlags const flag) const -> bool {
        return sched_domain::has_flag(m_flags, flag);
    }

    /// Every possible CPU covered by this domain, the owning CPU included.
    [[nodiscard]]
    constexpr auto span() const -> CpuMask const & {
        return m_span;
    }

    /// The enclosing wider domain, or null at the outermost domain.
    [[nodiscard]]
    constexpr auto parent() const -> SchedDomain const * {
        return m_parent;
    }

    /// The enclosed narrower domain, or null at the innermost domain.
    [[nodiscard]]
    constexpr auto child() const -> SchedDomain const * {
        return m_child;
    }

    /// The group within this domain that contains the owning CPU.
    [[nodiscard]]
    constexpr auto local_group() const -> SchedGroup const & {
        return *m_groups;
    }

    /// All groups of this domain in ring order, starting with local_group().
    [[nodiscard]]
    constexpr auto groups() const -> GroupRingView {
        return GroupRingView{m_groups, m_groups};
    }

    /// Every sibling group of this domain excluding local_group().
    [[nodiscard]]
    constexpr auto peer_groups() const -> GroupRingView {
        if (m_groups == nullptr || m_groups->next == m_groups) {
            return GroupRingView{};
        }
        return GroupRingView{m_groups->next, m_groups};
    }

  private:
    CpuMask m_span{};
    SchedDomain const *m_parent = nullptr;
    SchedDomain const *m_child = nullptr;
    SchedGroup const *m_groups = nullptr;
    DomainFlags m_flags = DomainFlags::None;
    DomainLevel m_level = DomainLevel::Smt;
};

/// Pairwise CPU equivalence predicates for each hardware boundary.
///
/// Predicates are automatically scoped top-down during construction (`same_node`, then
/// `same_package`, then `same_llc`, then `same_core`), so local hardware identifiers that repeat
/// across sockets or nodes never merge distinct domains.
template <typename SameCore, typename SameLlc, typename SamePackage, typename SameNode>
struct TopologyRelations {
    SameCore same_core;
    SameLlc same_llc;
    SamePackage same_package;
    SameNode same_node;
};

template <typename SameCore, typename SameLlc, typename SamePackage, typename SameNode>
TopologyRelations(SameCore, SameLlc, SamePackage, SameNode)
    -> TopologyRelations<SameCore, SameLlc, SamePackage, SameNode>;

/// Fixed-capacity arena owning all CPUs' SchedDomain chains and shared circular SchedGroup rings.
///
/// Non-copyable and non-movable because domains and groups hold internal cross-pointers into this
/// storage.
class TopologyStorage {
  public:
    constexpr TopologyStorage() = default;
    TopologyStorage(TopologyStorage const &) = delete;
    TopologyStorage(TopologyStorage &&) = delete;
    auto operator=(TopologyStorage const &) -> TopologyStorage & = delete;
    auto operator=(TopologyStorage &&) -> TopologyStorage & = delete;

    /// The innermost scheduling domain of |cpu|, or null when |cpu| has no peer domain.
    [[nodiscard]]
    constexpr auto sched_domain(CpuNum const cpu) const -> SchedDomain const * {
        if (cpu >= MAX_CPU) {
            return nullptr;
        }
        return m_leaf_domain[cpu];
    }

    /// The widest cache-sharing domain (`DomainFlags::ShareLlc`) of |cpu|, or null when none exists.
    [[nodiscard]]
    constexpr auto llc_domain(CpuNum const cpu) const -> SchedDomain const * {
        if (cpu >= MAX_CPU) {
            return nullptr;
        }
        return m_llc_domain[cpu];
    }

    template <typename SameCore, typename SameLlc, typename SamePackage, typename SameNode>
    friend constexpr auto
    build_topology(TopologyStorage &out, CpuMask const &possible,
                   TopologyRelations<SameCore, SameLlc, SamePackage, SameNode> const &relations)
        -> void;

  private:
    constexpr auto reset() -> void {
        m_leaf_domain.fill(nullptr);
        m_top_domain.fill(nullptr);
        m_llc_domain.fill(nullptr);
        m_domain_counts.fill(0);
        m_num_groups = 0;
    }

    constexpr auto append_domain(CpuNum const cpu, DomainLevel const level, CpuMask const &span,
                                 SchedGroup const *const local) -> void {
        auto const slot = m_domain_counts[cpu]++;
        auto &sd = m_domains[cpu][slot];
        sd.m_span = span;
        sd.m_parent = nullptr;
        sd.m_child = m_top_domain[cpu];
        sd.m_groups = local;
        sd.m_flags = default_flags(level);
        sd.m_level = level;

        if (m_top_domain[cpu] != nullptr) {
            m_top_domain[cpu]->m_parent = &sd;
        } else {
            m_leaf_domain[cpu] = &sd;
        }
        m_top_domain[cpu] = &sd;

        if (sd.has_flag(DomainFlags::ShareLlc)) {
            m_llc_domain[cpu] = &sd;
        }
    }

    std::array<std::array<SchedDomain, NUM_DOMAIN_LEVELS>, MAX_CPU> m_domains{};
    std::array<SchedDomain *, MAX_CPU> m_leaf_domain{};
    std::array<SchedDomain *, MAX_CPU> m_top_domain{};
    std::array<SchedDomain const *, MAX_CPU> m_llc_domain{};
    std::array<usize, MAX_CPU> m_domain_counts{};
    std::array<SchedGroup, NUM_DOMAIN_LEVELS * MAX_CPU> m_groups{};
    usize m_num_groups = 0;
};

/// Populates |out| with per-CPU SchedDomain hierarchies and shared circular SchedGroup rings.
///
/// Behavior: scopes predicates from outermost (`same_node`) to innermost (`same_core`), omits
/// singleton domains (`span.count() <= 1`), and collapses any level whose span equals its child
/// level (`k <= 1` distinct child groups).
template <typename SameCore, typename SameLlc, typename SamePackage, typename SameNode>
constexpr auto
build_topology(TopologyStorage &out, CpuMask const &possible,
               TopologyRelations<SameCore, SameLlc, SamePackage, SameNode> const &relations)
    -> void {
    out.reset();
    if (possible.count() <= 1) {
        return;
    }

    auto const same_node = [&](CpuNum const a, CpuNum const b) -> bool {
        return a == b || static_cast<bool>(relations.same_node(a, b));
    };
    auto const same_pkg = [&](CpuNum const a, CpuNum const b) -> bool {
        return same_node(a, b) && (a == b || static_cast<bool>(relations.same_package(a, b)));
    };
    auto const same_llc = [&](CpuNum const a, CpuNum const b) -> bool {
        return same_pkg(a, b) && (a == b || static_cast<bool>(relations.same_llc(a, b)));
    };
    auto const same_core = [&](CpuNum const a, CpuNum const b) -> bool {
        return same_llc(a, b) && (a == b || static_cast<bool>(relations.same_core(a, b)));
    };

    auto const same_domain_at = [&](DomainLevel const level, CpuNum const a,
                                    CpuNum const b) -> bool {
        switch (level) {
            case DomainLevel::Smt:
                return same_core(a, b);
            case DomainLevel::Llc:
                return same_llc(a, b);
            case DomainLevel::Package:
                return same_pkg(a, b);
            case DomainLevel::Numa:
                return true;
        }
        return false;
    };

    auto const same_group_at = [&](DomainLevel const level, CpuNum const a,
                                   CpuNum const b) -> bool {
        switch (level) {
            case DomainLevel::Smt:
                return a == b;
            case DomainLevel::Llc:
                return same_core(a, b);
            case DomainLevel::Package:
                return same_llc(a, b);
            case DomainLevel::Numa:
                return same_node(a, b);
        }
        return a == b;
    };

    constexpr std::array<DomainLevel, NUM_DOMAIN_LEVELS> LEVELS{
        DomainLevel::Smt,
        DomainLevel::Llc,
        DomainLevel::Package,
        DomainLevel::Numa,
    };

    for (auto const level: LEVELS) {
        CpuMask remaining = possible;
        for (CpuNum seed = 0; seed < MAX_CPU; ++seed) {
            if (!remaining.test(seed)) {
                continue;
            }

            CpuMask domain_span{};
            for (CpuNum cpu = seed; cpu < MAX_CPU; ++cpu) {
                if (remaining.test(cpu) && same_domain_at(level, seed, cpu)) {
                    domain_span.set(cpu);
                }
            }
            remaining &= ~domain_span;

            if (domain_span.count() <= 1) {
                continue;
            }

            // Partition domain_span into child equivalence groups.
            std::array<CpuMask, MAX_CPU> group_spans{};
            usize num_groups = 0;
            CpuMask ungrouped = domain_span;
            for (CpuNum gseed = 0; gseed < MAX_CPU; ++gseed) {
                if (!ungrouped.test(gseed)) {
                    continue;
                }
                CpuMask gspan{};
                for (CpuNum cpu = gseed; cpu < MAX_CPU; ++cpu) {
                    if (ungrouped.test(cpu) && same_group_at(level, gseed, cpu)) {
                        gspan.set(cpu);
                    }
                }
                ungrouped &= ~gspan;
                group_spans[num_groups++] = gspan;
            }

            // A single child group means every CPU in domain_span already shared this exact span
            // at a narrower level, so this wider level adds no peer groups and collapses.
            if (num_groups <= 1) {
                continue;
            }

            auto const ring_base = out.m_num_groups;
            out.m_num_groups += num_groups;
            for (usize i = 0; i < num_groups; ++i) {
                out.m_groups[ring_base + i] = SchedGroup{
                    .span = group_spans[i],
                    .next = &out.m_groups[ring_base + ((i + 1) % num_groups)],
                };
            }

            for (CpuNum cpu = 0; cpu < MAX_CPU; ++cpu) {
                if (!domain_span.test(cpu)) {
                    continue;
                }
                SchedGroup const *local = nullptr;
                for (usize i = 0; i < num_groups; ++i) {
                    if (out.m_groups[ring_base + i].span.test(cpu)) {
                        local = &out.m_groups[ring_base + i];
                        break;
                    }
                }

                out.append_domain(cpu, level, domain_span, local);
            }
        }
    }
}

/// Populates |out| from a NUMA node lookup function |node_of| when sub-node cache/SMT data is
/// absent: CPUs on the same node form an Llc domain of single-CPU groups, and multiple nodes form
/// an enclosing Numa domain of node groups.
template <typename NodeOf>
    requires std::invocable<NodeOf const &, CpuNum> &&
             std::equality_comparable<std::invoke_result_t<NodeOf const &, CpuNum>>
constexpr auto build_node_topology(TopologyStorage &out, CpuMask const &possible,
                                   NodeOf const &node_of) -> void {
    auto const same_node = [&node_of](CpuNum const a, CpuNum const b) -> bool {
        return node_of(a) == node_of(b);
    };
    build_topology(out, possible,
                   TopologyRelations{
                       .same_core = [](CpuNum const a, CpuNum const b) { return a == b; },
                       .same_llc = same_node,
                       .same_package = same_node,
                       .same_node = same_node,
                   });
}

} // namespace sched_domain

#endif // #ifndef SCHED_DOMAIN_SCHED_DOMAIN_HPP
