/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef OURS_MM_VM_PAGE_LIST_HPP
#define OURS_MM_VM_PAGE_LIST_HPP 1

#include <ours/assert.hpp>
#include <ours/mm/pm_frame.hpp>
#include <ours/mm/types.hpp>
#include <ours/status.hpp>

#include <array>
#include <limits>
#include <new>
#include <type_traits>
#include <utility>

#include <ustl/collections/btree.hpp>
#include <ustl/util/move.hpp>
#include <ustl/util/noncopyable.hpp>

namespace ours::mm {
/// Sparse indexed store of VMO page slots, chunked into fixed 16-slot nodes
/// (64 KiB per tree entry) keyed by aligned chunk base.
///
/// Each slot holds one of three states: empty, an owned `VmPage *`, or a zero
/// marker (content known to be all zeros without holding a physical page).
/// `Slot` is move-only RAII: destroying or overwriting a `Slot` that still
/// owns a page trips a debug assertion, so callers cannot silently drop page
/// ownership.
///
/// Class invariants:
/// - Every `Node` present in `m_nodes` contains at least one non-empty slot.
/// - `m_nr_pages` equals the exact count of `Slot::is_page()` entries across
///   all nodes.
/// - The list must be empty before destruction (`drain()` or `remove_*()`).
class VmPageList final {
    using Self = VmPageList;

  public:
    static constexpr usize PAGE_FAN_OUT = 16;
    static constexpr usize FAN_OUT_SHIFT = 4;
    static constexpr PgOff FAN_OUT_MASK = PAGE_FAN_OUT - 1;
    static_assert((usize{1} << FAN_OUT_SHIFT) == PAGE_FAN_OUT);

    /// Controls early termination during range and mutating walks.
    enum class VisitAction : u8 {
        Continue,
        Stop,
    };

    /// Move-only RAII owner of a single slot's content: empty, an owned page,
    /// or a zero marker.
    ///
    /// Packed into one word: `0` is empty, `ZERO_MARKER` (bit 1) is a zero
    /// marker, and any other value is a `VmPage *` whose low alignment bits
    /// are clear (`PageFrame::ALIGNMENT == 64`).
    class Slot final {
      public:
        constexpr Slot() noexcept = default;

        ~Slot() noexcept {
            DEBUG_ASSERT(!is_page(), "Slot destroyed while still owning a VmPage");
        }

        Slot(Slot &&other) noexcept : m_word(std::exchange(other.m_word, 0)) {}

        auto operator=(Slot &&other) noexcept -> Slot & {
            if (this != &other) {
                DEBUG_ASSERT(!is_page(), "overwriting an owned VmPage would leak it");
                m_word = std::exchange(other.m_word, 0);
            }
            return *this;
        }

        Slot(Slot const &) = delete;
        auto operator=(Slot const &) -> Slot & = delete;

        [[nodiscard]]
        static constexpr auto empty() noexcept -> Slot {
            return Slot();
        }

        [[nodiscard]]
        static constexpr auto zero_marker() noexcept -> Slot {
            return Slot(ZERO_MARKER);
        }

        [[nodiscard]]
        static auto page(VmPage *const frame) noexcept -> Slot {
            DEBUG_ASSERT(frame != nullptr, "an empty slot is represented by Slot::empty()");
            auto const raw = reinterpret_cast<usize>(frame);
            DEBUG_ASSERT((raw & KIND_MASK) == 0, "VmPage pointer {:#x} violates alignment", raw);
            return Slot(raw);
        }

        [[nodiscard]]
        constexpr auto is_empty() const noexcept -> bool {
            return m_word == 0;
        }

        [[nodiscard]]
        constexpr auto is_zero_marker() const noexcept -> bool {
            return m_word == ZERO_MARKER;
        }

        [[nodiscard]]
        constexpr auto is_page() const noexcept -> bool {
            return !is_empty() && !is_zero_marker();
        }

        /// Non-owning peek at the page pointer, or nullptr when this slot holds
        /// no page (empty or zero marker).
        [[nodiscard]]
        auto page() const noexcept -> VmPage * {
            if (!is_page()) {
                return nullptr;
            }
            return reinterpret_cast<VmPage *>(m_word);
        }

        /// Transfers ownership of the page out of this slot, leaving it empty.
        [[nodiscard]]
        auto release_page() noexcept -> VmPage * {
            DEBUG_ASSERT(is_page(), "release_page() requires a page slot");
            auto *const frame = reinterpret_cast<VmPage *>(m_word);
            m_word = 0;
            return frame;
        }

