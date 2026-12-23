#include <ours/mm/vm_aspace.hpp>
#include <ours/mm/vm_mapping.hpp>
#include <ours/mm/vm_object.hpp>

namespace ours::mm {
VmObject::VmObject(u32 magic, Type type, Flags vmof, lockdep::Lock<sync::Mutex> &lock,
                   LockOrder const lock_order)
    : m_canary(magic)
    , m_lock(lock)
    , m_lock_order(lock_order)
    , m_type(type)
    // The view flags the object itself answers for. Pinned and LargePages belong to the backing
    // pages, which a paged object's VmCowPages keeps.
    , m_flags(vmof & (Flags::Resizable | Flags::Cached))
    , m_mappings() {
    DEBUG_ASSERT(type == Type::Paged || type == Type::Physical);
}

auto VmObject::range_change_locked(usize const offset, usize const len, RangeOp const op) -> void {
    TlbShootdownBatch batch;
    range_change_locked(offset, len, op, batch);
    batch.flush();
}

auto VmObject::range_change_locked(usize const offset, usize const len, RangeOp const op,
                                   TlbShootdownBatch &batch) -> void {
    for (auto &mapping: m_mappings) {
        mapping.range_change_locked_object(*this, offset, len, op, batch);
    }
}

auto VmObject::harvest_mappings_locked(usize const offset, usize const len,
                                       AccessedVisitor const visit, void *const context,
                                       TlbShootdownBatch &batch) -> usize {
    usize cleared = 0;
    for (auto &mapping: m_mappings) {
        cleared +=
            mapping.harvest_accessed_locked_object(*this, offset, len, visit, context, batch);
    }
    return cleared;
}
} // namespace ours::mm
