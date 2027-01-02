#include <ours/boot/options.hpp>
#include <ours/cpu.hpp>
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
        Guard guard{m_aging_lock};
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

struct PageQueues::CandidateBatch {
    ustl::Arc<VmCowPages> owner;
    std::array<VmCowPages::ReclaimItem, RECLAIM_BATCH_SIZE> items{};
    usize count = 0;
};

namespace {
    /// Maximum non-matching pages stepped past in a single shard list once an
    /// owner has been chosen, keeping shard spinlock hold time bounded while
    /// coalescing interleaved pages from a small set of active VMOs.
    constexpr usize MAX_OWNER_LOOKAHEAD = 16;
} // namespace

auto PageQueues::adopt_batch_locked(VmPage::List &list, usize const max_items,
                                    CandidateBatch *const out) -> bool {
    out->owner = {};
    out->count = 0;
    auto const cap = std::min(max_items, RECLAIM_BATCH_SIZE);
    if (cap == 0) {
        return false;
    }

    VmCowPages *target_owner = nullptr;
    usize skipped_other = 0;
    for (auto &page: list) {
        auto const &vmm = page.as<page::VmmBody>();
        if (vmm.owner == nullptr) {
            continue;
        }
        if (target_owner == nullptr) {
            auto adopted = ustl::Arc<VmCowPages>::try_adopt(vmm.owner);
            if (!adopted) {
                continue;
            }
            target_owner = vmm.owner;
            out->owner = std::move(adopted);
            out->items[0] = VmCowPages::ReclaimItem{.index = vmm.pgoff, .page = &page};
            out->count = 1;
            if (out->count >= cap) {
                break;
            }
            continue;
        }
        if (vmm.owner == target_owner) {
            out->items[out->count] = VmCowPages::ReclaimItem{.index = vmm.pgoff, .page = &page};
            out->count += 1;
            if (out->count >= cap) {
                break;
            }
            continue;
        }
        skipped_other += 1;
        if (skipped_other >= MAX_OWNER_LOOKAHEAD) {
            break;
        }
    }
    return out->count != 0;
}

auto PageQueues::current_shard_index() -> usize {
    return static_cast<usize>(Cpu::id()) % NUM_SHARDS;
}

auto PageQueues::oldest_reclaimable_batch(usize const max_items, CandidateBatch *const out)
    -> bool {
    constexpr auto RECLAIM_BASE = queue_index(QueueType::ReclaimableStart);
    out->owner = {};
    out->count = 0;
    auto const cap = std::min(max_items, RECLAIM_BATCH_SIZE);
    if (cap == 0) {
        return false;
    }

    while (true) {
        auto const lru = m_lrugen.load(std::memory_order_acquire);
        auto const mru = m_mrugen.load(std::memory_order_acquire);
        bool made_progress = false;
        bool restart_generations = false;

        for (auto gen = lru; gen <= mru && !restart_generations; ++gen) {
            auto const slot = reclaimable_queue(gen);
            auto const from = queue_index(slot);
            auto const start_shard = m_reclaim_cursor.load(std::memory_order_relaxed) % NUM_SHARDS;

            for (usize offset = 0; offset < NUM_SHARDS && !restart_generations; ++offset) {
                auto const shard_idx = (start_shard + offset) % NUM_SHARDS;
                auto &shard = m_shards[shard_idx];
                if (shard.sizes[from].load(std::memory_order_acquire) == 0) {
                    continue;
                }

                Guard guard{shard.lock, IrqSave};
                auto const cur_lru = m_lrugen.load(std::memory_order_acquire);
                if (gen < cur_lru) {
                    // A concurrent rotation folded this generation forward.
                    made_progress = true;
                    restart_generations = true;
                    break;
                }
                auto const cur_mru = m_mrugen.load(std::memory_order_acquire);

                auto &list = shard.queues[from];
                std::array<usize, NUM_RECLAIMABLE> added{};
                usize removed = 0;
                usize promoted = 0;
                VmCowPages *target_owner = nullptr;
                usize skipped_other = 0;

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
                        auto const target_gen = std::min(logical_gen, cur_mru);
                        auto const target_slot = reclaimable_queue(target_gen);
                        auto const to = queue_index(target_slot);
                        if (to != from) {
                            vmm.list_queue = std::to_underlying(target_slot);
                            shard.queues[to].splice(shard.queues[to].end(), list, page_it);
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
                    if (target_owner == nullptr) {
                        auto adopted = ustl::Arc<VmCowPages>::try_adopt(vmm.owner);
                        if (!adopted) {
                            continue;
                        }
                        target_owner = vmm.owner;
                        out->owner = std::move(adopted);
                        out->items[0] = VmCowPages::ReclaimItem{.index = vmm.pgoff, .page = &page};
                        out->count = 1;
                        if (out->count >= cap) {
                            break;
                        }
                        continue;
                    }
                    if (vmm.owner == target_owner) {
                        out->items[out->count] =
                            VmCowPages::ReclaimItem{.index = vmm.pgoff, .page = &page};
                        out->count += 1;
                        if (out->count >= cap) {
                            break;
                        }
                        continue;
                    }
                    skipped_other += 1;
                    if (skipped_other >= MAX_OWNER_LOOKAHEAD) {
                        break;
                    }
                }

                if (removed != 0) {
                    shard.sizes[from].fetch_sub(removed, std::memory_order_release);
                    for (usize s = 0; s < NUM_RECLAIMABLE; ++s) {
                        if (added[s] != 0) {
                            shard.sizes[RECLAIM_BASE + s].fetch_add(added[s],
                                                                    std::memory_order_release);
                        }
                    }
                }

                if (out->count != 0) {
                    m_reclaim_cursor.store((shard_idx + 1) % NUM_SHARDS, std::memory_order_relaxed);
                    return true;
                }
            }
        }

        if (!made_progress) {
            return false;
        }
    }
}

