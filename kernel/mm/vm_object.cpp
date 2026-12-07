#include <ours/mm/vm_aspace.hpp>
#include <ours/mm/vm_mapping.hpp>
#include <ours/mm/vm_object.hpp>

namespace ours::mm {
VmObject::VmObject(u32 magic, Type type, Flags vmof, sync::Mutex &lock)
    : m_canary(magic), m_lock(lock), m_type(type), m_flags(vmof & Flags::Resizable), m_mappings() {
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
} // namespace ours::mm
