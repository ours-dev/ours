#include <ours/mm/early_mem.hpp>
#include <ours/mm/pmm.hpp>
#include <ours/mm/priv/sparse_memmap.hpp>
#include <ours/panic.hpp>

#include <memory>
#include <utility>

#include <heap/kmalloc.hpp>
#include <logz4/log.hpp>

namespace ours::mm::priv {
namespace {
    /// Allocates and value-constructs |count| objects of type |T|, from the
    /// kernel heap once that is up and from EarlyMem during early bring-up.
    ///
    /// Storage first and the elements in it after, on both paths: `new T[count]`
    /// may put a count in front, which would take a section's frames, exactly a
    /// block of the page allocator, to the next order. Value-constructing zeroes
    /// them and starts the lifetime of those that are not implicit-lifetime,
    /// such as PmFrame, which embeds an AutoUnlink list hook.
    template <typename T>
    [[nodiscard]]
    auto allocate_array(usize const count, NodeId const nid) -> T * {
        auto const from_heap = heap_enabled();
        auto *const storage =
            from_heap
                ? static_cast<T *>(
                      heap::allocate_raw(count * sizeof(T), PAGE_SIZE, ALLOC_KERNEL, nid))
                : EarlyMem::allocate<T>(count, PAGE_SIZE, nid, bootmem::MemoryType::KernelData);
        if (!storage) {
            if (from_heap) {
                return nullptr;
            }
            panic("Failed to allocate sparse memmap storage");
        }
        std::uninitialized_value_construct_n(storage, count);
        return storage;
    }
} // namespace

INIT_CODE
auto SparseMemMap::init() -> Status {
    m_root = allocate_array<L2Table>(1, 0);
    if (!m_root) {
        panic("Failed to allocate root section table");
    }
    return Status::Ok;
}

auto SparseMemMap::ensure_section(SecNum const secnum, NodeId const nid) -> Status {
    DEBUG_ASSERT(m_root != nullptr);
    if (secnum >= MAX_SECTIONS) {
        return Status::OutOfRange;
    }

    auto &l1_slot = m_root->entries[index_at<2>(secnum)];
    if (!l1_slot) {
        l1_slot = allocate_array<L1Table>(1, nid);
        if (!l1_slot) {
            return Status::OutOfMem;
        }
    }

    auto &l0_slot = l1_slot->entries[index_at<1>(secnum)];
    if (!l0_slot) {
        l0_slot = allocate_array<L0Table>(1, nid);
        if (!l0_slot) {
            return Status::OutOfMem;
        }
    }

    auto &frames_slot = l0_slot->entries[index_at<0>(secnum)];
    if (!frames_slot) {
        frames_slot = allocate_array<PmFrame>(FRAMES_PER_SECTION, nid);
        if (!frames_slot) {
            return Status::OutOfMem;
        }
    }

    return Status::Ok;
}

auto SparseMemMap::add_range(PhysAddr const start, PhysAddr const end, NodeId const nid) -> Status {
    if (start >= end) {
        return Status::Ok;
    }

    auto const sec_begin = phys_to_secnum(start);
    auto const sec_end = phys_to_secnum(PhysAddr{std::to_underlying(end) - 1}) + 1;
    if (sec_end > MAX_SECTIONS) {
        return Status::OutOfRange;
    }

    for (auto sec = sec_begin; sec < sec_end; ++sec) {
        if (auto const status = ensure_section(sec, nid); Status::Ok != status) {
            return status;
        }
    }
    return Status::Ok;
}

auto SparseMemMap::dump() const -> void {
    log::debug("Section mapping information");
    if (!m_root) {
        return;
    }

    for (usize i2 = 0; i2 < ENTRIES_PER_TABLE; ++i2) {
        auto *const l1 = m_root->entries[i2];
        if (!l1) {
            continue;
        }
        log::debug("  L2[{}]: {:X}", i2, reinterpret_cast<usize>(l1));
        for (usize i1 = 0; i1 < ENTRIES_PER_TABLE; ++i1) {
            auto *const l0 = l1->entries[i1];
            if (!l0) {
                continue;
            }
            log::debug("    L1[{}]: {:X}", i1, reinterpret_cast<usize>(l0));
            for (usize i0 = 0; i0 < ENTRIES_PER_TABLE; ++i0) {
                auto *const frames = l0->entries[i0];
                if (!frames) {
                    continue;
                }
                log::debug("      L0[{}]: {:X}", i0, reinterpret_cast<usize>(frames));
            }
        }
    }
}

} // namespace ours::mm::priv