auto PageQueues::oldest_zero_fork_batch(usize const max_items, CandidateBatch *const out) -> bool {
    constexpr auto ZERO_IDX = queue_index(QueueType::AnonymousZeroFork);
    auto const start_shard = m_zero_fork_cursor.load(std::memory_order_relaxed) % NUM_SHARDS;
    for (usize offset = 0; offset < NUM_SHARDS; ++offset) {
        auto const shard_idx = (start_shard + offset) % NUM_SHARDS;
        auto &shard = m_shards[shard_idx];
        if (shard.sizes[ZERO_IDX].load(std::memory_order_acquire) == 0) {
            continue;
        }
        Guard guard{shard.lock, IrqSave};
        if (adopt_batch_locked(shard.queues[ZERO_IDX], max_items, out)) {
            m_zero_fork_cursor.store((shard_idx + 1) % NUM_SHARDS, std::memory_order_relaxed);
            return true;
        }
    }
    return false;
}

auto PageQueues::reclaim(usize const target_frames) -> usize {
    usize freed = 0;
    // Each page is looked at once at most. What stays is not on the ring, bar
    // a page that should never be there, which reclaim_pages() files as
    // anonymous; the bound does not rest on it.
    auto looks = count(PageKind::Reclaimable);
    while (freed < target_frames && looks != 0) {
        CandidateBatch batch;
        auto const want = std::min(target_frames - freed, RECLAIM_BATCH_SIZE);
        if (!oldest_reclaimable_batch(want, &batch)) {
            break;
        }
        if (batch.count >= looks) {
            looks = 0;
        } else {
            looks -= batch.count;
        }
        freed += batch.owner->reclaim_pages(
            ustl::views::Span<VmCowPages::ReclaimItem const>(batch.items.data(), batch.count));
        // |batch.owner| drops here with no queue lock held: its owner may be
        // dying, and its destructor takes the queue lock.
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
        CandidateBatch batch;
        auto const want = std::min(target_frames - freed, RECLAIM_BATCH_SIZE);
        if (!oldest_zero_fork_batch(want, &batch)) {
            break;
        }
        if (batch.count >= looks) {
            looks = 0;
        } else {
            looks -= batch.count;
        }
        freed += batch.owner->dedup_zero_pages(
            ustl::views::Span<VmCowPages::ReclaimItem const>(batch.items.data(), batch.count));
    }
    if (freed != 0) {
        PmZone::drain_local_all_zones();
    }
    return freed;
}

