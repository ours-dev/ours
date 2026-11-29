/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef OURS_MM_VM_PAGE_SPLICE_LIST_HPP
#define OURS_MM_VM_PAGE_SPLICE_LIST_HPP 1

#include <ours/assert.hpp>
#include <ours/mm/types.hpp>
#include <ours/mm/vm_page_list.hpp>
#include <ours/status.hpp>

#include <array>
#include <concepts>
#include <limits>
#include <new>

#include <ustl/collections/allocator.hpp>
#include <ustl/util/move.hpp>
#include <ustl/util/noncopyable.hpp>

namespace ours::mm {
/// Parameterized sparse, strictly ascending FIFO buffer carrying a fixed-length
/// run of `VmPageOrMarker` entries between VMOs.
///
/// Extensible across three axes without rewriting the data structure:
/// - `ChunkBytes` (default 256): target slab size for each window `Chunk`;
///   `CHUNK_CAPACITY` is derived automatically from `ChunkBytes` and
///   `sizeof(ChunkHeader)` rather than hardcoded.
/// - `Allocator` / `MemoryResource`: supports compile-time allocator selection
///   and runtime `MemoryResource` injection (custom pools or host OOM tests).
/// - Consumers can pull one entry at a time (`pop()`), mutate unread entries in
///   place (`mutate_entries()`), or stream owned entries alongside maximal
///   coalesced gap ranges (`consume()`), keeping room for future interval
///   supply without changing the underlying representation.
///
/// Window-base chunking anchors each chunk's `base` at its first occupied
/// relative index (`entries[0]` and `entries[end - base - 1]` are always
/// occupied). The first chunk (`m_inline`) lives inline inside the object so
/// small transfers perform zero heap allocations regardless of alignment;
/// wider or sparse runs chain overflow chunks singly at `m_tail` and free each
/// consumed heap chunk eagerly.
///
/// Strict lifecycle state machine:
/// 1. `Initialized`: accepts ascending `append()` calls or one atomic `take_from()`.
/// 2. `Finalized`: sealed against writes; `pop()` / `consume()` / `mutate_entries()`
///    operate over `[position(), nr_pages())`.
/// 3. `Processed`: every page position of the run has been consumed (`m_read == nullptr`).
template <usize ChunkBytes = 256,
          template <typename> class Allocator = ustl::collections::Allocator>
class BasicVmPageSpliceList {
    using Self = BasicVmPageSpliceList;

    struct Chunk;
    struct ChunkHeader {
        Chunk *next = nullptr;
        usize base = 0;
        usize end = 0;
    };

  public:
    static constexpr usize CHUNK_BYTES = ChunkBytes;
    static_assert(ChunkBytes >= sizeof(ChunkHeader) + sizeof(VmPageOrMarker),
                  "ChunkBytes must fit ChunkHeader plus at least one VmPageOrMarker");
    static constexpr usize CHUNK_CAPACITY =
        (ChunkBytes - sizeof(ChunkHeader)) / sizeof(VmPageOrMarker);

    /// Constructs a splice buffer covering |nr_pages| positions in state
    /// `Initialized`, using the default allocator.
    explicit BasicVmPageSpliceList(usize const nr_pages) noexcept : m_nr_pages(nr_pages) {}

    /// Constructs a splice buffer backed by |resource| for overflow chunks.
    BasicVmPageSpliceList(usize const nr_pages,
                          ustl::collections::MemoryResource &resource) noexcept
        requires(std::constructible_from<Allocator<std::byte>, ustl::collections::MemoryResource &>)
        : m_chunk_alloc(resource), m_nr_pages(nr_pages) {}

    ~BasicVmPageSpliceList() noexcept {
        DEBUG_ASSERT(m_read == nullptr,
                     "BasicVmPageSpliceList destroyed without draining remaining entries");
    }

    USTL_NO_MOVEABLE_AND_COPYABLE(BasicVmPageSpliceList);

    /// Total length of the run in pages, gaps included.
    [[nodiscard]]
    auto nr_pages() const noexcept -> usize {
        return m_nr_pages;
    }

    /// Next index `pop()` or `consume()` will hand out.
    [[nodiscard]]
    auto position() const noexcept -> usize {
        return m_position;
    }

    /// True while the list is open for filling (`take_pages()` or `append()`).
    [[nodiscard]]
    auto is_initialized() const noexcept -> bool {
        return m_state == State::Initialized;
    }

    /// True once sealed and ready for consumption (`supply_pages()`).
    [[nodiscard]]
    auto is_finalized() const noexcept -> bool {
        return m_state == State::Finalized;
    }

    /// True once all `nr_pages()` positions have been consumed.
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
            m_inline.header.base = index;
            m_inline.header.end = index + 1;
            m_inline.entries[0] = ustl::move(entry);
            m_read = &m_inline;
            m_tail = &m_inline;
            return Status::Ok;
        }

