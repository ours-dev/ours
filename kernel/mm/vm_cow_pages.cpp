#include <ours/lockdep.hpp>
#include <ours/mm/memmap.hpp>
#include <ours/mm/object_cache.hpp>
#include <ours/mm/page_queues.hpp>
#include <ours/mm/physmap.hpp>
#include <ours/mm/pm_node.hpp>
#include <ours/mm/pmm.hpp>
#include <ours/mm/vm_aspace.hpp>
#include <ours/mm/vm_cow_pages.hpp>
#include <ours/mm/vm_object_paged.hpp>
#include <ours/mm/vmm.hpp>
#include <ours/task/thread.hpp>

#include <algorithm>

#include <cstring>

#include <gktl/init_hook.hpp>
#include <heap/new.hpp>
#include <ustl/mem/align.hpp>

namespace ours::mm {
static ObjectCache<VmCowPages> VM_COW_PAGES_CACHE;

decltype(VmCowPages::SOURCE_COW_LIST) VmCowPages::SOURCE_COW_LIST;
lockdep::Lock<sync::SpinLock> VmCowPages::SOURCE_COW_LIST_LOCK{
    lockdep::lock_class<struct SourceCowListLock, lockdep::ValidationOptions::Leaf>};

namespace {
    /// The queues of the node |page|'s frame is on: a page is filed with the
    /// memory it is, wherever its VMO is used from.
    auto queues_of(VmPage const *page) -> PageQueues & {
        auto *const node = find_node(page->nid());
        DEBUG_ASSERT(node, "a VMO page on node {}, which does not exist", page->nid());
        return node->page_queues();
    }

    /// Whether every byte of |page| is zero, read through the physmap. Not
    /// atomic as a whole: a program writing the page meanwhile may be seen
    /// half way, which dedup_zero_page() allows for.
    auto is_zero_filled(VmPage const *page) -> bool {
        auto const *const words =
            reinterpret_cast<u64 const *>(PhysMap::phys_to_virt(frame_to_phys(page)));
        for (usize i = 0; i < PAGE_SIZE / sizeof(u64); ++i) {
            if (words[i] != 0) {
                return false;
            }
        }
        return true;
    }

    auto sort_reclaim_items(VmCowPages::ReclaimItem *const items, usize const count) -> void {
        for (usize i = 1; i < count; ++i) {
            auto const key = items[i];
            usize j = i;
            while (j > 0 && items[j - 1].index > key.index) {
                items[j] = items[j - 1];
                j -= 1;
            }
            items[j] = key;
        }
    }

