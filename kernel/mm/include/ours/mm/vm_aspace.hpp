/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef OURS_MM_VM_ASPACE_HPP
#define OURS_MM_VM_ASPACE_HPP 1

#if !__has_include(<ours/mm/arch_vm_aspace.hpp>)
#error "The header <ours/mm/arch_vm_aspace.hpp> is required by [protocol.module.mem]"
#endif
#include <ours/init.hpp>
#include <ours/mm/arch_vm_aspace.hpp>
#include <ours/mm/vm_fault.hpp>
#include <ours/mm/vmas_flags.hpp>
#include <ours/sync/rwlock.hpp>
#include <ours/sync/spin_lock.hpp>

#include <atomic>

#include <gktl/canary.hpp>
#include <gktl/range.hpp>
#include <ktl/name.hpp>
#include <ktl/result.hpp>
#include <ustl/collections/intrusive/list.hpp>
#include <ustl/rc.hpp>
#include <ustl/util/enum_bits.hpp>

namespace ours::mm {
template <typename T>
class ObjectCache;

class VmAspace final: public ustl::RefCounted<VmAspace, ustl::sync::ThreadSafePolicy> {
    using Self = VmAspace;
    using Base = ustl::RefCounted<VmAspace, ustl::sync::ThreadSafePolicy>;

  public:
    using Kind = VmasKind;
    using Flags = VmasFlags;

    static auto clone(Flags, ustl::Arc<VmAspace> *) -> Status;

    static auto create(Kind, Flags, char const *, ustl::Arc<VmAspace> *out) -> Status;

    static auto create(VirtAddr, usize, Kind, Flags, char const *, ustl::Arc<VmAspace> *) -> Status;

    /// Perform the initialization of kernel address space.
    /// Just once called at boot-time.
    static auto init_kernel_aspace() -> void;

    static auto switch_aspace(Self *, Self *) -> void;

    /// The kernel address space, which nobody owns: a bare pointer because it is a singleton built
    /// once by init_kernel_aspace() and never destroyed. Null until init_vmm() has run; callers
    /// that run earlier (the boot thread is built in task::init_early()) have to be attached later.
    static auto kernel_aspace() -> VmAspace * {
        return KERNEL_ASPACE;
    }

    auto page_fault(VirtAddr va, VmFault::Cause cause) -> Status;

    auto soft_fault(VirtAddr va, VmFault::Cause cause) -> Status;

    TA_RETURN_CAPABILITY(m_lock)
    FORCE_INLINE auto get_lock() const -> lockdep::Lock<sync::RwLock> & {
        return m_lock;
    }

    FORCE_INLINE
    auto is_user() const -> bool {
        return m_kind == Kind::User;
    }

    FORCE_INLINE
    auto arch_aspace() -> ArchVmAspace & {
        return m_arch;
    }

    auto root_vma() -> ustl::Arc<VmArea>;

    /// Where the space starts and how large it is; fixed when it is built.
    [[nodiscard]]
    FORCE_INLINE
    auto base() const -> VirtAddr {
        return m_base;
    }

    [[nodiscard]]
    FORCE_INLINE
    auto size() const -> usize {
        return m_size;
    }

    /// What for_each_node() calls for each node, with the context it was
    /// given, under the space's lock.
    using NodeVisitor = void (*)(void *context, VmAreaOrMapping &node, usize depth);

    /// Calls |visit| for the root area at depth 1 and every active area and mapping under it,
    /// depth first in address order, under the space's lock.
    ///
    /// Behavior: mappings still in State::Publishing are skipped. |visit| runs with the space's
    /// lock held, so it must not copy to or from user memory, allocate, or take any lock other
    /// than an object's, which nests inside it.
    ///
    /// Returns:
    /// - Ok: every active node was visited
    /// - BadState: the address space has been destroyed and its root area is gone
    auto for_each_node(void *context, NodeVisitor visit) -> Status;

    /// The mapping that holds |va|, into |out|, with a reference of its own,
    /// so that it and its object outlive the lock this takes and drops.
    /// NotFound if no mapping holds it, BadState once the space is destroyed.
    auto find_mapping(VirtAddr va, ustl::Arc<VmMapping> *out) -> Status;

