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
#include <limits>
#include <new>
#include <type_traits>
#include <utility>

#include <ustl/collections/allocator.hpp>
#include <ustl/collections/btree.hpp>
#include <ustl/option.hpp>

namespace ours::mm {
/// Move-only RAII owner of a single VMO page-list entry: empty, an owned
/// `VmPage *`, a single-page zero marker, or a boundary endpoint of a sparse
/// multi-page zero interval (`ZeroIntervalStart` / `ZeroIntervalEnd`).
///
/// Packed into one word using `Kind` in the low `KIND_BITS` alignment bits of
/// `PageFrame` (`PageFrame::ALIGNMENT == 64`, leaving 6 low bits clear):
/// - Word `0` is empty (`Kind::Page` with null payload).
/// - Non-zero word with `Kind::Page` is an owned `VmPage *` (no masking needed
///   on read).
/// - `Kind::ZeroMarker` is a single-page zero marker.
/// - `Kind::ZeroIntervalStart` and `Kind::ZeroIntervalEnd` mark the inclusive
///   endpoints `[start, end]` (`start < end`) of a sparse zero interval with
///   no entries stored in `(start, end)`.
/// - Remaining values in `KIND_BITS` are reserved for future entry kinds
///   (such as compressed references or loaned pages).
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
        ZeroIntervalStart = 2,
        ZeroIntervalEnd = 3,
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
    static constexpr auto zero_interval_start() noexcept -> Self {
        return Self(encode(0, Kind::ZeroIntervalStart));
    }

