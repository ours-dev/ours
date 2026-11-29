/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#include <ours/mm/pmm.hpp>
#include <ours/mm/vm_page_splice_list.hpp>

namespace ours::mm {
VmPageSpliceList::~VmPageSpliceList() {
    m_pages.drain([](VmPage *const page) { free_frames(page); });
}

} // namespace ours::mm
