/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef OURS_MM_VM_PAGE_LIST_HPP
#define OURS_MM_VM_PAGE_LIST_HPP 1

#include <ours/assert.hpp>
#include <ours/mm/pm_frame.hpp>
#include <ours/mm/types.hpp>
#include <ours/status.hpp>

#include <array>
#include <bit>
#include <new>
#include <type_traits>
#include <utility>

#include <ustl/collections/allocator.hpp>
#include <ustl/collections/btree.hpp>
#include <ustl/util/move.hpp>
#include <ustl/util/noncopyable.hpp>

namespace ours::mm {
/// Move-only RAII owner of a single VMO page-list entry: empty, an owned
/// `VmPage *`, or a zero marker (content known to be all zeros without holding
/// a physical page).
///
/// Packed into one word using `Kind` in the low `KIND_BITS` alignment bits of
/// `PageFrame` (`PageFrame::ALIGNMENT == 64`, leaving 6 low bits clear):
/// - Word `0` is empty (`Kind::Page` with null payload).
/// - Non-zero word with `Kind::Page` is an owned `VmPage *` (no masking needed
///   on read).
/// - `Kind::ZeroMarker` is a zero marker.
/// - Remaining values in `KIND_BITS` are reserved for future entry kinds
///   (such as compressed references, loaned pages, or sparse zero intervals).
///
/// Destroying or overwriting an entry that still owns a page trips a debug
/// assertion, so callers cannot silently leak physical frames.
class VmPageOrMarker final {
    using Self = VmPageOrMarker;

  public:
    /// Tag stored in the low `KIND_BITS` of `m_word`.
    enum class Kind : usize {
        Page = 0,
        ZeroMarker = 1,
    };

    static constexpr usize KIND_BITS = 3;
    static constexpr usize KIND_MASK = (usize{1} << KIND_BITS) - 1;

    static_assert(PageFrame::ALIGNMENT >= (usize{1} << KIND_BITS),
                  "Kind tag bits must fit inside PageFrame's alignment");

    constexpr VmPageOrMarker() noexcept = default;

    ~VmPageOrMarker() noexcept {
        DEBUG_ASSERT(!is_page(), "VmPageOrMarker destroyed while still owning a VmPage");
    }

    VmPageOrMarker(Self &&other) noexcept : m_word(std::exchange(other.m_word, 0)) {}

    auto operator=(Self &&other) noexcept -> Self & {
        if (this != &other) {
            DEBUG_ASSERT(!is_page(), "overwriting an owned VmPage would leak it");
            m_word = std::exchange(other.m_word, 0);
        }
        return *this;
    }

    VmPageOrMarker(Self const &) = delete;
    auto operator=(Self const &) -> Self & = delete;

    [[nodiscard]]
    static constexpr auto empty() noexcept -> Self {
        return Self();
    }

    [[nodiscard]]
    static constexpr auto zero_marker() noexcept -> Self {
        return Self(encode(0, Kind::ZeroMarker));
    }

    [[nodiscard]]
    static auto page(VmPage *const frame) noexcept -> Self {
        DEBUG_ASSERT(frame != nullptr, "an empty entry is represented by VmPageOrMarker::empty()");
        auto const raw = reinterpret_cast<usize>(frame);
        DEBUG_ASSERT((raw & KIND_MASK) == 0, "VmPage pointer {:#x} violates alignment", raw);
        return Self(encode(raw, Kind::Page));
    }

    [[nodiscard]]
    constexpr auto kind() const noexcept -> Kind {
        return static_cast<Kind>(m_word & KIND_MASK);
    }

    [[nodiscard]]
    constexpr auto is_empty() const noexcept -> bool {
        return m_word == 0;
    }

    [[nodiscard]]
    constexpr auto is_zero_marker() const noexcept -> bool {
        return kind() == Kind::ZeroMarker;
    }

    [[nodiscard]]
    constexpr auto is_page() const noexcept -> bool {
        return !is_empty() && kind() == Kind::Page;
    }