auto PageQueues::harvest_accessed() -> usize {
    if (count(PageKind::Reclaimable) == 0) {
        return 0;
    }
    auto const cleared = VmCowPages::harvest_all_reclaimable_accessed(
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
    auto any_reclaimable = false;
    for (usize i = 0; i < num_pages; ++i) {
        if (mark_accessed_at(&first[i], mru)) {
            any_reclaimable = true;
        }
    }
    return any_reclaimable;
}

auto PageQueues::age_of(VmPage const &page) const -> usize {
    Guard guard{m_aging_lock};
    auto const raw = load_logical(page.as<page::VmmBody>());
    DEBUG_ASSERT(decode_kind(raw) == PageKind::Reclaimable,
                 "the age of a page that is not reclaimable");
    auto const lru = m_lrugen.load(std::memory_order_relaxed);
    auto const mru = m_mrugen.load(std::memory_order_relaxed);
    auto const gen = std::clamp(decode_gen(raw), lru, mru);
    return static_cast<usize>(mru - gen);
}

auto PageQueues::next_rotation_due() const -> TimePoint<> {
    Guard guard{m_aging_lock};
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
    set_queue_backlink(page, object, pgoff, QueueType::Pinned, PageKind::Pinned, false);
}

auto PageQueues::set_anonymous(VmPage *page, VmCowPages *object, PgOff pgoff) -> void {
    set_queue_backlink(page, object, pgoff, QueueType::Anonymous, PageKind::Anonymous, false);
}

auto PageQueues::set_anonymous_zero_fork(VmPage *page, VmCowPages *object, PgOff pgoff) -> void {
    set_queue_backlink(page, object, pgoff, QueueType::AnonymousZeroFork,
                       PageKind::AnonymousZeroFork, false);
}

auto PageQueues::set_reclaimable(VmPage *page, VmCowPages *object, PgOff pgoff) -> void {
    set_queue_backlink(page, object, pgoff, QueueType::ReclaimableStart, PageKind::Reclaimable,
                       true);
}

auto PageQueues::set_pager_dirty(VmPage *page, VmCowPages *object, PgOff pgoff) -> void {
    set_queue_backlink(page, object, pgoff, QueueType::PagerDirty, PageKind::PagerDirty, false);
}

auto PageQueues::set_owner(VmPage *page, VmCowPages *object, PgOff pgoff) -> void {
    auto &vmm = page->as<page::VmmBody>();
    auto const shard_tag = vmm.list_shard_plus_one;
    if (shard_tag == 0) {
        return;
    }
    auto &shard = m_shards[shard_tag - 1];
    Guard guard{shard.lock, IrqSave};
    if (QueueType::None == QueueType(vmm.list_queue)) {
        return;
    }
    // Under the shard lock a reclaimer reads the backlink with: it must see
    // the old owner or the new one, never half of each.
    vmm.owner = object;
    vmm.pgoff = pgoff;
}

auto PageQueues::kind_of(VmPage const &page) const -> PageKind {
    auto const raw = load_logical(page.as<page::VmmBody>());
    return decode_kind(raw);
}

auto PageQueues::count(PageKind const kind) const -> usize {
    auto const sum_slot = [this](usize const idx) {
        usize total = 0;
        for (auto const &shard: m_shards) {
            total += shard.sizes[idx].load(std::memory_order_relaxed);
        }
        return total;
    };
    switch (kind) {
        case PageKind::None:
            return 0;
        case PageKind::Pinned:
            return sum_slot(queue_index(QueueType::Pinned));
        case PageKind::Anonymous:
            return sum_slot(queue_index(QueueType::Anonymous));
        case PageKind::AnonymousZeroFork:
            return sum_slot(queue_index(QueueType::AnonymousZeroFork));
        case PageKind::PagerDirty:
            return sum_slot(queue_index(QueueType::PagerDirty));
        case PageKind::Reclaimable:
            break;
    }
    usize total = 0;
    for (auto const &shard: m_shards) {
        for (auto i = queue_index(QueueType::ReclaimableStart);
             i <= queue_index(QueueType::ReclaimableEnd); ++i) {
            total += shard.sizes[i].load(std::memory_order_relaxed);
        }
    }
    return total;
}

auto PageQueues::generation_count(usize const age) const -> usize {
    if (age >= NUM_RECLAIMABLE) {
        return 0;
    }
    Guard guard{m_aging_lock};
    auto const lru = m_lrugen.load(std::memory_order_relaxed);
    auto const mru = m_mrugen.load(std::memory_order_relaxed);
    if (age > mru - lru) {
        return 0;
    }
    auto const idx = queue_index(reclaimable_queue(mru - age));
    usize total = 0;
    for (auto const &shard: m_shards) {
        total += shard.sizes[idx].load(std::memory_order_relaxed);
    }
    return total;
}

auto PageQueues::remove(VmPage *page) -> void {
    auto &vmm = page->as<page::VmmBody>();
    auto const shard_tag = vmm.list_shard_plus_one;
    if (shard_tag == 0) {
        atomic_logical(vmm).store(encode_logical(PageKind::None, 0), std::memory_order_release);
        return;
    }

    auto &shard = m_shards[shard_tag - 1];
    Guard guard{shard.lock, IrqSave};

    // Clear logical_queue first so any concurrent lock-free mark_accessed()
    // stops immediately and cannot revive a frame that is leaving the queues.
    atomic_logical(vmm).store(encode_logical(PageKind::None, 0), std::memory_order_release);
    dequeue_locked(shard, page);

    // Drop the backlink and shard tag. A frame on its way back to the buddy
    // allocator keeps this payload until the next become(), so leaving the
    // owner pointer behind would hand the next reader a stale VmCowPages.
    vmm.list_shard_plus_one = 0;
    vmm.owner = nullptr;
    vmm.pgoff = 0;
}

auto PageQueues::remove_batch(ustl::views::Span<VmPage *const> const pages) -> void {
    usize i = 0;
    while (i < pages.size()) {
        auto *const first = pages[i];
        auto &first_vmm = first->as<page::VmmBody>();
        auto const shard_tag = first_vmm.list_shard_plus_one;
        if (shard_tag == 0) {
            atomic_logical(first_vmm).store(encode_logical(PageKind::None, 0),
                                            std::memory_order_release);
            i += 1;
            continue;
        }

        auto &shard = m_shards[shard_tag - 1];
        Guard guard{shard.lock, IrqSave};
        std::array<usize, NUM_QUEUES> removed_counts{};

        while (i < pages.size()) {
            auto *const page = pages[i];
            auto &vmm = page->as<page::VmmBody>();
            if (vmm.list_shard_plus_one != shard_tag) {
                break;
            }
            atomic_logical(vmm).store(encode_logical(PageKind::None, 0), std::memory_order_release);
            auto const type = QueueType(vmm.list_queue);
            if (QueueType::None != type) {
                page->unlink();
                vmm.list_queue = std::to_underlying(QueueType::None);
                removed_counts[queue_index(type)] += 1;
            }
            vmm.list_shard_plus_one = 0;
            vmm.owner = nullptr;
            vmm.pgoff = 0;
            i += 1;
        }

        for (usize q = 0; q < NUM_QUEUES; ++q) {
            if (removed_counts[q] != 0) {
                shard.sizes[q].fetch_sub(removed_counts[q], std::memory_order_release);
            }
        }
    }
}

auto PageQueues::set_queue_backlink(VmPage *page, VmCowPages *object, PgOff pgoff, QueueType slot,
                                    PageKind const kind, bool const use_mru_gen) -> void {
    auto &vmm = page->as<page::VmmBody>();
    usize shard_idx = 0;
    if (vmm.list_shard_plus_one != 0) {
        shard_idx = static_cast<usize>(vmm.list_shard_plus_one - 1);
    } else {
        shard_idx = current_shard_index();
    }
    auto &shard = m_shards[shard_idx];

    Guard guard{shard.lock, IrqSave};
    // Vacate the hook first using list_queue (not logical_queue), so any
    // concurrent lock-free generation bump never corrupts shard.sizes[].
    dequeue_locked(shard, page);

    u64 gen = 0;
    if (use_mru_gen) {
        // Loaded inside shard.lock so a concurrent rotation cannot advance
        // m_lrugen past |gen| until this lock is released.
        gen = m_mrugen.load(std::memory_order_acquire);
        slot = reclaimable_queue(gen);
    }

    vmm.pgoff = pgoff;
    vmm.owner = object;
    vmm.list_queue = std::to_underlying(slot);
    vmm.list_shard_plus_one = static_cast<u8>(shard_idx + 1);

    auto const index = queue_index(slot);
    shard.queues[index].push_back(*page);
    shard.sizes[index].fetch_add(1, std::memory_order_release);

    // Publish logical_queue last: if the new kind is non-reclaimable this
    // overwrites any racing mark_accessed() CAS; if reclaimable, the page is
    // already linked and counted before mark_accessed() can observe it.
    atomic_logical(vmm).store(encode_logical(kind, gen), std::memory_order_release);
}

auto PageQueues::dequeue_locked(Shard &shard, VmPage *page) -> void {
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
    shard.sizes[queue_index(type)].fetch_sub(1, std::memory_order_release);
}

auto PageQueues::mark_accessed_at(VmPage *const page, u64 const mru) -> bool {
    auto *const vmm = page->try_as<page::VmmBody>();
    if (vmm == nullptr) {
        return false;
    }
    auto logical = atomic_logical(*vmm);
    auto current = logical.load(std::memory_order_acquire);
    while (decode_kind(current) == PageKind::Reclaimable) {
        if (decode_gen(current) >= mru) {
            return true;
        }
        auto const desired = encode_logical(PageKind::Reclaimable, mru);
        if (logical.compare_exchange_weak(current, desired, std::memory_order_acq_rel,
                                          std::memory_order_acquire)) {
            return true;
        }
    }
    return false;
}

auto PageQueues::mark_accessed(VmPage *const page) -> void {
    auto const mru = m_mrugen.load(std::memory_order_acquire);
    // Callers on software VMO paths do not act on whether |page| was reclaimable.
    auto _ = mark_accessed_at(page, mru);
}

auto PageQueues::rotate_reclaimable_queues(AgeReason const reason) -> void {
    constexpr auto RECLAIM_BASE = queue_index(QueueType::ReclaimableStart);
    Guard aging_guard{m_aging_lock};

    auto const lru = m_lrugen.load(std::memory_order_relaxed);
    auto const mru = m_mrugen.load(std::memory_order_relaxed);
    if ((mru - lru) + 1 < NUM_RECLAIMABLE) {
        m_mrugen.store(mru + 1, std::memory_order_release);
        m_last_age_time = time::SteadyClock::now();
        log::trace("mm: page queues aged ({}), generations {}..{}", to_string(reason), lru,
                   mru + 1);
        return;
    }

    // The ring is full: drain the oldest slot across every shard in bounded
    // batches so no shard spinlock is held for an unbounded walk. Because the
    // ring is full, set_reclaimable() inserts into |mru| != |lru|, so once a
    // shard's oldest slot is empty it stays empty until m_mrugen advances.
    auto const older = reclaimable_queue(lru);
    auto const from = queue_index(older);
    auto const next_gen = lru + 1;
    auto const next_slot = reclaimable_queue(next_gen);
    auto const to_next = queue_index(next_slot);

    for (auto &shard: m_shards) {
        while (shard.sizes[from].load(std::memory_order_acquire) != 0) {
            Guard guard{shard.lock, IrqSave};
            auto &source = shard.queues[from];
            auto &target_next = shard.queues[to_next];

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
                if (logical_gen <= lru) {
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
                shard.queues[to].splice(shard.queues[to].end(), source, it);
                added[to - RECLAIM_BASE] += 1;
                removed += 1;
                it = next_it;
            }

            if (cold_run != 0) {
                target_next.splice(target_next.end(), source, source.begin(), it, cold_run);
                added[to_next - RECLAIM_BASE] += cold_run;
            }

            if (removed != 0) {
                shard.sizes[from].fetch_sub(removed, std::memory_order_release);
                for (usize s = 0; s < NUM_RECLAIMABLE; ++s) {
                    if (added[s] != 0) {
                        shard.sizes[RECLAIM_BASE + s].fetch_add(added[s],
                                                                std::memory_order_release);
                    }
                }
            }

            if (source.empty()) {
                DEBUG_ASSERT(shard.sizes[from].load(std::memory_order_relaxed) == 0,
                             "oldest slot empty while size counter is non-zero");
                break;
            }
        }
    }

    // Publish m_lrugen before m_mrugen so oldest_reclaimable() never observes
    // a wrapped m_mrugen slot while still believing the old lru is live.
    m_lrugen.store(next_gen, std::memory_order_release);
    m_mrugen.store(mru + 1, std::memory_order_release);
    m_last_age_time = time::SteadyClock::now();
    log::trace("mm: page queues aged ({}), generations {}..{}", to_string(reason), next_gen,
               mru + 1);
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
    GKTL_INIT_HOOK(PageAging, start_page_aging, gktl::InitLevel::KernelThreads);
} // namespace

} // namespace ours::mm
