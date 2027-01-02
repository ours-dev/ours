/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#include <ours/arch/aspace_layout.hpp>
#include <ours/assert.hpp>
#include <ours/lockdep.hpp>
#include <ours/mm/alloc_flags.hpp>
#include <ours/mm/physmap.hpp>
#include <ours/sync/mutex.hpp>
#include <ours/sync/spin_lock.hpp>
#include <ours/time/clock.hpp>
#include <ours/time/vdso_time.hpp>

#include <atomic>
#include <utility>

#include <cstring>

#include <arch/spin_hint.hpp>
#include <gktl/init_hook.hpp>
#include <logz4/log.hpp>
#include <ustl/mem/align.hpp>

namespace ours::time {
namespace {
    static_assert(PROCESS_ASPACE_BASE == USER_ASPACE_BASE,
                  "public PROCESS_ASPACE_BASE must match arch USER_ASPACE_BASE");

    /// Encapsulates the kernel-owned `VdsoTimePage` RAM VMO, its physmap pointer, and optional
    /// companion MMIO counter VMO. `m_init_mutex` serializes one-time VMO allocations; `m_page_lock`
    /// is a leaf spinlock taken with interrupts off for direct physmap writes.
    class VdsoTimeState {
      private:
        lockdep::Lock<sync::Mutex> m_init_mutex{lockdep::lock_class<struct VdsoTimeInitLock>};
        lockdep::Lock<sync::SpinLock> m_page_lock{
            lockdep::lock_class<struct VdsoTimePageLock, lockdep::ValidationOptions::Leaf>};

        ustl::Arc<mm::VmObjectPaged> m_time_vmo TA_GUARDED(m_init_mutex);
        ustl::Arc<mm::VmObjectPhysical> m_mmio_vmo TA_GUARDED(m_init_mutex);

        VdsoTimePage *m_page TA_GUARDED(m_page_lock) = nullptr;
        u64 m_seq TA_GUARDED(m_page_lock) = 0;
        PhysAddr m_exported_mmio_phys TA_GUARDED(m_page_lock){};

      public:
        TA_REQUIRES(m_init_mutex)
        auto ensure_time_page_locked() -> Status {
            if (m_time_vmo) {
                return Status::Ok;
            }

            ustl::Arc<mm::VmObjectPaged> vmo;
            if (auto const status = mm::VmObjectPaged::create(mm::ALLOC_USER, PAGE_SIZE,
                                                              mm::VmoFlags::Pinned, &vmo);
                status != Status::Ok) {
                return status;
            }

            PhysAddr phys{};
            if (auto const status = vmo->lookup_contiguous(0, PAGE_SIZE, &phys);
                status != Status::Ok) {
                return status;
            }

            auto *const page = mm::PhysMap::phys_to_virt<VdsoTimePage>(phys);
            if (page == nullptr) {
                return Status::OutOfRange;
            }

            std::memset(page, 0, PAGE_SIZE);
            page->magic = VDSO_TIME_PAGE_MAGIC;
            page->version = VDSO_TIME_PAGE_VERSION;
            page->mode = std::to_underlying(ClockReadMode::SyscallFallback);
            page->ns_denominator = 1;

            {
                Guard guard{m_page_lock, IrqSave};
                m_page = page;
                m_seq = 0;
            }
            m_time_vmo = std::move(vmo);

            // Publish the current anchor immediately now that the page exists.
            publish(SteadyClock::anchor());
            return Status::Ok;
        }

        auto publish(AnchorSnapshot const &snapshot) -> void {
            Guard guard{m_page_lock, IrqSave};
            if (m_page == nullptr) {
                return;
            }

            auto mode = snapshot.mode;
            auto mmio_offset = u64{0};
            if (mode == ClockReadMode::Mmio64) {
                bool const mmio_valid = snapshot.mmio_phys != PhysAddr{} &&
                                        snapshot.mmio_phys == m_exported_mmio_phys &&
                                        (snapshot.mmio_offset % sizeof(u64)) == 0 &&
                                        snapshot.mmio_offset <= PAGE_SIZE - sizeof(u64);
                if (mmio_valid) {
                    mmio_offset = snapshot.mmio_offset;
                } else {
                    // Never advertise Mmio64 until userspace has the matching MMIO page mapped.
                    mode = ClockReadMode::SyscallFallback;
                }
            }

            m_seq += 1;
            __atomic_store_n(&m_page->seq, m_seq, __ATOMIC_RELEASE);

            __atomic_store_n(&m_page->mode, std::to_underlying(mode), __ATOMIC_RELAXED);
            __atomic_store_n(&m_page->cycle_base, snapshot.cycle_base, __ATOMIC_RELAXED);
            __atomic_store_n(&m_page->mono_ns_base, snapshot.mono_ns_base, __ATOMIC_RELAXED);
            __atomic_store_n(&m_page->ns_numerator, snapshot.ns_numerator, __ATOMIC_RELAXED);
            __atomic_store_n(&m_page->ns_denominator, snapshot.ns_denominator, __ATOMIC_RELAXED);
            __atomic_store_n(&m_page->ticks_per_second, snapshot.ticks_per_second,
                             __ATOMIC_RELAXED);
            __atomic_store_n(&m_page->mono_to_utc_offset_ns, snapshot.mono_to_utc_offset_ns,
                             __ATOMIC_RELAXED);
            __atomic_store_n(&m_page->mmio_counter_offset, mmio_offset, __ATOMIC_RELAXED);

            m_seq += 1;
            __atomic_store_n(&m_page->seq, m_seq, __ATOMIC_RELEASE);
        }

