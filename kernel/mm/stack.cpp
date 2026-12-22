#include <ours/assert.hpp>
#include <ours/mm/stack.hpp>
#include <ours/mm/vm_area.hpp>
#include <ours/mm/vm_aspace.hpp>
#include <ours/mm/vm_mapping.hpp>
#include <ours/mm/vm_object_paged.hpp>

#include <logz4/log.hpp>

namespace ours::mm {
extern char const KERNEL_STACK[] LINK_NAME("KERNEL_STACK");
extern char const KERNEL_STACK_END[] LINK_NAME("KERNEL_STACK_END");

Stack::Stack() : m_area(), m_base{}, m_size(0) {}

Stack::~Stack() {
    if (m_area) {
        auto rvma = VmAspace::kernel_aspace()->root_vma();
        DEBUG_ASSERT(rvma);
        // Unlinks the area from the kernel root VMA, with the mapping under it,
        // so the mapping, its page tables, the VA range and the pinned backing
        // pages are freed once m_area is cleared below.
        auto _ = rvma->destroy_child(*m_area);
        m_area = {};
    }
    m_base = {};
    m_size = 0;
}

INIT_CODE
auto Stack::init_first() -> void {
    DEBUG_ASSERT(!m_area && m_size == 0, "Stack initialized twice");
    m_base = VirtAddr{reinterpret_cast<usize>(KERNEL_STACK)};
    m_size = static_cast<usize>(KERNEL_STACK_END - KERNEL_STACK);
}

auto Stack::init(usize size) -> Status {
    DEBUG_ASSERT(!m_area && m_size == 0, "Stack initialized twice");

    ustl::Arc<VmObjectPaged> vmo;
    auto status = VmObjectPaged::create(ALLOC_KERNEL, size, VmoFlags::Pinned, &vmo);
    if (Status::Ok != status) {
        log::trace("Failed to allocate a kernel stack, size={}", size);
        return status;
    }
    vmo->set_name("k-stack");

    auto rvma = VmAspace::kernel_aspace()->root_vma();
    DEBUG_ASSERT(rvma);

    // The stack lives in an area of its own, one page longer than itself. The
    // page at the bottom of the area is never mapped, and nothing else can be
    // placed there.
    ustl::Arc<VmArea> area;
    status = rvma->create_subvma(VirtAddr::Anywhere, size + PAGE_SIZE,
                                 VmaFlags::Read | VmaFlags::Write | VmaFlags::CanMapSpecific,
                                 "k-stack", &area);
    if (Status::Ok != status) {
        return status;
    }

    // Every page must be the stack's own and mapped before the stack is used.
    auto mapping = area->map_vmo(
        area->base() + PAGE_SIZE, size, 0, MmuFlags::Readable | MmuFlags::Writable,
        VmaFlags::Read | VmaFlags::Write, ustl::move(vmo), MapOptions::Commit, "k-stack-mapping");
    if (mapping.is_err()) {
        auto _ = rvma->destroy_child(*area);
        return mapping.unwrap_err();
    }

    m_base = (*mapping)->base();
    m_size = (*mapping)->size();
    m_area = ustl::move(area);

    log::trace("Allocated Kernel stack:[{:X}, {:X})", m_base, top());
    return Status::Ok;
}

} // namespace ours::mm