        DEBUG_ASSERT(index >= m_tail->header.end, "append() indices must be strictly ascending");
        if (index - m_tail->header.base < CHUNK_CAPACITY) {
            m_tail->entries[index - m_tail->header.base] = ustl::move(entry);
            m_tail->header.end = index + 1;
            return Status::Ok;
        }

        auto *const chunk = allocate_chunk();
        if (chunk == nullptr) {
            return Status::OutOfMem;
        }
        chunk->header.base = index;
        chunk->header.end = index + 1;
        chunk->entries[0] = ustl::move(entry);
        m_tail->header.next = chunk;
        m_tail = chunk;
        return Status::Ok;
    }

    /// Transfers `[first, first + nr_pages())` out of any `BasicVmPageList`
    /// |source| via |transfer| with strong OOM safety, and finalizes this list
    /// on success.
    ///
    /// Phase 1 scans |source| once to count and pre-allocate any needed
    /// overflow chunks beyond `m_inline`. If allocation fails, all pre-allocated
    /// chunks are freed and both |source| and this list remain untouched.
    /// Phase 2 runs infallibly in a single linear sweep with zero heap
    /// allocations.
    template <usize FanOut, template <typename> class PageAlloc, typename Transfer>
    [[nodiscard]]
    auto take_from(BasicVmPageList<FanOut, PageAlloc> &source, PgOff const first,
                   Transfer &&transfer) -> Status {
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
            chunk->header.next = pool;
            pool = chunk;
        }

        // Phase 2: infallible single-pass transfer using m_inline + pre-allocated pool.
        source.remove_in_range(first, last, [&](PgOff const index, VmPageOrMarker &src) {
            auto const rel = static_cast<usize>(index - first);
            auto moved = transfer(index, src);
            DEBUG_ASSERT(!moved.is_empty(), "transfer must produce a non-empty entry");

            if (m_tail == nullptr) {
                m_inline.header.base = rel;
                m_inline.header.end = rel + 1;
                m_inline.entries[0] = ustl::move(moved);
                m_read = &m_inline;
                m_tail = &m_inline;
                return;
            }
            if (rel - m_tail->header.base < CHUNK_CAPACITY) {
                m_tail->entries[rel - m_tail->header.base] = ustl::move(moved);
                m_tail->header.end = rel + 1;
                return;
            }

            DEBUG_ASSERT(pool != nullptr, "pre-allocated overflow chunk pool exhausted");
            auto *const chunk = pool;
            pool = chunk->header.next;
            chunk->header.next = nullptr;
            chunk->header.base = rel;
            chunk->header.end = rel + 1;
            chunk->entries[0] = ustl::move(moved);
            m_tail->header.next = chunk;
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

    /// Visits every remaining unread non-empty entry in `[position(), nr_pages())`
    /// in ascending order without popping or removing it, allowing in-place
    /// mutation (such as updating metadata or replacing content).
    /// |visitor| takes `(usize index, VmPageOrMarker &entry)` and returns
    /// `Status` (`Status::Ok` continues, any other status stops and is returned).
    template <typename Visitor>
    auto mutate_entries(Visitor &&visitor) -> Status {
        DEBUG_ASSERT(is_finalized(), "mutate_entries() requires a Finalized splice list");
        for (auto *chunk = m_read; chunk != nullptr; chunk = chunk->header.next) {
            usize start = 0;
            if (m_position > chunk->header.base) {
                start = m_position - chunk->header.base;
            }
            auto const count = chunk->header.end - chunk->header.base;
            for (usize i = start; i < count; ++i) {
                auto &entry = chunk->entries[i];
                if (entry.is_empty()) {
                    continue;
                }
                if (auto const status = visitor(chunk->header.base + i, entry);
                    Status::Ok != status) {
                    return status;
                }
            }
        }
        return Status::Ok;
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
        if (m_read != nullptr && index >= m_read->header.base) {
            DEBUG_ASSERT(index < m_read->header.end, "pop({}) moved past chunk end {}", index,
                         m_read->header.end);
            taken = ustl::move(m_read->entries[index - m_read->header.base]);
            if (index + 1 == m_read->header.end) {
                release_front_chunk();
            }
        }

        if (m_position == m_nr_pages) {
            DEBUG_ASSERT(m_read == nullptr, "all entries popped but chunks remain");
            m_state = State::Processed;
        }
        return taken;
    }

    /// Streams remaining `[position(), nr_pages())` as owned `VmPageOrMarker`
    /// entries and maximal coalesced `[gap_start, gap_end)` gap ranges in
    /// ascending order, in O(entries + chunks) time regardless of gap width.
    ///
    /// - `on_entry(usize index, VmPageOrMarker &&entry) -> Status`: receives
    ///   ownership of `entry`; `position()` advances past `index` even on error
    ///   because ownership has already been transferred.
    /// - `on_gap(usize gap_start, usize gap_end) -> Status`: receives a maximal
    ///   empty range `gap_start < gap_end`; returning a non-`Ok` status leaves
    ///   `position()` at `gap_start` so consumption can resume.
    template <typename EntryFn, typename GapFn>
    auto consume(EntryFn &&on_entry, GapFn &&on_gap) -> Status {
        DEBUG_ASSERT(is_finalized(), "consume() requires a Finalized splice list");

        while (m_position < m_nr_pages) {
            if (m_read == nullptr) {
                auto const status = on_gap(m_position, m_nr_pages);
                if (Status::Ok != status) {
                    return status;
                }
                m_position = m_nr_pages;
                break;
            }

            if (m_position < m_read->header.base) {
                auto const gap_end = m_read->header.base;
                auto const status = on_gap(m_position, gap_end);
                if (Status::Ok != status) {
                    return status;
                }
                m_position = gap_end;
                continue;
            }

            auto const off = m_position - m_read->header.base;
            if (m_read->entries[off].is_empty()) {
                auto const gap_start = m_position;
                auto scan = off + 1;
                while (m_read->header.base + scan < m_read->header.end &&
                       m_read->entries[scan].is_empty()) {
                    scan += 1;
                }
                auto const gap_end = m_read->header.base + scan;
                auto const status = on_gap(gap_start, gap_end);
                if (Status::Ok != status) {
                    return status;
                }
                m_position = gap_end;
                continue;
            }

            auto const index = m_position;
            auto entry = ustl::move(m_read->entries[off]);
            m_position += 1;
            if (index + 1 == m_read->header.end) {
                release_front_chunk();
            }
            auto const status = on_entry(index, ustl::move(entry));
            if (Status::Ok != status) {
                if (m_position == m_nr_pages) {
                    DEBUG_ASSERT(m_read == nullptr);
                    m_state = State::Processed;
                }
                return status;
            }
        }

        if (m_position == m_nr_pages) {
            DEBUG_ASSERT(m_read == nullptr, "all entries consumed but chunks remain");
            m_state = State::Processed;
        }
        return Status::Ok;
    }

    /// Releases every remaining unpopped page to |release_page| (`void(VmPage *)`),
    /// clears remaining zero markers, and frees all overflow heap chunks.
    template <typename ReleasePage>
    auto drain_remaining(ReleasePage &&release_page) noexcept -> void {
        auto *chunk = m_read;
        m_read = nullptr;
        m_tail = nullptr;
        while (chunk != nullptr) {
            auto *const next = chunk->header.next;
            auto const count = chunk->header.end - chunk->header.base;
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
                m_inline.header.next = nullptr;
                m_inline.header.base = 0;
                m_inline.header.end = 0;
            }
            chunk = next;
        }
    }

  private:
    enum class State : u8 {
        Initialized,
        Finalized,
        Processed,
    };

    struct Chunk final {
        ChunkHeader header{};
        std::array<VmPageOrMarker, CHUNK_CAPACITY> entries{};
    };
    static_assert(sizeof(Chunk) <= ChunkBytes,
                  "Chunk size must not exceed the configured ChunkBytes");

    using ChunkAllocator = Allocator<Chunk>;

    [[nodiscard]]
    auto allocate_chunk() noexcept -> Chunk * {
        auto mem = m_chunk_alloc.try_allocate(1);
        if (mem.is_err()) {
            return nullptr;
        }
        return new (mem.value()) Chunk();
    }

    auto free_chunk(Chunk *const chunk) noexcept -> void {
        chunk->~Chunk();
        m_chunk_alloc.deallocate(chunk, 1);
    }

    auto free_chunk_chain(Chunk *chunk) noexcept -> void {
        while (chunk != nullptr) {
            auto *const next = chunk->header.next;
            free_chunk(chunk);
            chunk = next;
        }
    }

    auto release_front_chunk() noexcept -> void {
        auto *const done = m_read;
        m_read = done->header.next;
        if (m_read == nullptr) {
            m_tail = nullptr;
        }
        if (done != &m_inline) {
            free_chunk(done);
        } else {
            m_inline.header.next = nullptr;
            m_inline.header.base = 0;
            m_inline.header.end = 0;
        }
    }

    ChunkAllocator m_chunk_alloc{};
    Chunk m_inline{};
    Chunk *m_read = nullptr;
    Chunk *m_tail = nullptr;
    usize m_nr_pages;
    usize m_position = 0;
    State m_state = State::Initialized;
};

/// Kernel splice list: default 256-byte chunk geometry (`BasicVmPageSpliceList<>`)
/// whose destructor automatically returns any unconsumed pages to the PMM.
class VmPageSpliceList final: public BasicVmPageSpliceList<> {
    using Base = BasicVmPageSpliceList<>;

  public:
    using Base::Base;
    ~VmPageSpliceList();
    USTL_NO_MOVEABLE_AND_COPYABLE(VmPageSpliceList);
};

} // namespace ours::mm

#endif // #ifndef OURS_MM_VM_PAGE_SPLICE_LIST_HPP
