#include <ours/boot/options.hpp>
#include <ours/init.hpp>
#include <ours/lockdep.hpp>
#include <ours/mm/alloc_flags.hpp>
#include <ours/mm/memmap.hpp>
#include <ours/mm/page_queues.hpp>
#include <ours/mm/pm_node.hpp>
#include <ours/mm/vm_aspace.hpp>
#include <ours/mm/vm_cow_pages.hpp>
#include <ours/mm/vmm.hpp>
#include <ours/task/thread.hpp>
#include <ours/time/clock.hpp>
#include <ours/time/timer.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <utility>

#include <gktl/init_hook.hpp>
#include <logz4/log.hpp>
#include <ustl/rc.hpp>

namespace ours::mm {

auto PageQueues::run_aging() -> void {
    while (true) {
        // Sleep to an instant rather than for an interval. The next rotation
        // is due one period after the last one actually happened, so this
        // cadence does not drift by however long a rotation took, and a
        // manual rotation pushes the next automatic one out instead of the
        // two landing on top of each other.
        auto const next = next_rotation_due();
        auto _ =
            task::Thread::Current::sleep_until(time::Deadline::at(next), task::Interruptible::Yes);

        // A manual rotation may have moved the deadline while this slept.
        if (time::SteadyClock::now() < next_rotation_due()) {
            continue;
        }
        // Harvested first, so that a page used through a mapping in the
        // period that ends is in the newest generation when it becomes one
        // older, as one the kernel used is.
        auto _ = harvest_accessed();
        rotate_reclaimable_queues(AgeReason::Timeout);
    }
}

auto PageQueues::start_aging(Duration const period) -> Status {
    if (m_started.exchange(true, std::memory_order_acq_rel)) {
        return Status::BadState;
    }

    {
        Guard<sync::Mutex> guard{m_lock};
        m_aging_period = period;
        // The first rotation one period from now, not at once: a page filed
        // during boot is as young as the clock says.
        m_last_age_time = time::SteadyClock::now();
    }

    auto *const thread = task::Thread::spawn(
        "page-aging",
        [](void *const self) -> i32 {
            static_cast<Self *>(self)->run_aging();
            return 0;
        },
        this, task::DEFAULT_PRIORITY);
    if (thread == nullptr) {
        m_started.store(false, std::memory_order_release);
        return Status::OutOfMem;
    }
    auto _ = thread->detach();
    auto const status = thread->resume();
    if (status != Status::Ok) {
        m_started.store(false, std::memory_order_release);
    }
    return status;
}

auto PageQueues::rotate() -> void {
    auto _ = harvest_accessed();
    rotate_reclaimable_queues(AgeReason::Manual);
}

struct PageQueues::Candidate {
    ustl::Arc<VmCowPages> owner;
    PgOff index = 0;
    VmPage *page = nullptr;
};

auto PageQueues::adopt_first_locked(VmPage::List &list, Candidate *const out) -> bool {
    for (auto &page: list) {
        auto const &vmm = page.as<page::VmmBody>();
        if (vmm.owner == nullptr) {
            continue;
        }
        auto adopted = ustl::Arc<VmCowPages>::try_adopt(vmm.owner);
        if (!adopted) {
            continue;
        }
        out->owner = ustl::move(adopted);
        out->index = vmm.pgoff;
        out->page = &page;
        return true;
    }
    return false;
}

auto PageQueues::oldest_reclaimable(Candidate *const out) -> bool {
    constexpr auto RECLAIM_BASE = queue_index(QueueType::ReclaimableStart);
    while (true) {
        Guard<sync::Mutex> guard{m_lock};

        // Generations [lru, mru] are live, oldest first. Because mark_accessed()
        // updates vmm.logical_queue lock-free without moving list nodes, any
        // page whose logical generation advanced past the slot it sits on is
        // lazily promoted to its target slot in bounded batches before picking
        // an eviction candidate.
        auto const mru = m_mrugen.load(std::memory_order_relaxed);
        usize promoted = 0;
        bool made_progress = false;

        for (auto gen = m_lrugen; gen <= mru; ++gen) {
            auto const slot = reclaimable_queue(gen);
            auto const from = queue_index(slot);
            auto &list = m_queues[from];
            std::array<usize, NUM_RECLAIMABLE> added{};
            usize removed = 0;

            for (auto it = list.begin(); it != list.end();) {
                auto page_it = it;
                auto &page = *page_it;
                ++it;
                auto &vmm = page.as<page::VmmBody>();
                auto const raw = atomic_logical(vmm).load(std::memory_order_acquire);
                DEBUG_ASSERT(decode_kind(raw) == PageKind::Reclaimable,
                             "non-reclaimable page {} on reclaimable slot {}",
                             std::to_underlying(decode_kind(raw)), from);
                auto const logical_gen = decode_gen(raw);
                if (logical_gen > gen) {
                    auto const target_gen = std::min(logical_gen, mru);
                    auto const target_slot = reclaimable_queue(target_gen);
                    auto const to = queue_index(target_slot);
                    if (to != from) {
                        vmm.list_queue = std::to_underlying(target_slot);
                        m_queues[to].splice(m_queues[to].end(), list, page_it);
                        removed += 1;
                        added[to - RECLAIM_BASE] += 1;
                        made_progress = true;
                        promoted += 1;
                        if (promoted >= RECONCILE_BATCH_SIZE) {
                            break;
                        }
                        continue;
                    }
                }
                if (vmm.owner == nullptr) {
                    continue;
                }
                auto adopted = ustl::Arc<VmCowPages>::try_adopt(vmm.owner);
                if (!adopted) {
                    continue;
                }
                if (removed != 0) {
                    m_sizes[from].fetch_sub(removed, std::memory_order_relaxed);
                    for (usize s = 0; s < NUM_RECLAIMABLE; ++s) {
                        if (added[s] != 0) {
                            m_sizes[RECLAIM_BASE + s].fetch_add(added[s],
                                                                std::memory_order_relaxed);
                        }
                    }
                }
                out->owner = ustl::move(adopted);
                out->index = vmm.pgoff;
                out->page = &page;
                return true;
            }

            if (removed != 0) {
                m_sizes[from].fetch_sub(removed, std::memory_order_relaxed);
                for (usize s = 0; s < NUM_RECLAIMABLE; ++s) {
                    if (added[s] != 0) {
                        m_sizes[RECLAIM_BASE + s].fetch_add(added[s], std::memory_order_relaxed);
                    }
                }
            }
            if (promoted >= RECONCILE_BATCH_SIZE) {
                break;
            }
        }

        if (!made_progress) {
            return false;
        }
        // Release m_lock between bounded reconcile batches and retry.
    }
}

auto PageQueues::oldest_zero_fork(Candidate *const out) -> bool {
    Guard<sync::Mutex> guard{m_lock};

    return adopt_first_locked(m_queues[queue_index(QueueType::AnonymousZeroFork)], out);
}

auto PageQueues::reclaim(usize const target_frames) -> usize {
    usize freed = 0;
    // Each page is looked at once at most. What stays is not on the ring, bar
    // a page that should never be there, which reclaim_page() files as just
    // used; the bound does not rest on it.
    auto looks = count(PageKind::Reclaimable);
    while (freed < target_frames && looks != 0) {
        looks -= 1;
        Candidate candidate;
        if (!oldest_reclaimable(&candidate)) {
            break;
        }
        if (VmCowPages::ReclaimResult::Evicted ==
            candidate.owner->reclaim_page(candidate.index, candidate.page)) {
            freed += 1;
        }
        // |candidate| goes here, with no lock of this node's held: its owner
        // may be dying, and its destructor takes the queue lock.
    }
    if (freed != 0) {
        // Return frames reclaimed on this CPU from its per-CPU cache back into
        // the buddy immediately so every CPU and the memory watchdog see them.
        PmZone::drain_local_all_zones();
    }
    return freed;
}

auto PageQueues::dedup_zero_pages(usize const target_frames) -> usize {
    usize freed = 0;
    // Each page once at most: one found not to be zero leaves the queue.
    auto looks = count(PageKind::AnonymousZeroFork);
    while (freed < target_frames && looks != 0) {
        looks -= 1;
        Candidate candidate;
        if (!oldest_zero_fork(&candidate)) {
            break;
        }
        if (VmCowPages::ReclaimResult::Evicted ==
            candidate.owner->dedup_zero_page(candidate.index, candidate.page)) {
            freed += 1;
        }
    }
    if (freed != 0) {
        PmZone::drain_local_all_zones();
    }
    return freed;
}

auto PageQueues::harvest_accessed() -> usize {
    // The harvest takes a plain function: this one finds the queues it was
    // handed and asks them.
    auto const cleared = VmAspace::harvest_all_user_accessed(
        [](void *const self, PhysAddr const pa, usize const size) -> bool {
            return static_cast<Self *>(self)->take_accessed(pa, size);
        },
        this);
    log::trace("mm: page queues harvested {} accessed bits", cleared);
    return cleared;
}

/// Under the page table's lock, with the leaf present: the page cannot be
/// freed meanwhile, since its object unmaps it, under that lock, before it
/// frees it. So the descriptor stays alive and mark_accessed_at() may perform
/// a lock-free atomic update on its logical queue state without acquiring
/// PageQueues::m_lock.
///
/// A 2 MiB leaf maps one contiguous block within a single memmap section, so
/// its descriptors are consecutive starting at |first|.
auto PageQueues::take_accessed(PhysAddr const pa, usize const size) -> bool {
    auto *const first = phys_to_frame(pa);
    if (first == get_zero_page()) {
        return false;
    }
    if (&find_node(first->nid())->page_queues() != this) {
        return false;
    }
    auto const mru = m_mrugen.load(std::memory_order_acquire);
    auto const num_pages = size / PAGE_SIZE;
    DEBUG_ASSERT(num_pages > 0, "harvested leaf has zero size");
    DEBUG_ASSERT(num_pages == 1 || phys_to_frame(pa + size - PAGE_SIZE) == &first[num_pages - 1],
                 "contiguous leaf descriptors must be consecutive in the memmap");
    for (usize i = 0; i < num_pages; ++i) {
        mark_accessed_at(&first[i], mru);
    }
    return true;
}

auto PageQueues::age_of(VmPage const &page) const -> usize {
    Guard<sync::Mutex> guard{m_lock};
    auto const raw = load_logical(page.as<page::VmmBody>());
    DEBUG_ASSERT(decode_kind(raw) == PageKind::Reclaimable,
                 "the age of a page that is not reclaimable");
    auto const mru = m_mrugen.load(std::memory_order_relaxed);
    auto const gen = std::clamp(decode_gen(raw), m_lrugen, mru);
    return static_cast<usize>(mru - gen);
}

auto PageQueues::next_rotation_due() const -> TimePoint<> {
    Guard<sync::Mutex> guard{m_lock};
    return m_last_age_time + m_aging_period;
}

auto to_string(PageQueues::AgeReason const reason) -> char const * {
    switch (reason) {
        case PageQueues::AgeReason::Timeout:
            return "timeout";
        case PageQueues::AgeReason::Manual:
            return "manual";
    }
    return "?";
}

auto PageQueues::set_pinned(VmPage *page, VmCowPages *object, PgOff pgoff) -> void {
    Guard<sync::Mutex> guard{m_lock};

    return set_queue_backlink_locked(page, object, pgoff, QueueType::Pinned, PageKind::Pinned, 0);
}

auto PageQueues::set_anonymous(VmPage *page, VmCowPages *object, PgOff pgoff) -> void {
    Guard<sync::Mutex> guard{m_lock};

    return set_queue_backlink_locked(page, object, pgoff, QueueType::Anonymous, PageKind::Anonymous,
                                     0);
}

auto PageQueues::set_anonymous_zero_fork(VmPage *page, VmCowPages *object, PgOff pgoff) -> void {
    Guard<sync::Mutex> guard{m_lock};

    return set_queue_backlink_locked(page, object, pgoff, QueueType::AnonymousZeroFork,
                                     PageKind::AnonymousZeroFork, 0);
}

auto PageQueues::set_reclaimable(VmPage *page, VmCowPages *object, PgOff pgoff) -> void {
    Guard<sync::Mutex> guard{m_lock};

    auto const mru = m_mrugen.load(std::memory_order_relaxed);
    return set_queue_backlink_locked(page, object, pgoff, reclaimable_queue(mru),
                                     PageKind::Reclaimable, mru);
}

auto PageQueues::set_owner(VmPage *page, VmCowPages *object, PgOff pgoff) -> void {
    Guard<sync::Mutex> guard{m_lock};

    auto &vmm = page->as<page::VmmBody>();
    if (QueueType::None == QueueType(vmm.list_queue)) {
        return;
    }
    // Under the lock a reclaimer reads the backlink with: it must see the old
    // owner or the new one, never half of each.
    vmm.owner = object;
    vmm.pgoff = pgoff;
}

auto PageQueues::kind_of(VmPage const &page) const -> PageKind {
    auto const raw = load_logical(page.as<page::VmmBody>());
    return decode_kind(raw);
}

auto PageQueues::count(PageKind const kind) const -> usize {
    auto const size = [this](QueueType const type) {
        return m_sizes[queue_index(type)].load(std::memory_order_relaxed);
    };
    switch (kind) {
        case PageKind::None:
            return 0;
        case PageKind::Pinned:
            return size(QueueType::Pinned);
        case PageKind::Anonymous:
            return size(QueueType::Anonymous);
        case PageKind::AnonymousZeroFork:
            return size(QueueType::AnonymousZeroFork);
        case PageKind::Reclaimable:
            break;
    }
    usize total = 0;
    for (auto i = queue_index(QueueType::ReclaimableStart);
         i <= queue_index(QueueType::ReclaimableEnd); ++i) {
        total += m_sizes[i].load(std::memory_order_relaxed);
    }
    return total;
}

auto PageQueues::generation_count(usize const age) const -> usize {
    if (age >= NUM_RECLAIMABLE) {
        return 0;
    }
    Guard<sync::Mutex> guard{m_lock};
    auto const mru = m_mrugen.load(std::memory_order_relaxed);
    if (age > mru - m_lrugen) {
        return 0;
    }
    auto const slot = reclaimable_queue(mru - age);
    return m_sizes[queue_index(slot)].load(std::memory_order_relaxed);
}

auto PageQueues::remove(VmPage *page) -> void {
    Guard<sync::Mutex> guard{m_lock};

    auto &vmm = page->as<page::VmmBody>();
    // Clear logical_queue first so any concurrent lock-free mark_accessed()
    // stops immediately and cannot revive a frame that is leaving the queues.
    atomic_logical(vmm).store(encode_logical(PageKind::None, 0), std::memory_order_release);
    if (QueueType::None == QueueType(vmm.list_queue)) {
        return;
    }

    dequeue_locked(page);

    // Drop the backlink as well, which the setters installed. A frame on its
    // way back to the buddy allocator keeps this payload until the next
    // become(), so leaving the owner pointer behind would hand the next reader
    // of the descriptor a VmCowPages that may already be gone.
    vmm.owner = nullptr;
    vmm.pgoff = 0;
}

auto PageQueues::set_queue_backlink_locked(VmPage *page, VmCowPages *object, PgOff pgoff,
                                           QueueType const slot, PageKind const kind, u64 const gen)
    -> void {
    // Vacate the hook first using list_queue (not logical_queue), so any
    // concurrent lock-free generation bump never corrupts m_sizes[].
    dequeue_locked(page);

    auto &vmm = page->as<page::VmmBody>();
    vmm.pgoff = pgoff;
    vmm.owner = object;
    vmm.list_queue = std::to_underlying(slot);

    auto const index = queue_index(slot);
    m_queues[index].push_back(*page);
    m_sizes[index].fetch_add(1, std::memory_order_relaxed);

    // Publish logical_queue last: if the new kind is non-reclaimable this
    // overwrites any racing mark_accessed() CAS; if reclaimable, the page is
    // already linked and counted before mark_accessed() can observe it.
    atomic_logical(vmm).store(encode_logical(kind, gen), std::memory_order_release);
}

auto PageQueues::dequeue_locked(VmPage *page) -> void {
    auto &vmm = page->as<page::VmmBody>();
    auto const type = QueueType(vmm.list_queue);
    if (QueueType::None == type) {
        // Either never filed, or filed and taken off again. It may still be
        // linked -- the buddy allocator threads free frames through the same
        // hook -- so this early return is what keeps us from stealing a page
        // out of a list that is not ours.
        return;
    }

    // AutoUnlink, so the node detaches itself without the list header; that is
    // why the size has to be maintained from list_queue here.
    page->unlink();
    vmm.list_queue = std::to_underlying(QueueType::None);
    m_sizes[queue_index(type)].fetch_sub(1, std::memory_order_relaxed);
}

auto PageQueues::mark_accessed_at(VmPage *const page, u64 const mru) -> void {
    auto *const vmm = page->try_as<page::VmmBody>();
    if (vmm == nullptr) {
        return;
    }
    auto logical = atomic_logical(*vmm);
    auto current = logical.load(std::memory_order_acquire);
    while (decode_kind(current) == PageKind::Reclaimable) {
        if (decode_gen(current) >= mru) {
            return;
        }
        auto const desired = encode_logical(PageKind::Reclaimable, mru);
        if (logical.compare_exchange_weak(current, desired, std::memory_order_acq_rel,
                                          std::memory_order_acquire)) {
            return;
        }
    }
}

auto PageQueues::mark_accessed(VmPage *const page) -> void {
    auto const mru = m_mrugen.load(std::memory_order_acquire);
    mark_accessed_at(page, mru);
}

auto PageQueues::rotate_reclaimable_queues(AgeReason const reason) -> void {
    constexpr auto RECLAIM_BASE = queue_index(QueueType::ReclaimableStart);
    Guard<sync::Mutex> aging_guard{m_aging_lock};

    while (true) {
        Guard<sync::Mutex> guard{m_lock};

        auto const mru = m_mrugen.load(std::memory_order_relaxed);
        if ((mru - m_lrugen) + 1 < NUM_RECLAIMABLE) {
            m_mrugen.store(mru + 1, std::memory_order_release);
            m_last_age_time = time::SteadyClock::now();
            log::trace("mm: page queues aged ({}), generations {}..{}", to_string(reason), m_lrugen,
                       mru + 1);
            return;
        }

        // The ring is full: drain the oldest slot in bounded batches so m_lock
        // is never held for an unbounded walk. Pages whose logical_queue was
        // bumped lock-free are promoted to their target slot; genuinely old
        // pages fold forward into m_lrugen + 1.
        auto const older = reclaimable_queue(m_lrugen);
        auto const from = queue_index(older);
        auto &source = m_queues[from];
        auto const next_gen = m_lrugen + 1;
        auto const next_slot = reclaimable_queue(next_gen);
        auto const to_next = queue_index(next_slot);
        auto &target_next = m_queues[to_next];

        std::array<usize, NUM_RECLAIMABLE> added{};
        usize removed = 0;
        usize cold_run = 0;

        auto it = source.begin();
        while (it != source.end() && removed < RECONCILE_BATCH_SIZE) {
            auto &page = *it;
            auto &vmm = page.as<page::VmmBody>();
            auto const raw = atomic_logical(vmm).load(std::memory_order_acquire);
            DEBUG_ASSERT(decode_kind(raw) == PageKind::Reclaimable,
                         "non-reclaimable page on oldest reclaimable slot");
            auto const logical_gen = decode_gen(raw);
            if (logical_gen <= m_lrugen) {
                vmm.list_queue = std::to_underlying(next_slot);
                ++it;
                cold_run += 1;
                removed += 1;
                continue;
            }

            if (cold_run != 0) {
                target_next.splice(target_next.end(), source, source.begin(), it, cold_run);
                added[to_next - RECLAIM_BASE] += cold_run;
                cold_run = 0;
            }
            auto next_it = it;
            ++next_it;
            auto const target_gen = std::min(logical_gen, mru);
            auto const target_slot = reclaimable_queue(target_gen);
            auto const to = queue_index(target_slot);
            DEBUG_ASSERT(to != from, "oldest slot must drain into a newer slot");
            vmm.list_queue = std::to_underlying(target_slot);
            m_queues[to].splice(m_queues[to].end(), source, it);
            added[to - RECLAIM_BASE] += 1;
            removed += 1;
            it = next_it;
        }

        if (cold_run != 0) {
            target_next.splice(target_next.end(), source, source.begin(), it, cold_run);
            added[to_next - RECLAIM_BASE] += cold_run;
        }

        if (removed != 0) {
            m_sizes[from].fetch_sub(removed, std::memory_order_relaxed);
            for (usize s = 0; s < NUM_RECLAIMABLE; ++s) {
                if (added[s] != 0) {
                    m_sizes[RECLAIM_BASE + s].fetch_add(added[s], std::memory_order_relaxed);
                }
            }
        }

        if (source.empty()) {
            DEBUG_ASSERT(m_sizes[from].load(std::memory_order_relaxed) == 0,
                         "oldest slot empty while size counter is non-zero");
            m_lrugen = next_gen;
            m_mrugen.store(mru + 1, std::memory_order_release);
            m_last_age_time = time::SteadyClock::now();
            log::trace("mm: page queues aged ({}), generations {}..{}", to_string(reason), m_lrugen,
                       mru + 1);
            return;
        }
        // Release m_lock between bounded batches so VMO operations proceed.
    }
}

namespace {
    /// Starts every node's aging thread, once threads can be made.
    INIT_CODE
    auto start_page_aging() -> void {
        auto const seconds = boot::options().page_aging_seconds();
        auto const period = duration_cast<Duration>(Seconds(seconds));
        for_each_node(NodeState::Online, [seconds, period](PmNode &node) {
            if (auto const status = node.page_queues().start_aging(period); Status::Ok != status) {
                log::error("mm: no page aging thread for node {}: {}", node.nid(),
                           to_string(status));
                return;
            }
            log::info("mm: node {} ages its pages every {} s", node.nid(), seconds);
        });
    }
    GKTL_INIT_HOOK(PageAging, start_page_aging, gktl::InitLevel::Threading + 1);
} // namespace

} // namespace ours::mm
