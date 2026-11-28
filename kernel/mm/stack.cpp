#include <ours/assert.hpp>
#include <ours/mm/stack.hpp>
#include <ours/mm/vm_area.hpp>
#include <ours/mm/vm_aspace.hpp>
#include <ours/mm/vm_object_paged.hpp>

#include <logz4/log.hpp>

namespace ours::mm {
extern char const KERNEL_STACK[] LINK_NAME("KERNEL_STACK");
extern char const KERNEL_STACK_END[] LINK_NAME("KERNEL_STACK_END");

Stack::Stack() : m_stack(), m_base{}, m_size(0) {}

Stack::~Stack() {
    if (m_stack) {
        auto rvma = VmAspace::kernel_aspace()->root_vma();
        DEBUG_ASSERT(rvma);
        // Unlinks the mapping from the kernel root VMA so the mapping, its
        // page tables, its VA range, and its pinned backing pages are freed
        // once m_stack is cleared below.
        auto _ = rvma->destroy_child(*m_stack);
        m_stack = {};
    }
    m_base = {};
    m_size = 0;
}

INIT_CODE
auto Stack::init_first() -> void {
    DEBUG_ASSERT(!m_stack && m_size == 0, "Stack initialized twice");
    m_base = VirtAddr{reinterpret_cast<usize>(KERNEL_STACK)};
    m_size = static_cast<usize>(KERNEL_STACK_END - KERNEL_STACK);
}

auto Stack::init(usize size) -> Status {
    DEBUG_ASSERT(!m_stack && m_size == 0, "Stack initialized twice");

    ustl::Arc<VmObjectPaged> vmo;
    auto status = VmObjectPaged::create(ALLOC_KERNEL, size, VmoFlags::Pinned, &vmo);
    if (Status::Ok != status) {
        log::trace("Failed to allocate a kernel stack, size={}", size);
        return status;
    }
    vmo->set_name("k-stack");

    auto rvma = VmAspace::kernel_aspace()->root_vma();
    DEBUG_ASSERT(rvma);

    // Every page must be the stack's own and mapped before the stack is used.
    auto mapping = rvma->map_vmo(
        VirtAddr::Anywhere, size, 0, MmuFlags::Readable | MmuFlags::Writable,
        VmaFlags::Read | VmaFlags::Write, ustl::move(vmo), MapOptions::Commit, "k-stack-mapping");
    if (mapping.is_err()) {
        return mapping.unwrap_err();
    }

    m_stack = ustl::move(mapping).unwrap();
    m_base = m_stack->base();
    m_size = m_stack->size();

    log::trace("Allocated Kernel stack:[{:X}, {:X})", m_base, top());
    return Status::Ok;
}

} // namespace ours::mm