    /// Non-owning peek at the page pointer, or nullptr when this entry holds
    /// no page (empty or zero marker).
    [[nodiscard]]
    auto page() const noexcept -> VmPage * {
        if (!is_page()) {
            return nullptr;
        }
        return reinterpret_cast<VmPage *>(payload());
    }

    /// Transfers ownership of the page out of this entry, leaving it empty.
    [[nodiscard]]
    auto release_page() noexcept -> VmPage * {
        DEBUG_ASSERT(is_page(), "release_page() requires a page entry");
        auto *const frame = reinterpret_cast<VmPage *>(payload());
        m_word = 0;
        return frame;
    }

    /// Clears a zero marker, leaving the entry empty.
    auto clear_zero_marker() noexcept -> void {
        DEBUG_ASSERT(is_zero_marker(), "clear_zero_marker() requires a zero-marker entry");
        m_word = 0;
    }

    /// Atomically replaces this entry's content with |other| and returns the
    /// previous content.
    [[nodiscard]]
    auto swap(Self &&other) noexcept -> Self {
        auto const prev = m_word;
        m_word = std::exchange(other.m_word, 0);
        return Self(prev);
    }

  private:
    static constexpr auto encode(usize const payload_bits, Kind const tag) noexcept -> usize {
        return payload_bits | static_cast<usize>(tag);
    }

    [[nodiscard]]
    constexpr auto payload() const noexcept -> usize {
        return m_word & ~KIND_MASK;
    }

    explicit constexpr VmPageOrMarker(usize const word) noexcept : m_word(word) {}

    usize m_word = 0;
};

/// Sparse indexed store of `VmPageOrMarker` entries, chunked into fixed
/// power-of-two `FanOut`-entry nodes keyed by aligned chunk base.
///
/// Parameterized by `FanOut` (default 16 -> 64 KiB per tree key, 128-byte
/// node slab) and `Allocator` (default `ustl::collections::Allocator`), with
/// runtime `MemoryResource` injection so callers or tests can supply custom
/// memory pools or deterministic OOM injectors.
///
/// Class invariants:
/// - Every `Node` present in `m_nodes` contains at least one non-empty entry.
/// - `m_nr_pages` equals the exact count of `VmPageOrMarker::is_page()` entries
///   across all nodes.
/// - The list must be empty before destruction (`drain()` or `remove_*()`).
template <usize FanOut = 16, template <typename> class Allocator = ustl::collections::Allocator>
class BasicVmPageList final {
    using Self = BasicVmPageList;

  public:
    static_assert(std::has_single_bit(FanOut), "VmPageList FanOut must be a power of two");

    static constexpr usize PAGE_FAN_OUT = FanOut;
    static constexpr usize FAN_OUT_SHIFT = static_cast<usize>(std::countr_zero(FanOut));
    static constexpr PgOff FAN_OUT_MASK = static_cast<PgOff>(FanOut - 1);

    /// Controls early termination during range and mutating walks.
    enum class VisitAction : u8 {
        Continue,
        Stop,
    };

    BasicVmPageList() = default;

    explicit BasicVmPageList(ustl::collections::MemoryResource &resource)
        requires(std::constructible_from<Allocator<std::byte>, ustl::collections::MemoryResource &>)
        : m_node_alloc(resource), m_nodes(TreeAllocator(resource)) {}

    ~BasicVmPageList() {
        DEBUG_ASSERT(m_nodes.empty() && m_nr_pages == 0, "VmPageList destroyed with live entries");
    }

    [[nodiscard]]
    auto is_empty() const noexcept -> bool {
        return m_nodes.empty();
    }

    /// Number of real pages currently stored across all chunks (zero markers
    /// are excluded).
    [[nodiscard]]
    auto nr_pages() const noexcept -> usize {
        return m_nr_pages;
    }

    /// Non-owning view of the entry at |index|, or nullptr when empty (whether
    /// its chunk exists or not).
    [[nodiscard]]
    auto lookup(PgOff const index) const noexcept -> VmPageOrMarker const * {
        auto const found = m_nodes.find(chunk_base(index));
        if (found.is_none()) {
            return nullptr;
        }
        auto const &entry = found.value()->second->at(entry_index(index));
        if (entry.is_empty()) {
            return nullptr;
        }
        return &entry;
    }