        /// Clears a zero marker, leaving the slot empty.
        auto clear_zero_marker() noexcept -> void {
            DEBUG_ASSERT(is_zero_marker(), "clear_zero_marker() requires a zero-marker slot");
            m_word = 0;
        }

        /// Atomically replaces this slot's content with |other| and returns the
        /// previous content.
        [[nodiscard]]
        auto swap(Slot &&other) noexcept -> Slot {
            auto const prev = m_word;
            m_word = std::exchange(other.m_word, 0);
            return Slot(prev);
        }

      private:
        static constexpr usize ZERO_MARKER = 1_bit;
        static constexpr usize KIND_MASK = 0_bit | ZERO_MARKER;

        static_assert(PageFrame::ALIGNMENT > KIND_MASK,
                      "slot tag bits must fit inside PageFrame's alignment");

        explicit constexpr Slot(usize const word) noexcept : m_word(word) {}

        usize m_word = 0;
    };

    VmPageList() = default;

    ~VmPageList() {
        DEBUG_ASSERT(m_nodes.empty() && m_nr_pages == 0, "VmPageList destroyed with live slots");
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

    /// Non-owning view of the slot at |index|, or nullptr when the slot is
    /// empty (whether its chunk exists or not).
    [[nodiscard]]
    auto lookup(PgOff const index) const noexcept -> Slot const * {
        auto const found = m_nodes.find(chunk_base(index));
        if (found.is_none()) {
            return nullptr;
        }
        auto const &slot = found.value()->second->at(slot_index(index));
        if (slot.is_empty()) {
            return nullptr;
        }
        return &slot;
    }

    /// Visits every occupied slot in the list in ascending index order.
    /// |visitor| takes `(PgOff index, Slot const &slot)` and may return `void`
    /// or `VisitAction`.
    template <typename Visitor>
    auto for_each(Visitor &&visitor) const -> void {
        for (auto const &[base, node]: m_nodes) {
            for (usize i = 0; i < PAGE_FAN_OUT; ++i) {
                auto const &slot = node->at(i);
                if (slot.is_empty()) {
                    continue;
                }
                if (invoke_const_visitor(visitor, base + i, slot) == VisitAction::Stop) {
                    return;
                }
            }
        }
    }

    /// Visits every occupied slot in `[first, last)` in ascending index order,
    /// descending the tree once at `chunk_base(first)`.
    /// |visitor| takes `(PgOff index, Slot const &slot)` and may return `void`
    /// or `VisitAction`.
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
                auto const &slot = node.at(i);
                if (slot.is_empty()) {
                    continue;
                }
                if (invoke_const_visitor(visitor, base + i, slot) == VisitAction::Stop) {
                    return;
                }
            }
        }
    }

    /// Whether any slot in `[first, last)` holds a page or a zero marker.
    [[nodiscard]]
    auto has_content_in(PgOff const first, PgOff const last) const -> bool {
        bool found = false;
        for_each_in_range(first, last, [&found](PgOff, Slot const &) {
            found = true;
            return VisitAction::Stop;
        });
        return found;
    }

    /// Number of real pages in `[first, last)` (zero markers excluded).
    [[nodiscard]]
    auto nr_pages_in(PgOff const first, PgOff const last) const -> usize {
        usize count = 0;
        for_each_in_range(first, last, [&count](PgOff, Slot const &slot) {
            if (slot.is_page()) {
                count += 1;
            }
        });
        return count;
    }

    /// Installs a non-empty |slot| at |index|, taking ownership only on
    /// `Status::Ok`. Refuses to overwrite an occupied slot (`AlreadyExists`)
    /// and returns `OutOfMem` if chunk or tree storage cannot be allocated.
    /// On any error, |slot| is left untouched so the caller retains ownership.
    [[nodiscard]]
    auto insert(PgOff const index, Slot &slot) -> Status {
        DEBUG_ASSERT(!slot.is_empty(), "cannot insert an empty Slot");
        auto const base = chunk_base(index);
        auto const off = slot_index(index);

        if (auto found = m_nodes.find(base); found.is_some()) {
            auto &existing = found.value()->second->at(off);
            if (!existing.is_empty()) {
                return Status::AlreadyExists;
            }
            if (slot.is_page()) {
                m_nr_pages += 1;
            }
            existing = ustl::move(slot);
            return Status::Ok;
        }

        auto node = NodeOwner::create();
        if (!node) {
            return Status::OutOfMem;
        }
        auto inserted = m_nodes.try_emplace(base, ustl::move(node));
        if (inserted.is_err()) {
            return Status::OutOfMem;
        }
        DEBUG_ASSERT(inserted.unwrap().second, "chunk {} appeared during insertion", base);
        if (slot.is_page()) {
            m_nr_pages += 1;
        }
        inserted.unwrap().first->second->at(off) = ustl::move(slot);
        return Status::Ok;
    }

    /// Installs |page| at |index|. On error, |page| remains owned by caller.
    [[nodiscard]]
    auto insert_page(PgOff const index, VmPage *const page) -> Status {
        auto slot = Slot::page(page);
        auto const status = insert(index, slot);
        if (Status::Ok != status) {
            auto _ = slot.release_page();
        }
        return status;
    }

    /// Installs a zero marker at |index|.
    [[nodiscard]]
    auto insert_zero_marker(PgOff const index) -> Status {
        auto slot = Slot::zero_marker();
        return insert(index, slot);
    }

    /// Removes and returns whatever occupies |index|, or `Slot::empty()` when
    /// absent. Prunes the chunk if it becomes empty.
    [[nodiscard]]
    auto remove(PgOff const index) -> Slot {
        auto found = m_nodes.find(chunk_base(index));
        if (found.is_none()) {
            return Slot::empty();
        }
        auto it = found.value();
        auto &node = *it->second;
        auto taken = ustl::move(node.at(slot_index(index)));
        if (taken.is_page()) {
            m_nr_pages -= 1;
        }
        if (node.is_empty()) {
            auto _ = m_nodes.erase(it);
        }
        return taken;
    }

    /// Removes the page at |index| and returns it, or nullptr if the slot is
    /// empty or holds a zero marker (a zero marker is left untouched).
    [[nodiscard]]
    auto remove_page(PgOff const index) -> VmPage * {
        auto found = m_nodes.find(chunk_base(index));
        if (found.is_none()) {
            return nullptr;
        }
        auto it = found.value();
        auto &node = *it->second;
        auto &slot = node.at(slot_index(index));
        if (!slot.is_page()) {
            return nullptr;
        }
        auto *const frame = slot.release_page();
        m_nr_pages -= 1;
        if (node.is_empty()) {
            auto _ = m_nodes.erase(it);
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
        auto &node = *it->second;
        auto &slot = node.at(slot_index(index));
        if (!slot.is_zero_marker()) {
            return false;
        }
        slot.clear_zero_marker();
        if (node.is_empty()) {
            auto _ = m_nodes.erase(it);
        }
        return true;
    }

    /// Replaces the existing zero marker at |index| with |page| in place.
    /// Allocates nothing and cannot fail.
    auto replace_zero_marker(PgOff const index, VmPage *const page) -> void {
        auto found = m_nodes.find(chunk_base(index));
        DEBUG_ASSERT(found.is_some(), "no chunk for zero marker at index {}", index);
        auto &slot = found.value()->second->at(slot_index(index));
        DEBUG_ASSERT(slot.is_zero_marker(), "no zero marker at index {} to replace", index);
        slot.clear_zero_marker();
        slot = Slot::page(page);
        m_nr_pages += 1;
    }

    /// Replaces the existing page at |index| with a zero marker in place and
    /// returns the removed page. Allocates nothing and cannot fail.
    [[nodiscard]]
    auto replace_page_with_zero_marker(PgOff const index) -> VmPage * {
        auto found = m_nodes.find(chunk_base(index));
        DEBUG_ASSERT(found.is_some(), "no chunk for page at index {}", index);
        auto &slot = found.value()->second->at(slot_index(index));
        DEBUG_ASSERT(slot.is_page(), "no page at index {} to replace", index);
        auto *const frame = slot.release_page();
        slot = Slot::zero_marker();
        m_nr_pages -= 1;
        return frame;
    }

    /// Visits every occupied slot in `[first, last)` mutably, allowing the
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
            auto &node = *it->second;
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
                auto &slot = node.at(i);
                if (slot.is_empty()) {
                    continue;
                }
                auto const was_page = slot.is_page();
                auto const action = invoke_mut_visitor(visitor, base + i, slot);
                auto const is_page_now = slot.is_page();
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
            if (node.is_empty()) {
                it = m_nodes.erase(it);
            } else {
                ++it;
            }
            if (stop) {
                return;
            }
        }
    }

    /// Visits every occupied slot across the entire list mutably, pruning any
    /// chunks emptied during the walk.
    template <typename Visitor>
    auto remove_all(Visitor &&visitor) -> void {
        auto it = m_nodes.begin();
        while (it != m_nodes.end()) {
            auto const base = it->first;
            auto &node = *it->second;
            bool stop = false;
            for (usize i = 0; i < PAGE_FAN_OUT; ++i) {
                auto &slot = node.at(i);
                if (slot.is_empty()) {
                    continue;
                }
                auto const was_page = slot.is_page();
                auto const action = invoke_mut_visitor(visitor, base + i, slot);
                auto const is_page_now = slot.is_page();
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
            if (node.is_empty()) {
                it = m_nodes.erase(it);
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
        m_nodes.swap(from.m_nodes);
        std::swap(m_nr_pages, from.m_nr_pages);
    }

    /// Transfers every occupied slot in `[first, first + count)` of |source|
    /// into `[0, count)` of this empty list, with strong OOM safety.
    ///
    /// Phase 1 pre-allocates every destination chunk needed for the occupied
    /// slots in |source|. If any allocation fails, all pre-allocated chunks
    /// are discarded and |source| is left completely untouched.
    /// Phase 2 runs infallibly with zero tree lookups in the destination,
    /// calling `transfer(PgOff src_index, Slot &src_slot) -> Slot` for each
    /// occupied slot and placing the returned non-empty `Slot` at
    /// `src_index - first`.
    template <typename Transfer>
    [[nodiscard]]
    auto take_range_from(Self &source, PgOff const first, usize const count, Transfer &&transfer)
        -> Status {
        DEBUG_ASSERT(&source != this, "cannot take range from self");
        DEBUG_ASSERT(m_nodes.empty() && m_nr_pages == 0, "destination VmPageList must be empty");
        if (count == 0) {
            return Status::Ok;
        }
        DEBUG_ASSERT(first >= 0 &&
                         count <= static_cast<usize>(std::numeric_limits<PgOff>::max() - first),
                     "take_range_from range overflows PgOff");
        auto const last = first + static_cast<PgOff>(count);

        bool have_chunk = false;
        PgOff last_chunk = 0;
        auto status = Status::Ok;
        source.for_each_in_range(first, last, [&](PgOff const index, Slot const &) -> VisitAction {
            auto const dst_chunk = chunk_base(index - first);
            if (!have_chunk || dst_chunk != last_chunk) {
                auto node = NodeOwner::create();
                if (!node) {
                    status = Status::OutOfMem;
                    return VisitAction::Stop;
                }
                auto inserted = m_nodes.try_emplace(dst_chunk, ustl::move(node));
                if (inserted.is_err()) {
                    status = Status::OutOfMem;
                    return VisitAction::Stop;
                }
                have_chunk = true;
                last_chunk = dst_chunk;
            }
            return VisitAction::Continue;
        });
        if (Status::Ok != status) {
            m_nodes.clear();
            return status;
        }

        auto dst_it = m_nodes.begin();
        source.remove_in_range(first, last, [&](PgOff const index, Slot &src_slot) {
            auto const dst_index = index - first;
            auto const dst_chunk = chunk_base(dst_index);
            while (dst_it->first != dst_chunk) {
                ++dst_it;
            }
            Slot moved = transfer(index, src_slot);
            DEBUG_ASSERT(!moved.is_empty(), "transfer must produce a non-empty slot");
            if (moved.is_page()) {
                m_nr_pages += 1;
            }
            dst_it->second->at(slot_index(dst_index)) = ustl::move(moved);
        });
        return Status::Ok;
    }

    /// Removes and returns the slot at |index| under the precondition that no
    /// occupied slot exists at any index below |index| (ascending front pop).
    /// Runs in O(1) for gaps and within a chunk, erasing the front chunk when
    /// its last occupied slot is popped.
    [[nodiscard]]
    auto pop_front_at(PgOff const index) -> Slot {
        if (m_nodes.empty()) {
            return Slot::empty();
        }
        auto it = m_nodes.begin();
        auto const base = it->first;
        if (index < base) {
            return Slot::empty();
        }
        DEBUG_ASSERT(static_cast<usize>(index - base) < PAGE_FAN_OUT,
                     "pop_front_at({}) skipped occupied chunk at {}", index, base);
        auto &node = *it->second;
        auto taken = ustl::move(node.at(slot_index(index)));
        if (taken.is_page()) {
            m_nr_pages -= 1;
        }
        if (node.is_empty()) {
            auto _ = m_nodes.erase(it);
        }
        return taken;
    }

    /// Hands every owned page to |visitor| (`void(VmPage *)`), clears all zero
    /// markers, and empties the list.
    template <typename Visitor>
    auto drain(Visitor &&visitor) -> void {
        for (auto &[_, node]: m_nodes) {
            for (usize i = 0; i < PAGE_FAN_OUT; ++i) {
                auto &slot = node->at(i);
                if (slot.is_page()) {
                    visitor(slot.release_page());
                } else if (slot.is_zero_marker()) {
                    slot.clear_zero_marker();
                }
            }
        }
        m_nodes.clear();
        m_nr_pages = 0;
    }

  private:
    USTL_NO_MOVEABLE_AND_COPYABLE(VmPageList);

    class Node final {
      public:
        Node() noexcept = default;
        ~Node() noexcept = default;
        USTL_NO_MOVEABLE_AND_COPYABLE(Node);

        [[nodiscard]]
        auto at(usize const index) noexcept -> Slot & {
            DEBUG_ASSERT(index < PAGE_FAN_OUT);
            return m_slots[index];
        }

        [[nodiscard]]
        auto at(usize const index) const noexcept -> Slot const & {
            DEBUG_ASSERT(index < PAGE_FAN_OUT);
            return m_slots[index];
        }

        [[nodiscard]]
        auto is_empty() const noexcept -> bool {
            for (auto const &slot: m_slots) {
                if (!slot.is_empty()) {
                    return false;
                }
            }
            return true;
        }

      private:
        std::array<Slot, PAGE_FAN_OUT> m_slots{};
    };
    static_assert(sizeof(Node) == PAGE_FAN_OUT * sizeof(usize),
                  "Node must fit exactly in a 128-byte slab with no padding");

    class NodeOwner final {
      public:
        NodeOwner() noexcept = default;

        ~NodeOwner() noexcept {
            reset();
        }

        NodeOwner(NodeOwner &&other) noexcept : m_ptr(std::exchange(other.m_ptr, nullptr)) {}

        auto operator=(NodeOwner &&other) noexcept -> NodeOwner & {
            if (this != &other) {
                reset();
                m_ptr = std::exchange(other.m_ptr, nullptr);
            }
            return *this;
        }

        NodeOwner(NodeOwner const &) = delete;
        auto operator=(NodeOwner const &) -> NodeOwner & = delete;

        [[nodiscard]]
        static auto create() noexcept -> NodeOwner {
            ustl::collections::Allocator<Node> alloc;
            auto mem = alloc.try_allocate(1);
            if (mem.is_err()) {
                return NodeOwner();
            }
            return NodeOwner(new (mem.value()) Node());
        }

        [[nodiscard]]
        explicit operator bool() const noexcept {
            return m_ptr != nullptr;
        }

        [[nodiscard]]
        auto operator->() const noexcept -> Node * {
            return m_ptr;
        }

        [[nodiscard]]
        auto operator*() const noexcept -> Node & {
            return *m_ptr;
        }

      private:
        explicit NodeOwner(Node *const ptr) noexcept : m_ptr(ptr) {}

        auto reset() noexcept -> void {
            if (m_ptr != nullptr) {
                m_ptr->~Node();
                ustl::collections::Allocator<Node> alloc;
                alloc.deallocate(m_ptr, 1);
                m_ptr = nullptr;
            }
        }

        Node *m_ptr = nullptr;
    };

    [[nodiscard]]
    static constexpr auto chunk_base(PgOff const index) noexcept -> PgOff {
        return static_cast<PgOff>(static_cast<usize>(index) & ~static_cast<usize>(FAN_OUT_MASK));
    }

    [[nodiscard]]
    static constexpr auto slot_index(PgOff const index) noexcept -> usize {
        return static_cast<usize>(index) & static_cast<usize>(FAN_OUT_MASK);
    }

    template <typename Visitor>
    static auto invoke_const_visitor(Visitor &&visitor, PgOff const index, Slot const &slot)
        -> VisitAction {
        if constexpr (std::is_same_v<decltype(visitor(index, slot)), VisitAction>) {
            return visitor(index, slot);
        } else {
            visitor(index, slot);
            return VisitAction::Continue;
        }
    }

    template <typename Visitor>
    static auto invoke_mut_visitor(Visitor &&visitor, PgOff const index, Slot &slot)
        -> VisitAction {
        if constexpr (std::is_same_v<decltype(visitor(index, slot)), VisitAction>) {
            return visitor(index, slot);
        } else {
            visitor(index, slot);
            return VisitAction::Continue;
        }
    }

    ustl::collections::BTreeMap<PgOff, NodeOwner> m_nodes;
    usize m_nr_pages = 0;
};

} // namespace ours::mm

#endif // #ifndef OURS_MM_VM_PAGE_LIST_HPP
