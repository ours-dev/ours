/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
//
// KernelStack.KeepsAnUnmappedPageBelowIt: a kernel stack owns the page below its lowest byte and
// maps nothing there, so running off the bottom faults at the first write instead of writing into
// whatever was placed next to it.
//
// Why an in-kernel test: a kernel stack is a mapping in the kernel address space, which only a
// booted kernel has and no program can ask about.
#include <ours/mm/stack.hpp>
#include <ours/mm/vm_area.hpp>
#include <ours/mm/vm_aspace.hpp>
#include <ours/mm/vm_mapping.hpp>
#include <ours/mm/vm_object_paged.hpp>

#include <ktest/ktest.hpp>

namespace ours {
namespace {

    KTEST(KernelStack, KeepsAnUnmappedPageBelowIt) {
        mm::Stack stack;
        ASSERT_EQ(stack.init(), Status::Ok);
        auto const below = stack.base() - PAGE_SIZE;
        auto aspace = mm::VmAspace::kernel_aspace();

        ustl::Arc<mm::VmMapping> found;
        EXPECT_TRUE(aspace->find_mapping(below, &found) != Status::Ok,
                    "nothing is mapped below the stack");

        ustl::Arc<mm::VmObjectPaged> vmo;
        ASSERT_EQ(mm::VmObjectPaged::create(mm::ALLOC_KERNEL, PAGE_SIZE, mm::VmoFlags::Lazy, &vmo),
                  Status::Ok);
        auto root = aspace->root_vma();
        auto squatter =
            root->map_vmo(below, PAGE_SIZE, 0, mm::MmuFlags::Readable, mm::VmaFlags::PermMask,
                          ustl::move(vmo), mm::MapOptions::Lazy, "kernelstack.test");
        EXPECT_TRUE(squatter.is_err() && squatter.unwrap_err() == Status::AlreadyExists,
                    "nothing else can be placed below the stack");
        if (squatter.is_ok()) {
            EXPECT_TRUE(root->destroy_child(**squatter) == Status::Ok);
        }
    }

} // namespace
} // namespace ours