    /// Visits every occupied entry in the list in ascending index order.
    /// |visitor| takes `(PgOff index, VmPageOrMarker const &entry)` and may
    /// return `void` or `VisitAction`.
    template <typename Visitor>
    auto for_each(Visitor &&visitor) const -> void {
        for (auto const &[base, node]: m_nodes) {
            for (usize i = 0; i < PAGE_FAN_OUT; ++i) {
                auto const &entry = node->at(i);
                if (entry.is_empty()) {
                    continue;
                }
                if (invoke_const_visitor(visitor, base + i, entry) == VisitAction::Stop) {
                    return;
                }
            }
        }
    }

    /// Visits every occupied entry in `[first, last)` in ascending index order,
    /// descending the tree once at `chunk_base(first)`.
    /// |visitor| takes `(PgOff index, VmPageOrMarker const &entry)` and may
    /// return `void` or `VisitAction`.
    template <typename Visitor>
    auto for_each_in_range(PgOff const first, PgOff const last, Visitor &&visitor) const -> void {
        if (first >= last) {
            return;
        }
        auto found = m_nodes.lower_bound(chunk_base(first));
        if (found.is_none()) {
            return;
        }
        for (auto it = found.value(); it != m_nodes.end() && it->first < last; ++it) {
            auto const base = it->first;
            auto const &node = *it->second;
            usize start = 0;
            if (first > base) {
                start = static_cast<usize>(first - base);
            }
            usize end = PAGE_FAN_OUT;
            if (static_cast<usize>(last - base) < PAGE_FAN_OUT) {
                end = static_cast<usize>(last - base);
            }
            for (usize i = start; i < end; ++i) {
                auto const &entry = node.at(i);
                if (entry.is_empty()) {
                    continue;
                }
                if (invoke_const_visitor(visitor, base + i, entry) == VisitAction::Stop) {
                    return;
                }
            }
        }
    }

    /// Whether any entry in `[first, last)` holds a page or a zero marker.
    [[nodiscard]]
    auto has_content_in(PgOff const first, PgOff const last) const -> bool {
        bool found = false;
        for_each_in_range(first, last, [&found](PgOff, VmPageOrMarker const &) {
            found = true;
            return VisitAction::Stop;
        });
        return found;
    }

    /// Number of real pages in `[first, last)` (zero markers excluded).
    [[nodiscard]]
    auto nr_pages_in(PgOff const first, PgOff const last) const -> usize {
        usize count = 0;
        for_each_in_range(first, last, [&count](PgOff, VmPageOrMarker const &entry) {
            if (entry.is_page()) {
                count += 1;
            }
        });
        return count;
    }

    /// Installs a non-empty |entry| at |index|, taking ownership only on
    /// `Status::Ok`. Refuses to overwrite an occupied position (`AlreadyExists`)
    /// and returns `OutOfMem` if chunk or tree storage cannot be allocated.
    /// On any error, |entry| is left untouched so the caller retains ownership.
    [[nodiscard]]
    auto insert(PgOff const index, VmPageOrMarker &entry) -> Status {
        DEBUG_ASSERT(!entry.is_empty(), "cannot insert an empty VmPageOrMarker");
        auto const base = chunk_base(index);
        auto const off = entry_index(index);

        if (auto found = m_nodes.find(base); found.is_some()) {
            auto &existing = found.value()->second->at(off);
            if (!existing.is_empty()) {
                return Status::AlreadyExists;
            }
            if (entry.is_page()) {
                m_nr_pages += 1;
            }
            existing = ustl::move(entry);
            return Status::Ok;
        }

        auto *const node = create_node();
        if (node == nullptr) {
            return Status::OutOfMem;
        }
        NodeGuard guard{this, node};
        auto inserted = m_nodes.try_emplace(base, node);
        if (inserted.is_err()) {
            return Status::OutOfMem;
        }
        DEBUG_ASSERT(inserted.unwrap().second, "chunk {} appeared during insertion", base);
        guard.release();
        if (entry.is_page()) {
            m_nr_pages += 1;
        }
        node->at(off) = ustl::move(entry);
        return Status::Ok;
    }

