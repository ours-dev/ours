/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef OURS_MM_VM_PAGE_SPLICE_LIST_HPP
#define OURS_MM_VM_PAGE_SPLICE_LIST_HPP 1

#include <ours/assert.hpp>
#include <ours/mm/types.hpp>
#include <ours/mm/vm_page_list.hpp>
#include <ours/status.hpp>

#include <array>
#include <limits>
#include <new>

#include <ustl/collections/allocator.hpp>
#include <ustl/util/move.hpp>
#include <ustl/util/noncopyable.hpp>

namespace ours::mm {
/// A sparse, strictly ascending FIFO transfer buffer carrying a fixed-length
/// run of `VmPageOrMarker` entries between VMOs (what `VmObjectPaged::take_pages()`
/// fills and `supply_pages()` drains).
///
/// Designed specifically for its write-once/read-once stack-lived workload
/// rather than embedding a B-tree:
/// - One uniform `Chunk` covers a window `[base, base + CHUNK_CAPACITY)` anchored
///   at its first occupied relative index (never wasting prefix entries on
///   unaligned offsets or leading gaps), sized to an exact 256-byte slab.
/// - The first chunk (`m_inline`) lives inline inside the object, so any
///   transfer spanning at most `CHUNK_CAPACITY` (29) pages -- including 4 KiB,
///   16 KiB, and 64 KiB ranges regardless of alignment -- performs zero heap
///   allocations.
/// - Wider or sparse runs chain additional 256-byte chunks singly at `m_tail`;
///   `pop()` walks `m_read` in O(1), skips arbitrary gaps in O(1), and frees
///   each consumed heap chunk immediately.
///
/// Strict lifecycle state machine:
/// 1. `Initialized`: accepts ascending `append()` calls or one atomic `take_from()`.
/// 2. `Finalized`: sealed against writes; `pop()` consumes `[0, nr_pages)` in
///    ascending order.
/// 3. `Processed`: every page position of the run has been popped (`m_read == nullptr`).
///
/// Any pages still owned when the list is destroyed are returned to the frame
/// allocator automatically, so a partial or abandoned supply never leaks.
class VmPageSpliceList final {
    using Self = VmPageSpliceList;

  public:
    /// Number of entries in one 256-byte window chunk:
    /// `sizeof(Chunk) = 8 (next) + 8 (base) + 8 (end) + 29 * 8 (entries) = 256`.
    static constexpr usize CHUNK_CAPACITY = 29;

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

    /// True while the list is open for filling (`take_pages()` or `append()`).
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
        return m_read == nullptr;
    }

    /// Appends a non-empty |entry| at |index| (strictly greater than every
    /// previously appended index) while `Initialized`, taking ownership only on
    /// `Status::Ok`. On `OutOfMem`, |entry| is untouched so the caller retains
    /// ownership of its page.
    [[nodiscard]]
    auto append(usize const index, VmPageOrMarker &entry) -> Status {
        DEBUG_ASSERT(is_initialized(), "cannot append to a finalized or processed splice list");
        DEBUG_ASSERT(index < m_nr_pages, "index {} is past the run of {}", index, m_nr_pages);
        DEBUG_ASSERT(!entry.is_empty(), "gaps are represented by appending nothing");

        if (m_tail == nullptr) {
            m_inline.base = index;
            m_inline.end = index + 1;
            m_inline.entries[0] = ustl::move(entry);
            m_read = &m_inline;
            m_tail = &m_inline;
            return Status::Ok;
        }

        DEBUG_ASSERT(index >= m_tail->end, "append() indices must be strictly ascending");
        if (index - m_tail->base < CHUNK_CAPACITY) {
            m_tail->entries[index - m_tail->base] = ustl::move(entry);
            m_tail->end = index + 1;
            return Status::Ok;
        }

        auto *const chunk = allocate_chunk();
        if (chunk == nullptr) {
            return Status::OutOfMem;
        }
        chunk->base = index;
        chunk->end = index + 1;
        chunk->entries[0] = ustl::move(entry);
        m_tail->next = chunk;
        m_tail = chunk;
        return Status::Ok;
    }

    /// Transfers `[first, first + nr_pages())` out of |source| via |transfer|
    /// with strong OOM safety, and finalizes this list on success.
    ///
    /// Phase 1 scans |source| once to count and pre-allocate any needed
    /// overflow chunks beyond `m_inline`. If allocation fails, all pre-allocated
    /// chunks are freed and both |source| and this list remain untouched.
    /// Phase 2 runs infallibly in a single linear sweep with zero heap
    /// allocations.
    template <typename Transfer>
    [[nodiscard]]
    auto take_from(VmPageList &source, PgOff const first, Transfer &&transfer) -> Status {
        DEBUG_ASSERT(is_initialized() && is_empty(),
                     "take_from() requires an empty Initialized splice list");
        if (m_nr_pages == 0) {
            finalize();
            return Status::Ok;
        }
        DEBUG_ASSERT(first >= 0 && m_nr_pages <= static_cast<usize>(
                                                     std::numeric_limits<PgOff>::max() - first),
                     "take_from() range overflows PgOff");
        auto const last = first + static_cast<PgOff>(m_nr_pages);

        // Phase 1: count overflow chunks beyond m_inline and pre-allocate them.
        bool have_window = false;
        usize window_base = 0;
        usize needed_overflow = 0;
        source.for_each_in_range(first, last, [&](PgOff const index, VmPageOrMarker const &) {
            auto const rel = static_cast<usize>(index - first);
            if (!have_window) {
                have_window = true;
                window_base = rel;
            } else if (rel - window_base >= CHUNK_CAPACITY) {
                window_base = rel;
                needed_overflow += 1;
            }
        });

        Chunk *pool = nullptr;
        for (usize i = 0; i < needed_overflow; ++i) {
            auto *const chunk = allocate_chunk();
            if (chunk == nullptr) {
                free_chunk_chain(pool);
                return Status::OutOfMem;
            }
            chunk->next = pool;
            pool = chunk;
        }

        // Phase 2: infallible single-pass transfer using m_inline + pre-allocated pool.
        source.remove_in_range(first, last, [&](PgOff const index, VmPageOrMarker &src) {
            auto const rel = static_cast<usize>(index - first);
            auto moved = transfer(index, src);
            DEBUG_ASSERT(!moved.is_empty(), "transfer must produce a non-empty entry");

            if (m_tail == nullptr) {
                m_inline.base = rel;
                m_inline.end = rel + 1;
                m_inline.entries[0] = ustl::move(moved);
                m_read = &m_inline;
                m_tail = &m_inline;
                return;
            }
            if (rel - m_tail->base < CHUNK_CAPACITY) {
                m_tail->entries[rel - m_tail->base] = ustl::move(moved);
                m_tail->end = rel + 1;
                return;
            }

            DEBUG_ASSERT(pool != nullptr, "pre-allocated overflow chunk pool exhausted");
            auto *const chunk = pool;
            pool = chunk->next;
            chunk->next = nullptr;
            chunk->base = rel;
            chunk->end = rel + 1;
            chunk->entries[0] = ustl::move(moved);
            m_tail->next = chunk;
            m_tail = chunk;
        });

        DEBUG_ASSERT(pool == nullptr, "unused chunk left in pre-allocated pool");
        finalize();
        return Status::Ok;
    }

