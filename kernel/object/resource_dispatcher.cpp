/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#include <ours/mm/alloc_flags.hpp>
#include <ours/mm/vmm.hpp>
#include <ours/object/resource_dispatcher.hpp>
#include <ours/platform/mmio.hpp>
#if defined(ARCH_X86)
#include <ours/platform/pc/ioport.hpp>
#endif

#include <heap/new.hpp>

namespace ours::object {
ResourceDispatcher::ResourceDispatcher(Kind kind, u64 base, u64 size, Flag flags, Name const &name)
    // Initializer order follows the member declaration order in the header.
    : Base()
    , m_name(name)
    , m_kind(kind)
    , m_flags(flags)
    , m_base(base)
    , m_size(size)
    , m_rsrclist(nullptr) {}

auto ResourceDispatcher::create(KernelHandle<Self> *out, Rights &rights, Kind kind, u64 base,
                                u64 size, Flag flags, Name const &name, Storage *storage)
    -> Status {
    static_cast<void>(storage);
    if (!out) {
        return Status::InvArgs;
    }
    switch (kind) {
        case Kind::System:
            // One slot at a time, and only a slot this kernel knows: a size
            // of exactly 1 and a base inside the slot table.
            if (size != 1 || base >= RSRC_SYSTEM_COUNT) {
                return Status::InvArgs;
            }
            break;
        case Kind::Irq:
        case Kind::IoPort:
        case Kind::MmIo: {
            // The root, or at least one number inside the kind's space,
            // compared so that nothing overflows.
            auto const space = space_of(kind);
            auto const root = base == 0 && size == 0;
            if (!root && (size == 0 || size > space || base > space - size)) {
                return Status::InvArgs;
            }
            break;
        }
        default:
            // A number the ABI names no kind for, such as the 3 and 4 it
            // keeps out of use.
            return Status::InvArgs;
    }

    auto self = ustl::Arc<Self>::adopt(new (mm::ALLOC_KERNEL) Self(kind, base, size, flags, name));
    if (!self) {
        return Status::OutOfMem;
    }

    rights = default_right();
    *out = adopt_new(std::move(self));
    return Status::Ok;
}

auto ResourceDispatcher::is_root() const -> bool {
    return space_of(m_kind) != 0 && m_base == 0 && m_size == 0;
}

/// Every field is set at construction and never changes, so this takes no
/// lock.
auto ResourceDispatcher::get_info() const -> InfoResource {
    m_canary.verify<Self>();
    InfoResource info{};
    info.kind = m_kind;
    info.flags = m_flags;
    info.base = m_base;
    info.size = m_size;
    m_name.get(info.name, sizeof(info.name));
    return info;
}

auto ResourceDispatcher::space_of(Kind const kind) -> u64 {
    switch (kind) {
        case Kind::Irq:
            return u64{1} << 32;
        case Kind::IoPort:
            return u64{1} << 16;
        case Kind::MmIo:
            return u64{1} << mm::get_phys_addr_bits();
        default:
            return 0;
    }
}

auto ResourceDispatcher::validate_range(Kind const kind, u64 const base, u64 const size) const
    -> Status {
    if (m_kind != kind) {
        return Status::BadType;
    }

    // [base, base + size) inside [rbase, rbase + rsize), written so that
    // nothing overflows: base is compared first, then the rest measured from
    // the resource's own base. A root's range is its kind's whole space.
    auto rbase = m_base;
    auto rsize = m_size;
    if (is_root()) {
        rbase = 0;
        rsize = space_of(kind);
    }
    if (base < rbase || size > rsize || base - rbase > rsize - size) {
        return Status::OutOfRange;
    }

    // Checked for every IoPort resource, the root included, since the root
    // is the one that covers these ports. Non-x86 architectures have no I/O
    // port space.
    if (kind == Kind::IoPort) {
#if defined(ARCH_X86)
        if (platform::pc::touches_kernel_ioports(base, size)) {
            return Status::AccessDenied;
        }
#else
        return Status::NotSupported;
#endif
    }

    // The same for MmIo, and for the same reason: the root covers all the
    // physical address space, the kernel's own memory and devices included.
    if (kind == Kind::MmIo && platform::touches_kernel_physical(PhysAddr{base}, size)) {
        return Status::AccessDenied;
    }
    return Status::Ok;
}

auto ResourceDispatcher::validate_root(Kind const kind) const -> Status {
    if (m_kind != kind) {
        return Status::BadType;
    }
    if (!is_root()) {
        return Status::AccessDenied;
    }
    return Status::Ok;
}
} // namespace ours::object
