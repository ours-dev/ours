/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef OURS_MM_VM_OBJECT_HPP
#define OURS_MM_VM_OBJECT_HPP

#include <ours/lockdep.hpp>
#include <ours/mm/types.hpp>
#include <ours/mm/vm_mapping.hpp>
#include <ours/status.hpp>
#include <ours/sync/mutex.hpp>
#include <ours/syscall.hpp>

#include <atomic>

#include <gktl/canary.hpp>
#include <ktl/name.hpp>
#include <lockdep/lock_class.hpp>
#include <ustl/collections/intrusive/list.hpp>
#include <ustl/rc.hpp>

namespace ours::mm {
class TlbShootdownBatch;

/// How the CPU caches an object's memory, for every mapping of it. Only who makes
/// the object knows what the memory is. Two views of one frame that differ in it
/// are a conflict the CPU does not define, which is why an object has one policy.
enum class CachePolicy : u8 {
    /// Ordinary memory, as the kernel's own view of it is.
    Cached,

    /// Memory that someone else changes without the caches knowing.
    Uncached,

    /// A device's registers: no access is cached, merged or made ahead.
    UncachedDevice,

    /// A buffer a device reads, whose writes may be gathered. The page tables have
    /// no type for it yet and map it uncached, which is slower and never wrong.
    WriteCombining,
};

/// What a page table entry carries for |policy|, next to its permissions.
constexpr auto cache_flags_of(CachePolicy const policy) -> MmuFlags {
    return policy == CachePolicy::Cached ? MmuFlags{} : MmuFlags::Discache;
}

/// Memory that can be mapped: what every kind of it has in common. The pages, or
/// the runs of physical memory, are the business of VmObjectPaged and
/// VmObjectPhysical, which as_paged() and as_physical() lead to.
class VmObject: public ustl::RefCounted<VmObject, ustl::sync::ThreadSafePolicy> {
    using Self = VmObject;

  public:
    /// Which of the two kinds this is. Apart from the canary, which is there to
    /// find corruption and is compared with a value the object cannot hold by
    /// accident.
    enum class Type : u8 {
        Paged,
        Physical,
    };

    FORCE_INLINE
    auto type() const -> Type {
        return m_type;
    }

    /// This object as the kind it is, or null when it is the other kind.
    [[nodiscard]]
    auto as_paged() -> VmObjectPaged *;
    [[nodiscard]]
    auto as_paged() const -> VmObjectPaged const *;
    [[nodiscard]]
    auto as_physical() -> VmObjectPhysical *;
    [[nodiscard]]
    auto as_physical() const -> VmObjectPhysical const *;

    /// The object's size in bytes.
    ///
    /// Behavior: A resizable object may have another one by the time the caller uses
    /// it, so an answer to act on is asked again under the lock of its pages.
    [[nodiscard]]
    FORCE_INLINE
    auto size() const -> usize {
        return m_size.load(std::memory_order_relaxed);
    }

    FORCE_INLINE
    auto set_name(char const *name) -> void {
        // set() refuses only a null name, which it records as empty; a long
        // one is cut short, and a name is only ever read in dumps.
        auto _ = m_name.set(name);
    }

    /// The name into |out|, NUL-terminated; empty when it has none.
    FORCE_INLINE
    auto get_name(char *out, usize len) const -> void {
        m_name.get(out, len);
    }

    /// The koid of the VMO object that wraps this one for userspace, or 0
    /// while none does: how a process's maps name the VMO behind a mapping.
    /// Written once, by set_user_id(), before the wrapper's first handle
    /// exists; relaxed, since a reader reaches the object only through a
    /// mapping made after that, under locks that order the two.
    [[nodiscard]]
    FORCE_INLINE
    auto user_id() const -> u64 {
        return m_user_id.load(std::memory_order_relaxed);
    }

    FORCE_INLINE
    auto set_user_id(u64 const user_id) -> void {
        m_user_id.store(user_id, std::memory_order_relaxed);
    }

    /// How mappings of this object are cached.
    ///
    /// Behavior: It holds still while there is one, so a mapping reads it without a
    /// lock.
    [[nodiscard]]
    FORCE_INLINE
    auto cache_policy() const -> CachePolicy {
        return m_cache_policy.load(std::memory_order_relaxed);
    }