    /// Seals the list against further appends and transitions to `Finalized`
    /// (or directly to `Processed` when `nr_pages() == 0`).
    auto finalize() noexcept -> void {
        DEBUG_ASSERT(is_initialized(), "finalize() called on a non-Initialized splice list");
        if (m_nr_pages == 0) {
            DEBUG_ASSERT(m_read == nullptr);
            m_state = State::Processed;
        } else {
            m_state = State::Finalized;
        }
    }

    /// Pops and returns the move-only `VmPageOrMarker` at `position()`,
    /// advancing the cursor in O(1) and freeing consumed heap chunks eagerly.
    /// Transitions to `Processed` when the final position is popped.
    [[nodiscard]]
    auto pop() noexcept -> VmPageOrMarker {
        DEBUG_ASSERT(is_finalized(), "pop() requires a Finalized splice list");
        DEBUG_ASSERT(m_position < m_nr_pages, "popped past the end of the run");

        auto const index = m_position;
        m_position += 1;

        VmPageOrMarker taken;
        if (m_read != nullptr && index >= m_read->base) {
            DEBUG_ASSERT(index < m_read->end, "pop({}) moved past chunk end {}", index,
                         m_read->end);
            taken = ustl::move(m_read->entries[index - m_read->base]);
            if (index + 1 == m_read->end) {
                auto *const done = m_read;
                m_read = done->next;
                if (m_read == nullptr) {
                    m_tail = nullptr;
                }
                if (done != &m_inline) {
                    free_chunk(done);
                } else {
                    m_inline.next = nullptr;
                    m_inline.base = 0;
                    m_inline.end = 0;
                }
            }
        }

        if (m_position == m_nr_pages) {
            DEBUG_ASSERT(m_read == nullptr, "all entries popped but chunks remain");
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

    struct Chunk final {
        Chunk *next = nullptr;
        usize base = 0;
        usize end = 0;
        std::array<VmPageOrMarker, CHUNK_CAPACITY> entries{};
    };
    static_assert(sizeof(Chunk) == 256,
                  "Chunk must fit exactly in a 256-byte slab with no wasted padding");

    [[nodiscard]]
    static auto allocate_chunk() noexcept -> Chunk * {
        ustl::collections::Allocator<Chunk> alloc;
        auto mem = alloc.try_allocate(1);
        if (mem.is_err()) {
            return nullptr;
        }
        return new (mem.value()) Chunk();
    }

    static auto free_chunk(Chunk *const chunk) noexcept -> void {
        chunk->~Chunk();
        ustl::collections::Allocator<Chunk> alloc;
        alloc.deallocate(chunk, 1);
    }

    static auto free_chunk_chain(Chunk *chunk) noexcept -> void {
        while (chunk != nullptr) {
            auto *const next = chunk->next;
            free_chunk(chunk);
            chunk = next;
        }
    }

    /// Releases every remaining unpopped page to |release_page| (`void(VmPage *)`),
    /// clears remaining zero markers, and frees all overflow heap chunks.
    template <typename ReleasePage>
    auto drain_remaining(ReleasePage &&release_page) noexcept -> void {
        auto *chunk = m_read;
        m_read = nullptr;
        m_tail = nullptr;
        while (chunk != nullptr) {
            auto *const next = chunk->next;
            auto const count = chunk->end - chunk->base;
            for (usize i = 0; i < count; ++i) {
                auto &entry = chunk->entries[i];
                if (entry.is_page()) {
                    release_page(entry.release_page());
                } else if (entry.is_zero_marker()) {
                    entry.clear_zero_marker();
                }
            }
            if (chunk != &m_inline) {
                free_chunk(chunk);
            } else {
                m_inline.next = nullptr;
                m_inline.base = 0;
                m_inline.end = 0;
            }
            chunk = next;
        }
    }

    Chunk m_inline{};
    Chunk *m_read = nullptr;
    Chunk *m_tail = nullptr;
    usize m_nr_pages;
    usize m_position = 0;
    State m_state = State::Initialized;
};

} // namespace ours::mm

#endif // #ifndef OURS_MM_VM_PAGE_SPLICE_LIST_HPP
