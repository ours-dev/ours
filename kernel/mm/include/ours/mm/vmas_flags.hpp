/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef OURS_MM_VMAS_FLAGS_HPP
#define OURS_MM_VMAS_FLAGS_HPP 1

#include <ours/mm/types.hpp>
#include <ours/status.hpp>

#include <arch/paging/controls.hpp>
#include <ustl/util/enum_bits.hpp>

namespace ours::mm {
using ::arch::paging::HarvestOptions;
using ::arch::paging::UnmapOptions;

/// Which address space this is. An enum and not a bit in VmasFlags, since it is a choice of exactly
/// one of three, which a flag word cannot say: `User | Kernel` would be representable with no
/// meaning. As an enum each kind has one value, a switch over it is checked for exhaustiveness, and
/// there is no catch-all branch for a fourth kind to fall into silently.
enum class VmasKind : u8 {
    User,
    Kernel,
    Guest,
};

/// Properties an address space carries in any combination. Unlike the kind
/// above, these really are independent bits.
enum class VmasFlags : usize {
    None = 0,

    /// Set by VmAspace::destroy(). A destroyed aspace answers no more faults:
    /// its root VMA is gone.
    Destroyed = 0_bit,

    /// Set from VmAspace::claim_vdso() on, so only one mapping of the vDSO's code can register.
    /// Cleared again only when that mapping fails (release_vdso()) or is undone by the call that
    /// made it (withdraw_vdso_locked()).
    Vdso = 1_bit,

    /// Set if ASLR enabled.
    Aslr = 2_bit,
};
USTL_ENABLE_ENUM_BITMASK(VmasFlags);

} // namespace ours::mm

#endif // #ifndef OURS_MM_VMAS_FLAGS_HPP
