#include <ours/assert.hpp>
#include <ours/mm/stack.hpp>
#include <ours/mm/vm_area.hpp>
#include <ours/mm/vm_aspace.hpp>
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
        // Unlinks the area from the kernel root VMA so its mapping, the
        // mapping's page tables and pinned backing pages, and the VA range,
        // the guard's included, are freed once m_area is cleared below.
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

    // An area of its own keeps the guard empty: the root VMA places nothing
    // inside it, and the stack is all that is ever mapped in it.
    constexpr auto PERMS = VmaFlags::Read | VmaFlags::Write;
    ustl::Arc<VmArea> area;
    status = rvma->create_subvma(VirtAddr::Anywhere, GUARD_SIZE + size,
                                 PERMS | VmaFlags::CanMapSpecific, "k-stack", &area);
    if (Status::Ok != status) {
        return status;
    }

    // Every page must be the stack's own and mapped before the stack is used.
    auto mapping =
        area->map_vmo(area->base() + GUARD_SIZE, size, 0, MmuFlags::Readable | MmuFlags::Writable,
                      PERMS, ustl::move(vmo), MapOptions::Commit, "k-stack-mapping");
    if (mapping.is_err()) {
        auto _ = rvma->destroy_child(*area);
        return mapping.unwrap_err();
    }

    m_area = ustl::move(area);
    m_base = (*mapping)->base();
    m_size = (*mapping)->size();

    log::trace("Allocated Kernel stack:[{:X}, {:X})", m_base, top());
    return Status::Ok;
}

auto Stack::guards(VirtAddr const addr) const -> bool {
    return m_area && addr >= m_area->base() && addr < m_base;
}

} // namespace ours::mm