    [[nodiscard]]
    static constexpr auto zero_interval_end() noexcept -> Self {
        return Self(encode(0, Kind::ZeroIntervalEnd));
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
    constexpr auto is_zero_interval_start() const noexcept -> bool {
        return kind() == Kind::ZeroIntervalStart;
    }

    [[nodiscard]]
    constexpr auto is_zero_interval_end() const noexcept -> bool {
        return kind() == Kind::ZeroIntervalEnd;
    }

    [[nodiscard]]
    constexpr auto is_zero_interval() const noexcept -> bool {
        return is_zero_interval_start() || is_zero_interval_end();
    }

    [[nodiscard]]
    constexpr auto is_zero() const noexcept -> bool {
        return is_zero_marker() || is_zero_interval();
    }

    [[nodiscard]]
    constexpr auto is_page() const noexcept -> bool {
        return !is_empty() && kind() == Kind::Page;
    }

    /// Non-owning peek at the page pointer, or nullptr when this entry holds
    /// no page (empty or any zero entry).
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

    /// Clears a single-page zero marker, leaving the entry empty.
    auto clear_zero_marker() noexcept -> void {
        DEBUG_ASSERT(is_zero_marker(), "clear_zero_marker() requires a zero-marker entry");
        m_word = 0;
    }

    /// Clears any zero entry (single-page marker or interval endpoint),
    /// leaving the entry empty.
    auto clear_zero() noexcept -> void {
        DEBUG_ASSERT(is_zero(), "clear_zero() requires a zero entry");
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
/// `PAGE_FAN_OUT`-entry nodes keyed by aligned chunk base.
///
/// Supports default allocation or runtime `MemoryResource` injection so callers
/// and host tests can supply custom pools or deterministic OOM injectors.
///
/// Class invariants:
/// - Every `Node` present in `m_nodes` contains at least one non-empty entry.
/// - `m_num_pages` equals the exact count of `VmPageOrMarker::is_page()` entries
///   across all nodes.
/// - The list must be empty before destruction (`drain()` or `remove_*()`).
class VmPageList final {
    using Self = VmPageList;

  public:
    static constexpr usize PAGE_FAN_OUT = 16;
    static_assert(std::has_single_bit(PAGE_FAN_OUT), "PAGE_FAN_OUT must be a power of two");
    static constexpr usize FAN_OUT_SHIFT = static_cast<usize>(std::countr_zero(PAGE_FAN_OUT));
    static constexpr PgOff FAN_OUT_MASK = static_cast<PgOff>(PAGE_FAN_OUT - 1);

    /// Controls early termination during range and mutating walks.
    enum class VisitAction : u8 {
        Continue,
        Stop,
    };

    /// Inclusive endpoints `[start, end]` (`start < end`) of a sparse zero
    /// interval stored in this list.
    struct ZeroInterval final {
        PgOff start;
        PgOff end;
    };

    /// Half-open page-index window `[first, last)` bounding occupied chunks.
    struct Span final {
        PgOff first;
        PgOff last;
    };

    VmPageList() = default;

    explicit VmPageList(ustl::collections::MemoryResource &resource)
        : m_node_alloc(resource), m_nodes(TreeAllocator(resource)) {}

    ~VmPageList() {
        DEBUG_ASSERT(m_nodes.empty() && m_num_pages == 0 && m_num_zero_intervals == 0,
                     "VmPageList destroyed with live entries");
    }

    [[nodiscard]]
    auto is_empty() const noexcept -> bool {
        return m_nodes.empty();
    }

    /// Half-open page-index window `[first, last)` bounding every occupied
    /// chunk in this list in O(1), or `ustl::NONE` when the list is empty.
    [[nodiscard]]
    auto populated_span() const noexcept -> ustl::Option<Span> {
        if (m_nodes.empty()) {
            return ustl::NONE;
        }
        auto const first = m_nodes.begin()->first;
        auto last_it = m_nodes.end();
        --last_it;
        return ustl::some(
            Span{.first = first, .last = last_it->first + static_cast<PgOff>(PAGE_FAN_OUT)});
    }

    /// Number of real pages currently stored across all chunks (zero markers
    /// and zero intervals are excluded).
    [[nodiscard]]
    auto num_pages() const noexcept -> usize {
        return m_num_pages;
    }

    /// Number of sparse multi-page zero intervals currently stored.
    [[nodiscard]]
    auto num_zero_intervals() const noexcept -> usize {
        return m_num_zero_intervals;
    }

    /// Non-owning view of the entry at |index|, or nullptr when empty (whether
    /// its chunk exists or not). When |index| falls strictly inside a sparse
    /// zero interval `(start, end)`, returns the interval's `ZeroIntervalStart`
    /// entry so callers see `slot->is_zero() == true` and `slot->page() == nullptr`.
    [[nodiscard]]
    auto lookup(PgOff const index) const noexcept -> VmPageOrMarker const * {
        auto const found = m_nodes.find(chunk_base(index));
        if (found.is_some()) {
            auto const &entry = found.value()->second->at(entry_index(index));
            if (!entry.is_empty()) {
                return &entry;
            }
        }
        if (m_num_zero_intervals != 0) [[unlikely]] {
            if (auto const prev = find_prev_occupied(index);
                prev.is_some() && prev->entry->is_zero_interval_start()) {
                return prev->entry;
            }
        }
        return nullptr;
    }

    /// Collects up to |max_pages| consecutive real `VmPage *` entries starting
    /// at |start| in a single chunk-amortized walk, stopping at the first empty
    /// slot or zero entry (marker or zero interval). Returns the number of pages
    /// written into |out_pages|.
    [[nodiscard]]
    auto lookup_contiguous_pages(PgOff const start, VmPage **const out_pages,
                                 usize const max_pages) const noexcept -> usize {
        if (max_pages == 0 || m_nodes.empty()) {
            return 0;
        }
        auto base = chunk_base(start);
        auto found = m_nodes.find(base);
        if (found.is_none()) {
            return 0;
        }
        auto iter = found.value();
        auto slot = entry_index(start);
        usize count = 0;
        while (count < max_pages) {
            auto const &node = *iter->second;
            while (slot < PAGE_FAN_OUT && count < max_pages) {
                auto const &entry = node.at(slot);
                if (!entry.is_page()) {
                    return count;
                }
                out_pages[count++] = entry.page();
                ++slot;
            }
            if (count == max_pages) {
                break;
            }
            ++iter;
            base += PAGE_FAN_OUT;
            if (iter == m_nodes.end() || iter->first != base) {
                break;
            }
            slot = 0;
        }
        return count;
    }

    /// Returns the smallest page index in `[start, limit)` that currently holds
    /// a real page (`entry.is_page()`), or `ustl::NONE` when none exists. Skips
    /// empty gaps and zero intervals in O(log chunks).
    [[nodiscard]]
    auto next_page_index(PgOff const start, PgOff const limit) const noexcept
        -> ustl::Option<PgOff> {
        if (start >= limit || m_nodes.empty()) {
            return ustl::NONE;
        }
        auto found = m_nodes.lower_bound(chunk_base(start));
        if (found.is_none()) {
            return ustl::NONE;
        }
        auto iter = found.value();
        while (iter != m_nodes.end() && iter->first < limit) {
            auto const base = iter->first;
            auto const &node = *iter->second;
            usize slot = 0;
            if (base < start) {
                slot = static_cast<usize>(start - base);
            }
            auto const end_slot = std::min<usize>(PAGE_FAN_OUT, static_cast<usize>(limit - base));
            for (; slot < end_slot; ++slot) {
                if (node.at(slot).is_page()) {
                    return ustl::some(static_cast<PgOff>(base + slot));
                }
            }
            ++iter;
        }
        return ustl::NONE;
    }

    /// True when |index| is known to be zero (single-page zero marker or part
    /// of a sparse zero interval).
    [[nodiscard]]
    auto is_zero(PgOff const index) const noexcept -> bool {
        auto const *const slot = lookup(index);
        return slot != nullptr && slot->is_zero();
    }

    /// Returns the matching `ZeroIntervalEnd` index for a `ZeroIntervalStart`
    /// stored at |start|.
    [[nodiscard]]
    auto zero_interval_end_of(PgOff const start) const noexcept -> PgOff {
        auto const next = find_next_occupied(start);
        DEBUG_ASSERT(next.is_some() && next->entry->is_zero_interval_end(),
                     "ZeroIntervalStart at {} has no matching ZeroIntervalEnd", start);
        return next->index;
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

    /// Whether any entry in `[first, last)` holds a page, a zero marker, or
    /// lies inside a sparse zero interval.
    [[nodiscard]]
    auto has_content_in(PgOff const first, PgOff const last) const -> bool {
        if (first >= last) {
            return false;
        }
        bool found = false;
        for_each_in_range(first, last, [&found](PgOff, VmPageOrMarker const &) {
            found = true;
            return VisitAction::Stop;
        });
        if (found) {
            return true;
        }
        if (m_num_zero_intervals != 0) {
            return is_inside_zero_interval(first);
        }
        return false;
    }

    /// Number of real pages in `[first, last)` (zero markers excluded).
    [[nodiscard]]
    auto num_pages_in(PgOff const first, PgOff const last) const -> usize {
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
        DEBUG_ASSERT(!entry.is_zero_interval(),
                     "use insert_zero_range() to install sparse zero intervals");
        if (m_num_zero_intervals != 0 && is_inside_zero_interval(index)) {
            return Status::AlreadyExists;
        }
        auto const base = chunk_base(index);
        auto const off = entry_index(index);

        if (auto found = m_nodes.find(base); found.is_some()) {
            auto &existing = found.value()->second->at(off);
            if (!existing.is_empty()) {
                return Status::AlreadyExists;
            }
            if (entry.is_page()) {
                m_num_pages += 1;
            }
            existing = std::move(entry);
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
            m_num_pages += 1;
        }
        node->at(off) = std::move(entry);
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

    /// Marks the empty half-open range `[first, last)` as zero using sparse
    /// interval endpoints (`ZeroIntervalStart` / `ZeroIntervalEnd`), coalescing
    /// with immediately adjacent zero markers or zero intervals.
    ///
    /// Returns `Status::AlreadyExists` if any entry already overlaps
    /// `[first, last)` and `Status::OutOfMem` on allocation failure, leaving
    /// the list completely unchanged on any error.
    [[nodiscard]]
    auto insert_zero_range(PgOff const first, PgOff const last) -> Status {
        if (first >= last) {
            return Status::Ok;
        }
        if (has_content_in(first, last)) {
            return Status::AlreadyExists;
        }

        auto left_pos = first;
        bool left_merged_interval = false;
        while (left_pos > 0) {
            auto const *const raw = raw_slot_const(left_pos - 1);
            if (raw == nullptr) {
                break;
            }
            if (raw->is_zero_marker()) {
                left_pos -= 1;
                continue;
            }
            if (raw->is_zero_interval_end()) {
                left_merged_interval = true;
            }
            break;
        }

        auto right_pos = last;
        bool right_merged_interval = false;
        while (right_pos < std::numeric_limits<PgOff>::max()) {
            auto const *const raw = raw_slot_const(right_pos);
            if (raw == nullptr) {
                break;
            }
            if (raw->is_zero_marker()) {
                right_pos += 1;
                continue;
            }
            if (raw->is_zero_interval_start()) {
                right_merged_interval = true;
            }
            break;
        }

        if (right_pos - left_pos == 1 && !left_merged_interval && !right_merged_interval) {
            return insert_zero_marker(first);
        }

        auto const need_start = !left_merged_interval;
        auto const need_end = !right_merged_interval;

        ChunkBatch batch{this};
        if (need_start) {
            if (auto const status = batch.ensure(left_pos); Status::Ok != status) {
                return status;
            }
        }
        if (need_end) {
            if (auto const status = batch.ensure(right_pos - 1); Status::Ok != status) {
                return status;
            }
        }
        batch.commit();

        // Write new or promoted endpoints before clearing absorbed interior
        // markers and merged interval endpoints so shared chunks are never
        // pruned prematurely.
        if (need_start) {
            auto &slot = raw_slot_mut(left_pos);
            if (slot.is_zero()) {
                slot.clear_zero();
            }
            slot = VmPageOrMarker::zero_interval_start();
        }
        if (need_end) {
            auto &slot = raw_slot_mut(right_pos - 1);
            if (slot.is_zero()) {
                slot.clear_zero();
            }
            slot = VmPageOrMarker::zero_interval_end();
        }

        auto clear_left_begin = left_pos;
        if (!left_merged_interval) {
            clear_left_begin += 1;
        }
        for (PgOff idx = clear_left_begin; idx < first; ++idx) {
            clear_raw_zero_and_prune(idx);
        }
        auto clear_right_end = right_pos;
        if (!right_merged_interval) {
            clear_right_end -= 1;
        }
        for (PgOff idx = last; idx < clear_right_end; ++idx) {
            clear_raw_zero_and_prune(idx);
        }

        if (left_merged_interval) {
            clear_raw_zero_and_prune(left_pos - 1);
        }
        if (right_merged_interval) {
            clear_raw_zero_and_prune(right_pos);
        }

        usize merged = 0;
        if (left_merged_interval) {
            merged += 1;
        }
        if (right_merged_interval) {
            merged += 1;
        }
        m_num_zero_intervals = m_num_zero_intervals + 1 - merged;
        return Status::Ok;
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
        auto taken = std::move(node->at(entry_index(index)));
        if (taken.is_page()) {
            m_num_pages -= 1;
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
        m_num_pages -= 1;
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
    /// Allocates nothing and cannot fail; requires a single-page `ZeroMarker`.
    auto replace_zero_marker(PgOff const index, VmPage *const page) -> void {
        auto found = m_nodes.find(chunk_base(index));
        DEBUG_ASSERT(found.is_some(), "no chunk for zero marker at index {}", index);
        auto &entry = found.value()->second->at(entry_index(index));
        DEBUG_ASSERT(entry.is_zero_marker(), "no zero marker at index {} to replace", index);
        entry.clear_zero_marker();
        entry = VmPageOrMarker::page(page);
        m_num_pages += 1;
    }

    /// Replaces any zero entry at |index| (either a single-page `ZeroMarker`
    /// or a position inside a sparse zero interval) with |page|, splitting the
    /// enclosing zero interval when needed.
    ///
    /// Allocates nothing for a `ZeroMarker`. On `Status::OutOfMem` during an
    /// interval split, the list is left unchanged and |page| remains owned by
    /// the caller.
    [[nodiscard]]
    auto replace_zero_with_page(PgOff const index, VmPage *const page) -> Status {
        if (auto *const raw = raw_slot_ptr(index); raw != nullptr && raw->is_zero_marker()) {
            raw->clear_zero_marker();
            *raw = VmPageOrMarker::page(page);
            m_num_pages += 1;
            return Status::Ok;
        }

        auto const interval = find_enclosing_zero_interval(index);
        DEBUG_ASSERT(interval.is_some(), "no zero entry at index {} to replace", index);
        auto const start = interval->start;
        auto const end = interval->end;
        auto const left_len = static_cast<usize>(index - start);
        auto const right_len = static_cast<usize>(end - index);

        ChunkBatch batch{this};
        if (auto const status = batch.ensure(index); Status::Ok != status) {
            return status;
        }
        if (left_len >= 2) {
            if (auto const status = batch.ensure(index - 1); Status::Ok != status) {
                return status;
            }
        }
        if (right_len >= 2) {
            if (auto const status = batch.ensure(index + 1); Status::Ok != status) {
                return status;
            }
        }
        batch.commit();

        if (left_len == 1) {
            auto &slot = raw_slot_mut(start);
            slot.clear_zero();
            slot = VmPageOrMarker::zero_marker();
        } else if (left_len >= 2) {
            raw_slot_mut(index - 1) = VmPageOrMarker::zero_interval_end();
        }

        if (right_len == 1) {
            auto &slot = raw_slot_mut(end);
            slot.clear_zero();
            slot = VmPageOrMarker::zero_marker();
        } else if (right_len >= 2) {
            raw_slot_mut(index + 1) = VmPageOrMarker::zero_interval_start();
        }

        auto &middle = raw_slot_mut(index);
        if (middle.is_zero()) {
            middle.clear_zero();
        }
        middle = VmPageOrMarker::page(page);
        m_num_pages += 1;

        usize new_intervals = 0;
        if (left_len >= 2) {
            new_intervals += 1;
        }
        if (right_len >= 2) {
            new_intervals += 1;
        }
        m_num_zero_intervals = m_num_zero_intervals - 1 + new_intervals;
        return Status::Ok;
    }

    /// Removes all zero markers and clips or splits any sparse zero intervals
    /// overlapping `[first, last)`, leaving real pages untouched. On
    /// `Status::OutOfMem` while splitting a spanning interval, the list is left
    /// completely unchanged.
    [[nodiscard]]
    auto clear_zero_range(PgOff const first, PgOff const last) -> Status {
        if (first >= last) {
            return Status::Ok;
        }

        auto const left_iv = find_enclosing_zero_interval(first);
        auto const right_iv = find_enclosing_zero_interval(last - 1);

        auto const has_left_tail = left_iv.is_some() && left_iv->start < first;
        auto const has_right_tail = right_iv.is_some() && right_iv->end >= last;
        usize left_tail_len = 0;
        if (has_left_tail) {
            left_tail_len = static_cast<usize>(first - left_iv->start);
        }
        usize right_tail_len = 0;
        if (has_right_tail) {
            right_tail_len = static_cast<usize>(right_iv->end - last + 1);
        }

        ChunkBatch batch{this};
        if (left_tail_len >= 2) {
            if (auto const status = batch.ensure(first - 1); Status::Ok != status) {
                return status;
            }
        }
        if (right_tail_len >= 2) {
            if (auto const status = batch.ensure(last); Status::Ok != status) {
                return status;
            }
        }
        batch.commit();

        // Single zero interval completely enclosing [first, last).
        if (has_left_tail && has_right_tail && left_iv->start == right_iv->start) {
            if (left_tail_len == 1) {
                auto &slot = raw_slot_mut(left_iv->start);
                slot.clear_zero();
                slot = VmPageOrMarker::zero_marker();
            } else {
                raw_slot_mut(first - 1) = VmPageOrMarker::zero_interval_end();
            }

            if (right_tail_len == 1) {
                auto &slot = raw_slot_mut(right_iv->end);
                slot.clear_zero();
                slot = VmPageOrMarker::zero_marker();
            } else {
                raw_slot_mut(last) = VmPageOrMarker::zero_interval_start();
            }

            usize new_intervals = 0;
            if (left_tail_len >= 2) {
                new_intervals += 1;
            }
            if (right_tail_len >= 2) {
                new_intervals += 1;
            }
            m_num_zero_intervals = m_num_zero_intervals - 1 + new_intervals;
            return Status::Ok;
        }

        // General case: rewrite any surviving left/right tails outside
        // [first, last), then clear every zero entry inside [first, last).
        if (has_left_tail) {
            if (left_tail_len == 1) {
                auto &slot = raw_slot_mut(left_iv->start);
                slot.clear_zero();
                slot = VmPageOrMarker::zero_marker();
            } else {
                raw_slot_mut(first - 1) = VmPageOrMarker::zero_interval_end();
                m_num_zero_intervals += 1;
            }
        }

        if (has_right_tail) {
            if (right_tail_len == 1) {
                auto &slot = raw_slot_mut(right_iv->end);
                slot.clear_zero();
                slot = VmPageOrMarker::zero_marker();
                m_num_zero_intervals -= 1;
            } else {
                raw_slot_mut(last) = VmPageOrMarker::zero_interval_start();
            }
        }

        remove_in_range(first, last, [](PgOff, VmPageOrMarker &entry) {
            if (entry.is_zero()) {
                entry.clear_zero();
            }
        });
        return Status::Ok;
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
        m_num_pages -= 1;
        return frame;
    }

    /// Visits every occupied entry in `[first, last)` mutably, allowing the
    /// visitor to release pages, clear markers, or replace content in place.
    /// Automatically updates `m_num_pages` and prunes chunks emptied during the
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
                auto const was_interval_end = entry.is_zero_interval_end();
                auto const action = invoke_mut_visitor(visitor, base + i, entry);
                auto const is_page_now = entry.is_page();
                auto const is_interval_end_now = entry.is_zero_interval_end();
                if (was_page && !is_page_now) {
                    m_num_pages -= 1;
                } else if (!was_page && is_page_now) {
                    m_num_pages += 1;
                }
                if (was_interval_end && !is_interval_end_now) {
                    m_num_zero_intervals -= 1;
                } else if (!was_interval_end && is_interval_end_now) {
                    m_num_zero_intervals += 1;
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
                auto const was_interval_end = entry.is_zero_interval_end();
                auto const action = invoke_mut_visitor(visitor, base + i, entry);
                auto const is_page_now = entry.is_page();
                auto const is_interval_end_now = entry.is_zero_interval_end();
                if (was_page && !is_page_now) {
                    m_num_pages -= 1;
                } else if (!was_page && is_page_now) {
                    m_num_pages += 1;
                }
                if (was_interval_end && !is_interval_end_now) {
                    m_num_zero_intervals -= 1;
                } else if (!was_interval_end && is_interval_end_now) {
                    m_num_zero_intervals += 1;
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
        DEBUG_ASSERT(m_nodes.empty() && m_num_pages == 0 && m_num_zero_intervals == 0,
                     "destination VmPageList must be empty");
        std::swap(m_node_alloc, from.m_node_alloc);
        m_nodes.swap(from.m_nodes);
        std::swap(m_num_pages, from.m_num_pages);
        std::swap(m_num_zero_intervals, from.m_num_zero_intervals);
    }

    /// Hands every owned page to |visitor| (`void(VmPage *)`), clears all zero
    /// markers and sparse zero intervals, and empties the list.
    template <typename Visitor>
    auto drain(Visitor &&visitor) -> void {
        for (auto &[_, node]: m_nodes) {
            for (usize i = 0; i < PAGE_FAN_OUT; ++i) {
                auto &entry = node->at(i);
                if (entry.is_page()) {
                    visitor(entry.release_page());
                } else if (entry.is_zero()) {
                    entry.clear_zero();
                }
            }
            destroy_node(node);
        }
        m_nodes.clear();
        m_num_pages = 0;
        m_num_zero_intervals = 0;
    }

  private:
    VmPageList(VmPageList const &) = delete ("it owns its pages");
    auto operator=(VmPageList const &) -> VmPageList & = delete ("it owns its pages");

    class Node final {
      public:
        Node() noexcept = default;
        ~Node() noexcept = default;
        Node(Node const &) = delete ("its list owns it, and it owns its pages");
        auto operator=(Node const &) -> Node & = delete ("its list owns it, and it owns its pages");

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

    using NodeAllocator = ustl::collections::Allocator<Node>;
    using TreeAllocator = ustl::collections::Allocator<std::pair<PgOff const, Node *>>;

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

    struct Located final {
        PgOff index;
        VmPageOrMarker const *entry;
    };

    /// Pre-allocates up to 3 chunks for an atomic interval mutation and rolls
    /// back every newly inserted empty chunk if any allocation fails before
    /// `commit()`.
    class ChunkBatch final {
      public:
        explicit ChunkBatch(Self *const owner) noexcept : m_owner(owner) {}

        ~ChunkBatch() noexcept {
            for (usize i = 0; i < m_count; ++i) {
                if (auto found = m_owner->m_nodes.find(m_added[i]); found.is_some()) {
                    auto *const node = found.value()->second;
                    auto _ = m_owner->m_nodes.erase(found.value());
                    m_owner->destroy_node(node);
                }
            }
        }

        ChunkBatch(ChunkBatch const &) = delete;
        auto operator=(ChunkBatch const &) -> ChunkBatch & = delete;

        [[nodiscard]]
        auto ensure(PgOff const index) noexcept -> Status {
            auto const base = chunk_base(index);
            if (m_owner->m_nodes.find(base).is_some()) {
                return Status::Ok;
            }
            auto *const node = m_owner->create_node();
            if (node == nullptr) {
                return Status::OutOfMem;
            }
            NodeGuard guard{m_owner, node};
            auto inserted = m_owner->m_nodes.try_emplace(base, node);
            if (inserted.is_err()) {
                return Status::OutOfMem;
            }
            guard.release();
            DEBUG_ASSERT(m_count < m_added.size(), "ChunkBatch capacity exceeded");
            m_added[m_count] = base;
            m_count += 1;
            return Status::Ok;
        }

        auto commit() noexcept -> void {
            m_count = 0;
        }

      private:
        Self *m_owner;
        std::array<PgOff, 3> m_added{};
        usize m_count = 0;
    };

    [[nodiscard]]
    auto raw_slot_const(PgOff const index) const noexcept -> VmPageOrMarker const * {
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

    [[nodiscard]]
    auto raw_slot_ptr(PgOff const index) noexcept -> VmPageOrMarker * {
        auto found = m_nodes.find(chunk_base(index));
        if (found.is_none()) {
            return nullptr;
        }
        auto &entry = found.value()->second->at(entry_index(index));
        if (entry.is_empty()) {
            return nullptr;
        }
        return &entry;
    }

    [[nodiscard]]
    auto raw_slot_mut(PgOff const index) noexcept -> VmPageOrMarker & {
        auto found = m_nodes.find(chunk_base(index));
        DEBUG_ASSERT(found.is_some(), "expected chunk for index {}", index);
        return found.value()->second->at(entry_index(index));
    }

    auto clear_raw_zero_and_prune(PgOff const index) noexcept -> void {
        auto found = m_nodes.find(chunk_base(index));
        DEBUG_ASSERT(found.is_some(), "expected chunk for zero endpoint at {}", index);
        auto it = found.value();
        auto *const node = it->second;
        node->at(entry_index(index)).clear_zero();
        if (node->is_empty()) {
            auto _ = m_nodes.erase(it);
            destroy_node(node);
        }
    }

    [[nodiscard]]
    auto find_prev_occupied(PgOff const index) const noexcept -> ustl::Option<Located> {
        if (index == 0 || m_nodes.empty()) {
            return ustl::NONE;
        }
        auto const base = chunk_base(index);
        auto const off = entry_index(index);
        auto const found = m_nodes.lower_bound(base);
        auto it = m_nodes.end();
        if (found.is_some()) {
            it = found.value();
            if (it->first == base) {
                auto const &node = *it->second;
                for (usize i = off; i > 0; --i) {
                    auto const &entry = node.at(i - 1);
                    if (!entry.is_empty()) {
                        return ustl::Option<Located>{
                            Located{base + static_cast<PgOff>(i - 1), &entry}};
                    }
                }
            }
        }
        if (it == m_nodes.begin()) {
            return ustl::NONE;
        }
        --it;
        auto const prev_base = it->first;
        auto const &prev_node = *it->second;
        for (usize i = PAGE_FAN_OUT; i > 0; --i) {
            auto const &entry = prev_node.at(i - 1);
            if (!entry.is_empty()) {
                return ustl::Option<Located>{
                    Located{prev_base + static_cast<PgOff>(i - 1), &entry}};
            }
        }
        DEBUG_ASSERT(false, "empty Node left in VmPageList");
        return ustl::NONE;
    }

    [[nodiscard]]
    auto find_next_occupied(PgOff const index) const noexcept -> ustl::Option<Located> {
        if (m_nodes.empty() || index >= std::numeric_limits<PgOff>::max()) {
            return ustl::NONE;
        }
        auto const next_idx = index + 1;
        auto const base = chunk_base(next_idx);
        auto const off = entry_index(next_idx);
        auto const found = m_nodes.lower_bound(base);
        if (found.is_none()) {
            return ustl::NONE;
        }
        auto it = found.value();
        usize start = 0;
        if (it->first == base) {
            start = off;
        }
        auto const &node = *it->second;
        for (usize i = start; i < PAGE_FAN_OUT; ++i) {
            auto const &entry = node.at(i);
            if (!entry.is_empty()) {
                return ustl::Option<Located>{Located{it->first + static_cast<PgOff>(i), &entry}};
            }
        }
        ++it;
        if (it == m_nodes.end()) {
            return ustl::NONE;
        }
        auto const &next_node = *it->second;
        for (usize i = 0; i < PAGE_FAN_OUT; ++i) {
            auto const &entry = next_node.at(i);
            if (!entry.is_empty()) {
                return ustl::Option<Located>{Located{it->first + static_cast<PgOff>(i), &entry}};
            }
        }
        DEBUG_ASSERT(false, "empty Node left in VmPageList");
        return ustl::NONE;
    }

    [[nodiscard]]
    auto is_inside_zero_interval(PgOff const index) const noexcept -> bool {
        if (m_num_zero_intervals == 0) {
            return false;
        }
        auto const prev = find_prev_occupied(index);
        return prev.is_some() && prev->entry->is_zero_interval_start();
    }

    [[nodiscard]]
    auto find_enclosing_zero_interval(PgOff const index) const noexcept
        -> ustl::Option<ZeroInterval> {
        if (m_num_zero_intervals == 0) {
            return ustl::NONE;
        }
        if (auto const *const raw = raw_slot_const(index); raw != nullptr) {
            if (raw->is_zero_interval_start()) {
                return ustl::Option<ZeroInterval>{ZeroInterval{index, zero_interval_end_of(index)}};
            }
            if (raw->is_zero_interval_end()) {
                auto const prev = find_prev_occupied(index);
                DEBUG_ASSERT(prev.is_some() && prev->entry->is_zero_interval_start(),
                             "ZeroIntervalEnd at {} has no matching ZeroIntervalStart", index);
                return ustl::Option<ZeroInterval>{ZeroInterval{prev->index, index}};
            }
            return ustl::NONE;
        }
        auto const prev = find_prev_occupied(index);
        if (prev.is_some() && prev->entry->is_zero_interval_start()) {
            auto const end = zero_interval_end_of(prev->index);
            DEBUG_ASSERT(index < end, "index {} outside enclosing interval [{}, {}]", index,
                         prev->index, end);
            return ustl::Option<ZeroInterval>{ZeroInterval{prev->index, end}};
        }
        return ustl::NONE;
    }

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
    usize m_num_pages = 0;
    usize m_num_zero_intervals = 0;
};

} // namespace ours::mm

#endif // #ifndef OURS_MM_VM_PAGE_LIST_HPP