    /// What is mapped at an address: |object| from byte |offset| on, for |size| bytes
    /// up to the end of its mapping.
    struct Window {
        ustl::Arc<VmObject> object;
        usize offset;
        usize size;
    };

    /// What [va, ...) shows, from one look under the lock. The object outlives it, and
    /// the mapping need not.
    ///
    /// Returns:
    ///   - NotFound if nothing is mapped there, or a range with no object behind it.
    ///   - BadState once the space is destroyed.
    auto find_window(VirtAddr va) -> ktl::Result<Window>;

    /// The vDSO of this address space: the mapping of its code, the only place the kernel accepts a
    /// `syscall` from (vdso_contains()). Registered once, from the mapping of the vDSO's VMO and by
    /// nothing else (object::VmaDispatcher::map()), in three steps, since the mapping itself takes
    /// m_lock (the root VMA's lock) and so cannot run under it:
    ///   1. claim_vdso() sets Flags::Vdso under m_lock, so that two mappings racing for the
    ///      vDSO cannot both win;
    ///   2. the caller maps it, without the lock;
    ///   3. set_vdso() stores the mapping, or release_vdso() clears the bit if the mapping
    ///      failed, so a failed call does not keep the vDSO from ever being mapped.
    ///
    /// Withdrawn only with its mapping, and only while nobody knows where it is: the call that
    /// registered it destroys the mapping again when it cannot report the address
    /// (VmArea::destroy_child()), and VmMapping::destroy() withdraws the registration
    /// (withdraw_vdso_locked()); the range is then accepted no more and the claim is free for the
    /// next mapping of the vDSO.
    ///
    /// Two copies of where it is, for two kinds of reader:
    ///   - m_vdso_mapping, the mapping itself, under m_lock: for whoever manages it, through
    ///     vdso();
    ///   - m_vdso_code_base and m_vdso_code_size, written under m_lock by set_vdso() and
    ///     withdraw_vdso_locked() and read without a lock on every system call, through
    ///     vdso_contains(); a mutex there would put every system call of the process behind
    ///     every map and fault on its address space.
    [[nodiscard]]
    auto vdso() const -> ustl::Arc<VmMapping>;

    /// Step 1 of the registration, see vdso(). False if another mapping holds
    /// the claim or has registered already.
    [[nodiscard]]
    auto claim_vdso() -> bool {
        Guard guard{m_lock};
        if (!!(m_flags & Flags::Vdso)) {
            return false;
        }
        m_flags |= Flags::Vdso;
        return true;
    }

    /// Step 3 of a registration whose mapping failed: gives the claim back.
    auto release_vdso() -> void {
        Guard guard{m_lock};
        DEBUG_ASSERT(!m_vdso_mapping, "released after it was registered");
        m_flags &= ~Flags::Vdso;
    }

    /// Step 3 of a registration whose mapping succeeded: records it, and
    /// publishes where it is for vdso_contains(). Unless the aspace was
    /// destroyed in between: then the mapping is dropped; see the definition.
    auto set_vdso(ustl::Arc<VmMapping> mapping) -> void;

    /// Whether the vDSO is registered. Read from the lock-free copy, so that
    /// it agrees with vdso_contains().
    [[nodiscard]]
    FORCE_INLINE
    auto has_vdso() const -> bool {
        return m_vdso_code_size.load(std::memory_order_acquire) != 0;
    }

    /// Whether all of [addr, addr + len) lies inside the vDSO's code: a range, since what is asked
    /// about is an instruction (the `syscall` a trap came from) and all of its bytes have to be the
    /// vDSO's. Without a lock: set_vdso() stores the base first and the size last, with release;
    /// this loads the size first, with acquire, so a reader that sees a size sees the base that
    /// goes with it, and one that sees none answers false for every range (a process without a vDSO
    /// makes no system call at all). A withdrawal zeroes the size alone and leaves the base, so a
    /// reader that loaded the size just before it still pairs it with a base some registration
    /// wrote; see withdraw_vdso_locked(). Written as two comparisons that cannot wrap: |len| no
    /// larger than the vDSO, then |addr|'s offset into it no further than leaves room for |len|; an
    /// |addr| below the base wraps to a huge offset, which the second comparison refuses, the shape
    /// ours::mm::is_kernel_address() uses for one end.
    [[nodiscard]]
    FORCE_INLINE
    auto vdso_contains(VirtAddr addr, usize len) const -> bool {
        auto const size = m_vdso_code_size.load(std::memory_order_acquire);
        return len <= size && addr - m_vdso_code_base.load(std::memory_order_relaxed) <= size - len;
    }

