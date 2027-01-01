#include <ours/assert.hpp>
#include <ours/mm/protection_ranges.hpp>

#include <ustl/mem/align.hpp>

namespace ours::mm {
auto ProtectionRanges::init(VirtAddr const base, usize const size, MmuFlags const mmuf) -> Status {
    if (size == 0 || size > ~usize{0} - std::to_underlying(base)) {
        return Status::InvArgs;
    }
    DEBUG_ASSERT(ustl::is_aligned(base, PAGE_SIZE));
    DEBUG_ASSERT(ustl::is_aligned(size, PAGE_SIZE));

    m_regions.clear();
    m_base = base;
    m_end = base + size;
    m_default_flags = mmuf;
    return Status::Ok;
}

auto ProtectionRanges::update(VirtAddr const base, usize const size, MmuFlags const mmuf)
    -> Status {
    auto pending = prepare_update(base, size, mmuf);
    if (pending.is_err()) {
        return pending.unwrap_err();
    }
    pending.unwrap().commit();
    return Status::Ok;
}

auto ProtectionRanges::prepare_update(VirtAddr const base, usize const size, MmuFlags const mmuf)
    -> ustl::Result<PendingUpdate, Status> {
    DEBUG_ASSERT(m_base < m_end, "update before init");

    if (size == 0 || size > ~usize{0} - std::to_underlying(base)) {
        return ustl::err(Status::InvArgs);
    }
    auto const end = base + size;
    if (base < m_base || end > m_end) {
        return ustl::err(Status::InvArgs);
    }

    if (m_regions.empty()) {
        // Uniform single-regime fast path: a no-op or full-window rewrite needs
        // no B-tree allocation at all.
        if (mmuf == m_default_flags || (base == m_base && end == m_end)) {
            return ustl::ok(PendingUpdate{this, base, end, mmuf});
        }

        // Materialize the initial tiling and the requested boundary splits, all
        // still carrying m_default_flags until commit(). Any OOM resets back to
        // inline mode with zero leaked nodes.
        if (m_regions.insert(Region{m_base, m_default_flags}).is_err()) {
            m_regions.clear();
            return ustl::err(Status::OutOfMem);
        }
        if (base > m_base && m_regions.insert(Region{base, m_default_flags}).is_err()) {
            m_regions.clear();
            return ustl::err(Status::OutOfMem);
        }
        if (end < m_end && m_regions.insert(Region{end, m_default_flags}).is_err()) {
            m_regions.clear();
            return ustl::err(Status::OutOfMem);
        }
        return ustl::ok(PendingUpdate{this, base, end, mmuf});
    }

    // Multi-region mode: split the right boundary first, then the left.
    // Because regions store only |base|, inserting a split key automatically
    // truncates the preceding region without mutating an invalidated iterator.
    if (end < m_end) {
        auto b = region_containing(end - 1);
        if (region_end(b) > end && b->mmuf != mmuf) {
            auto split = m_regions.insert(Region{end, b->mmuf});
            if (split.is_err()) {
                return ustl::err(Status::OutOfMem);
            }
            DEBUG_ASSERT(split.unwrap().second, "the end boundary already exists");
        }
    }

    if (base > m_base) {
        auto a = region_containing(base);
        if (a->base < base && a->mmuf != mmuf) {
            auto split = m_regions.insert(Region{base, a->mmuf});
            if (split.is_err()) {
                coalesce_boundary(end);
                collapse_if_single();
                return ustl::err(Status::OutOfMem);
            }
            DEBUG_ASSERT(split.unwrap().second, "the base boundary already exists");
        }
    }

    return ustl::ok(PendingUpdate{this, base, end, mmuf});
}

auto ProtectionRanges::narrow(VirtAddr const base, usize const size) -> void {
    auto const end = base + size;
    DEBUG_ASSERT(size != 0 && base >= m_base && end <= m_end, "narrowed past the window");

    if (!m_regions.empty()) {
        while (true) {
            auto const past = m_regions.lower_bound(end);
            if (past.is_none()) {
                break;
            }
            m_regions.erase(past.value());
        }
        auto const first = region_containing(base)->base;
        while (m_regions.begin()->base != first) {
            m_regions.erase(m_regions.begin());
        }
        // The first region keeps its place in the order, whatever its key: it has
        // none before it, and the next one starts behind |base|.
        m_regions.begin()->base = base;
    }
    m_base = base;
    m_end = end;
    collapse_if_single();
}

auto ProtectionRanges::copy_window(VirtAddr const base, usize const size) const
    -> ustl::Result<ProtectionRanges, Status> {
    auto copy = ProtectionRanges{m_regions.get_allocator()};
    if (auto const status = copy.init(base, size, flags_at(base)); Status::Ok != status) {
        return ustl::err(status);
    }

    auto enumerator = make_enumerator(base, size);
    auto const first = enumerator.next();
    if (first.size == size) {
        return ustl::ok(ustl::move(copy));
    }
    for (auto region = first; region; region = enumerator.next()) {
        if (copy.m_regions.insert(Region{region.base, region.mmuf}).is_err()) {
            return ustl::err(Status::OutOfMem);
        }
    }
    return ustl::ok(ustl::move(copy));
}

auto ProtectionRanges::apply_update(VirtAddr const base, VirtAddr const end, MmuFlags const mmuf)
    -> void {
    if (m_regions.empty()) {
        if (base == m_base && end == m_end) {
            m_default_flags = mmuf;
        }
        return;
    }

    // Anchor at the region containing |base| (if its base < |base|, prepare_update
    // left it unsplit only because it already carries |mmuf|), overwrite its
    // flags, and erase every strictly interior region in (keep_base, end).
    auto first = region_containing(base);
    DEBUG_ASSERT(first->base == base || first->mmuf == mmuf,
                 "left boundary was not split before apply_update");
    first->mmuf = mmuf;
    VirtAddr const keep_base = first->base;

    while (true) {
        auto next = m_regions.upper_bound(keep_base);
        if (next.is_none() || next.value()->base >= end) {
            break;
        }
        m_regions.erase(next.value()->base);
    }

    // Merge locally with immediate neighbours only (O(log N)): check the right
    // neighbour first (at or after |end|), then the left neighbour of keep_base.
    auto right = m_regions.upper_bound(keep_base);
    if (right.is_some() && right.value()->mmuf == mmuf) {
        m_regions.erase(right.value()->base);
    }
    coalesce_boundary(keep_base);
    collapse_if_single();
}

auto ProtectionRanges::abort_update(VirtAddr const base, VirtAddr const end) -> void {
    if (m_regions.empty()) {
        return;
    }
    coalesce_boundary(base);
    coalesce_boundary(end);
    collapse_if_single();
}

auto ProtectionRanges::coalesce_boundary(VirtAddr const boundary) -> void {
    if (m_regions.empty() || boundary <= m_base || boundary >= m_end) {
        return;
    }
    auto found = m_regions.find(boundary);
    if (found.is_none()) {
        return;
    }
    auto iter = found.value();
    if (iter == m_regions.begin()) {
        return;
    }
    auto prev = iter;
    --prev;
    if (prev->mmuf == iter->mmuf) {
        m_regions.erase(boundary);
    }
}

auto ProtectionRanges::collapse_if_single() -> void {
    if (m_regions.empty()) {
        return;
    }
    auto first = m_regions.begin();
    auto next = first;
    ++next;
    if (next == m_regions.end()) {
        m_default_flags = first->mmuf;
        m_regions.clear();
    }
}

auto ProtectionRanges::make_enumerator(VirtAddr const base, usize const size) const -> Enumerator {
    DEBUG_ASSERT(m_base < m_end, "make_enumerator before init");
    DEBUG_ASSERT(size <= ~usize{0} - std::to_underlying(base), "range overflows address space");
    auto const end = base + size;
    DEBUG_ASSERT(base >= m_base && end <= m_end, "range escapes the window");

    if (m_regions.empty()) {
        return Enumerator{base, end, m_default_flags};
    }
    if (size == 0) {
        return Enumerator{m_regions.end(), m_regions.end(), m_end, base, end};
    }
    return Enumerator{region_containing(base), m_regions.end(), m_end, base, end};
}

auto ProtectionRanges::validate() const -> void {
    if (m_base == m_end) {
        DEBUG_ASSERT(m_regions.empty(), "uninitialized tracker holds regions");
        return;
    }
    DEBUG_ASSERT(m_base < m_end, "inverted window");
    if (m_regions.empty()) {
        return;
    }

    auto current = m_regions.begin();
    DEBUG_ASSERT(current->base == m_base, "regions do not reach the window start");
    [[maybe_unused]]
    usize count = 0;
    for (; current != m_regions.end(); ++current) {
        count += 1;
        DEBUG_ASSERT(current->base < m_end, "region starts at or past window end");
        if (current != m_regions.begin()) {
            auto previous = current;
            --previous;
            DEBUG_ASSERT(previous->base < current->base, "regions out of order or duplicate");
            DEBUG_ASSERT(previous->mmuf != current->mmuf, "uncoalesced equal-flag neighbours");
        }
    }
    DEBUG_ASSERT(count >= 2, "single-regime tracker was not collapsed to inline mode");
    (void)count;
}

auto ProtectionRanges::region_containing(VirtAddr const addr) -> RegionTree::iterator {
    auto successor = m_regions.upper_bound(addr);
    if (successor.is_none()) {
        auto last = m_regions.end();
        --last;
        return last;
    }

    auto region = successor.value();
    --region;
    return region;
}

auto ProtectionRanges::region_containing(VirtAddr const addr) const -> RegionTree::const_iterator {
    auto successor = m_regions.upper_bound(addr);
    if (successor.is_none()) {
        auto last = m_regions.end();
        --last;
        return last;
    }

    auto region = successor.value();
    --region;
    return region;
}

} // namespace ours::mm
