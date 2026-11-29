/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef OURS_MM_VM_PAGE_SPLICE_LIST_HPP
#define OURS_MM_VM_PAGE_SPLICE_LIST_HPP 1

#include <ours/assert.hpp>
#include <ours/mm/types.hpp>
#include <ours/mm/vm_page_list.hpp>
#include <ours/status.hpp>

#include <ustl/util/move.hpp>
#include <ustl/util/noncopyable.hpp>

namespace ours::mm {
/// A sparse transfer buffer carrying a fixed-length run of `VmPageOrMarker`
/// entries between VMOs (what `VmObjectPaged::take_pages()` fills and
/// `supply_pages()` drains).
///
/// Backed directly by `VmPageList` rather than a second sparse container, so
/// sparse ranges cost only the chunks that hold content and page ownership is
/// enforced by move-only `VmPageOrMarker`.
///
/// Strict lifecycle state machine:
/// 1. `Initialized`: accepts `insert()` calls or one atomic `take_from()`.
/// 2. `Finalized`: sealed against writes; `pop()` consumes `[0, nr_pages)` in
///    ascending order.
/// 3. `Processed`: every page position of the run has been popped
///    (`m_pages.is_empty()`).
///
/// Any pages still owned when the list is destroyed are returned to the frame
/// allocator automatically, so a partial or abandoned supply never leaks.
class VmPageSpliceList final {
    using Self = VmPageSpliceList;

  public:
    /// Constructs a splice list covering |nr_pages| positions in state
    /// `Initialized`.
    explicit VmPageSpliceList(usize const nr_pages) noexcept : m_nr_pages(nr_pages) {}
    ~VmPageSpliceList();
    USTL_NO_MOVEABLE_AND_COPYABLE(VmPageSpliceList);

    /// Total length of the run in pages, gaps included.
    [[nodiscard]]
    auto nr_pages() const noexcept -> usize {
        return m_nr_pages;
    }

    /// Next index `pop()` will hand out.
    [[nodiscard]]
    auto position() const noexcept -> usize {
        return m_position;
    }

    /// True while the list is open for filling (`take_pages()` or `insert()`).
    [[nodiscard]]
    auto is_initialized() const noexcept -> bool {
        return m_state == State::Initialized;
    }

    /// True once sealed and ready for `pop()` (`supply_pages()`).
    [[nodiscard]]
    auto is_finalized() const noexcept -> bool {
        return m_state == State::Finalized;
    }

    /// True once all `nr_pages()` positions have been popped.
    [[nodiscard]]
    auto is_processed() const noexcept -> bool {
        return m_state == State::Processed;
    }

    /// True when no pages or zero markers are currently stored.
    [[nodiscard]]
    auto is_empty() const noexcept -> bool {
        return m_pages.is_empty();
    }

    /// Inserts a non-empty |entry| at |index| while `Initialized`, taking
    /// ownership only on `Status::Ok`. On error, |entry| is untouched so the
    /// caller retains ownership of its page.
    [[nodiscard]]
    auto insert(usize const index, VmPageOrMarker &entry) -> Status {
        DEBUG_ASSERT(is_initialized(), "cannot insert into a finalized or processed splice list");
        DEBUG_ASSERT(index < m_nr_pages, "index {} is past the run of {}", index, m_nr_pages);
        return m_pages.insert(static_cast<PgOff>(index), entry);
    }

    /// Transfers `[first, first + nr_pages())` out of |source| via |transfer|
    /// with strong OOM safety, and finalizes this list on success. On `OutOfMem`
    /// this list remains `Initialized` and empty and |source| is untouched.
    template <typename Transfer>
    [[nodiscard]]
    auto take_from(VmPageList &source, PgOff const first, Transfer &&transfer) -> Status {
        DEBUG_ASSERT(is_initialized() && m_pages.is_empty(),
                     "take_from() requires an empty Initialized splice list");
        auto const status =
            m_pages.take_range_from(source, first, m_nr_pages, ustl::forward<Transfer>(transfer));
        if (Status::Ok != status) {
            return status;
        }
        finalize();
        return Status::Ok;
    }

    /// Seals the list against further insertions and transitions to `Finalized`
    /// (or directly to `Processed` when `nr_pages() == 0`).
    auto finalize() noexcept -> void {
        DEBUG_ASSERT(is_initialized(), "finalize() called on a non-Initialized splice list");
        if (m_nr_pages == 0) {
            DEBUG_ASSERT(m_pages.is_empty());
            m_state = State::Processed;
        } else {
            m_state = State::Finalized;
        }
    }

    /// Pops and returns the move-only `VmPageOrMarker` at `position()`,
    /// advancing the cursor. Transitions to `Processed` when the final position
    /// is popped.
    [[nodiscard]]
    auto pop() -> VmPageOrMarker {
        DEBUG_ASSERT(is_finalized(), "pop() requires a Finalized splice list");
        DEBUG_ASSERT(m_position < m_nr_pages, "popped past the end of the run");
        auto taken = m_pages.pop_front_at(static_cast<PgOff>(m_position));
        m_position += 1;
        if (m_position == m_nr_pages) {
            DEBUG_ASSERT(m_pages.is_empty(), "all entries popped but VmPageList is not empty");
            m_state = State::Processed;
        }
        return taken;
    }

  private:
    enum class State : u8 {
        Initialized,
        Finalized,
        Processed,
    };

    VmPageList m_pages;
    usize m_nr_pages;
    usize m_position = 0;
    State m_state = State::Initialized;
};

} // namespace ours::mm

#endif // #ifndef OURS_MM_VM_PAGE_SPLICE_LIST_HPP
