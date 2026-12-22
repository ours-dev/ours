/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef COUNTERS_INDEX_HPP
#define COUNTERS_INDEX_HPP 1

#include <ours/counters.hpp>
#include <ours/status.hpp>
#include <ours/types.hpp>

#include <array>
#include <iterator>
#include <ranges>
#include <span>
#include <string_view>

#include <cstddef>

#include <counters/group.hpp>
#include <ustl/option.hpp>
#include <ustl/result.hpp>

/// The names of the kernel's counters, as a tree: the dotted name "schedule.steals" is the counter
/// `steals` in the group `schedule`. A name is a path of segments, and a group holds the counters
/// below it however deep.
///
/// What a name stands for is a type. A node of the tree is a Group or a Counter, and each has only
/// what is true of it: a group has children and the counters below it, a counter has the place of
/// its count and its kind. A path that may end in either is an Entry, which says which.
///
/// Siblings are kept in name order, and the counters are numbered in depth-first order, so a
/// lookup walks one sibling list a segment and a group's counters are one contiguous run of that
/// numbering, read as a range.
///
/// The tree is built from the descriptors of <ours/counters.hpp> and is the same for every holder of
/// them. It keeps views into the descriptors' names, which must outlive it. Storage is fixed, so it
/// needs no allocator, and so the views of its nodes point into it: it must not move or be built
/// again while one is in use.
namespace counters {
static_assert(sizeof(ours::CounterDescriptor::name) == MAX_NAME_BYTES + 1);

/// The most counters a tree holds.
inline constexpr auto MAX_COUNTERS = usize{512};

/// The most nodes, the root and the groups and the counters together.
inline constexpr auto MAX_NODES = usize{1024};

/// A node of an Index, as a number that can travel where a view cannot (a connection's cookie):
/// meaningful only to the Index that gave it.
enum class NodeId : u32 {};

/// Why Index::build() refused its descriptors.
struct BuildError {
    /// InvArgs for a name with an empty segment (a leading, trailing or doubled dot, or no name at
    /// all), a '/', or no terminating NUL; AlreadyExists for a name given twice, or a name that is
    /// a counter and the front of another, since one node cannot be both; NoResource for more than
    /// MAX_COUNTERS counters or MAX_NODES nodes.
    ours::Status status;

    /// The index of the descriptor it refused: the second of two names given twice, and the one
    /// that came second of a counter and a group of its name. descriptors.size() when it failed on
    /// their number.
    usize descriptor;
};

class Index final {
    struct Node;

  public:
    class Counter;
    class Group;
    class Entry;
    class Children;

    /// A counter: a name in a group, and where its count is and how its counts add up.
    class Counter final {
      public:
        [[nodiscard]]
        auto id() const -> NodeId;

        /// The last segment of its name: "steals" of "schedule.steals".
        [[nodiscard]]
        auto segment() const -> std::string_view;

        /// The index of its descriptor, which is the place of its count in a CPU's part of the
        /// counts.
        [[nodiscard]]
        auto index() const -> u32;

        [[nodiscard]]
        auto type() const -> ours::CounterType;

        [[nodiscard]]
        auto unit() const -> ours::CounterUnit;

        [[nodiscard]]
        auto flags() const -> ours::CounterFlags;

        /// Whether it is a counter of |index|, not of another tree built from the same names.
        [[nodiscard]]
        constexpr auto is_of(Index const &index) const -> bool {
            return m_index == &index;
        }

        friend constexpr auto operator==(Counter const &, Counter const &) -> bool = default;

      private:
        friend class Index;
        friend class Entry;
        friend struct CounterAt;

        constexpr Counter(Index const *const index, u32 const node)
            : m_index(index), m_node(node) {}

        Index const *m_index;
        u32 m_node;
    };

    /// Turns the number of a counter in the tree's own numbering into the counter.
    struct CounterAt {
        Index const *index;