    /// Installs |page| at |index|. On error, |page| remains owned by caller.
    [[nodiscard]]
    auto insert_page(PgOff const index, VmPage *const page) -> Status {
        auto entry = VmPageOrMarker::page(page);
        auto const status = insert(index, entry);
        if (Status::Ok != status) {
            auto _ = entry.release_page();
        }
        return status;
    }

    /// Installs a zero marker at |index|.
    [[nodiscard]]
    auto insert_zero_marker(PgOff const index) -> Status {
        auto entry = VmPageOrMarker::zero_marker();
        return insert(index, entry);
    }

    /// Removes and returns whatever occupies |index|, or
    /// `VmPageOrMarker::empty()` when absent. Prunes the chunk if emptied.
    [[nodiscard]]
    auto remove(PgOff const index) -> VmPageOrMarker {
        auto found = m_nodes.find(chunk_base(index));
        if (found.is_none()) {
            return VmPageOrMarker::empty();
        }
        auto it = found.value();
        auto *const node = it->second;
        auto taken = ustl::move(node->at(entry_index(index)));
        if (taken.is_page()) {
            m_nr_pages -= 1;
        }
        if (node->is_empty()) {
            auto _ = m_nodes.erase(it);
            destroy_node(node);
        }
        return taken;
    }

    /// Removes the page at |index| and returns it, or nullptr if empty or
    /// holding a zero marker (a zero marker is left untouched).
    [[nodiscard]]
    auto remove_page(PgOff const index) -> VmPage * {
        auto found = m_nodes.find(chunk_base(index));
        if (found.is_none()) {
            return nullptr;
        }
        auto it = found.value();
        auto *const node = it->second;
        auto &entry = node->at(entry_index(index));
        if (!entry.is_page()) {
            return nullptr;
        }
        auto *const frame = entry.release_page();
        m_nr_pages -= 1;
        if (node->is_empty()) {
            auto _ = m_nodes.erase(it);
            destroy_node(node);
        }
        return frame;
    }

    /// Removes the zero marker at |index|, returning false if none is present.
    [[nodiscard]]
    auto remove_zero_marker(PgOff const index) -> bool {
        auto found = m_nodes.find(chunk_base(index));
        if (found.is_none()) {
            return false;
        }
        auto it = found.value();
        auto *const node = it->second;
        auto &entry = node->at(entry_index(index));
        if (!entry.is_zero_marker()) {
            return false;
        }
        entry.clear_zero_marker();
        if (node->is_empty()) {
            auto _ = m_nodes.erase(it);
            destroy_node(node);
        }
        return true;
    }

    /// Replaces the existing zero marker at |index| with |page| in place.
    /// Allocates nothing and cannot fail.
    auto replace_zero_marker(PgOff const index, VmPage *const page) -> void {
        auto found = m_nodes.find(chunk_base(index));
        DEBUG_ASSERT(found.is_some(), "no chunk for zero marker at index {}", index);
        auto &entry = found.value()->second->at(entry_index(index));
        DEBUG_ASSERT(entry.is_zero_marker(), "no zero marker at index {} to replace", index);
        entry.clear_zero_marker();
        entry = VmPageOrMarker::page(page);
        m_nr_pages += 1;
    }

    /// Replaces the existing page at |index| with a zero marker in place and
    /// returns the removed page. Allocates nothing and cannot fail.
    [[nodiscard]]
    auto replace_page_with_zero_marker(PgOff const index) -> VmPage * {
        auto found = m_nodes.find(chunk_base(index));
        DEBUG_ASSERT(found.is_some(), "no chunk for page at index {}", index);
        auto &entry = found.value()->second->at(entry_index(index));
        DEBUG_ASSERT(entry.is_page(), "no page at index {} to replace", index);
        auto *const frame = entry.release_page();
        entry = VmPageOrMarker::zero_marker();
        m_nr_pages -= 1;
        return frame;
    }

