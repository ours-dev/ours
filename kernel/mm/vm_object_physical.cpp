#include <ours/mm/memmap.hpp>
#include <ours/mm/vm_object_physical.hpp>

#include <algorithm>

#include <heap/new.hpp>

namespace ours::mm {
VmObjectPhysical::VmObjectPhysical(std::span<PhysRun const> const runs, usize const size,
                                   CachePolicy const cache_policy)
    : Base(gktl::magic<Self>(), Type::Physical, cache_policy, size), m_num_runs(runs.size()) {
    std::ranges::copy(runs, m_runs.begin());
}

auto VmObjectPhysical::create(PhysAddr base, usize size, CachePolicy const cache_policy,
                              ustl::Arc<Self> *out) -> Status {
    auto const run = PhysRun{.base = base, .size = size};
    return create(std::span{&run, 1}, cache_policy, out);
}

auto VmObjectPhysical::create(std::span<PhysRun const> runs, CachePolicy const cache_policy,
                              ustl::Arc<Self> *out) -> Status {
    if (runs.empty() || runs.size() > MAX_RUNS) {
        return Status::InvArgs;
    }

    auto total = usize{0};
    for (auto const &run: runs) {
        if (run.size == 0 || run.base == PhysAddr{} ||
            run.size > ~usize{0} - std::to_underlying(run.base) || run.size > ~usize{0} - total) {
            return Status::InvArgs;
        }
        total += run.size;
    }

    auto self = new (ALLOC_KERNEL) VmObjectPhysical(runs, total, cache_policy);
    if (!self) {
        return Status::OutOfMem;
    }

    *out = ustl::Arc<Self>::adopt(self);
    return Status::Ok;
}

auto VmObjectPhysical::locate(usize const offset) const -> ustl::Option<Located> {
    // |start| is where the run under the cursor begins in the object. A run is passed only when
    // |offset| lies at or past its end, so |offset| is never before |start| and the difference
    // cannot wrap.
    auto start = usize{0};
    for (auto const &run: std::span{m_runs}.first(m_num_runs)) {
        auto const into = offset - start;
        if (into < run.size) {
            return ustl::some(Located{.phys = run.base + into, .available = run.size - into});
        }
        start += run.size;
    }
    return ustl::NONE;
}

} // namespace ours::mm