        auto time_page_vmo() -> ustl::Result<ustl::Arc<mm::VmObjectPaged>, Status> {
            Guard guard{m_init_mutex};
            if (auto const status = ensure_time_page_locked(); status != Status::Ok) {
                return ustl::err(status);
            }
            return ustl::ok(m_time_vmo);
        }

        auto export_mmio_counter_vmo() -> ustl::Result<ustl::Arc<mm::VmObjectPhysical>, Status> {
            Guard guard{m_init_mutex};
            if (auto const status = ensure_time_page_locked(); status != Status::Ok) {
                return ustl::err(status);
            }

            auto const anchor = SteadyClock::anchor();
            if (anchor.mode != ClockReadMode::Mmio64 || anchor.mmio_phys == PhysAddr{} ||
                !ustl::is_aligned(anchor.mmio_phys, PAGE_SIZE) ||
                (anchor.mmio_offset % sizeof(u64)) != 0 ||
                anchor.mmio_offset > PAGE_SIZE - sizeof(u64)) {
                return ustl::ok(ustl::Arc<mm::VmObjectPhysical>{});
            }

            {
                Guard page_guard{m_page_lock, IrqSave};
                if (m_mmio_vmo && m_exported_mmio_phys == anchor.mmio_phys) {
                    return ustl::ok(m_mmio_vmo);
                }
            }

            ustl::Arc<mm::VmObjectPhysical> vmo;
            if (auto const status = mm::VmObjectPhysical::create(
                    anchor.mmio_phys, PAGE_SIZE, mm::CachePolicy::UncachedDevice, &vmo);
                status != Status::Ok) {
                return ustl::err(status);
            }

            {
                Guard page_guard{m_page_lock, IrqSave};
                m_exported_mmio_phys = anchor.mmio_phys;
            }
            m_mmio_vmo = vmo;

            // Re-publish now that the MMIO counter VMO is exported so VdsoTimePage can advertise
            // ClockReadMode::Mmio64.
            publish(SteadyClock::anchor());
            return ustl::ok(std::move(vmo));
        }

        auto read_page_snapshot() -> VdsoTimePage {
            VdsoTimePage const *page = nullptr;
            {
                Guard guard{m_page_lock, IrqSave};
                page = m_page;
            }
            if (page == nullptr) {
                return {};
            }

            for (;;) {
                auto const seq1 = __atomic_load_n(&page->seq, __ATOMIC_ACQUIRE);
                if ((seq1 & 1U) != 0U) {
                    arch::spin_hint();
                    continue;
                }

                VdsoTimePage copy{};
                copy.magic = __atomic_load_n(&page->magic, __ATOMIC_RELAXED);
                copy.version = __atomic_load_n(&page->version, __ATOMIC_RELAXED);
                copy.mode = __atomic_load_n(&page->mode, __ATOMIC_RELAXED);
                copy.seq = seq1;
                copy.cycle_base = __atomic_load_n(&page->cycle_base, __ATOMIC_RELAXED);
                copy.mono_ns_base = __atomic_load_n(&page->mono_ns_base, __ATOMIC_RELAXED);
                copy.ns_numerator = __atomic_load_n(&page->ns_numerator, __ATOMIC_RELAXED);
                copy.ns_denominator = __atomic_load_n(&page->ns_denominator, __ATOMIC_RELAXED);
                copy.ticks_per_second = __atomic_load_n(&page->ticks_per_second, __ATOMIC_RELAXED);
                copy.mono_to_utc_offset_ns =
                    __atomic_load_n(&page->mono_to_utc_offset_ns, __ATOMIC_RELAXED);
                copy.mmio_counter_offset =
                    __atomic_load_n(&page->mmio_counter_offset, __ATOMIC_RELAXED);

                __atomic_thread_fence(__ATOMIC_ACQUIRE);
                if (__atomic_load_n(&page->seq, __ATOMIC_RELAXED) == seq1) {
                    return copy;
                }
            }
        }
    };

    // NOLINTNEXTLINE(readability-identifier-naming): UPPER_CASE namespace-scope object.
    [[clang::no_destroy]]
    VdsoTimeState VDSO_TIME_STATE;

    auto init_vdso_time_hook() -> void {
        VdsoTime::init();
    }
} // namespace

auto VdsoTime::init() -> void {
    auto const vmo = VDSO_TIME_STATE.time_page_vmo();
    if (vmo.is_err()) {
        log::error("time: failed to allocate VdsoTimePage VMO: {}", to_string(vmo.unwrap_err()));
    }
}

auto VdsoTime::publish(AnchorSnapshot const &snapshot) -> void {
    VDSO_TIME_STATE.publish(snapshot);
}

auto VdsoTime::time_page_vmo() -> ustl::Result<ustl::Arc<mm::VmObjectPaged>, Status> {
    return VDSO_TIME_STATE.time_page_vmo();
}

auto VdsoTime::export_mmio_counter_vmo() -> ustl::Result<ustl::Arc<mm::VmObjectPhysical>, Status> {
    return VDSO_TIME_STATE.export_mmio_counter_vmo();
}

auto VdsoTime::read_page_snapshot() -> VdsoTimePage {
    return VDSO_TIME_STATE.read_page_snapshot();
}

GKTL_INIT_HOOK(InitVdsoTimePage, init_vdso_time_hook, gktl::InitLevel::KernelObjects);
} // namespace ours::time