    /// Visits every occupied entry in `[first, last)` mutably, allowing the
    /// visitor to release pages, clear markers, or replace content in place.
    /// Automatically updates `m_nr_pages` and prunes chunks emptied during the
    /// walk (including when the visitor returns `VisitAction::Stop`).
    template <typename Visitor>
    auto remove_in_range(PgOff const first, PgOff const last, Visitor &&visitor) -> void {
        if (first >= last) {
            return;
        }
        auto found = m_nodes.lower_bound(chunk_base(first));
        if (found.is_none()) {
            return;
        }
        auto it = found.value();
        while (it != m_nodes.end() && it->first < last) {
            auto const base = it->first;
            auto *const node = it->second;
            usize start = 0;
            if (first > base) {
                start = static_cast<usize>(first - base);
            }
            usize end = PAGE_FAN_OUT;
            if (static_cast<usize>(last - base) < PAGE_FAN_OUT) {
                end = static_cast<usize>(last - base);
            }
            bool stop = false;
            for (usize i = start; i < end; ++i) {
                auto &entry = node->at(i);
                if (entry.is_empty()) {
                    continue;
                }
                auto const was_page = entry.is_page();
                auto const action = invoke_mut_visitor(visitor, base + i, entry);
                auto const is_page_now = entry.is_page();
                if (was_page && !is_page_now) {
                    m_nr_pages -= 1;
                } else if (!was_page && is_page_now) {
                    m_nr_pages += 1;
                }
                if (action == VisitAction::Stop) {
                    stop = true;
                    break;
                }
            }
            if (node->is_empty()) {
                it = m_nodes.erase(it);
                destroy_node(node);
            } else {
                ++it;
            }
            if (stop) {
                return;
            }
        }
    }

    /// Visits every occupied entry across the entire list mutably, pruning any
    /// chunks emptied during the walk.
    template <typename Visitor>
    auto remove_all(Visitor &&visitor) -> void {
        auto it = m_nodes.begin();
        while (it != m_nodes.end()) {
            auto const base = it->first;
            auto *const node = it->second;
            bool stop = false;
            for (usize i = 0; i < PAGE_FAN_OUT; ++i) {
                auto &entry = node->at(i);
                if (entry.is_empty()) {
                    continue;
                }
                auto const was_page = entry.is_page();
                auto const action = invoke_mut_visitor(visitor, base + i, entry);
                auto const is_page_now = entry.is_page();
                if (was_page && !is_page_now) {
                    m_nr_pages -= 1;
                } else if (!was_page && is_page_now) {
                    m_nr_pages += 1;
                }
                if (action == VisitAction::Stop) {
                    stop = true;
                    break;
                }
            }
            if (node->is_empty()) {
                it = m_nodes.erase(it);
                destroy_node(node);
            } else {
                ++it;
            }
            if (stop) {
                return;
            }
        }
    }

    /// Moves all chunks out of |from| into this empty list in O(1), with no
    /// allocations.
    auto take_all_from(Self &from) noexcept -> void {
        DEBUG_ASSERT(m_nodes.empty() && m_nr_pages == 0, "destination VmPageList must be empty");
        std::swap(m_node_alloc, from.m_node_alloc);
        m_nodes.swap(from.m_nodes);
        std::swap(m_nr_pages, from.m_nr_pages);
    }

    /// Hands every owned page to |visitor| (`void(VmPage *)`), clears all zero
    /// markers, and empties the list.
    template <typename Visitor>
    auto drain(Visitor &&visitor) -> void {
        for (auto &[_, node]: m_nodes) {
            for (usize i = 0; i < PAGE_FAN_OUT; ++i) {
                auto &entry = node->at(i);
                if (entry.is_page()) {
                    visitor(entry.release_page());
                } else if (entry.is_zero_marker()) {
                    entry.clear_zero_marker();
                }
            }
            destroy_node(node);
        }
        m_nodes.clear();
        m_nr_pages = 0;
    }