        [[nodiscard]]
        auto operator()(u32 node) const -> Counter;
    };
    using Counters = std::ranges::transform_view<std::span<u32 const>, CounterAt>;

    /// A group: the names that share a prefix of segments, the root being the one with no name.
    class Group final {
      public:
        [[nodiscard]]
        auto id() const -> NodeId;

        /// The last segment of its name, "" for the root.
        [[nodiscard]]
        auto segment() const -> std::string_view;

        [[nodiscard]]
        auto entry() const -> Entry;

        /// Its children, groups and counters, in name order.
        [[nodiscard]]
        auto children() const -> Children;

        /// The child whose segment is |segment|.
        [[nodiscard]]
        auto child(std::string_view segment) const -> ustl::Option<Entry>;

        /// Every counter at or below it, in the order of the tree. The counters of a group are
        /// next to each other in that order, so this is a slice of its parent's.
        [[nodiscard]]
        auto counters() const -> Counters;

        /// Writes the dotted name of |counter| from this group down into |out|: "vmo.create" for
        /// `create` below `dispatcher` from `dispatcher`. Returns the name, a view of |out|; none
        /// when |counter| is not below the group, or all of the name does not fit.
        [[nodiscard]]
        auto relative_name(Counter counter, std::span<char> out) const
            -> ustl::Option<std::string_view>;

        /// Whether it is a group of |index|, not of another tree built from the same names.
        [[nodiscard]]
        constexpr auto is_of(Index const &index) const -> bool {
            return m_index == &index;
        }

        friend constexpr auto operator==(Group const &, Group const &) -> bool = default;

      private:
        friend class Index;
        friend class Entry;

        constexpr Group(Index const *const index, u32 const node) : m_index(index), m_node(node) {}

        Index const *m_index;
        u32 m_node;
    };

    /// A name that may be a group or a counter, as a path or a listing finds it.
    class Entry final {
      public:
        [[nodiscard]]
        auto id() const -> NodeId;

        [[nodiscard]]
        auto segment() const -> std::string_view;

        [[nodiscard]]
        auto as_group() const -> ustl::Option<Group>;

        [[nodiscard]]
        auto as_counter() const -> ustl::Option<Counter>;

        friend constexpr auto operator==(Entry const &, Entry const &) -> bool = default;

      private:
        friend class Index;
        friend class Group;
        friend class Children;

        constexpr Entry(Index const *const index, u32 const node) : m_index(index), m_node(node) {}

        Index const *m_index;
        u32 m_node;
    };

    /// The children of one group, in name order: a forward range of Entry, so a loop over a group
    /// is a range-for and the algorithms of <algorithm> and <ranges> read it as they read any
    /// sequence.
    class Children final {
      public:
        class Iterator final {
          public:
            using difference_type = std::ptrdiff_t;
            using value_type = Entry;
            using iterator_concept = std::forward_iterator_tag;

            constexpr Iterator() = default;

            [[nodiscard]]
            auto operator*() const -> Entry;

            auto operator++() -> Iterator &;

            auto operator++(int) -> Iterator {
                auto const before = *this;
                ++*this;
                return before;
            }

            friend constexpr auto operator==(Iterator const &, Iterator const &) -> bool = default;

          private:
            friend class Children;

            constexpr Iterator(Index const *const index, u32 const current)
                : m_index(index), m_current(current) {}

            Index const *m_index = nullptr;
            u32 m_current = NO_NODE;
        };

        [[nodiscard]]
        constexpr auto begin() const -> Iterator {
            return Iterator{m_index, m_first};
        }

        [[nodiscard]]
        constexpr auto end() const -> Iterator {
            return Iterator{m_index, NO_NODE};
        }

      private:
        friend class Group;

        constexpr Children(Index const *const index, u32 const first)
            : m_index(index), m_first(first) {}

        Index const *m_index;
        u32 m_first;
    };

    /// An empty tree: the root, and nothing in it.
    constexpr Index() = default;

    /// The nodes and the views of them point into the tree, so it stays where it is.
    Index(Index const &) = delete;
    auto operator=(Index const &) -> Index & = delete;