    auto free_pages_batch(ustl::views::Span<VmPage *const> const pages) -> void {
        if (pages.empty()) {
            return;
        }
        usize run_start = 0;
        while (run_start < pages.size()) {
            auto &queues = queues_of(pages[run_start]);
            usize run_end = run_start + 1;
            while (run_end < pages.size() && &queues_of(pages[run_end]) == &queues) {
                run_end += 1;
            }
            queues.remove_batch(
                ustl::views::Span<VmPage *const>(pages.data() + run_start, run_end - run_start));
            run_start = run_end;
        }

        PmFrame::List free_list;
        for (auto *const page: pages) {
            free_list.push_back(*page);
        }
        free_frames(&free_list);
    }
} // namespace

auto VmCowPages::file_page_locked(VmPage *const page, PgOff const index, Fill const fill) -> void {
    auto &queues = queues_of(page);
    if (!!(m_flags & Flags::Pinned)) {
        queues.set_pinned(page, this, index);
    } else if (Fill::Reclaimable == fill) {
        DEBUG_ASSERT(m_page_source && !m_page_source->is_detached(),
                     "filing a reclaimable page without an attached page source");
        queues.set_reclaimable(page, this, index);
    } else if (Fill::PagerDirty == fill) {
        DEBUG_ASSERT(m_page_source, "filing a pager-dirty page without a page source");
        queues.set_pager_dirty(page, this, index);
    } else if (Fill::ZeroFork == fill) {
        queues.set_anonymous_zero_fork(page, this, index);
    } else {
        queues.set_anonymous(page, this, index);
    }
}

auto VmCowPages::file_dirty_locked(VmPage *const page, PgOff const index) -> void {
    if (!m_page_source || !!(m_flags & Flags::Pinned)) {
        return;
    }
    auto &queues = queues_of(page);
    if (PageQueues::PageKind::Reclaimable == queues.kind_of(*page)) {
        queues.set_pager_dirty(page, this, index);
    }
}

auto VmCowPages::reclaim_page(PgOff const index, VmPage *const page) -> ReclaimResult {
    Guard guard{m_lock, lock_order()};

    auto const *const slot = m_pages.lookup(index);
    if (!slot || !slot->is_page() || slot->page() != page) {
        return ReclaimResult::Gone;
    }
    auto &queues = queues_of(page);
    if (PageQueues::PageKind::Reclaimable != queues.kind_of(*page)) {
        // Written, or pinned, since the reclaimer chose it: not on the ring any more.
        return ReclaimResult::Kept;
    }
    if (is_hidden() || !m_page_source || m_page_source->is_detached()) {
        // Nothing files such a page as reclaimable, and detach_source_locked()
        // moves existing pages off the reclaimable queues under this lock. If
        // one ever reaches here anyway, move it to anonymous so the reclaimer
        // cannot spin on it.
        queues.set_anonymous(page, this, index);
        return ReclaimResult::Kept;
    }
    if (nr_children_locked() != 0) {
        // COW children may hold read-only mappings to this clean source page,
        // and bottom-up lock order forbids locking children from the parent.
        // Move to the back of the MRU reclaimable queue so reclaim() can make
        // progress on other VMOs, while keeping the page reclaimable once all
        // clones are gone.
        queues.set_reclaimable(page, this, index);
        return ReclaimResult::Kept;
    }

    // The entries go first, as in take_pages_locked(): a frame that leaves
    // must leave no mapping behind. No fault can map the page again until the
    // lock is let go, since every fault takes it to find the page, and by
    // then the slot is a hole.
    range_change_locked(usize(index) << PAGE_SHIFT, PAGE_SIZE, RangeOp::Unmap);

    [[maybe_unused]]
    auto *const removed = m_pages.remove_page(index);
    DEBUG_ASSERT(removed == page, "the page at {} left the list under the lock", index);
    free_page(page);
    return ReclaimResult::Evicted;
}

auto VmCowPages::dedup_zero_page(PgOff const index, VmPage *const page) -> ReclaimResult {
    Guard guard{m_lock, lock_order()};

    auto const *const slot = m_pages.lookup(index);
    if (!slot || !slot->is_page() || slot->page() != page) {
        return ReclaimResult::Gone;
    }
    auto &queues = queues_of(page);
    if (PageQueues::PageKind::AnonymousZeroFork != queues.kind_of(*page)) {
        return ReclaimResult::Kept;
    }

    // Not the reclaimer's again, whatever the reason.
    auto const leave = [&]() {
        queues.set_anonymous(page, this, index);
        return ReclaimResult::Kept;
    };
    // A node with relatives shares what it holds: a hidden node's page is seen
    // by every node below, through mappings that are not this node's to change;
    // a node with children is the same in a tree only a test makes.
    if (is_hidden() || nr_children_locked() != 0) {
        return leave();
    }
    if (!is_zero_filled(page)) {
        return leave();
    }

    // Unmap across all views in one shootdown pass. If at least one mapping
    // existed, re-verify the frame after the shootdown barrier so a store that
    // raced through a writable PTE right before unmap is never discarded: the
    // page remains in m_pages on the anonymous queue and re-faults cleanly.
    // When no view has any mapping, no CPU holds a PTE while m_lock is held,
    // so the second 4 KiB scan is unnecessary.
    if (has_mappings_locked()) {
        auto const offset = usize(index) << PAGE_SHIFT;
        range_change_locked(offset, PAGE_SIZE, RangeOp::Unmap);
        if (!is_zero_filled(page)) {
            return leave();
        }
    }
    [[maybe_unused]]
    auto *const taken = m_pages.replace_page_with_zero_marker(index);
    DEBUG_ASSERT(taken == page, "the page at {} left the list under the lock", index);
    free_page(page);
    return ReclaimResult::Evicted;
}

auto VmCowPages::reclaim_pages(ustl::views::Span<ReclaimItem const> const items) -> usize {
    if (items.empty()) {
        return 0;
    }
    Guard guard{m_lock, lock_order()};

    std::array<ReclaimItem, PageQueues::RECLAIM_BATCH_SIZE> valid{};
    usize valid_count = 0;
    bool const can_evict = !is_hidden() && m_page_source && !m_page_source->is_detached();
    bool const has_children = nr_children_locked() != 0;

    for (auto const &item: items) {
        auto const *const slot = m_pages.lookup(item.index);
        if (!slot || !slot->is_page() || slot->page() != item.page) {
            continue;
        }
        auto &queues = queues_of(item.page);
        if (PageQueues::PageKind::Reclaimable != queues.kind_of(*item.page)) {
            continue;
        }
        if (!can_evict) {
            queues.set_anonymous(item.page, this, item.index);
            continue;
        }
        if (has_children) {
            queues.set_reclaimable(item.page, this, item.index);
            continue;
        }
        DEBUG_ASSERT(valid_count < valid.size());
        valid[valid_count] = item;
        valid_count += 1;
    }
    if (valid_count == 0) {
        return 0;
    }

    sort_reclaim_items(valid.data(), valid_count);

    if (has_mappings_locked()) {
        TlbShootdownBatch batch;
        usize run_start = 0;
        while (run_start < valid_count) {
            usize run_end = run_start + 1;
            while (run_end < valid_count && valid[run_end].index == valid[run_end - 1].index + 1) {
                run_end += 1;
            }
            auto const offset = static_cast<usize>(valid[run_start].index) << PAGE_SHIFT;
            auto const len = (run_end - run_start) * PAGE_SIZE;
            range_change_locked(offset, len, RangeOp::Unmap, batch);
            run_start = run_end;
        }
        batch.flush();
    }

    std::array<VmPage *, PageQueues::RECLAIM_BATCH_SIZE> pages_to_free{};
    for (usize i = 0; i < valid_count; ++i) {
        [[maybe_unused]]
        auto *const removed = m_pages.remove_page(valid[i].index);
        DEBUG_ASSERT(removed == valid[i].page, "the page at {} left the list under the lock",
                     valid[i].index);
        DEBUG_ASSERT(valid[i].page->pin_count() == 0, "a pinned page is being freed");
        pages_to_free[i] = valid[i].page;
    }

    free_pages_batch(ustl::views::Span<VmPage *const>(pages_to_free.data(), valid_count));
    return valid_count;
}

auto VmCowPages::dedup_zero_pages(ustl::views::Span<ReclaimItem const> const items) -> usize {
    if (items.empty()) {
        return 0;
    }
    Guard guard{m_lock, lock_order()};

    std::array<ReclaimItem, PageQueues::RECLAIM_BATCH_SIZE> candidates{};
    usize cand_count = 0;
    bool const can_dedup = !is_hidden() && nr_children_locked() == 0;

    for (auto const &item: items) {
        auto const *const slot = m_pages.lookup(item.index);
        if (!slot || !slot->is_page() || slot->page() != item.page) {
            continue;
        }
        auto &queues = queues_of(item.page);
        if (PageQueues::PageKind::AnonymousZeroFork != queues.kind_of(*item.page)) {
            continue;
        }
        if (!can_dedup || !is_zero_filled(item.page)) {
            queues.set_anonymous(item.page, this, item.index);
            continue;
        }
        DEBUG_ASSERT(cand_count < candidates.size());
        candidates[cand_count] = item;
        cand_count += 1;
    }
    if (cand_count == 0) {
        return 0;
    }

    sort_reclaim_items(candidates.data(), cand_count);

    bool const mapped = has_mappings_locked();
    if (mapped) {
        TlbShootdownBatch unmap_batch;
        usize run_start = 0;
        while (run_start < cand_count) {
            usize run_end = run_start + 1;
            while (run_end < cand_count &&
                   candidates[run_end].index == candidates[run_end - 1].index + 1) {
                run_end += 1;
            }
            auto const offset = static_cast<usize>(candidates[run_start].index) << PAGE_SHIFT;
            auto const len = (run_end - run_start) * PAGE_SIZE;
            range_change_locked(offset, len, RangeOp::Unmap, unmap_batch);
            run_start = run_end;
        }
        unmap_batch.flush();
    }

    std::array<VmPage *, PageQueues::RECLAIM_BATCH_SIZE> pages_to_free{};
    usize evict_count = 0;
    for (usize i = 0; i < cand_count; ++i) {
        auto const &item = candidates[i];
        // Once unmap_batch.flush() completes under m_lock, no CPU can mutate
        // |item.page| without faulting on m_lock. Re-check only when a mapping
        // existed; if a store raced right before the shootdown, keep the page
        // in m_pages on the anonymous queue so the writer re-faults its bytes.
        if (mapped && !is_zero_filled(item.page)) {
            queues_of(item.page).set_anonymous(item.page, this, item.index);
            continue;
        }
        [[maybe_unused]]
        auto *const taken = m_pages.replace_page_with_zero_marker(item.index);
        DEBUG_ASSERT(taken == item.page, "the page at {} left the list under the lock", item.index);
        DEBUG_ASSERT(item.page->pin_count() == 0, "a pinned page is being freed");
        pages_to_free[evict_count] = item.page;
        evict_count += 1;
    }
    if (evict_count == 0) {
        return 0;
    }

    free_pages_batch(ustl::views::Span<VmPage *const>(pages_to_free.data(), evict_count));
    return evict_count;
}

auto VmCowPages::own_all_pages_locked() -> void {
    m_pages.for_each([this](PgOff const index, VmPageOrMarker const &slot) {
        if (auto *const page = slot.page()) {
            set_page_owner(page, this, index);
        }
    });
}

auto VmCowPages::set_page_owner(VmPage *const page, VmCowPages *const owner, PgOff const index)
    -> void {
    queues_of(page).set_owner(page, owner, index);
}

auto VmCowPages::unfile_page(VmPage *const page) -> void {
    queues_of(page).remove(page);
}

auto VmCowPages::free_page(VmPage *const page) -> void {
    DEBUG_ASSERT(page->pin_count() == 0, "a pinned page is being freed");
    unfile_page(page);
    free_frames(page);
}

VmCowPages::VmCowPages(Gaf alloc_flags, usize size, ustl::Arc<VmCowPages> parent, u64 parent_offset,
                       u64 parent_limit, Flags flags, u64 lock_order)
    // Initializer order follows the member declaration order in the header.
    : m_alloc_flags(alloc_flags)
    , m_size(size)
    , m_parent(std::move(parent))
    , m_parent_offset(parent_offset)
    , m_parent_limit(parent_limit)
    , m_flags(flags)
    , m_lock_order(lock_order)
    // A hidden node never has a view, so it is reachable from the start.
    , m_life_cycle(!!(flags & Flags::Hidden) ? LifeCycle::Alive : LifeCycle::Init) {}

/// Only the memory is left to give back for a node that died when its last
/// view left (maybe_dead_transition()). One that never had a view -- made and
/// dropped, or a test's -- dies here.
///
/// The node may sleep on its lock here, so a VmCowPages must not be
/// released from a context that cannot.
VmCowPages::~VmCowPages() {
    DEBUG_ASSERT(m_representative == nullptr, "a COW node still has a VMO view");

    // Off the list only now, not at death: the harvest walk holds a reference
    // to the node it stands on and steps from it to the next.
    if (m_source_list_hook.is_linked()) {
        Guard guard{SOURCE_COW_LIST_LOCK, IrqSave};
        auto _ = SOURCE_COW_LIST.erase(SOURCE_COW_LIST.iterator_to(*this));
    }

    // Stops the program, in every build, where the thread would otherwise
    // wait for itself for ever: the last reference to this node was released
    // by a thread that holds this node's lock, which is taken below. The
    // mutex is not recursive, and lockdep only reports it
    // in the builds that have lockdep.
    ASSERT(m_lock.lock().holder() != task::Thread::Current::get(),
           "the last reference to a VmCowPages was released with its tree's lock held");

    bool alive = false;
    {
        Guard guard{m_lock, lock_order()};
        DEBUG_ASSERT(m_life_cycle != LifeCycle::Dying, "a dying node lost its last reference");
        if (m_life_cycle != LifeCycle::Dead) {
            m_life_cycle = LifeCycle::Dying;
            alive = true;
        }
    }
    if (alive) {
        if (auto parent = die()) {
            parent->maybe_dead_transition();
        }
    }

    DEBUG_ASSERT(m_nr_pinned_pages == 0, "a node with {} pinned pages is being destroyed",
                 m_nr_pinned_pages);
}

TA_NO_THREAD_SAFETY_ANALYSIS
VmCowPages::LockedNode::LockedNode(VmCowPages *const node, u64 const order) : m_node(node) {
    Guard guard{node->m_lock, LockOrder{order}};
    m_held = guard.take();
}

VmCowPages::LockedNode::LockedNode(VmCowPages *const node) : LockedNode(node, node->m_lock_order) {}

VmCowPages::LockedNode::LockedNode(LockedNode &&other) noexcept
    : m_node(other.m_node), m_held(std::move(other.m_held)) {
    other.m_node = nullptr;
}

auto VmCowPages::LockedNode::operator=(LockedNode &&other) noexcept -> LockedNode & {
    if (this != &other) {
        reset();
        m_held = std::move(other.m_held);
        m_node = other.m_node;
        other.m_node = nullptr;
    }
    return *this;
}

VmCowPages::LockedNode::~LockedNode() {
    reset();
}

TA_NO_THREAD_SAFETY_ANALYSIS
auto VmCowPages::LockedNode::reset() -> void {
    if (m_node) {
        // Adopted by a guard that ends here, which releases it.
        Guard guard{lockdep::ADOPT_LOCK, m_node->m_lock, std::move(m_held)};
        m_node = nullptr;
    }
}

TA_NO_THREAD_SAFETY_ANALYSIS
VmCowPages::LockedChain::LockedChain(VmCowPages &from) {
    auto **link = &m_first;
    for (auto *node = from.m_parent.as_ptr_mut(); node; node = node->m_parent.as_ptr_mut()) {
        Guard guard{node->m_lock, node->lock_order()};
        node->m_chain_held = guard.take();
        node->m_chain_next = nullptr;
        *link = node;
        link = &node->m_chain_next;
    }
}

TA_NO_THREAD_SAFETY_ANALYSIS
VmCowPages::LockedChain::~LockedChain() {
    for (auto *node = m_first; node;) {
        auto *const next = node->m_chain_next;
        Guard guard{lockdep::ADOPT_LOCK, node->m_lock, std::move(node->m_chain_held)};
        node = next;
    }
}

TA_NO_THREAD_SAFETY_ANALYSIS
VmCowPages::LockedPath::~LockedPath() {
    for (auto *node = m_first; node;) {
        auto *const next = node->m_chain_next;
        Guard guard{lockdep::ADOPT_LOCK, node->m_lock, std::move(node->m_chain_held)};
        node = next;
    }
}

TA_NO_THREAD_SAFETY_ANALYSIS
auto VmCowPages::LockedPath::find(u64 offset) -> FoundContent {
    auto *node = m_from;
    // Where the path keeps the node one step above |node|.
    auto **link = &m_first;
    while (true) {
        if (auto const *const slot = node->m_pages.lookup(PgOff(offset >> PAGE_SHIFT))) {
            return {.page = slot->page(),
                    .zero_marker = slot->is_zero(),
                    .source_miss = false,
                    .owner = node,
                    .offset = offset,
                    .source_limit = 0,
                    .held = {}};
        }
        if (!node->m_parent || offset >= node->m_parent_limit) {
            return {.page = nullptr,
                    .zero_marker = false,
                    .source_miss = false,
                    .owner = nullptr,
                    .offset = 0,
                    .source_limit = 0,
                    .held = {}};
        }
        offset += node->m_parent_offset;
        node = node->m_parent.as_ptr_mut();
        // A node below is held, so the parent it names cannot have changed.
        if (*link == nullptr) {
            Guard guard{node->m_lock, node->lock_order()};
            node->m_chain_held = guard.take();
            node->m_chain_next = nullptr;
            *link = node;
        }
        DEBUG_ASSERT(*link == node);
        link = &node->m_chain_next;
    }
}

auto VmCowPages::maybe_dead_transition() -> void {
    // A loop and not a recursion: a node that dies hands up the reference it
    // held on its parent, and the parent is asked next.
    for (auto parent = die_if_unreachable(); parent; parent = parent->die_if_unreachable()) {
    }
}

auto VmCowPages::die_if_unreachable() -> ustl::Arc<VmCowPages> {
    {
        Guard guard{m_lock, lock_order()};
        if (m_life_cycle != LifeCycle::Alive || m_representative || !m_children.empty()) {
            return {};
        }
        // Nothing gets a view of it or hangs under it again, so the answer
        // holds while the lock is let go.
        m_life_cycle = LifeCycle::Dying;
    }
    return die();
}

TA_NO_THREAD_SAFETY_ANALYSIS
auto VmCowPages::die() -> ustl::Arc<VmCowPages> {
    // Closed before the pages go, so the provider stops being asked for pages
    // of a node that is going away, and every thread still waiting on one is
    // woken: its retry finds the source detached, or the mapping gone.
    if (m_page_source) {
        m_page_source->close();
    }

    ustl::Arc<VmCowPages> parent;
    ustl::Arc<VmCowPages> sibling;
    VmPageList doomed;
    // Whether leaving the parent's list leaves a hidden node with one child,
    // which is merged into that child, the sibling. Asked under the parent's
    // lock.
    auto const merge_follows = [this] {
        if (!m_parent || !m_parent->is_hidden() || !m_sibling_hook.is_linked()) {
            return false;
        }
        m_parent->lock().assert_held();
        return m_parent->m_children.size() == 2;
    };
    while (true) {
        // Dropped with no lock held: it may be the sibling's last reference.
        sibling = {};
        bool needs_sibling = false;
        {
            LockedNode self{this};
            if (m_parent) {
                LockedNode up{m_parent.as_ptr_mut()};
                if (merge_follows()) {
                    needs_sibling = true;
                    for (auto &child: m_parent->m_children) {
                        if (&child != this) {
                            sibling = ustl::Arc<Self>::try_adopt(&child);
                        }
                    }
                }
            }
        }
        if (needs_sibling && !sibling) {
            // The sibling is being destroyed and leaves the list on its own.
            task::Thread::Current::yield();
            continue;
        }

        // The merge writes the sibling, so it is locked too. Two siblings can
        // die at once, so which is locked first cannot be "the other one":
        // the lower order, and of equal orders the lower address.
        LockedNode first;
        LockedNode second;
        if (sibling) {
            auto *lower = sibling.as_ptr_mut();
            auto *higher = this;
            if (higher->m_lock_order < lower->m_lock_order ||
                (higher->m_lock_order == lower->m_lock_order && higher < lower)) {
                ustl::swap(lower, higher);
            }
            first = LockedNode{lower};
            second = LockedNode{higher, std::max(higher->m_lock_order, lower->m_lock_order + 1)};
        } else {
            first = LockedNode{this};
        }
        LockedChain chain{*this};
        if (merge_follows() != static_cast<bool>(sibling) ||
            (sibling && sibling->m_parent.as_ptr() != m_parent.as_ptr())) {
            continue;
        }

        if (m_parent) {
            m_parent->lock().assert_held();

            // In this order, in one hold of the locks. What this node sees has
            // to be let go of while its parent chain is still what it saw; it
            // leaves the list before anyone can count it a child; and whether
            // the parent is now left with one is only known after it has left.
            release_viewed_pages_locked();

            // Not linked when the node was made and dropped before anything
            // linked it: create_child() links under the lock after make_node().
            if (m_sibling_hook.is_linked()) {
                m_parent->m_children.erase(*this);
            }

            if (sibling) {
                m_parent->merge_into_only_child_locked();
            }

            parent = std::move(m_parent);
            m_parent_offset = 0;
            m_parent_limit = 0;
        }

        // Out of the node under the lock, so that a reclaimer holding a
        // reference to it finds no page there once the lock is let go.
        doomed.take_all_from(m_pages);
        m_life_cycle = LifeCycle::Dead;
        break;
    }

    // Each page off its queue, under the queue's lock, while the node is still
    // there to be read: a reclaimer that found a page on a queue reads its
    // owner under that lock (Rc::try_adopt()).
    doomed.drain([](VmPage *const page) { free_page(page); });
    return parent;
}

auto VmCowPages::attach_view_locked(VmObjectPaged &view) -> void {
    DEBUG_ASSERT(m_life_cycle == LifeCycle::Init || m_life_cycle == LifeCycle::Alive,
                 "a view of a node that is dying or dead");
    m_life_cycle = LifeCycle::Alive;
    if (m_representative == nullptr) {
        m_representative = &view;
        return;
    }
    m_representative->lock().assert_held();
    m_representative->add_sibling_view_locked(view);
}

auto VmCowPages::detach_view_locked(VmObjectPaged &view) -> void {
    DEBUG_ASSERT(m_representative != nullptr,
                 "detaching a view from a node with no representative");
    if (m_representative != &view) {
        m_representative->lock().assert_held();
        m_representative->remove_sibling_view_locked(view);
        return;
    }
    view.lock().assert_held();
    m_representative = view.promote_next_view_locked();
}

auto VmCowPages::range_change_locked(usize const offset, usize const len, RangeOp const op)
    -> void {
    if (auto *const representative = m_representative) {
        representative->lock().assert_held();
        representative->operate_views_locked(offset, len, op);
    }
}

auto VmCowPages::range_change_locked(usize const offset, usize const len, RangeOp const op,
                                     TlbShootdownBatch &batch) -> void {
    if (auto *const representative = m_representative) {
        representative->lock().assert_held();
        representative->operate_views_locked(offset, len, op, batch);
    }
}

auto VmCowPages::has_mappings_locked() const -> bool {
    if (auto const *const representative = m_representative) {
        representative->lock().assert_held();
        return representative->has_views_mappings_locked();
    }
    return false;
}

auto VmCowPages::harvest_accessed(AccessedVisitor const visit, void *const context) -> usize {
    Guard guard{m_lock};
    if (m_representative == nullptr || m_pages.num_pages() == 0 || !m_page_source ||
        m_page_source->is_detached()) {
        return 0;
    }
    auto const span = m_pages.populated_span();
    if (!span) {
        return 0;
    }
    usize offset = static_cast<usize>(span->first) * PAGE_SIZE;
    usize end = std::min(m_size, static_cast<usize>(span->last) * PAGE_SIZE);
    if (uses_large_blocks()) {
        offset = ustl::round_down(offset, BLOCK_SIZE);
        end = std::min(m_size, ustl::round_up(end, BLOCK_SIZE));
    }
    if (offset >= end) {
        return 0;
    }
    m_representative->lock().assert_held();
    return m_representative->harvest_views_locked(offset, end - offset, visit, context);
}

auto VmCowPages::harvest_all_reclaimable_accessed(AccessedVisitor const visit, void *const context)
    -> usize {
    usize cleared = 0;
    ustl::Arc<Self> current;
    while (true) {
        ustl::Arc<Self> next;
        {
            Guard guard{SOURCE_COW_LIST_LOCK, IrqSave};
            auto at = SOURCE_COW_LIST.begin();
            if (current) {
                at = SOURCE_COW_LIST.iterator_to(*current);
                ++at;
            }
            for (; at != SOURCE_COW_LIST.end(); ++at) {
                next = ustl::Arc<Self>::try_adopt(&*at);
                if (next) {
                    break;
                }
            }
        }
        current = std::move(next);
        if (!current) {
            return cleared;
        }
        cleared += current->harvest_accessed(visit, context);
    }
}

auto VmCowPages::is_shadowed_below_locked(u64 leaf_offset, VmCowPages const *const ancestor) const
    -> bool {
    // The nodes between are held by the caller; a clone not yet reachable is not.
    auto const *node = this;
    while (node != ancestor) {
        if (!node->m_pages.is_empty() &&
            node->m_pages.lookup(PgOff(leaf_offset >> PAGE_SHIFT)) != nullptr) {
            return true;
        }
        DEBUG_ASSERT(node->m_parent && leaf_offset < node->m_parent_limit,
                     "ancestor window out of sync with parent limits");
        leaf_offset += node->m_parent_offset;
        node = node->m_parent.as_ptr();
    }
    return false;
}

auto VmCowPages::release_viewed_pages_locked() -> void {
    if (is_hidden() || !m_parent || m_parent_limit == 0) {
        return;
    }

    // Walk only pages that actually exist in each hidden ancestor's visible
    // window, rather than probing every 4 KiB offset of [0, m_parent_limit).
    //
    // Ancestors are visited top-down (furthest first, down to m_parent): when
    // this leaf is the last viewer of a page in a nearer hidden node, removing
    // that page empties its slot. Visiting higher ancestors first guarantees
    // is_shadowed_below_locked() still observes every nearer node's intact
    // pages and markers before any of them are removed.
    struct AncestorWindow {
        VmCowPages *node = nullptr;
        u64 start = 0;
        u64 len = 0;
    };

    auto const step_up = [](VmCowPages *&anc, u64 &start, u64 &len) -> bool {
        if (!anc->m_parent || start >= anc->m_parent_limit) {
            anc = nullptr;
            len = 0;
            return false;
        }
        len = std::min<u64>(len, anc->m_parent_limit - start);
        start += anc->m_parent_offset;
        anc = anc->m_parent.as_ptr_mut();
        return len != 0;
    };

    auto const release_window = [this](AncestorWindow const &window) -> void {
        if (!window.node->is_hidden() || window.node->m_pages.is_empty()) {
            return;
        }
        auto const first = PgOff(window.start >> PAGE_SHIFT);
        auto const last = PgOff((window.start + window.len) >> PAGE_SHIFT);
        window.node->m_pages.remove_in_range(
            first, last, [&](PgOff const idx, VmPageOrMarker &slot) {
                if (!slot.is_page()) {
                    return;
                }
                auto const leaf_offset = (static_cast<u64>(idx) << PAGE_SHIFT) - window.start;
                if (is_shadowed_below_locked(leaf_offset, window.node)) {
                    return;
                }
                auto *const page = slot.page();
                auto &vmm = page->as<page::VmmBody>();
                if (vmm.share_count > 0) {
                    vmm.drop_share();
                    return;
                }
                auto *const taken = slot.release_page();
                DEBUG_ASSERT(taken == page,
                             "the page left a slot other than the one it was found in");
                free_page(taken);
            });
    };

    constexpr usize MAX_STACK_DEPTH = 32;
    std::array<AncestorWindow, MAX_STACK_DEPTH> windows{};
    usize depth = 0;
    auto *anc = m_parent.as_ptr_mut();
    u64 start = m_parent_offset;
    u64 len = m_parent_limit;
    while (anc != nullptr && len != 0) {
        if (depth < MAX_STACK_DEPTH) {
            windows[depth] = AncestorWindow{.node = anc, .start = start, .len = len};
        }
        ++depth;
        step_up(anc, start, len);
    }

    if (depth <= MAX_STACK_DEPTH) {
        for (usize i = depth; i > 0; --i) {
            release_window(windows[i - 1]);
        }
        return;
    }

    // Deep-chain fallback: process slices of MAX_STACK_DEPTH from the top down
    // with zero heap allocation and fixed stack usage.
    usize remaining = depth;
    while (remaining > 0) {
        auto const batch = std::min(remaining, MAX_STACK_DEPTH);
        auto const skip = remaining - batch;
        auto *cur = m_parent.as_ptr_mut();
        u64 cur_start = m_parent_offset;
        u64 cur_len = m_parent_limit;
        for (usize s = 0; s < skip; ++s) {
            step_up(cur, cur_start, cur_len);
        }
        for (usize b = 0; b < batch; ++b) {
            windows[b] = AncestorWindow{.node = cur, .start = cur_start, .len = cur_len};
            step_up(cur, cur_start, cur_len);
        }
        for (usize b = batch; b > 0; --b) {
            release_window(windows[b - 1]);
        }
        remaining -= batch;
    }
}

auto VmCowPages::stop_viewing_locked(FoundContent const &found) -> void {
    DEBUG_ASSERT(found.page && found.owner->is_hidden(), "only a hidden node's page has viewers");
    auto *const page = found.page;
    auto &vmm = page->as<page::VmmBody>();
    if (vmm.share_count > 0) {
        vmm.drop_share();
        return;
    }

    // The last viewer. Nobody else can see the page, and it is in a hidden
    // node that nobody writes, so it is freed here rather than left until the
    // hidden node goes.
    [[maybe_unused]]
    auto *const taken = found.owner->m_pages.remove_page(PgOff(found.offset >> PAGE_SHIFT));
    DEBUG_ASSERT(taken == page, "the page left a slot other than the one it was found in");
    free_page(page);
}

auto VmCowPages::merge_into_only_child_locked() -> void {
    DEBUG_ASSERT(is_hidden() && 1 == m_children.size());
    // A reference to the survivor is never taken: it may be a node whose last
    // reference has gone and whose destructor is waiting for the lock held here,
    // and its fields are all this needs.
    VmCowPages &survivor = m_children.front().value();

    // Where the survivor sees this node: [survivor_at, survivor_at + survivor_limit).
    u64 const survivor_at = survivor.m_parent_offset;
    u64 const survivor_limit = survivor.m_parent_limit;

    bool aborted = false;
    bool clearing_interval = false;
    auto const survivor_first_pg = PgOff(survivor_at >> PAGE_SHIFT);
    auto const survivor_last_pg = PgOff((survivor_at + survivor_limit) >> PAGE_SHIFT);
    m_pages.remove_all([&](PgOff const index, VmPageOrMarker &slot) -> VmPageList::VisitAction {
        if (slot.is_zero_interval_end()) {
            DEBUG_ASSERT(clearing_interval, "unmatched ZeroIntervalEnd during child merge");
            slot.clear_zero();
            clearing_interval = false;
            return VmPageList::VisitAction::Continue;
        }
        if (slot.is_zero_interval_start()) {
            auto const interval_end = m_pages.zero_interval_end_of(index);
            auto const vis_first = std::max(index, survivor_first_pg);
            auto const vis_last = std::min(interval_end + 1, survivor_last_pg);
            PgOff cursor = vis_first;
            while (cursor < vis_last) {
                auto const there = static_cast<PgOff>(cursor - survivor_first_pg);
                if (survivor.m_pages.lookup(there) != nullptr) {
                    cursor += 1;
                    continue;
                }
                auto const run_start = cursor;
                cursor += 1;
                while (cursor < vis_last && survivor.m_pages.lookup(static_cast<PgOff>(
                                                cursor - survivor_first_pg)) == nullptr) {
                    cursor += 1;
                }
                auto const dst_first = static_cast<PgOff>(run_start - survivor_first_pg);
                auto const dst_last = static_cast<PgOff>(cursor - survivor_first_pg);
                if (Status::Ok != survivor.m_pages.insert_zero_range(dst_first, dst_last)) {
                    aborted = true;
                    return VmPageList::VisitAction::Stop;
                }
            }
            slot.clear_zero();
            clearing_interval = true;
            return VmPageList::VisitAction::Continue;
        }

        u64 const here = static_cast<u64>(index) << PAGE_SHIFT;

        // Not in the survivor's window, or in it but under a page or a zero
        // marker of the survivor's own: nobody sees this slot, and it goes.
        bool visible = here >= survivor_at && here - survivor_at < survivor_limit;
        PgOff const there = static_cast<PgOff>((here - survivor_at) >> PAGE_SHIFT);
        if (visible && survivor.m_pages.lookup(there) != nullptr) {
            visible = false;
        }

        // A zero marker the survivor sees moves into it: once this node is gone
        // the survivor hangs under this node's parent, and the marker is what
        // keeps the parent's page there hidden from it. Into the survivor first,
        // as a page goes, so that running out of memory stops the merge with
        // the marker still here, still hiding the page.
        if (slot.is_zero_marker()) {
            if (visible && Status::Ok != survivor.m_pages.insert_zero_marker(there)) {
                aborted = true;
                return VmPageList::VisitAction::Stop;
            }
            slot.clear_zero_marker();
            return VmPageList::VisitAction::Continue;
        }

        auto *const page = slot.page();
        if (!visible) {
            auto *const taken = slot.release_page();
            free_page(taken);
            return VmPageList::VisitAction::Continue;
        }

        // Only the survivor sees this page now, so it has no count to keep,
        // unless the survivor is itself a hidden node that leaves below it see.
        DEBUG_ASSERT(survivor.is_hidden() || 0 == page->as<page::VmmBody>().share_count,
                     "a page with another viewer in a hidden node with one child");

        // Into the survivor first and out of this node after, so that a failed
        // insertion leaves the page where it was. It is the one thing here that
        // can fail, and stopping leaves a consistent tree: see the declaration.
        if (Status::Ok != survivor.m_pages.insert_page(there, page)) {
            aborted = true;
            return VmPageList::VisitAction::Stop;
        }
        auto *const taken = slot.release_page();
        DEBUG_ASSERT(taken == page);
        set_page_owner(taken, &survivor, there);
        return VmPageList::VisitAction::Continue;
    });
    if (aborted) {
        return;
    }

    // What the survivor sees of this node's parent: its window in this node,
    // cut at the end of this node's own window in the parent. The limit is
    // computed from the survivor's offset as it was, before it is composed.
    u64 window = 0;
    if (survivor_at < m_parent_limit) {
        window = std::min<u64>(survivor_limit, m_parent_limit - survivor_at);
    }

    // The survivor takes this node's place on the parent's list, and off this one.
    m_children.erase(survivor);
    if (m_parent) {
        m_parent->lock().assert_held();
        m_parent->m_children.erase(*this);
        m_parent->m_children.push_back(survivor);
    }

    survivor.m_parent_offset = survivor_at + m_parent_offset;
    survivor.m_parent_limit = window;
    // Moves this node's parent to the survivor and drops the survivor's
    // reference to this node. That is not the last one: the caller holds
    // another and drops it after releasing the tree lock.
    survivor.m_parent = std::move(m_parent);
    m_parent_offset = 0;
    m_parent_limit = 0;
}

auto VmCowPages::make_node(Gaf const alloc_flags, usize const size, ustl::Arc<VmCowPages> parent,
                           u64 const parent_offset, u64 const parent_limit, Flags const flags,
                           u64 const lock_order, ustl::Arc<VmCowPages> *const out) -> Status {
    auto cow_pages = VM_COW_PAGES_CACHE.get(ALLOC_KERNEL, alloc_flags, size, std::move(parent),
                                            parent_offset, parent_limit, flags, lock_order);
    if (!cow_pages) {
        return Status::OutOfMem;
    }
    *out = ustl::Arc<Self>::adopt(cow_pages);

    return Status::Ok;
}

auto VmCowPages::create(Gaf alloc_flags, usize size, ustl::Arc<VmCowPages> *out) -> Status {
    return create(alloc_flags, size, Flags::None, out);
}

auto VmCowPages::create(Gaf const alloc_flags, usize const size, Flags const flags,
                        ustl::Arc<VmCowPages> *const out) -> Status {
    DEBUG_ASSERT(!(flags & (Flags::Hidden | Flags::BackedByPageSource)),
                 "a plain root node is neither hidden nor source-backed");

    return make_node(alloc_flags, size, ustl::Arc<VmCowPages>{}, 0, 0, flags, LOCK_ORDER_FIRST_ANON,
                     out);
}

auto VmCowPages::with_source(ustl::Arc<PageSource> src, Gaf const alloc_flags, usize const size,
                             ustl::Arc<VmCowPages> *const out) -> Status {
    DEBUG_ASSERT(src);

    ustl::Arc<VmCowPages> node;
    if (auto const status = make_node(alloc_flags, size, ustl::Arc<VmCowPages>{}, 0, 0,
                                      Flags::BackedByPageSource, LOCK_ORDER_ROOT, &node);
        Status::Ok != status) {
        return status;
    }
    // Before anyone else can see the node, so no lock on the node: nothing can
    // look a page up in it yet. Link onto SOURCE_COW_LIST while |node| holds a
    // live reference so ~VmCowPages() is guaranteed to unlink it.
    node->m_page_source = std::move(src);
    {
        Guard guard{SOURCE_COW_LIST_LOCK, IrqSave};
        SOURCE_COW_LIST.push_back(*node);
    }
    *out = std::move(node);

    return Status::Ok;
}

auto VmCowPages::create_child(ustl::Arc<VmCowPages> parent, u64 const parent_offset,
                              u64 const parent_limit, usize const size, Flags const flags,
                              ustl::Arc<VmCowPages> *out) -> Status {
    DEBUG_ASSERT(parent);

    if (!ustl::is_aligned(parent_offset, PAGE_SIZE) || !ustl::is_aligned(parent_limit, PAGE_SIZE) ||
        !ustl::is_aligned(size, PAGE_SIZE)) {
        return Status::InvArgs;
    }

    // Clamped, so that what a child claims to see of its parent is never more
    // than the child can hold nor more than the parent has from |parent_offset|
    // on. Read without the lock: a parent has a child only if it is not
    // resizable (create_clone() refuses one that is), and the size of any other
    // is fixed when it is made.
    u64 limit = std::min<u64>(parent_limit, size);
    if (parent_offset >= parent->m_size) {
        limit = 0;
    } else {
        limit = std::min<u64>(limit, parent->m_size - parent_offset);
    }

    // Copied out before |parent| is handed on: the node that takes it does not
    // exist yet, and what it borrows is the parent's.
    auto const alloc_flags = parent->m_alloc_flags;
    auto const order = order_below(parent->m_lock_order);
    auto const child_flags = flags | (parent->m_flags & Flags::BackedByPageSource);

    // Held before it is linked, so that whatever happens between the two steps
    // the node has an owner, and the destructor that would take it off the list
    // is the one that runs.
    ustl::Arc<VmCowPages> node;
    if (auto const status = make_node(alloc_flags, size, std::move(parent), parent_offset, limit,
                                      child_flags, order, &node);
        Status::Ok != status) {
        return status;
    }

    // Onto the parent's list under both locks.
    // Nothing can fail from here, and the list needs no allocation: the hook is
    // in the node.
    {
        LockedNode child{node.as_ptr_mut()};
        LockedNode up{node->m_parent.as_ptr_mut()};
        node->m_parent->lock().assert_held();
        DEBUG_ASSERT(node->m_parent->m_life_cycle == LifeCycle::Init ||
                         node->m_parent->m_life_cycle == LifeCycle::Alive,
                     "a child of a node that is dying or dead");
        node->m_parent->m_children.push_back(*node);
    }
    *out = std::move(node);

    return Status::Ok;
}

/// Where the clone hangs is decided first, and everything that can fail --
/// the two allocations -- is done before anything is changed, so a failure
/// leaves the tree as it was and the tail of the function, which links and
/// counts, cannot fail at all.
///
/// The analysis is off for the body: it names a lock by the object it is a
/// member of, and this touches the lists of several nodes, every one of them
/// in this tree and so under the one mutex that is required on entry (asserted
/// below in the debug build).
TA_NO_THREAD_SAFETY_ANALYSIS
auto VmCowPages::create_clone_locked(u64 const offset, usize const size, u64 const end,
                                     ustl::Arc<VmCowPages> *const out) -> Status {
    m_lock.assert_held();

    if (is_hidden() || !!(m_flags & Flags::Pinned)) {
        return Status::BadState;
    }
    if (!ustl::is_aligned(offset, PAGE_SIZE) || !ustl::is_aligned(size, PAGE_SIZE)) {
        return Status::InvArgs;
    }
    // A clone makes this node's pages shared (or visible to a COW child), and
    // a pinned page must stay in the frame a device writes.
    if (m_nr_pinned_pages != 0) {
        return Status::BadState;
    }

    // How much of the window is this node's own content: past this node's end
    // there is nothing to see, and the clone reads zero there.
    u64 const window_end = std::min<u64>(end, m_size);
    u64 visible = 0;
    if (offset < window_end) {
        visible = std::min<u64>(size, window_end - offset);
    }

    // Unidirectional COW child directly under a PageSource root: the root's
    // pages stay in place so supply_pages() and PageSource stay attached to
    // the root. Read misses on the child walk up and issue PageRequests against
    // this root's source; writes privatize anonymous frames in the child
    // without touching the root.
    if (m_page_source) {
        ustl::Arc<VmCowPages> clone;
        if (auto const status =
                make_node(m_alloc_flags, size, ustl::Arc<VmCowPages>::adopt(this), offset, visible,
                          Flags::BackedByPageSource, order_below(m_lock_order), &clone);
            Status::Ok != status) {
            return status;
        }
        m_children.push_back(*clone);
        *out = std::move(clone);
        return Status::Ok;
    }

    auto const inherited = m_flags & Flags::BackedByPageSource;

    // The shares of every page the clone will see change, and a page is shadowed
    // by nodes in between, so the whole chain is held from here on.
    LockedChain chain{*this};

    // Look for a node the clone can hang under without a new hidden node above
    // this one. Going up is worth it only while the node holds nothing of its
    // own in the window -- no page, and no zero marker, which hides the page
    // above it -- and its parent is hidden: then everything this node
    // shows in the window is in the hidden parent, and the clone can see it
    // there directly. This is what keeps a program started many times from
    // growing a chain: after the first clone this node holds nothing, and every
    // later clone finds the same hidden node.
    //
    // |at| is the window's start in the coordinates of |chosen|; each step up
    // compares it with that node's limit before it adds that node's offset, as
    // find_content() does.
    VmCowPages *chosen = this;
    u64 at = offset;
    while (chosen->m_parent && chosen->m_parent->is_hidden() &&
           !chosen->m_pages.has_content_in(PgOff(at >> PAGE_SHIFT),
                                           PgOff((at + visible) >> PAGE_SHIFT))) {
        if (at >= chosen->m_parent_limit) {
            visible = 0;
        } else {
            visible = std::min<u64>(visible, chosen->m_parent_limit - at);
        }
        at += chosen->m_parent_offset;
        chosen = chosen->m_parent.as_ptr_mut();
    }

    ustl::Arc<VmCowPages> clone;
    if (chosen->is_hidden()) {
        // Hangs under a hidden node that is already there. The window is
        // translated into that node's coordinates by the walk above.
        if (auto const status =
                make_node(m_alloc_flags, size, ustl::Arc<VmCowPages>::adopt(chosen), at, visible,
                          inherited, order_below(chosen->m_lock_order), &clone);
            Status::Ok != status) {
            return status;
        }
        chosen->m_children.push_back(*clone);
    } else {
        // A new hidden node between this one and its parent. It stands in this
        // node's place, so it is this node's size and has this node's parent
        // and window of it; this node then hangs under it, with everything it
        // held, and so does the clone.
        //
        // Both raw slots are allocated before constructing either node so an
        // allocation failure can return raw storage without running
        // ~VmCowPages(), which takes node locks of the chain held here.
        auto *const raw_hidden = VM_COW_PAGES_CACHE.allocate(ALLOC_KERNEL);
        if (!raw_hidden) {
            return Status::OutOfMem;
        }
        auto *const raw_clone = VM_COW_PAGES_CACHE.allocate(ALLOC_KERNEL);
        if (!raw_clone) {
            VM_COW_PAGES_CACHE.deallocate(raw_hidden);
            return Status::OutOfMem;
        }

        // First, Write comes off every mapping of the pages that are about to be
        // shared, of every object over this node: a writable entry left over a
        // page that another node is about to see would write to all of them.
        // Under the lock, so no fault can map a page writable in between.
        range_change_locked(0, m_size, RangeOp::RemoveWrite);

        auto *const old_parent = m_parent.as_ptr_mut();
        auto const hidden_order =
            old_parent ? old_parent->m_lock_order - LOCK_ORDER_DELTA : LOCK_ORDER_ROOT;
        auto hidden_node = ustl::Arc<VmCowPages>::adopt(
            new (raw_hidden) VmCowPages(m_alloc_flags, m_size, std::move(m_parent), m_parent_offset,
                                        m_parent_limit, Flags::Hidden | inherited, hidden_order));
        clone = ustl::Arc<VmCowPages>::adopt(new (raw_clone) VmCowPages(
            m_alloc_flags, size, hidden_node, at, visible, inherited, order_below(hidden_order)));

        // Held while it takes this node's pages: a reclaimer can reach it
        // through a page's owner. Above every order held here.
        LockedNode fresh{hidden_node.as_ptr_mut(), ~u64{0} - 1};

        hidden_node->m_pages.take_all_from(m_pages);
        hidden_node->own_all_pages_locked();
        if (old_parent) {
            // Not an in-place replacement: the list is in no particular order.
            old_parent->m_children.erase(*this);
            old_parent->m_children.push_back(*hidden_node);
        }
        hidden_node->m_children.push_back(*this);
        hidden_node->m_children.push_back(*clone);
        m_parent = std::move(hidden_node);
        m_parent_offset = 0;
        m_parent_limit = m_size;
    }

    // The clone is one more node that sees every page it can reach through
    // hidden ancestors, so each of those pages has one more viewer. Walk only
    // pages that actually exist in each hidden ancestor's visible window,
    // skipping any page shadowed by a nearer node's page or zero marker.
    auto *anc = clone->m_parent.as_ptr_mut();
    u64 anc_start = clone->m_parent_offset;
    u64 anc_len = clone->m_parent_limit;
    while (anc != nullptr && anc_len != 0) {
        if (anc->is_hidden() && !anc->m_pages.is_empty()) {
            auto const first = PgOff(anc_start >> PAGE_SHIFT);
            auto const last = PgOff((anc_start + anc_len) >> PAGE_SHIFT);
            anc->m_pages.for_each_in_range(
                first, last, [&](PgOff const idx, VmPageOrMarker const &slot) {
                    if (!slot.is_page()) {
                        return;
                    }
                    auto const leaf_offset = (static_cast<u64>(idx) << PAGE_SHIFT) - anc_start;
                    if (clone->is_shadowed_below_locked(leaf_offset, anc)) {
                        return;
                    }
                    slot.page()->as<page::VmmBody>().add_share();
                });
        }
        if (!anc->m_parent || anc_start >= anc->m_parent_limit) {
            break;
        }
        anc_len = std::min<u64>(anc_len, anc->m_parent_limit - anc_start);
        anc_start += anc->m_parent_offset;
        anc = anc->m_parent.as_ptr_mut();
    }

    *out = std::move(clone);

    return Status::Ok;
}

auto VmCowPages::lookup_cursor_locked(usize const offset, usize const size) -> Cursor {
    return Cursor(this, offset, size);
}

auto VmCowPages::find_block_locked(u64 const offset) -> ustl::Option<FoundBlock> {
    constexpr usize BLOCK = BLOCK_SIZE;
    constexpr usize NR_PAGES = BLOCK / PAGE_SIZE;

    if (!ustl::is_aligned(offset, BLOCK) || BLOCK > m_size || offset > m_size - BLOCK) {
        return ustl::NONE;
    }
    LockedPath path{*this};
    auto const first = path.find(offset);
    if (first.page == nullptr) {
        return ustl::NONE;
    }
    auto const base = frame_to_phys(first.page);
    if (!ustl::is_aligned(base, BLOCK)) {
        return ustl::NONE;
    }
    // The page at |index| is the block's own: held where the first one is, and
    // the frame right after the one before it.
    auto const in_line = [&](usize const index) {
        auto const found = path.find(offset + index * PAGE_SIZE);
        return found.page != nullptr && found.owner == first.owner &&
               frame_to_phys(found.page) == base + index * PAGE_SIZE;
    };
    if (!in_line(NR_PAGES - 1)) {
        return ustl::NONE;
    }
    for (usize i = 1; i < NR_PAGES - 1; ++i) {
        if (!in_line(i)) {
            return ustl::NONE;
        }
    }
    return ustl::some(FoundBlock{
        .base = base,
        .writable = first.owner == this && !is_hidden(),
    });
}

auto VmCowPages::alloc_pages(usize order, VmPage **page, AnonymousPageRequest *request,
                             ZeroFill const zero_fill) -> Status {
    // Every byte of a VMO that nobody has supplied reads as zero by definition,
    // and the buddy allocator hands back whatever the previous owner left in
    // the frame. ZeroFill::Zero forces Gaf::Zero here so callers do not have to
    // remember it; ZeroFill::Skip omits Gaf::Zero for callers that immediately
    // overwrite the entire frame (such as cow_page() copying an ancestor page).
    auto alloc_flags = m_alloc_flags;
    if (zero_fill == ZeroFill::Zero) {
        alloc_flags |= Gaf::Zero;
    } else {
        alloc_flags &= ~Gaf::Zero;
    }

    // The frame a wait got. If the earlier wait requested an unzeroed frame for
    // a copy-on-write fork, and the slot changed to a zero-fill path before the
    // retry, zero it here so stale data is never exposed.
    PmFrame *frame = nullptr;
    if (request && request->has_frame()) {
        DEBUG_ASSERT(order == 0, "a wait gets one frame, and a block never waits");
        auto const was_zeroed = request->frame_was_zeroed();
        frame = request->take_frame();
        if (zero_fill == ZeroFill::Zero && !was_zeroed) {
            std::memset(PhysMap::phys_to_virt<u8>(frame_to_phys(frame)), 0, PAGE_SIZE);
        }
    } else {
        auto result = alloc_frames(alloc_flags, order);
        if (!result) {
            auto const status = result.unwrap_err();
            if (Status::ShouldWait != status) {
                return status;
            }
            // Nobody to wait: refused, as a waiter would be.
            if (!request) {
                return Status::OutOfMem;
            }
            request->make_active(alloc_flags);
            return Status::ShouldWait;
        }
        frame = *result;
    }

    // Fresh from the buddy allocator: declare the role, do not query it.
    frame->become<page::VmmBody>();
    *page = frame;
    return Status::Ok;
}

auto VmCowPages::fill_block_locked(u64 const offset) -> VmPage * {
    constexpr usize BLOCK = BLOCK_SIZE;
    constexpr usize ORDER = 9;
    constexpr usize NR_PAGES = BLOCK / PAGE_SIZE;
    static_assert((usize{1} << ORDER) == NR_PAGES);

    if (!(m_flags & Flags::LargeBlocks) || m_parent || m_page_source) {
        return nullptr;
    }
    auto const start = ustl::round_down(offset, BLOCK);
    if (BLOCK > m_size || start > m_size - BLOCK) {
        return nullptr;
    }
    auto const first = PgOff(start >> PAGE_SHIFT);
    if (m_pages.has_content_in(first, first + NR_PAGES)) {
        return nullptr;
    }

    // Through the gate like any page of this node, but never waiting for it:
    // turned away, the hole gets one page instead, and that page waits.
    auto allocated = alloc_frames(m_alloc_flags | Gaf::Zero, ORDER);
    if (!allocated) {
        return nullptr;
    }
    auto *const block = *allocated;
    // 512 frames of order 0 from here on, as if each had been allocated alone.
    // The descriptors of one block are contiguous: a block never crosses the
    // memmap's sections (FrameBuddy).
    split_block(block);
    for (usize i = 0; i < NR_PAGES; ++i) {
        block[i].become<page::VmmBody>();
    }

    // Into the page list one by one. A failure gives back every page this put
    // in and every frame of the block, each alone, as they now are.
    for (usize i = 0; i < NR_PAGES; ++i) {
        if (Status::Ok != m_pages.insert_page(first + i, &block[i])) {
            m_pages.remove_in_range(first, first + i, [](PgOff, VmPageOrMarker &slot) {
                auto _ = slot.release_page();
            });
            for (usize j = 0; j < NR_PAGES; ++j) {
                free_frames(&block[j]);
            }
            return nullptr;
        }
    }
    // Filed once all are in: a failure above gives back pages no queue has.
    for (usize i = 0; i < NR_PAGES; ++i) {
        file_page_locked(&block[i], first + i, Fill::ZeroFork);
    }
    return &block[(offset - start) >> PAGE_SHIFT];
}

auto VmCowPages::insert_new_page_locked(usize const index, VmPage *const page, Fill const fill)
    -> Status {
    DEBUG_ASSERT(index < m_size / PAGE_SIZE, "page {} is past the node's end", index);
    page->become<page::VmmBody>();
    if (auto const status = m_pages.insert_page(index, page); Status::Ok != status) {
        return status;
    }
    file_page_locked(page, index, fill);
    return Status::Ok;
}

auto VmCowPages::add_new_page_locked(usize const index, VmPage *const page) -> Status {
    return insert_new_page_locked(index, page, Fill::Anonymous);
}

/// A marker over an empty slot hides what the node saw there through its
/// ancestors. When that is a page of a hidden node, the node is one of the
/// page's viewers, and stops being one: the share count every other path that
/// hides a page keeps (cow_page(), release_viewed_pages_locked()). It is
/// looked up before the marker goes in, since afterwards the node sees the
/// marker, and given up only once the marker is in, since a marker that could
/// not be put changes nothing.
auto VmCowPages::add_zero_marker_locked(usize const index) -> Status {
    DEBUG_ASSERT(index < m_size / PAGE_SIZE, "page {} is past the node's end", index);
    DEBUG_ASSERT(!is_hidden(), "a hidden node is never written");

    bool const was_empty = m_pages.lookup(PgOff(index)) == nullptr;

    auto const status = m_pages.insert_zero_marker(index);
    if (Status::Ok == status && was_empty) {
        // Above this node's slot, which holds the marker now.
        auto const hidden = find_above(u64{index} * PAGE_SIZE);
        if (hidden.page && hidden.owner->is_hidden()) {
            stop_viewing_locked(hidden);
        }
    }
    return status;
}

/// The source is told run by run, not once for the whole range: a page whose
/// slot was already full was not supplied now, and counting it would complete
/// a request for it that is waiting on a different supply. That can happen
/// only to a page that was supplied twice, which leaves nobody waiting on it.
auto VmCowPages::supply_pages_locked(u64 const offset, u64 const len, VmPageSpliceList *const pages)
    -> Status {
    DEBUG_ASSERT(ustl::is_aligned(offset, PAGE_SIZE) && ustl::is_aligned(len, PAGE_SIZE));
    DEBUG_ASSERT(offset <= m_size && len <= m_size - offset, "the range is past the node's end");
    DEBUG_ASSERT(pages->is_finalized() && pages->position() == 0 &&
                     pages->num_pages() == len / PAGE_SIZE,
                 "the list is not a finalized run of the range's length");

    if (!m_page_source) {
        return Status::NotSupported;
    }
    if (m_page_source->is_detached()) {
        return Status::BadState;
    }

    u64 run_start = offset;
    u64 run_len = 0;
    auto const end_run = [&] {
        if (run_len != 0) {
            m_page_source->on_pages_supplied(run_start, run_len);
        }
        run_len = 0;
    };
    auto const extend_run = [&](u64 const start_byte, u64 const bytes) {
        if (0 == run_len) {
            run_start = start_byte;
        }
        run_len += bytes;
    };

    auto const first_pg = PgOff(offset >> PAGE_SHIFT);
    auto const consume_status = pages->consume(
        [&](usize const rel, VmPageOrMarker slot) -> Status {
            m_lock.assert_held();
            auto const at = offset + u64{rel} * PAGE_SIZE;
            auto const index = at >> PAGE_SHIFT;
            auto status = Status::Ok;
            if (slot.is_page()) {
                auto *const page = slot.release_page();
                status = insert_new_page_locked(index, page, Fill::Reclaimable);
                // Consumed, so the page is this call's to give back when it does
                // not go in: the slot was full, or the map could not grow.
                if (Status::Ok != status) {
                    free_frames(page);
                }
            } else {
                if (slot.is_zero_marker()) {
                    slot.clear_zero_marker();
                }
                status = add_zero_marker_locked(index);
            }

            if (Status::Ok == status) {
                extend_run(at, PAGE_SIZE);
                return Status::Ok;
            }
            end_run();
            if (Status::AlreadyExists == status) {
                return Status::Ok;
            }
            return status;
        },
        [&](usize const gap_start, usize const gap_end) -> Status {
            m_lock.assert_held();
            auto const gap_first = static_cast<PgOff>(first_pg + gap_start);
            auto const gap_last = static_cast<PgOff>(first_pg + gap_end);

            // Fast path: whole zero gap is empty and has no hidden parent, so
            // record it in O(log N) as a single sparse zero interval.
            if (!m_parent && !m_pages.has_content_in(gap_first, gap_last)) {
                auto const status = m_pages.insert_zero_range(gap_first, gap_last);
                if (Status::Ok != status) {
                    end_run();
                    return status;
                }
                extend_run(static_cast<u64>(gap_first) << PAGE_SHIFT,
                           u64{gap_end - gap_start} * PAGE_SIZE);
                return Status::Ok;
            }

            // Partial overlap or parent-backed node: fill empty sub-runs while
            // splitting notifications around already-supplied slots.
            PgOff pg = gap_first;
            while (pg < gap_last) {
                if (m_pages.lookup(pg) != nullptr) {
                    end_run();
                    pg += 1;
                    continue;
                }
                if (m_parent) {
                    auto const status = add_zero_marker_locked(pg);
                    if (Status::Ok == status) {
                        extend_run(static_cast<u64>(pg) << PAGE_SHIFT, PAGE_SIZE);
                        pg += 1;
                        continue;
                    }
                    end_run();
                    if (Status::AlreadyExists == status) {
                        pg += 1;
                        continue;
                    }
                    return status;
                }
                auto const sub_start = pg;
                pg += 1;
                while (pg < gap_last && m_pages.lookup(pg) == nullptr) {
                    pg += 1;
                }
                auto const status = m_pages.insert_zero_range(sub_start, pg);
                if (Status::Ok != status) {
                    end_run();
                    return status;
                }
                extend_run(static_cast<u64>(sub_start) << PAGE_SHIFT,
                           static_cast<u64>(pg - sub_start) * PAGE_SIZE);
            }
            return Status::Ok;
        });

    end_run();
    return consume_status;
}

auto VmCowPages::detach_source_locked() -> void {
    // Under this node's lock, which a supply holds from its check that the
    // source is attached to its last page: a supply in flight finishes before
    // the detach, or finds it.
    if (!m_page_source) {
        return;
    }
    m_page_source->detach();

    // A detached source can never supply a page again, so move every page on
    // the reclaimable ring to anonymous before releasing the lock: evicting
    // one afterwards would leave a hole that every later read fails on.
    m_pages.for_each([this](PgOff const index, VmPageOrMarker const &slot) {
        if (auto *const page = slot.page()) {
            auto &queues = queues_of(page);
            if (PageQueues::PageKind::Reclaimable == queues.kind_of(*page)) {
                queues.set_anonymous(page, this, index);
            }
        }
    });
}

auto VmCowPages::page_source_owner_id() const -> ustl::Option<u64> {
    if (!m_page_source) {
        return ustl::NONE;
    }
    return m_page_source->owner_id();
}

auto VmCowPages::take_pages_locked(usize const offset, usize const len,
                                   VmPageSpliceList *const pages) -> Status {
    DEBUG_ASSERT(ustl::is_aligned(offset, PAGE_SIZE) && ustl::is_aligned(len, PAGE_SIZE));
    DEBUG_ASSERT(offset <= m_size && len <= m_size - offset, "the range is past the node's end");
    DEBUG_ASSERT(pages->is_initialized() && pages->is_empty() &&
                     pages->num_pages() == len / PAGE_SIZE,
                 "the list is not an empty initialized run of the range's length");
    DEBUG_ASSERT(!is_hidden(), "a hidden node is no object's to take from");

    if (!!(m_flags & Flags::Pinned)) {
        return Status::BadState;
    }
    if (has_root_page_source()) {
        return Status::NotSupported;
    }

    auto const first = PgOff(offset >> PAGE_SHIFT);
    auto const last = PgOff((offset + len) >> PAGE_SHIFT);

    // A pinned page cannot be taken out: a device holds its address.
    if (has_pinned_page_locked(first, last)) {
        return Status::BadState;
    }

    // The entries go first: a frame that leaves this node must not stay
    // reachable through a mapping of it. Harmless if a step below fails: the
    // pages fault back in. No fault can map one again until this returns,
    // since every fault takes this lock to find a page.
    range_change_locked(offset, len, RangeOp::Unmap);

    // A page this node sees through an ancestor is made its own, the way a
    // write makes it. Only then is it the node's to hand over: the ancestor's
    // page is still what the other nodes below it see.
    if (m_parent) {
        for (u64 at = offset; at < offset + len; at += PAGE_SIZE) {
            auto found = find_content(at);
            if (!found.page || found.owner == this) {
                continue;
            }
            // No request: this holds the node's lock throughout and cannot wait.
            // The upfront range_change_locked(offset, len, RangeOp::Unmap) above
            // already unmapped every mapping under this same held lock.
            if (auto owned = cow_page(at, std::move(found), nullptr, CowUnmap::AlreadyUnmapped);
                !owned) {
                return owned.unwrap_err();
            }
        }
    }

    return pages->take_from(m_pages, first, [&](PgOff const index, VmPageOrMarker &src) {
        m_lock.assert_held();
        // Whether the slot, once empty, would show a page further up: then
        // it keeps a zero marker to go on hiding it.
        auto const hides = shows_ancestor_page_locked(u64(index) << PAGE_SHIFT);
        if (src.is_zero_marker()) {
            if (!hides) {
                src.clear_zero_marker();
            }
            return VmPageOrMarker::zero_marker();
        }
        auto *const page = src.release_page();
        if (hides) {
            src = VmPageOrMarker::zero_marker();
        }
        unfile_page(page);
        return VmPageOrMarker::page(page);
    });
}

auto VmCowPages::has_pinned_page_locked(PgOff const first, PgOff const last) const -> bool {
    // Looked at only when there is a pin, so a node with none pays nothing.
    if (m_nr_pinned_pages == 0) {
        return false;
    }
    bool has_pinned = false;
    m_pages.for_each_in_range(first, last, [&](PgOff, VmPageOrMarker const &slot) {
        if (slot.is_page() && slot.page()->pin_count() != 0) {
            has_pinned = true;
            return VmPageList::VisitAction::Stop;
        }
        return VmPageList::VisitAction::Continue;
    });
    return has_pinned;
}

auto VmCowPages::decommit_locked(usize const offset, usize const len) -> Status {
    DEBUG_ASSERT(ustl::is_aligned(offset, PAGE_SIZE) && ustl::is_aligned(len, PAGE_SIZE));
    DEBUG_ASSERT(offset <= m_size && len <= m_size - offset, "the range is past the node's end");
    DEBUG_ASSERT(!is_hidden(), "a hidden node is no object's to decommit");

    if (m_parent || m_page_source) {
        return Status::NotSupported;
    }
    if (!!(m_flags & Flags::Pinned)) {
        return Status::BadState;
    }

    auto const first = PgOff(offset >> PAGE_SHIFT);
    auto const last = PgOff((offset + len) >> PAGE_SHIFT);
    if (has_pinned_page_locked(first, last)) {
        return Status::BadState;
    }

    // The entries go first, and the TLBs with them: a frame that is about to
    // be freed must not stay reachable through a mapping. No fault can map a
    // page again until this returns, since every fault takes this lock.
    range_change_locked(offset, len, RangeOp::Unmap);
    free_pages_locked(first, last);
    return Status::Ok;
}

auto VmCowPages::zero_slot_locked(PgOff const index, bool const unmap) -> Status {
    auto const offset = usize(index) << PAGE_SHIFT;
    auto *const slot = m_pages.lookup(index);
    if (slot && slot->is_zero()) {
        return Status::Ok;
    }
    auto const shown = m_parent && shows_ancestor_page_locked(offset);
    if (!slot) {
        if (!shown) {
            return Status::Ok;
        }
        if (unmap) {
            range_change_locked(offset, PAGE_SIZE, RangeOp::Unmap);
        }
        return add_zero_marker_locked(index);
    }

    auto *const page = slot->page();
    if (!!(m_flags & Flags::Pinned) || page->pin_count() != 0) {
        std::memset(PhysMap::phys_to_virt<u8>(frame_to_phys(page)), 0, PAGE_SIZE);
        return Status::Ok;
    }
    if (unmap) {
        range_change_locked(offset, PAGE_SIZE, RangeOp::Unmap);
    }
    // The marker takes the page's place, so it asks the list for nothing.
    auto *const taken =
        shown ? m_pages.replace_page_with_zero_marker(index) : m_pages.remove_page(index);
    DEBUG_ASSERT(taken == page, "the page at {} left the list under the lock", index);
    free_page(page);
    return Status::Ok;
}

auto VmCowPages::zero_pages_locked(usize const offset, usize const len) -> Status {
    DEBUG_ASSERT(ustl::is_aligned(offset, PAGE_SIZE) && ustl::is_aligned(len, PAGE_SIZE));
    DEBUG_ASSERT(offset <= m_size && len <= m_size - offset, "the range is past the node's end");
    DEBUG_ASSERT(!is_hidden() && !m_page_source);

    auto const first = PgOff(offset >> PAGE_SHIFT);
    auto const last = PgOff((offset + len) >> PAGE_SHIFT);
    // With no frame staying, the entries of the whole range go in one flush.
    // Otherwise only the pages that change lose theirs, one by one.
    auto const some_stay = !!(m_flags & Flags::Pinned) || has_pinned_page_locked(first, last);
    if (!some_stay) {
        range_change_locked(offset, len, RangeOp::Unmap);
    }

    // A slot has to be looked at one by one where it may keep its page or need
    // a marker. Past what the parent supplies a hole reads zero, so what is
    // there is only freed.
    auto walked = first;
    if (some_stay) {
        walked = last;
    } else if (m_parent) {
        walked = std::clamp(PgOff((m_parent_limit + PAGE_SIZE - 1) >> PAGE_SHIFT), first, last);
    }
    for (auto index = first; index < walked; ++index) {
        if (auto const status = zero_slot_locked(index, some_stay); status != Status::Ok) {
            return status;
        }
    }
    if (walked < last) {
        free_pages_locked(walked, last);
    }
    return Status::Ok;
}

auto VmCowPages::zero_in_page_locked(usize const offset, usize const len) -> Status {
    auto const page_offset = ustl::round_down(offset, PAGE_SIZE);
    DEBUG_ASSERT(len != 0 && offset + len <= page_offset + PAGE_SIZE, "more than one page");
    DEBUG_ASSERT(offset + len <= m_size, "the range is past the node's end");
    DEBUG_ASSERT(!is_hidden() && !m_page_source);

    auto found = find_content(page_offset);
    if (!found.page) {
        return Status::Ok;
    }
    auto *page = found.page;
    if (found.owner != this) {
        // No request: the node's lock is held throughout, so this cannot wait.
        auto owned = cow_page(page_offset, std::move(found), nullptr, CowUnmap::Required);
        if (!owned) {
            return owned.unwrap_err();
        }
        page = *owned;
    }
    std::memset(PhysMap::phys_to_virt<u8>(frame_to_phys(page)) + (offset - page_offset), 0, len);
    return Status::Ok;
}

auto VmCowPages::free_pages_locked(PgOff const first, PgOff const last) -> void {
    m_pages.remove_in_range(first, last, [](PgOff, VmPageOrMarker &slot) {
        if (!slot.is_page()) {
            return;
        }
        auto *const page = slot.release_page();
        DEBUG_ASSERT(0 == page->as<page::VmmBody>().share_count,
                     "a page of a node with no parent has another viewer");
        free_page(page);
    });
}

auto VmCowPages::resize_locked(usize const new_size) -> Status {
    DEBUG_ASSERT(ustl::is_aligned(new_size, PAGE_SIZE));
    DEBUG_ASSERT(!is_hidden(), "a hidden node is no object's to resize");

    if (m_parent || m_page_source || !m_children.empty() || !!(m_flags & Flags::Pinned)) {
        return Status::NotSupported;
    }
    if (new_size >= m_size) {
        // The tail is holes, which read zero: nothing to make.
        m_size = new_size;
        return Status::Ok;
    }

    auto const first = PgOff(new_size >> PAGE_SHIFT);
    auto const last = PgOff(m_size >> PAGE_SHIFT);
    if (has_pinned_page_locked(first, last)) {
        return Status::BadState;
    }

    // The one step that can fail, so the first to run: it cuts a zero interval
    // that crosses the new end, which may need a chunk, and leaves the list as
    // it was when it cannot. Nothing is mapped differently yet.
    if (auto const status = m_pages.clear_zero_range(first, last); status != Status::Ok) {
        return status;
    }

    // The entries go before the frames, as in decommit_locked(), and no fault
    // maps a page of the tail again: every fault takes this lock, and once the
    // size is set a fault there is OutOfRange.
    range_change_locked(new_size, m_size - new_size, RangeOp::Unmap);
    free_pages_locked(first, last);
    m_size = new_size;
    return Status::Ok;
}

auto VmCowPages::shows_ancestor_page_locked(u64 const offset) -> bool {
    auto const found = find_above(offset);
    return found.page != nullptr || found.source_miss;
}

auto VmCowPages::commit_range_locked(usize const offset, usize const size, CommitMode const mode,
                                     MultiPageRequest &request, usize &nr_done) -> Status {
    nr_done = 0;
    if (size == 0 || size > m_size || offset > m_size - size) {
        return Status::InvArgs;
    }

    auto cursor = lookup_cursor_locked(offset, size);
    auto const walk = [&](auto const &finish_page) -> Status {
        for (usize at = 0; at < size; at += PAGE_SIZE) {
            auto const result = cursor.require_owned_page(1, &request);
            if (!result) {
                return result.unwrap_err();
            }
            auto const status = finish_page(*result->page, PgOff((offset + at) >> PAGE_SHIFT));
            if (Status::Ok != status) {
                return status;
            }
            nr_done += 1;
        }
        return Status::Ok;
    };

    if (mode == CommitMode::Pin) {
        // The cursor makes the page the node's own before a device may write it.
        return walk([this](VmPage &page, PgOff const index) -> Status {
            // Under m_lock, the lock of the node that owns the page: the one
            // pin_frame() asks its caller to hold.
            if (auto const status = pin_frame(&page); Status::Ok != status) {
                return status;
            }
            if (page.pin_count() == 1) {
                // The reclaimer rechecks the queue under this lock.
                m_lock.assert_held();
                queues_of(&page).set_pinned(&page, this, index);
                m_nr_pinned_pages += 1;
            }
            return Status::Ok;
        });
    }
    return walk([](VmPage &, PgOff) -> Status { return Status::Ok; });
}

auto VmCowPages::unpin_range_locked(usize const offset, usize const size) -> Status {
    if (size == 0 || size > m_size || offset > m_size - size) {
        return Status::InvArgs;
    }

    // All or nothing: every page is looked at before any pin is undone.
    for (usize at = 0; at < size; at += PAGE_SIZE) {
        auto const *const slot = m_pages.lookup(PgOff((offset + at) >> PAGE_SHIFT));
        if (!slot || !slot->is_page() || slot->page()->pin_count() == 0) {
            return Status::BadState;
        }
    }

    for (usize at = 0; at < size; at += PAGE_SIZE) {
        auto const index = PgOff((offset + at) >> PAGE_SHIFT);
        auto *const page = m_pages.lookup(index)->page();
        // Every page was seen to hold a pin by the loop above, under the lock
        // still held here.
        [[maybe_unused]]
        auto const status = unpin_frame(page);
        DEBUG_ASSERT(Status::Ok == status, "a page counted as pinned had no pin");
        if (page->pin_count() == 0) {
            m_nr_pinned_pages -= 1;
            // Filed as its kind says, as when it was put here: a pinned node's
            // pages go back on the pinned queue. A pager's page does not become
            // reclaimable: the pin handed it to a device that may have written
            // it, which is why committing it for pinning went through
            // require_owned_page() and so marked it written. Filing it as
            // PagerDirty preserves its source-backed dirty identity while
            // keeping it non-evictable until writeback exists.
            file_page_locked(page, index, m_page_source ? Fill::PagerDirty : Fill::Anonymous);
        }
    }
    return Status::Ok;
}

auto VmCowPages::find_content(u64 const offset) -> FoundContent {
    if (auto const *const slot = m_pages.lookup(PgOff(offset >> PAGE_SHIFT))) {
        return {.page = slot->page(),
                .zero_marker = slot->is_zero(),
                .source_miss = false,
                .owner = this,
                .offset = offset,
                .source_limit = 0,
                .held = {}};
    }
    if (m_page_source) {
        return {.page = nullptr,
                .zero_marker = false,
                .source_miss = true,
                .owner = this,
                .offset = offset,
                .source_limit = m_size - offset,
                .held = {}};
    }
    return find_above(offset);
}

auto VmCowPages::find_above(u64 offset) -> FoundContent {
    auto *node = this;
    LockedNode held;
    u64 window_left = ~u64{0};

    // |offset| is in the coordinates of |node|; the limit and the parent offset
    // are that node's own, so the offset is compared with the limit first and
    // only then moved into the parent's coordinates.
    while (node->m_parent && offset < node->m_parent_limit) {
        window_left = std::min<u64>(window_left, node->m_parent_limit - offset);
        offset += node->m_parent_offset;
        auto *const parent = node->m_parent.as_ptr_mut();
        // The parent's lock, then the child's is let go.
        held = LockedNode{parent};
        node = parent;
        if (auto const *const slot = node->m_pages.lookup(PgOff(offset >> PAGE_SHIFT))) {
            return {.page = slot->page(),
                    .zero_marker = slot->is_zero(),
                    .source_miss = false,
                    .owner = node,
                    .offset = offset,
                    .source_limit = 0,
                    .held = std::move(held)};
        }
        if (node->m_page_source) {
            return {.page = nullptr,
                    .zero_marker = false,
                    .source_miss = true,
                    .owner = node,
                    .offset = offset,
                    .source_limit = std::min<u64>(window_left, node->m_size - offset),
                    .held = std::move(held)};
        }
    }
    return {.page = nullptr,
            .zero_marker = false,
            .source_miss = false,
            .owner = nullptr,
            .offset = 0,
            .source_limit = 0,
            .held = {}};
}

auto VmCowPages::cow_page(u64 const offset, FoundContent found, AnonymousPageRequest *const request,
                          CowUnmap const unmap) -> ktl::Result<VmPage *> {
    m_lock.assert_held();
    auto *const source = found.page;
    DEBUG_ASSERT(source && found.owner);
    bool const shared = found.owner->is_hidden();

    // The last viewer takes the page. Put into this node's store before it is
    // taken out of the hidden node's, so that when the insertion fails, which
    // is the only way this can, the page is still where it was.
    if (shared && 0 == source->as<page::VmmBody>().share_count) {
        if (auto const status = m_pages.insert_page(PgOff(offset >> PAGE_SHIFT), source);
            Status::Ok != status) {
            return ktl::err(status);
        }
        [[maybe_unused]]
        auto *const taken = found.owner->m_pages.remove_page(PgOff(found.offset >> PAGE_SHIFT));
        DEBUG_ASSERT(taken == source, "the page left a slot other than the one it was found in");
        set_page_owner(source, this, PgOff(offset >> PAGE_SHIFT));
        return ktl::ok(source);
    }

    // A hidden node's page stays while this node views it, so that node's lock
    // is let go over the allocation. A page of a node that is written has no
    // such promise, and its lock is kept.
    if (shared) {
        found.held.reset();
    }

    // Someone else still sees the page, or it is not the hidden node's to give:
    // allocate an unzeroed frame and overwrite all PAGE_SIZE bytes below.
    VmPage *copy = nullptr;
    if (auto const status = alloc_pages(0, &copy, request, ZeroFill::Skip); Status::Ok != status) {
        return ktl::err(status);
    }

    // Into this node's store before the copy: it is the last step that can
    // fail, and it fails with nothing given up.
    if (auto const status = m_pages.insert_page(PgOff(offset >> PAGE_SHIFT), copy);
        Status::Ok != status) {
        free_frames(copy);
        return ktl::err(status);
    }

    // Before this node stops viewing |source|: from then on the last viewer may
    // take that frame and write it, and an entry still pointing at it would
    // show this node the write.
    if (unmap == CowUnmap::Required) {
        range_change_locked(offset, PAGE_SIZE, RangeOp::Unmap);
    }

    // The copy section, the only one under the hidden node's lock. The page may
    // have moved down in a merge meanwhile, so it is looked up again.
    if (shared) {
        found = find_above(offset);
        DEBUG_ASSERT(found.page == source, "a viewed page changed under its viewer");
    }
    std::memcpy(PhysMap::phys_to_virt<u8>(frame_to_phys(copy)),
                PhysMap::phys_to_virt<u8>(frame_to_phys(source)), PAGE_SIZE);
    // Only a hidden node's page carries a count; a page a plain node holds
    // has no other viewer to lose.
    if (found.owner->is_hidden()) {
        stop_viewing_locked(found);
    }
    found.held.reset();

    file_page_locked(copy, PgOff(offset >> PAGE_SHIFT), Fill::Anonymous);
    return ktl::ok(copy);
}

/// The followings are in class VmCowPages::Cursor.

VmCowPages::Cursor::Cursor(VmCowPages *target, usize offset, usize size)
    // Initializer order follows the member declaration order in the header.
    : m_target(target), m_offset(offset), m_end(offset + size) {}

/// A page found in the node's own store may be written through a mapping, but
/// not in a node with a page source: such a page is mapped read-only, so that
/// the first write faults and comes to require_owned_page(), which is where
/// the page is marked written (file_dirty_locked()). A page mapped writable
/// would be written with nobody told, and a reclaimer would evict it and lose
/// the write. A hidden node's pages are shared, and never written through it.
auto VmCowPages::Cursor::writable_here(FoundContent const &found) const -> bool {
    return found.owner == m_target && !m_target->is_hidden() && !m_target->m_page_source;
}

auto VmCowPages::Cursor::handed_out(PageLookup const result) -> PageLookup {
    // The shared zero page is no node's and on no queue. Any other page goes
    // to the queues, which move it only if it is reclaimable: whether it is
    // can only be read under their lock, since the aging thread rewrites the
    // queue byte under that lock alone.
    if (!!(m_flags & Flags::MarkAccessed) && result.page != get_zero_page()) {
        queues_of(result.page).mark_accessed(result.page);
    }
    return result;
}

auto VmCowPages::Cursor::require_page(bool will_write, usize nr_pages, MultiPageRequest *request)
    -> ktl::Result<PageLookup> {
    if (will_write) {
        return require_owned_page(nr_pages, request);
    }
    return require_read_page(nr_pages, request);
}

auto VmCowPages::Cursor::require_owned_page(usize nr_pages, MultiPageRequest *request)
    -> ktl::Result<PageLookup> {
    m_target->lock().assert_held();
    DEBUG_ASSERT(m_offset < m_end, "the cursor stepped past the range it was made for");

    // A hidden node is never written, so it has nothing to give a writer, not
    // even a page it holds: that page is shared with every node below it.
    // Asked before the slot, so that the answer does not depend on whether the
    // slot happens to be full.
    if (m_target->is_hidden()) {
        return ktl::err(Status::BadState);
    }

    // The page this node sees first, before any thought of allocating. This
    // ordering is the whole point of the class: a fault on an offset this VMO
    // already sees must resolve to the page that is already there, or two
    // mappings of the same VMO see different memory and a re-fault silently
    // discards what the first fault wrote.
    //
    // Found in this node's own store, the page is its own and may be written.
    // Found further up, it is shared content: the node gets a page of its own
    // out of it, a copy or the page itself (VmCowPages::cow_page()), and the
    // writer never touches the one the others see. A zero marker, or nothing
    // found at all -- a hole, or the zero tail past a limit -- leaves nothing
    // to copy, and the page is allocated below.
    auto found = m_target->find_content(m_offset);
    if (found.page) {
        if (found.owner == m_target) {
            m_target->file_dirty_locked(found.page, index());
            advance();
            return ktl::ok(handed_out({.page = found.page, .writable = true}));
        }

        auto owned = m_target->cow_page(m_offset, std::move(found), request->anonymous(),
                                        CowUnmap::Required);
        if (!owned) {
            return ktl::err(owned.unwrap_err());
        }
        advance();
        return ktl::ok(handed_out({.page = *owned, .writable = true}));
    }

    // A zero marker or sparse zero interval in this node's own store: the
    // content is zero and known to be, so nobody is asked, a page source
    // included. A single ZeroMarker is replaced in place with no allocation;
    // splitting a sparse zero interval may allocate boundary chunks.
    if (found.zero_marker && found.owner == m_target) {
        VmPage *page = nullptr;
        if (auto const status =
                m_target->alloc_pages(0, &page, request->anonymous(), ZeroFill::Zero);
            Status::Ok != status) {
            return ktl::err(status);
        }
        if (auto const status = m_target->m_pages.replace_zero_with_page(index(), page);
            Status::Ok != status) {
            free_frames(page);
            return ktl::err(status);
        }
        m_target->file_page_locked(page, index(),
                                   m_target->m_page_source ? Fill::PagerDirty : Fill::ZeroFork);
        m_target->range_change_locked(m_offset, PAGE_SIZE, RangeOp::Unmap);
        advance();
        return ktl::ok(handed_out({.page = page, .writable = true}));
    }

    // A page-source miss in this node or an ancestor PageSource root: raise a
    // read request against the source while holding its lock (bottom-up order),
    // then return ShouldWait so the caller drops locks, waits, and retries.
    if (found.source_miss) {
        return ktl::err(create_read_request(*found.owner, found.offset, found.source_limit,
                                            nr_pages, request->read()));
    }

    // What is left to decide needs no ancestor, and allocating must not hold one.
    found.held.reset();

    // Anonymous, or under an ancestor's zero marker, or past a source-backed
    // clone's parent limit: the content is zero, so allocate synchronously.
    // A node that takes 2 MiB blocks fills the hole with the block it lies in,
    // when one fits; otherwise, and for every other node, with one page.
    if (!found.zero_marker) {
        if (auto *const page = m_target->fill_block_locked(m_offset)) {
            advance();
            return ktl::ok(handed_out({.page = page, .writable = true}));
        }
    }

    VmPage *page = nullptr;
    if (auto const status = m_target->alloc_pages(0, &page, request->anonymous(), ZeroFill::Zero);
        Status::Ok != status) {
        return ktl::err(status);
    }

    // Recorded before it is handed out, and the page given back if recording
    // fails. An unrecorded page is worse than no page: the caller maps it, the
    // VMO does not know it exists, and the next fault on this same offset
    // allocates a second one over the top of it.
    if (auto const status = m_target->m_pages.insert_page(index(), page); Status::Ok != status) {
        free_frames(page);
        return ktl::err(status);
    }
    m_target->file_page_locked(page, index(), Fill::ZeroFork);

    // A marker, a hole seen through a parent, or an empty slot where an earlier
    // read handed out the shared zero page may already have ZERO_PAGE mapped.
    if (found.zero_marker || m_target->m_parent ||
        !!(m_target->m_state_flags & StateFlags::MappedZeroPage)) {
        m_target->range_change_locked(m_offset, PAGE_SIZE, RangeOp::Unmap);
    }

    advance();
    return ktl::ok(handed_out({.page = page, .writable = true}));
}

auto VmCowPages::Cursor::require_read_page(usize nr_pages, MultiPageRequest *request)
    -> ktl::Result<PageLookup> {
    m_target->lock().assert_held();
    DEBUG_ASSERT(m_offset < m_end, "the cursor stepped past the range it was made for");

    // What the node sees here, wherever it is held. Writable only when it is the
    // node's own page, and not even then for a hidden node, whose pages are
    // shared with every node below it and are never written through it. A page
    // found further up is on loan and read-only, and allocates nothing.
    auto const found = m_target->find_content(m_offset);
    if (found.page) {
        advance();
        return ktl::ok(handed_out({.page = found.page, .writable = writable_here(found)}));
    }

    // A zero marker, in this node or further up: the shared zero page,
    // read-only, whoever holds the marker. Nothing is allocated, and a page
    // source is not asked: the marker is the content it already gave.
    if (found.zero_marker) {
        advance();
        return ktl::ok(handed_out({.page = get_zero_page(), .writable = false}));
    }

    // A page-source miss in this node or an ancestor PageSource root: issue a
    // read request against that root's source without writing to the root.
    if (found.source_miss) {
        return ktl::err(create_read_request(*found.owner, found.offset, found.source_limit,
                                            nr_pages, request->read()));
    }

    // Nothing there. Any ordinary anonymous node -- standalone, under a parent,
    // or hidden -- answers a read of an unpopulated offset with the shared zero
    // page, read-only, allocating no physical frame until a write arrives.
    //
    // MappedZeroPage records that a mapping over this node may hold a read-only
    // ZERO_PAGE entry at an empty slot (surviving even if a sibling clone dies
    // and merges m_parent back to null), so require_owned_page() unmaps stale
    // ZERO_PAGE translations before installing a real frame.
    //
    // LargeBlocks nodes fall through to require_owned_page() so a first read
    // fills the 2 MiB block rather than installing a 4 KiB level-1 page table
    // that would prevent a 2 MiB leaf; PageSource nodes fall through to raise a
    // read request against the source.
    if (m_target->m_parent || m_target->is_hidden() ||
        (!m_target->m_page_source && !m_target->uses_large_blocks() && !m_target->is_pinned())) {
        m_target->m_state_flags |= StateFlags::MappedZeroPage;
        advance();
        return ktl::ok(handed_out({.page = get_zero_page(), .writable = false}));
    }

    return require_owned_page(nr_pages, request);
}

auto VmCowPages::Cursor::maybe_page() -> ustl::Option<PageLookup> {
    DEBUG_ASSERT(m_offset < m_end, "the cursor stepped past the range it was made for");

    // As require_read_page() answers a page that is there, and nothing else.
    auto const found = m_target->find_content(m_offset);
    advance();
    if (!found.page) {
        return ustl::NONE;
    }
    return ustl::some(handed_out({.page = found.page, .writable = writable_here(found)}));
}

auto VmCowPages::Cursor::maybe_pages(PhysAddr *const out_pa, usize const max_pages) -> PageRun {
    if (max_pages == 0 || m_offset >= m_end) {
        return {};
    }
    auto const remaining = (m_end - m_offset) >> PAGE_SHIFT;
    auto const limit = std::min(max_pages, remaining);

    if (m_target->m_parent == nullptr) {
        constexpr usize CHUNK_BATCH = 32;
        auto const capped = std::min(limit, CHUNK_BATCH);
        std::array<VmPage *, CHUNK_BATCH> pages{};
        auto const count = m_target->m_pages.lookup_contiguous_pages(index(), pages.data(), capped);
        if (count == 0) {
            return {};
        }
        bool const writable = !m_target->is_hidden() && !m_target->m_page_source;
        bool const mark = !!(m_flags & Flags::MarkAccessed);
        for (usize i = 0; i < count; ++i) {
            if (mark) {
                queues_of(pages[i]).mark_accessed(pages[i]);
            }
            out_pa[i] = frame_to_phys(pages[i]);
        }
        m_offset += count * PAGE_SIZE;
        return {.count = count, .writable = writable};
    }

    LockedPath path{*m_target};
    auto const first = path.find(m_offset);
    if (!first.page) {
        return {};
    }
    bool const writable = writable_here(first);
    auto const first_lookup = handed_out({.page = first.page, .writable = writable});
    out_pa[0] = frame_to_phys(first_lookup.page);
    advance();
    usize count = 1;
    while (count < limit) {
        auto const next = path.find(m_offset);
        if (!next.page || writable_here(next) != writable) {
            break;
        }
        auto const lookup = handed_out({.page = next.page, .writable = writable});
        out_pa[count++] = frame_to_phys(lookup.page);
        advance();
    }
    return {.count = count, .writable = writable};
}

auto VmCowPages::Cursor::maybe_pages_matching(PhysAddr *const out_pa, usize const max_pages,
                                              bool const expected_writable) -> usize {
    if (max_pages == 0 || m_offset >= m_end) {
        return 0;
    }
    auto const remaining = (m_end - m_offset) >> PAGE_SHIFT;
    auto const limit = std::min(max_pages, remaining);

    if (m_target->m_parent == nullptr) {
        bool const writable = !m_target->is_hidden() && !m_target->m_page_source;
        if (writable != expected_writable) {
            return 0;
        }
        constexpr usize CHUNK_BATCH = 32;
        auto const capped = std::min(limit, CHUNK_BATCH);
        std::array<VmPage *, CHUNK_BATCH> pages{};
        auto const count = m_target->m_pages.lookup_contiguous_pages(index(), pages.data(), capped);
        bool const mark = !!(m_flags & Flags::MarkAccessed);
        for (usize i = 0; i < count; ++i) {
            if (mark) {
                queues_of(pages[i]).mark_accessed(pages[i]);
            }
            out_pa[i] = frame_to_phys(pages[i]);
        }
        m_offset += count * PAGE_SIZE;
        return count;
    }

    LockedPath path{*m_target};
    usize count = 0;
    while (count < limit) {
        auto const next = path.find(m_offset);
        if (!next.page || writable_here(next) != expected_writable) {
            break;
        }
        auto const lookup = handed_out({.page = next.page, .writable = expected_writable});
        out_pa[count++] = frame_to_phys(lookup.page);
        advance();
    }
    return count;
}

auto VmCowPages::Cursor::skip_absent(usize const max_bytes) -> usize {
    DEBUG_ASSERT(m_offset < m_end, "the cursor stepped past the range it was made for");
    auto const capped = std::min<usize>(max_bytes, m_end - m_offset);
    if (capped <= PAGE_SIZE || m_target->m_parent != nullptr) {
        m_offset += PAGE_SIZE;
        return PAGE_SIZE;
    }
    auto const start_idx = index();
    auto const limit_idx = PgOff((m_offset + capped) >> PAGE_SHIFT);
    auto const next = m_target->m_pages.next_page_index(start_idx, limit_idx);
    usize skipped = capped;
    if (next.is_some()) {
        skipped = static_cast<usize>(*next - start_idx) * PAGE_SIZE;
        if (skipped == 0) {
            skipped = PAGE_SIZE;
        }
    }
    m_offset += skipped;
    return skipped;
}

auto VmCowPages::Cursor::skip_additional_absent(usize const max_bytes) -> usize {
    if (max_bytes < PAGE_SIZE || m_offset >= m_end || m_target->m_parent != nullptr) {
        return 0;
    }
    auto const capped = std::min<usize>(max_bytes, m_end - m_offset);
    auto const max_pages = capped >> PAGE_SHIFT;
    if (max_pages == 0) {
        return 0;
    }
    auto const start_idx = index();
    auto const limit_idx = PgOff(start_idx + max_pages);
    auto const next = m_target->m_pages.next_page_index(start_idx, limit_idx);
    usize skipped_pages = max_pages;
    if (next.is_some()) {
        skipped_pages = static_cast<usize>(*next - start_idx);
    }
    auto const skipped = skipped_pages * PAGE_SIZE;
    m_offset += skipped;
    return skipped;
}

/// What the cursor is currently sitting on, in the node's own slot.
///
/// The run asked for starts at |source_offset| in |source_node| and is no
/// longer than |nr_pages|, the cursor's range, |source_limit|, or |source_node|,
/// and stops before the first slot already populated in |source_node| (or in
/// |m_target| for a COW child): a request for it would be answered by a supply
/// the node throws away.
auto VmCowPages::Cursor::create_read_request(VmCowPages &source_node, u64 const source_offset,
                                             u64 const source_limit, usize const nr_pages,
                                             PageRequest *const page_request) -> Status {
    source_node.lock().assert_held();
    DEBUG_ASSERT(source_node.m_page_source);
    DEBUG_ASSERT(nr_pages > 0);
    DEBUG_ASSERT(source_limit >= PAGE_SIZE);
    DEBUG_ASSERT(source_node.m_pages.lookup(PgOff(source_offset >> PAGE_SHIFT)) == nullptr,
                 "a read request for a page that is there");

    auto const limit = std::min<u64>(
        {nr_pages * PAGE_SIZE, m_end - m_offset, source_limit, source_node.m_size - source_offset});
    u64 len = PAGE_SIZE;
    while (len < limit &&
           source_node.m_pages.lookup(PgOff((source_offset + len) >> PAGE_SHIFT)) == nullptr &&
           (&source_node == m_target ||
            m_target->m_pages.lookup(PgOff((m_offset + len) >> PAGE_SHIFT)) == nullptr)) {
        len += PAGE_SIZE;
    }

    return source_node.m_page_source->request_pages(source_offset, len, page_request);
}

INIT_CODE
static auto init_vm_cow_pages_cache() -> void {
    auto const status = VM_COW_PAGES_CACHE.init("vm-cow-pages-cache", MemCache::Options::Folio);
    if (Status::Ok != status) {
        panic("Failed to create object cache for VmCowPages");
    }
    log::trace("VmCowPagesCache has been created");
}
// Heap, not PlatformEarly: this creates a MemCache, so it needs the object
// caches to be up.
GKTL_INIT_HOOK(VmCowPagesCacheInit, init_vm_cow_pages_cache, gktl::InitLevel::Heap);

} // namespace ours::mm