    /// Changes how later mappings of this object are cached.
    ///
    /// Returns:
    ///   - BadState when the object is mapped: its entries have the old policy.
    ///   - NotSupported for a paged object and any policy but Cached. The kernel has
    ///     a cached view of those pages at all times.
    auto set_cache_policy(CachePolicy policy) -> Status;

    /// The lock of the list of this object's mappings.
    ///
    /// Behavior: What part of the object a mapping shows and what it allows there is
    /// written under this lock and the one of its address space, and read under
    /// either. It is taken inside the address space's lock and inside the lock of a
    /// paged object's pages (VmObjectPaged::lock()), and only page tables' locks go
    /// inside it.
    TA_RETURN_CAPABILITY(m_mappings_lock)
    FORCE_INLINE auto mappings_lock() const -> lockdep::Lock<sync::Mutex> & {
        return m_mappings_lock;
    }

    /// Makes |op| to the page tables of every mapping of [offset, offset + len) of
    /// this object, in bytes of the object.
    ///
    /// Behavior: Each mapping's record of what it allows stays as it is, so that the
    /// next access to the page faults and is resolved instead of being refused. A
    /// clone takes Write this way before its pages are shared, and whatever takes
    /// pages out of the object unmaps them.
    ///
    /// Pre:
    ///   - The caller holds the lock of the pages, as whoever maps one of them does,
    ///     so that no mapping gets a new entry for them meanwhile.
    auto range_change(usize offset, usize len, RangeOp op, TlbShootdownBatch &batch) -> void;

    /// Harvests hardware accessed bits across every user mapping showing
    /// [offset, offset + len) of this object, recording affected virtual ranges
    /// into |batch|.
    auto harvest_mappings(usize offset, usize len, AccessedVisitor visit, void *context,
                          TlbShootdownBatch &batch) -> usize;

    /// Whether a mapping of this object exists.
    ///
    /// Behavior: One made after the answer has no entry for a page whose lock the
    /// caller has held since.
    [[nodiscard]]
    auto has_mappings() const -> bool;

  protected:
    friend class VmMapping;

    // RefCounted<VmObject,...>::destroy() calls ~VmObject() through the base class on the final
    // release(); the destructor is protected, so the call needs this friend.
    friend class ustl::RefCounted<VmObject, ustl::sync::ThreadSafePolicy>;

    /// `magic` is the derived class's own `gktl::magic<Derived>()`, passed in because only the
    /// derived constructor knows what it is being built as and the canary has to hold that from the
    /// start (the same shape as `VmAreaOrMapping`).
    VmObject(u32 magic, Type type, CachePolicy cache_policy, usize size);

    virtual ~VmObject() = default;
    VmObject(VmObject const &) = delete ("it is counted, and its mappings are linked into it");
    auto operator=(VmObject const &)
        -> VmObject & = delete ("it is counted, and its mappings are linked into it");

    TA_REQUIRES(m_mappings_lock)
    FORCE_INLINE
    auto add_mapping_locked(VmMapping &mapping) -> void {
        m_mappings.push_back(mapping);
    }

    TA_REQUIRES(m_mappings_lock)
    FORCE_INLINE
    auto remove_mapping_locked(VmMapping &mapping) -> void {
        auto _ = m_mappings.erase(m_mappings.iterator_to(mapping));
    }

    gktl::Canary m_canary;

    /// Fixed for every object but a resizable one, whose pages' lock a change is
    /// made under.
    std::atomic<usize> m_size;

  private:
    Type const m_type;

    /// Written under m_mappings_lock while there is no mapping.
    std::atomic<CachePolicy> m_cache_policy;

    mutable lockdep::Lock<sync::Mutex> m_mappings_lock{
        lockdep::lock_class<struct VmObjectMappingsLock>};
    VmMapping::List m_mappings TA_GUARDED(m_mappings_lock);
    ktl::Name<MAX_NAME_LEN> m_name;
    std::atomic<u64> m_user_id{0};
};

} // namespace ours::mm

#endif // #ifndef OURS_MM_VM_OBJECT_HPP
