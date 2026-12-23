/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#include <ours/counters.hpp>
#include <ours/mm/alloc_flags.hpp>
#include <ours/mm/vm_object_paged.hpp>
#include <ours/mm/vm_object_physical.hpp>
#include <ours/mm/vmm.hpp>

#include <array>
#include <span>
#include <utility>

#include <counter_export/counter_export.hpp>
#include <gktl/counter.hpp>
#include <ustl/mem/align.hpp>

namespace counter_export {
namespace {
    using namespace ours;

    // The public layout is the kernel's own, so the descriptors are copied as they are.
    static_assert(sizeof(CounterDescriptor) == sizeof(gktl::Counter::Descriptor));
    static_assert(offsetof(CounterDescriptor, name) == offsetof(gktl::Counter::Descriptor, name));
    static_assert(offsetof(CounterDescriptor, type) == offsetof(gktl::Counter::Descriptor, type));
    static_assert(offsetof(CounterDescriptor, unit) == offsetof(gktl::Counter::Descriptor, unit));
    static_assert(offsetof(CounterDescriptor, flags) == offsetof(gktl::Counter::Descriptor, flags));
    static_assert(std::to_underlying(CounterType::Sum) ==
                  std::to_underlying(gktl::Counter::Type::Sum));
    static_assert(std::to_underlying(CounterType::Min) ==
                  std::to_underlying(gktl::Counter::Type::Min));
    static_assert(std::to_underlying(CounterType::Max) ==
                  std::to_underlying(gktl::Counter::Type::Max));
    static_assert(std::to_underlying(CounterUnit::Count) ==
                  std::to_underlying(gktl::Counter::Unit::Count));
    static_assert(std::to_underlying(CounterUnit::Nanoseconds) ==
                  std::to_underlying(gktl::Counter::Unit::Nanoseconds));
    static_assert(std::to_underlying(CounterUnit::Bytes) ==
                  std::to_underlying(gktl::Counter::Unit::Bytes));
    static_assert(std::to_underlying(CounterFlags::None) ==
                  std::to_underlying(gktl::Counter::Flags::None));
    static_assert(std::to_underlying(CounterFlags::Monotonic) ==
                  std::to_underlying(gktl::Counter::Flags::Monotonic));
} // namespace

auto make_counts() -> ustl::Result<ustl::Arc<mm::VmObject>, Status> {
    auto const stride = gktl::Counter::storage_bytes();

    auto runs = std::array<mm::PhysRun, mm::VmObjectPhysical::MAX_RUNS>{};
    auto count = usize{0};
    for (auto cpu = CpuNum(0); cpu < MAX_CPU; ++cpu) {
        auto const base = gktl::Counter::storage_base(cpu);
        for (auto offset = usize{0}; offset < stride; offset += PAGE_SIZE) {
            auto const page = mm::virt_to_phys(base + offset);
            // A window is made of whole pages, so a counter page that is not one is not exported.
            if (page == PhysAddr::Invalid || !ustl::is_aligned(page, PAGE_SIZE)) {
                return ustl::err(Status::BadState);
            }

            // A page that follows the one before it in memory extends its run, so a unit whose
            // pages are together is one run, whatever its size.
            if (count != 0 && runs[count - 1].base + runs[count - 1].size == page) {
                runs[count - 1].size += PAGE_SIZE;
                continue;
            }
            if (count == runs.size()) {
                return ustl::err(Status::InvArgs);
            }
            runs[count++] = mm::PhysRun{.base = page, .size = PAGE_SIZE};
        }
    }

    // Cached, because the kernel maps these same frames cached through the physmap: one frame under
    // two cache attributes is undefined on x86.
    ustl::Arc<mm::VmObjectPhysical> vmo;
    auto const status = mm::VmObjectPhysical::create(
        std::span{runs}.first(count), mm::VmoFlags::Pinned | mm::VmoFlags::Cached, &vmo);
    if (status != Status::Ok) {
        return ustl::err(status);
    }
    return ustl::ok(ustl::Arc<mm::VmObject>(ustl::move(vmo)));
}

auto make_names() -> ustl::Result<ustl::Arc<mm::VmObject>, Status> {
    if (gktl::Counter::count() != gktl::Counter::slot_count()) {
        return ustl::err(Status::BadState);
    }

    auto const descriptors = gktl::Counter::descriptors();
    auto const table = CounterTable{
        .magic = COUNTER_TABLE_MAGIC,
        .version = COUNTER_TABLE_VERSION,
        .cpu_count = static_cast<u32>(MAX_CPU),
        .counter_count = static_cast<u32>(descriptors.size()),
        .stride_bytes = static_cast<u32>(gktl::Counter::storage_bytes()),
        .descriptors_offset = static_cast<u32>(sizeof(CounterTable)),
    };
    auto const bytes = sizeof(table) + descriptors.size_bytes();

    // Pinned and user class, as every VMO a program can reach.
    ustl::Arc<mm::VmObjectPaged> vmo;
    if (auto const status = mm::VmObjectPaged::create(
            mm::ALLOC_USER, ustl::round_up(bytes, PAGE_SIZE), mm::VmoFlags::Pinned, &vmo);
        status != Status::Ok) {
        return ustl::err(status);
    }
    if (auto const status = vmo->write(&table, 0, sizeof(table)); status != Status::Ok) {
        return ustl::err(status);
    }
    if (auto const status = vmo->write(descriptors.data(), sizeof(table), descriptors.size_bytes());
        status != Status::Ok) {
        return ustl::err(status);
    }
    return ustl::ok(ustl::Arc<mm::VmObject>(ustl::move(vmo)));
}
} // namespace counter_export