    /// Forgets every counter and group: the tree is empty again.
    auto clear() -> void;

    /// Builds the tree of |descriptors|, forgetting any it held. The counter at index i of
    /// |descriptors| is the one whose count is the i-th word of a CPU's part of the counts' VMO.
    /// The tree is built where it is, since it is too large to hand around by value, and a refused
    /// build leaves it empty.
    [[nodiscard]]
    auto build(std::span<ours::CounterDescriptor const> descriptors)
        -> ustl::Result<void, BuildError>;

    [[nodiscard]]
    auto root() const -> Group;

    [[nodiscard]]
    auto node_count() const -> usize {
        return m_node_count;
    }

    [[nodiscard]]
    auto counter_count() const -> usize {
        return m_counter_count;
    }

    /// What the dotted name |dotted| stands for; the root for "". None for a name that is not in
    /// the tree, or has an empty segment, or goes on below a counter.
    [[nodiscard]]
    auto find(std::string_view dotted) const -> ustl::Option<Entry>;

    /// The node |id| names, which must be one this tree gave out.
    [[nodiscard]]
    auto entry(NodeId id) const -> Entry;

  private:
    static constexpr auto NO_NODE = u32{0xFFFF'FFFF};
    static constexpr auto NO_COUNTER = u32{0xFFFF'FFFF};

    /// A node is linked to its relatives by the place they have in |m_nodes|, which keeps the
    /// storage one flat array with no pointers into itself.
    struct Node {
        std::string_view segment;
        u32 parent = NO_NODE;
        u32 first_child = NO_NODE;
        u32 next_sibling = NO_NODE;
        u32 counter = NO_COUNTER;
        u32 first_counter = 0;
        u32 last_counter = 0;
        ours::CounterType type = ours::CounterType::Sum;
        ours::CounterUnit unit = ours::CounterUnit::Count;
        ours::CounterFlags flags = ours::CounterFlags::None;
    };

    /// Where |segment| is in the sorted children of |directory|, or where it would go.
    struct Place {
        /// The child before it, NO_NODE when it would be first.
        u32 previous;

        /// The child that has it, NO_NODE when there is none.
        u32 found;
    };

    /// Adds the counter |name| of index |counter|; the status build() refuses with.
    [[nodiscard]]
    auto insert(std::string_view name, u32 counter, ours::CounterType type, ours::CounterUnit unit,
                ours::CounterFlags flags) -> ours::Status;

    [[nodiscard]]
    auto locate(u32 directory, std::string_view segment) const -> Place;

    /// The directory |segment| under |directory|, made if it is not there. None when the storage is
    /// full.
    [[nodiscard]]
    auto enter(u32 directory, std::string_view segment) -> ustl::Option<u32>;

    /// Makes a node for |segment| under |parent|, after |previous| in its list, or first when
    /// |previous| is NO_NODE. None when the storage is full.
    [[nodiscard]]
    auto make_node(std::string_view segment, u32 parent, u32 previous) -> ustl::Option<u32>;

    /// Numbers the counters and sets the range each node covers.
    auto number_counters() -> void;

    [[nodiscard]]
    auto is_counter(u32 const node) const -> bool {
        return m_nodes[node].counter != NO_COUNTER;
    }

    std::array<Node, MAX_NODES> m_nodes{};

    /// The node of the counter with each number.
    std::array<u32, MAX_COUNTERS> m_counters{};
    u32 m_node_count = 1;
    u32 m_counter_count = 0;
};
} // namespace counters

/// A group's children are a view: they are made by a call, hold only where to start, and are cheap
/// to copy, so a pipeline may take them straight from `group.children()`.
// The name is the standard's, which this specialises.
template <>
inline constexpr bool
    std::ranges::enable_view<counters::Index::Children> = // NOLINT(readability-identifier-naming)
    true;

#endif // #ifndef COUNTERS_INDEX_HPP