    /// Tears down everything mapped in this user address space; see the
    /// definition. Once only; the object itself lives on until its last
    /// reference goes.
    auto destroy() -> Status;

    [[nodiscard]]
    FORCE_INLINE
    auto name() const -> char const * {
        return m_name.data();
    }

  private:
    friend class ObjectCache<VmAspace>;
    friend class ustl::RefCounted<VmAspace, ustl::sync::ThreadSafePolicy>;
    friend class VmMapping;

    VmAspace(VirtAddr, usize, Kind, Flags, char const *);
    ~VmAspace();

    struct AslrConfig {
        u8 entropy_bits;
        u8 compact_entropy_bits;
        // We record the PRNG seed to enable reproducible debugging.
        u8 seed[2];
    };

    auto init() -> Status;

    auto page_fault_internal(VirtAddr va, VmFault::Cause cause, usize extra_pages) -> Status;

    /// Withdraws the address space's references before the mapping removes its pages.
    TA_REQUIRES(m_lock)
    auto on_mapping_destroyed_locked(VmMapping &mapping) -> void;

    /// Undoes set_vdso() and claim_vdso() together, for VmMapping::destroy()
    /// when the mapping going is the registered one: no range is accepted
    /// any more, the claim is free again, and the mapping is let go of. See
    /// vdso().
    TA_REQUIRES(m_lock)
    auto withdraw_vdso_locked() -> void;

    gktl::Canary m_canary{this};
    Kind m_kind;
    /// Destroyed and Vdso are written after construction, both under m_lock; the whole word is,
    /// since two racing read-modify-writes of it would erase each other's bit.
    Flags m_flags TA_GUARDED(m_lock);
    VirtAddr m_base;
    usize m_size;
    /// Sleepable reader-writer lock protecting the address space's VMA tree, flags and mapping
    /// metadata. Page faults, mapping lookups and tree dumps take it shared (`SharedGuard`), so
    /// CPUs fault concurrently on disjoint VMOs without serializing on one address space lock; tree
    /// and protection mutations (`map`, `unmap`, `protect`, `destroy`, vDSO registration) take it
    /// exclusively (`Guard`). Lock order: `VmAspace::m_lock` (shared or exclusive) ->
    /// `VmObjectPaged::lock()` -> `VmObject::mappings_lock()` -> `PageTable::m_lock`.
    mutable lockdep::Lock<sync::RwLock> m_lock{lockdep::lock_class<struct VmAspaceLock>};

    /// For diagnostics.
    ktl::Name<32> m_name;

    /// Architecture specific context.
    ArchVmAspace m_arch;

    /// See vdso(). Empty until registered, and again once destroyed.
    ustl::Arc<VmMapping> m_vdso_mapping TA_GUARDED(m_lock);

    /// See vdso_contains(). Zero size until registered, and again once withdrawn, which makes
    /// vdso_contains() refuse everything. The address space's teardown leaves them as they are: no
    /// thread of a destroyed address space runs user code to ask.
    std::atomic<VirtAddr> m_vdso_code_base{VirtAddr{}};
    std::atomic<usize> m_vdso_code_size{0};

    /// The only root region.
    ustl::Arc<VmArea> m_root_vma TA_GUARDED(m_lock);

    AslrConfig m_aslr_config;

    ustl::collections::intrusive::ListMemberHook<> m_managed_hook;
    USTL_DECLARE_HOOK_OPTION(Self, m_managed_hook, ManagedOptions);
    USTL_DECLARE_LIST(Self, List, ManagedOptions);

    /// The list which strungs all existing VmAspace.
    static Self::List ALL_ASPACE_LIST;
    static lockdep::Lock<sync::SpinLock> ALL_ASPACE_LIST_LOCK;

    static VmAspace *KERNEL_ASPACE;
};

} // namespace ours::mm

#endif // #ifndef OURS_MM_VM_ASPACE_HPP