  private:
    USTL_NO_MOVEABLE_AND_COPYABLE(BasicVmPageList);

    class Node final {
      public:
        Node() noexcept = default;
        ~Node() noexcept = default;
        USTL_NO_MOVEABLE_AND_COPYABLE(Node);

        [[nodiscard]]
        auto at(usize const index) noexcept -> VmPageOrMarker & {
            DEBUG_ASSERT(index < PAGE_FAN_OUT);
            return m_entries[index];
        }

        [[nodiscard]]
        auto at(usize const index) const noexcept -> VmPageOrMarker const & {
            DEBUG_ASSERT(index < PAGE_FAN_OUT);
            return m_entries[index];
        }

        [[nodiscard]]
        auto is_empty() const noexcept -> bool {
            for (auto const &entry: m_entries) {
                if (!entry.is_empty()) {
                    return false;
                }
            }
            return true;
        }

      private:
        std::array<VmPageOrMarker, PAGE_FAN_OUT> m_entries{};
    };
    static_assert(sizeof(Node) == PAGE_FAN_OUT * sizeof(VmPageOrMarker),
                  "Node must contain no padding beyond its entry array");

    using NodeAllocator = Allocator<Node>;
    using TreeAllocator = Allocator<std::pair<PgOff const, Node *>>;

    /// RAII rollback guard for a freshly allocated Node before B-tree insertion.
    class NodeGuard final {
      public:
        NodeGuard(Self *const owner, Node *const node) noexcept : m_owner(owner), m_node(node) {}

        ~NodeGuard() noexcept {
            if (m_node != nullptr) {
                m_owner->destroy_node(m_node);
            }
        }

        NodeGuard(NodeGuard const &) = delete;
        auto operator=(NodeGuard const &) -> NodeGuard & = delete;

        auto release() noexcept -> void {
            m_node = nullptr;
        }

      private:
        Self *m_owner;
        Node *m_node;
    };

    [[nodiscard]]
    auto create_node() noexcept -> Node * {
        auto mem = m_node_alloc.try_allocate(1);
        if (mem.is_err()) {
            return nullptr;
        }
        return new (mem.value()) Node();
    }

    auto destroy_node(Node *const node) noexcept -> void {
        node->~Node();
        m_node_alloc.deallocate(node, 1);
    }

    [[nodiscard]]
    static constexpr auto chunk_base(PgOff const index) noexcept -> PgOff {
        return static_cast<PgOff>(static_cast<usize>(index) & ~static_cast<usize>(FAN_OUT_MASK));
    }

    [[nodiscard]]
    static constexpr auto entry_index(PgOff const index) noexcept -> usize {
        return static_cast<usize>(index) & static_cast<usize>(FAN_OUT_MASK);
    }

    template <typename Visitor>
    static auto invoke_const_visitor(Visitor &&visitor, PgOff const index,
                                     VmPageOrMarker const &entry) -> VisitAction {
        if constexpr (std::is_same_v<decltype(visitor(index, entry)), VisitAction>) {
            return visitor(index, entry);
        } else {
            visitor(index, entry);
            return VisitAction::Continue;
        }
    }

    template <typename Visitor>
    static auto invoke_mut_visitor(Visitor &&visitor, PgOff const index, VmPageOrMarker &entry)
        -> VisitAction {
        if constexpr (std::is_same_v<decltype(visitor(index, entry)), VisitAction>) {
            return visitor(index, entry);
        } else {
            visitor(index, entry);
            return VisitAction::Continue;
        }
    }

    NodeAllocator m_node_alloc{};
    ustl::collections::BTreeMap<PgOff, Node *, ustl::collections::detail::DefaultCompare<PgOff>,
                                TreeAllocator>
        m_nodes{};
    usize m_nr_pages = 0;
};

using VmPageList = BasicVmPageList<>;

} // namespace ours::mm

#endif // #ifndef OURS_MM_VM_PAGE_LIST_HPP
