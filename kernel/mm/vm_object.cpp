#include <ours/mm/vm_aspace.hpp>
#include <ours/mm/vm_mapping.hpp>
#include <ours/mm/vm_object.hpp>

namespace ours::mm {
VmObject::VmObject(u32 const magic, Type const type, CachePolicy const cache_policy,
                   usize const size)
    : m_canary(magic), m_size(size), m_type(type), m_cache_policy(cache_policy), m_mappings() {
    DEBUG_ASSERT(type == Type::Paged || type == Type::Physical);
}

auto VmObject::set_cache_policy(CachePolicy const policy) -> Status {
    if (m_type == Type::Paged && policy != CachePolicy::Cached) {
        return Status::NotSupported;
    }
    Guard guard{m_mappings_lock};
    if (!m_mappings.empty()) {
        return Status::BadState;
    }
    m_cache_policy.store(policy, std::memory_order_relaxed);
    return Status::Ok;
}

auto VmObject::range_change(usize const offset, usize const len, RangeOp const op,
                            TlbShootdownBatch &batch) -> void {
    Guard guard{m_mappings_lock};
    for (auto &mapping: m_mappings) {
        mapping.range_change_locked_object(*this, offset, len, op, batch);
    }
}

auto VmObject::harvest_mappings(usize const offset, usize const len, AccessedVisitor const visit,
                                void *const context, TlbShootdownBatch &batch) -> usize {
    Guard guard{m_mappings_lock};
    usize cleared = 0;
    for (auto &mapping: m_mappings) {
        cleared +=
            mapping.harvest_accessed_locked_object(*this, offset, len, visit, context, batch);
    }
    return cleared;
}

auto VmObject::has_mappings() const -> bool {
    Guard guard{m_mappings_lock};
    return !m_mappings.empty();
}
} // namespace ours::mm
