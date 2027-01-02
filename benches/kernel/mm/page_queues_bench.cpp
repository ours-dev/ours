/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
//
// `pagequeues.bench`: microbenchmark for PageQueues hot paths and aging folds.
//
// Cases:
//   harvest-2m-leaf         8 x 2 MiB large leaves mapped into a scratch user
//                           address space, touched before every round so all
//                           8 hardware Accessed bits are set, then harvested
//                           via PageQueues::rotate() (exercising
//                           PageQueues::take_accessed() on 2 MiB leaves).
//   mark-accessed-512-cold  512 reclaimable pages aged >= 2 generations, each
//                           marked accessed via PageQueues::mark_accessed().
//   mark-accessed-512-hot   the same 512 reclaimable pages already in the
//                           newest generation, marked accessed again.
//   rotate-fold-2048        2048 unmapped reclaimable pages in the oldest
//                           generation slot; each round rotates the full ring
//                           and folds all 2048 pages forward.
//   harvest-4k-anon-512     512 x 4 KiB anonymous pages touched in a user
//                           aspace active across all online CPUs, harvested via
//                           PageQueues::rotate().
//   harvest-4k-reclaim-512  512 x 4 KiB reclaimable pages touched in a user
//                           aspace active across all online CPUs, harvested via
//                           PageQueues::rotate().
//   harvest-4k-reclaim-sparse-4
//                           4 strided pages touched out of 512 x 4 KiB
//                           reclaimable pages in a user aspace active across
//                           all online CPUs, harvested via PageQueues::rotate().
//   harvest-4k-idle-512     same 512 x 4 KiB anonymous pages when untouched
//                           since the previous harvest.
//   reclaim-4k-unmapped-64  64 supplied reclaimable pages evicted via
//                           PageQueues::reclaim(64) with no user mappings.
//   reclaim-4k-mapped-64    64 supplied reclaimable pages mapped read-only in
//                           a user aspace active across all online CPUs,
//                           evicted via PageQueues::reclaim(64).
//   dedup-zero-unmapped-64  64 committed zero-fork anonymous pages deduplicated
//                           via PageQueues::dedup_zero_pages(64) unmapped.
//   dedup-zero-mapped-64    64 committed zero-fork anonymous pages mapped RW in
//                           a user aspace active across all online CPUs,
//                           deduplicated via PageQueues::dedup_zero_pages(64).
#include <ours/arch/aspace_layout.hpp>
#include <ours/cpu.hpp>
#include <ours/mm/alloc_flags.hpp>
#include <ours/mm/memory_reclaimer.hpp>
#include <ours/mm/page_queues.hpp>
#include <ours/mm/page_request.hpp>
#include <ours/mm/pm_node.hpp>
#include <ours/mm/pmm.hpp>
#include <ours/mm/vm_area.hpp>
#include <ours/mm/vm_aspace.hpp>
#include <ours/mm/vm_cow_pages.hpp>
#include <ours/mm/vm_fault.hpp>
#include <ours/mm/vm_mapping.hpp>
#include <ours/mm/vm_object_paged.hpp>
#include <ours/mm/vm_page_splice_list.hpp>
#include <ours/task/auto_preempt_disabler.hpp>
#include <ours/task/thread.hpp>
#include <ours/time/clock.hpp>

#include <array>
#include <atomic>

#include <arch/spin_hint.hpp>
#include <bench/run.hpp>
#include <gktl/command.hpp>
#include <gktl/options.hpp>
#include <gktl/report.hpp>
#include <heap/new.hpp>
#include <logz4/log.hpp>
#include <user_copy/user_copy.hpp>
#include <ustl/rc.hpp>
#include <ustl/util/enum_bits.hpp>

namespace ours {
namespace {
    class PageArray final {
      public:
        PageArray() = default;
        ~PageArray() {
            delete[] m_data;
        }
        PageArray(PageArray const &) = delete;
        auto operator=(PageArray const &) -> PageArray & = delete;

        [[nodiscard]]
        auto allocate(usize const count) -> bool {
            m_data = new (mm::ALLOC_KERNEL) mm::VmPage *[count];
            if (m_data == nullptr) {
                return false;
            }
            m_size = count;
            return true;
        }

        auto set(usize const index, mm::VmPage *const page) -> void {
            m_data[index] = page;
        }

        [[nodiscard]]
        auto size() const -> usize {
            return m_size;
        }

        [[nodiscard]]
        auto operator[](usize const index) const -> mm::VmPage * {
            return m_data[index];
        }

      private:
        mm::VmPage **m_data = nullptr;
        usize m_size = 0;
    };
    constexpr usize LARGE_LEAF_BYTES = 2_mb;
    constexpr usize NUM_LARGE_LEAVES = 8;
    constexpr usize LARGE_VMO_BYTES = NUM_LARGE_LEAVES * LARGE_LEAF_BYTES;
    constexpr usize NUM_MARK_PAGES = 512;
    constexpr usize NUM_FOLD_PAGES = 2048;
    constexpr usize NUM_HARVEST_4K_PAGES = 512;
    constexpr usize SPARSE_HARVEST_STRIDE = 128;
    constexpr usize NUM_RECLAIM_PAGES = 64;
    constexpr usize MAX_HARVEST_PEERS = 15;
    constexpr usize DEFAULT_SAMPLES = 20;

    class SilentProvider final: public mm::PageProvider {
        auto send_async_request(mm::PageRequest *) -> void override {}
        auto clear_async_request(mm::PageRequest *) -> void override {}
        auto swap_async_request(mm::PageRequest *, mm::PageRequest *) -> void override {}
        auto wait_on_event(sync::Event *, task::Interruptible) -> Status override {
            return Status::TimeOut;
        }
        auto on_detach() -> void override {}
        auto on_close() -> void override {}
    };

    auto attach_aspace(mm::VmAspace *const next) -> mm::VmAspace * {
        task::AutoPreemptDisabler no_preemption;
        auto *const thread = task::Thread::Current::get();
        auto *const previous = thread->aspace();
        thread->set_aspace(next);
        mm::VmAspace::switch_aspace(previous, next);
        return previous;
    }

    /// Creates a PageSource-backed VMO with |num_pages| supplied reclaimable
    /// pages pinned to node 0 so all pages belong to node 0's PageQueues.
    auto make_reclaimable_vmo(usize const num_pages, ustl::Arc<mm::VmObjectPaged> *const out_vmo,
                              PageArray *const out_pages) -> Status {
        auto *const provider = new (mm::ALLOC_KERNEL) SilentProvider();
        if (provider == nullptr) {
            return Status::OutOfMem;
        }
        ustl::Arc<mm::PageSource> source;
        if (auto const status =
                mm::PageSource::create(ustl::Arc<mm::PageProvider>::adopt(provider), &source);
            status != Status::Ok) {
            return status;
        }
        ustl::Arc<mm::VmObjectPaged> vmo;
        if (auto const status = mm::VmObjectPaged::with_source(
                source, mm::ALLOC_USER, num_pages * PAGE_SIZE, mm::VmoFlags::Lazy, &vmo);
            status != Status::Ok) {
            return status;
        }

        if (out_pages != nullptr && !out_pages->allocate(num_pages)) {
            return Status::OutOfMem;
        }

        mm::VmPageSpliceList pages(num_pages);
        for (usize i = 0; i < num_pages; ++i) {
            auto frame = mm::alloc_frames(mm::ALLOC_KERNEL | mm::Gaf::Zero, 0);
            if (!frame) {
                return Status::OutOfMem;
            }
            auto *const ptr = frame.value();
            auto entry = mm::VmPageOrMarker::page(ptr);
            if (auto const status = pages.append(i, entry); status != Status::Ok) {
                mm::free_frames(entry.release_page());
                return status;
            }
            if (out_pages != nullptr) {
                out_pages->set(i, ptr);
            }
        }
        pages.finalize();

        if (auto const status = vmo->supply_pages(0, num_pages * PAGE_SIZE, &pages,
                                                  mm::VmObjectPaged::SupplyOptions::Default);
            status != Status::Ok) {
            return status;
        }

        *out_vmo = std::move(vmo);
        return Status::Ok;
    }

    auto emit_sample(bool const csv, char const *const case_name, char const *const metric,
                     char const *const unit, u64 const value) -> void {
        if (csv) {
            log::info("pagequeues.bench: csv,{},{},{},{}", case_name, metric, unit, value);
        }
    }

    auto bench_harvest_2m_leaves(usize const samples, bool const csv) -> Status {
        ustl::Arc<mm::VmAspace> aspace;
        if (auto const status = mm::VmAspace::create(USER_ASPACE_BASE, USER_ASPACE_RESTRICTED_SIZE,
                                                     mm::VmasKind::User, mm::VmasFlags::None,
                                                     "pagequeues.bench", &aspace);
            status != Status::Ok) {
            return status;
        }

        ustl::Arc<mm::VmObjectPaged> vmo;
        auto const vmo_flags = mm::VmoFlags::Lazy | mm::VmoFlags::LargePages;
        if (auto const status =
                mm::VmObjectPaged::create(mm::ALLOC_USER, LARGE_VMO_BYTES, vmo_flags, &vmo);
            status != Status::Ok) {
            auto _ = aspace->destroy();
            return status;
        }

        auto const rw = mm::MmuFlags::Readable | mm::MmuFlags::Writable | mm::MmuFlags::User;
        auto mapped = aspace->root_vma()->map_vmo(VirtAddr::Anywhere, LARGE_VMO_BYTES, 0, rw,
                                                  mm::VmaFlags::PermMask, vmo, mm::MapOptions::Lazy,
                                                  "pagequeues.bench");
        if (mapped.is_err()) {
            auto _ = aspace->destroy();
            return mapped.unwrap_err();
        }
        auto const base = mapped.unwrap()->base();
        auto *const previous = attach_aspace(aspace.as_ptr_mut());

        // Fault in all 8 x 2 MiB leaves once so every round measures steady-state
        // accessed-bit harvesting rather than initial allocation.
        auto status = Status::Ok;
        for (usize i = 0; i < NUM_LARGE_LEAVES && status == Status::Ok; ++i) {
            auto const va = base + i * LARGE_LEAF_BYTES;
            u8 const byte = static_cast<u8>(i);
            while (true) {
                auto const copied = user_copy::copy_to_user_capture_faults(va, &byte, sizeof(byte));
                if (copied.fault.is_none()) {
                    status = copied.status;
                    break;
                }
                status = task::Thread::Current::soft_fault(copied.fault->va, copied.fault->cause);
                if (status != Status::Ok) {
                    break;
                }
            }
        }

        if (status == Status::Ok) {
            auto &queues = mm::find_node(0)->page_queues();
            u64 total_ns = 0;
            for (usize round = 0; round <= samples; ++round) {
                // Touch each 2 MiB leaf so the hardware Accessed bit is set again
                // after the previous harvest's clear + TLB shootdown.
                for (usize i = 0; i < NUM_LARGE_LEAVES; ++i) {
                    u8 byte = 0;
                    auto const va = base + i * LARGE_LEAF_BYTES;
                    auto const copy_status = user_copy::copy_from_user(&byte, va, sizeof(byte));
                    if (copy_status != Status::Ok) {
                        status = copy_status;
                        break;
                    }
                }
                if (status != Status::Ok) {
                    break;
                }

                auto const start = time::SteadyClock::now();
                queues.rotate();
                auto const elapsed_ns = static_cast<u64>(
                    duration_cast<Nanoseconds>(time::SteadyClock::now() - start).count());
                if (round > 0) {
                    auto const per_leaf_ns = elapsed_ns / NUM_LARGE_LEAVES;
                    total_ns += per_leaf_ns;
                    emit_sample(csv, "harvest-2m-leaf", "ns/leaf", "ns", per_leaf_ns);
                }
            }
            if (status == Status::Ok && !csv) {
                log::info(
                    "pagequeues.bench: harvest-2m-leaf ({} leaves x {} rounds): avg {} ns/leaf",
                    NUM_LARGE_LEAVES, samples, total_ns / samples);
            }
        }

        attach_aspace(previous);
        vmo = {};
        auto const closed = aspace->destroy();
        if (status == Status::Ok) {
            status = closed;
        }
        return status;
    }

    auto bench_mark_accessed(usize const samples, bool const csv) -> Status {
        ustl::Arc<mm::VmObjectPaged> vmo;
        PageArray pages;
        if (auto const status = make_reclaimable_vmo(NUM_MARK_PAGES, &vmo, &pages);
            status != Status::Ok) {
            return status;
        }

        auto &queues = mm::find_node(0)->page_queues();
        u64 cold_total_ns = 0;
        u64 hot_total_ns = 0;

        for (usize round = 0; round <= samples; ++round) {
            // Age all 512 pages two generations before the cold pass.
            queues.rotate();
            queues.rotate();

            auto const cold_start = time::SteadyClock::now();
            for (usize i = 0; i < pages.size(); ++i) {
                queues.mark_accessed(pages[i]);
            }
            auto const cold_ns = static_cast<u64>(
                duration_cast<Nanoseconds>(time::SteadyClock::now() - cold_start).count());

            auto const hot_start = time::SteadyClock::now();
            for (usize i = 0; i < pages.size(); ++i) {
                queues.mark_accessed(pages[i]);
            }
            auto const hot_ns = static_cast<u64>(
                duration_cast<Nanoseconds>(time::SteadyClock::now() - hot_start).count());

            if (round > 0) {
                cold_total_ns += cold_ns;
                hot_total_ns += hot_ns;
                emit_sample(csv, "mark-accessed-512-cold", "ns/512pages", "ns", cold_ns);
                emit_sample(csv, "mark-accessed-512-hot", "ns/512pages", "ns", hot_ns);
            }
        }

        if (!csv) {
            log::info("pagequeues.bench: mark-accessed-512-cold ({} rounds): avg {} ns/512pages",
                      samples, cold_total_ns / samples);
            log::info("pagequeues.bench: mark-accessed-512-hot  ({} rounds): avg {} ns/512pages",
                      samples, hot_total_ns / samples);
        }
        return Status::Ok;
    }

    auto bench_rotate_fold(usize const samples, bool const csv) -> Status {
        ustl::Arc<mm::VmObjectPaged> vmo;
        if (auto const status = make_reclaimable_vmo(NUM_FOLD_PAGES, &vmo, nullptr);
            status != Status::Ok) {
            return status;
        }

        auto &queues = mm::find_node(0)->page_queues();
        // Push the 2048 pages all the way to the oldest slot so every measured
        // rotation exercises the full-ring fold path on all 2048 pages.
        for (usize i = 0; i < mm::PageQueues::NUM_RECLAIMABLE; ++i) {
            queues.rotate();
        }

        u64 total_ns = 0;
        for (usize round = 0; round <= samples; ++round) {
            auto const start = time::SteadyClock::now();
            queues.rotate();
            auto const elapsed_ns = static_cast<u64>(
                duration_cast<Nanoseconds>(time::SteadyClock::now() - start).count());
            if (round > 0) {
                total_ns += elapsed_ns;
                emit_sample(csv, "rotate-fold-2048", "ns/rotate", "ns", elapsed_ns);
            }
        }

        if (!csv) {
            log::info("pagequeues.bench: rotate-fold-2048 ({} rounds): avg {} ns/rotate", samples,
                      total_ns / samples);
        }
        return Status::Ok;
    }

    enum class HarvestGroupState : u8 {
        None = 0,

        /// Set once the calling thread's hard affinity has been narrowed.
        LeaderPinned = 0_bit,

        /// Set once the calling thread has switched into the target aspace.
        LeaderAttached = 1_bit,
    };
    USTL_ENABLE_ENUM_BITMASK(HarvestGroupState);

    class HarvestPeerGroup final {
      public:
        HarvestPeerGroup() = default;
        ~HarvestPeerGroup() {
            stop();
        }
        HarvestPeerGroup(HarvestPeerGroup const &) = delete;
        auto operator=(HarvestPeerGroup const &) -> HarvestPeerGroup & = delete;

        [[nodiscard]]
        auto start(mm::VmAspace *const aspace) -> Status {
            auto const online = Cpu::online_mask();
            usize count = 0;
            std::array<CpuNum, MAX_HARVEST_PEERS + 1> cpus{};
            online.for_each([&](CpuNum const cpu) -> void {
                if (count < cpus.size()) {
                    cpus[count] = cpu;
                    ++count;
                }
            });

            m_aspace = aspace;
            if (count > 0) {
                m_state |= HarvestGroupState::LeaderPinned;
                task::Thread::Current::get()->set_cpu_affinity_hard(CpuMask::of(cpus[0]));
            }
            m_previous_leader_aspace = attach_aspace(aspace);
            m_state |= HarvestGroupState::LeaderAttached;

            m_ready.store(0, std::memory_order_relaxed);
            m_stop.store(false, std::memory_order_relaxed);
            m_peer_count = 0;

            for (usize i = 1; i < count; ++i) {
                auto *const worker = task::Thread::spawn(
                    "pq-peer",
                    [](void *const self) -> i32 {
                        return static_cast<HarvestPeerGroup *>(self)->peer_loop();
                    },
                    this, task::DEFAULT_PRIORITY);
                if (worker == nullptr) {
                    stop();
                    return Status::OutOfMem;
                }
                worker->set_cpu_affinity_hard(CpuMask::of(cpus[i]));
                m_peers[m_peer_count] = worker;
                ++m_peer_count;
                // Newly spawned thread transitions cleanly to runnable here.
                auto _ = worker->resume();
            }

            while (m_ready.load(std::memory_order_acquire) < m_peer_count) {
                arch::spin_hint();
            }
            return Status::Ok;
        }

        auto stop() -> void {
            if (m_peer_count > 0) {
                m_stop.store(true, std::memory_order_release);
                for (usize i = 0; i < m_peer_count; ++i) {
                    i32 rc = 0;
                    auto _ = m_peers[i]->join(&rc, time::Deadline::infinite());
                    m_peers[i] = nullptr;
                }
                m_peer_count = 0;
            }
            if (!!(m_state & HarvestGroupState::LeaderAttached)) {
                attach_aspace(m_previous_leader_aspace);
                m_previous_leader_aspace = nullptr;
                m_state &= ~HarvestGroupState::LeaderAttached;
            }
            if (!!(m_state & HarvestGroupState::LeaderPinned)) {
                task::Thread::Current::get()->set_cpu_affinity_hard(cpu_possible_mask());
                m_state &= ~HarvestGroupState::LeaderPinned;
            }
        }

      private:
        auto peer_loop() -> i32 {
            auto *const previous = attach_aspace(m_aspace);
            m_ready.fetch_add(1, std::memory_order_release);
            while (!m_stop.load(std::memory_order_acquire)) {
                arch::spin_hint();
            }
            attach_aspace(previous);
            return 0;
        }

        mm::VmAspace *m_aspace = nullptr;
        mm::VmAspace *m_previous_leader_aspace = nullptr;
        std::array<task::Thread *, MAX_HARVEST_PEERS> m_peers{};
        usize m_peer_count = 0;
        std::atomic<usize> m_ready{0};
        std::atomic<bool> m_stop{false};
        HarvestGroupState m_state = HarvestGroupState::None;
    };

    auto touch_pages_ro(VirtAddr const base, usize const num_pages, usize const stride) -> Status {
        DEBUG_ASSERT(stride > 0);
        for (usize i = 0; i < num_pages; i += stride) {
            auto const va = base + i * PAGE_SIZE;
            u8 byte = 0;
            while (true) {
                auto const copied =
                    user_copy::copy_from_user_capture_faults(&byte, va, sizeof(byte));
                if (copied.fault.is_none()) {
                    if (copied.status != Status::Ok) {
                        return copied.status;
                    }
                    break;
                }
                auto const status =
                    task::Thread::Current::soft_fault(copied.fault->va, copied.fault->cause);
                if (status != Status::Ok) {
                    return status;
                }
            }
        }
        return Status::Ok;
    }

    auto supply_reclaimable_pages(mm::VmObjectPaged &vmo, usize const num_pages, NodeId const nid)
        -> Status {
        mm::VmPageSpliceList pages(num_pages);
        auto const alloc_flags = mm::ALLOC_KERNEL | mm::Gaf::Zero | mm::Gaf::ThisNode;
        for (usize i = 0; i < num_pages; ++i) {
            auto frame = mm::alloc_frames(alloc_flags, 0, nid);
            if (!frame) {
                return Status::OutOfMem;
            }
            auto entry = mm::VmPageOrMarker::page(frame.value());
            if (auto const status = pages.append(i, entry); status != Status::Ok) {
                mm::free_frames(entry.release_page());
                return status;
            }
        }
        pages.finalize();
        return vmo.supply_pages(0, num_pages * PAGE_SIZE, &pages,
                                mm::VmObjectPaged::SupplyOptions::Default);
    }

    auto touch_pages_rw_zero(VirtAddr const base, usize const num_pages) -> Status {
        u8 const zero = 0;
        for (usize i = 0; i < num_pages; ++i) {
            auto const va = base + i * PAGE_SIZE;
            while (true) {
                auto const copied = user_copy::copy_to_user_capture_faults(va, &zero, sizeof(zero));
                if (copied.fault.is_none()) {
                    if (copied.status != Status::Ok) {
                        return copied.status;
                    }
                    break;
                }
                auto const status =
                    task::Thread::Current::soft_fault(copied.fault->va, copied.fault->cause);
                if (status != Status::Ok) {
                    return status;
                }
            }
        }
        return Status::Ok;
    }

    auto bench_reclaim_4k(bool const mapped_case, usize const samples, bool const csv,
                          char const *const case_name) -> Status {
        mm::MemoryReclaimer::Pause const pause{mm::MemoryReclaimer::get()};
        constexpr usize BYTES = NUM_RECLAIM_PAGES * PAGE_SIZE;

        auto *const provider = new (mm::ALLOC_KERNEL) SilentProvider();
        if (provider == nullptr) {
            return Status::OutOfMem;
        }
        ustl::Arc<mm::PageSource> source;
        if (auto const status =
                mm::PageSource::create(ustl::Arc<mm::PageProvider>::adopt(provider), &source);
            status != Status::Ok) {
            return status;
        }
        ustl::Arc<mm::VmObjectPaged> vmo;
        if (auto const status = mm::VmObjectPaged::with_source(source, mm::ALLOC_USER, BYTES,
                                                               mm::VmoFlags::Lazy, &vmo);
            status != Status::Ok) {
            return status;
        }

        ustl::Arc<mm::VmAspace> aspace;
        VirtAddr base{0};
        HarvestPeerGroup peers;
        auto status = Status::Ok;
        bool pinned_unmapped = false;

        if (mapped_case) {
            status = mm::VmAspace::create(USER_ASPACE_BASE, USER_ASPACE_RESTRICTED_SIZE,
                                          mm::VmasKind::User, mm::VmasFlags::None, "pq.reclaim",
                                          &aspace);
            if (status == Status::Ok) {
                auto const ro = mm::MmuFlags::Readable | mm::MmuFlags::User;
                auto mapped = aspace->root_vma()->map_vmo(VirtAddr::Anywhere, BYTES, 0, ro,
                                                          mm::VmaFlags::PermMask, vmo,
                                                          mm::MapOptions::Lazy, "reclaim-4k");
                if (mapped.is_err()) {
                    status = mapped.unwrap_err();
                } else {
                    base = mapped.unwrap()->base();
                    status = peers.start(aspace.as_ptr_mut());
                }
            }
        } else {
            task::Thread::Current::get()->set_cpu_affinity_hard(CpuMask::of(Cpu::id()));
            pinned_unmapped = true;
        }

        auto const nid = mm::current_node();
        auto &queues = mm::find_node(nid)->page_queues();
        if (status == Status::Ok) {
            auto _ = queues.reclaim(~usize{0});
        }

        u64 total_ns = 0;
        for (usize round = 0; round <= samples && status == Status::Ok; ++round) {
            status = supply_reclaimable_pages(*vmo, NUM_RECLAIM_PAGES, nid);
            if (status != Status::Ok) {
                break;
            }
            if (mapped_case) {
                status = touch_pages_ro(base, NUM_RECLAIM_PAGES, 1);
                if (status != Status::Ok) {
                    break;
                }
            }

            auto const start = time::SteadyClock::now();
            auto const freed = queues.reclaim(NUM_RECLAIM_PAGES);
            auto const elapsed_ns = static_cast<u64>(
                duration_cast<Nanoseconds>(time::SteadyClock::now() - start).count());
            if (freed != NUM_RECLAIM_PAGES || vmo->committed_pages(0, BYTES) != 0) {
                status = Status::InternalError;
                break;
            }
            if (round > 0) {
                total_ns += elapsed_ns;
                emit_sample(csv, case_name, "ns/64pages", "ns", elapsed_ns);
            }
        }

        if (mapped_case) {
            peers.stop();
            if (aspace) {
                if (base != VirtAddr{0}) {
                    auto _ = aspace->root_vma()->unmap(base, BYTES);
                }
                vmo = {};
                auto const closed = aspace->destroy();
                if (status == Status::Ok) {
                    status = closed;
                }
            }
        } else {
            vmo = {};
            if (pinned_unmapped) {
                task::Thread::Current::get()->set_cpu_affinity_hard(cpu_possible_mask());
            }
        }

        if (status == Status::Ok && !csv) {
            log::info("pagequeues.bench: {} ({} rounds): avg {} ns/64pages", case_name, samples,
                      total_ns / samples);
        }
        return status;
    }

    auto bench_dedup_zero_4k(bool const mapped_case, usize const samples, bool const csv,
                             char const *const case_name) -> Status {
        mm::MemoryReclaimer::Pause const pause{mm::MemoryReclaimer::get()};
        constexpr usize BYTES = NUM_RECLAIM_PAGES * PAGE_SIZE;

        ustl::Arc<mm::VmObjectPaged> vmo;
        if (auto const status =
                mm::VmObjectPaged::create(mm::ALLOC_USER, BYTES, mm::VmoFlags::Lazy, &vmo);
            status != Status::Ok) {
            return status;
        }

        ustl::Arc<mm::VmAspace> aspace;
        VirtAddr base{0};
        HarvestPeerGroup peers;
        auto status = Status::Ok;
        bool pinned_unmapped = false;

        if (mapped_case) {
            status =
                mm::VmAspace::create(USER_ASPACE_BASE, USER_ASPACE_RESTRICTED_SIZE,
                                     mm::VmasKind::User, mm::VmasFlags::None, "pq.dedup", &aspace);
            if (status == Status::Ok) {
                auto const rw =
                    mm::MmuFlags::Readable | mm::MmuFlags::Writable | mm::MmuFlags::User;
                auto mapped = aspace->root_vma()->map_vmo(VirtAddr::Anywhere, BYTES, 0, rw,
                                                          mm::VmaFlags::PermMask, vmo,
                                                          mm::MapOptions::Lazy, "dedup-4k");
                if (mapped.is_err()) {
                    status = mapped.unwrap_err();
                } else {
                    base = mapped.unwrap()->base();
                    status = peers.start(aspace.as_ptr_mut());
                }
            }
        } else {
            task::Thread::Current::get()->set_cpu_affinity_hard(CpuMask::of(Cpu::id()));
            pinned_unmapped = true;
        }

        auto &queues = mm::find_node(mm::current_node())->page_queues();
        if (status == Status::Ok) {
            // Drain any boot-time zero-fork pages once so each round measures
            // deduplication of this benchmark VMO's 64 pages alone.
            auto _ = queues.dedup_zero_pages(~usize{0});
        }

        u64 total_ns = 0;
        for (usize round = 0; round <= samples && status == Status::Ok; ++round) {
            if (mapped_case) {
                status = touch_pages_rw_zero(base, NUM_RECLAIM_PAGES);
            } else {
                status = vmo->commit_range(0, BYTES);
            }
            if (status != Status::Ok) {
                break;
            }

            auto const start = time::SteadyClock::now();
            auto const freed = queues.dedup_zero_pages(NUM_RECLAIM_PAGES);
            auto const elapsed_ns = static_cast<u64>(
                duration_cast<Nanoseconds>(time::SteadyClock::now() - start).count());
            if (freed != NUM_RECLAIM_PAGES || vmo->committed_pages(0, BYTES) != 0) {
                status = Status::InternalError;
                break;
            }
            if (round > 0) {
                total_ns += elapsed_ns;
                emit_sample(csv, case_name, "ns/64pages", "ns", elapsed_ns);
            }
        }

        if (mapped_case) {
            peers.stop();
            if (aspace) {
                if (base != VirtAddr{0}) {
                    auto _ = aspace->root_vma()->unmap(base, BYTES);
                }
                vmo = {};
                auto const closed = aspace->destroy();
                if (status == Status::Ok) {
                    status = closed;
                }
            }
        } else {
            vmo = {};
            if (pinned_unmapped) {
                task::Thread::Current::get()->set_cpu_affinity_hard(cpu_possible_mask());
            }
        }

        if (status == Status::Ok && !csv) {
            log::info("pagequeues.bench: {} ({} rounds): avg {} ns/64pages", case_name, samples,
                      total_ns / samples);
        }
        return status;
    }

    auto bench_harvest_4k(bool const reclaimable, usize const touch_stride, usize const samples,
                          bool const csv, char const *const case_name) -> Status {
        ustl::Arc<mm::VmAspace> aspace;
        if (auto const status = mm::VmAspace::create(USER_ASPACE_BASE, USER_ASPACE_RESTRICTED_SIZE,
                                                     mm::VmasKind::User, mm::VmasFlags::None,
                                                     "pq.harvest4k", &aspace);
            status != Status::Ok) {
            return status;
        }

        constexpr usize BYTES = NUM_HARVEST_4K_PAGES * PAGE_SIZE;
        ustl::Arc<mm::VmObjectPaged> vmo;
        if (reclaimable) {
            if (auto const status = make_reclaimable_vmo(NUM_HARVEST_4K_PAGES, &vmo, nullptr);
                status != Status::Ok) {
                auto _ = aspace->destroy();
                return status;
            }
        } else {
            if (auto const status =
                    mm::VmObjectPaged::create(mm::ALLOC_USER, BYTES, mm::VmoFlags::Lazy, &vmo);
                status != Status::Ok) {
                auto _ = aspace->destroy();
                return status;
            }
            if (auto const status = vmo->commit_range(0, BYTES); status != Status::Ok) {
                auto _ = aspace->destroy();
                return status;
            }
        }

        // MapOptions::Resident installs PTEs for the already-resident pages
        // without calling require_owned_page(), which would dirty source-backed
        // pages into PageKind::Anonymous before the harvest loop begins.
        auto const ro = mm::MmuFlags::Readable | mm::MmuFlags::User;
        auto mapped =
            aspace->root_vma()->map_vmo(VirtAddr::Anywhere, BYTES, 0, ro, mm::VmaFlags::PermMask,
                                        vmo, mm::MapOptions::Resident, "harvest-4k");
        if (mapped.is_err()) {
            auto _ = aspace->destroy();
            return mapped.unwrap_err();
        }
        auto const base = mapped.unwrap()->base();
        mapped = ustl::err(Status::Ok);

        auto &queues = mm::find_node(0)->page_queues();
        DEBUG_ASSERT(!reclaimable ||
                     queues.count(mm::PageQueues::PageKind::Reclaimable) >= NUM_HARVEST_4K_PAGES);

        HarvestPeerGroup peers;
        auto status = peers.start(aspace.as_ptr_mut());
        if (status == Status::Ok) {
            status = touch_pages_ro(base, NUM_HARVEST_4K_PAGES, 1);
        }

        if (status == Status::Ok && touch_stride != 1) {
            // Clear accessed bits across all 512 leaves ahead of time so idle
            // and sparse rounds start with zero stale hardware Accessed bits.
            queues.rotate();
        }

        u64 total_ns = 0;
        for (usize round = 0; round <= samples && status == Status::Ok; ++round) {
            if (touch_stride != 0) {
                status = touch_pages_ro(base, NUM_HARVEST_4K_PAGES, touch_stride);
                if (status != Status::Ok) {
                    break;
                }
            }
            auto const start = time::SteadyClock::now();
            queues.rotate();
            auto const elapsed_ns = static_cast<u64>(
                duration_cast<Nanoseconds>(time::SteadyClock::now() - start).count());
            if (round > 0) {
                total_ns += elapsed_ns;
                emit_sample(csv, case_name, "ns/harvest", "ns", elapsed_ns);
            }
        }

        peers.stop();
        auto _ = aspace->root_vma()->unmap(base, BYTES);
        vmo = {};
        auto const closed = aspace->destroy();
        if (status == Status::Ok) {
            status = closed;
            if (!csv) {
                log::info("pagequeues.bench: {} ({} rounds): avg {} ns/harvest", case_name, samples,
                          total_ns / samples);
            }
        }
        return status;
    }

    auto pagequeues_bench_command(gktl::Invocation const &invocation) -> int {
        auto options = gktl::Options{"pagequeues.bench"};
        options.add<bool>("all").help("run hardware-only metrics on an emulator too");
        options.add<bool>("csv").help("emit raw CSV samples for `./ours perf stats`");
        options.add<u64>("samples")
            .defaults_to(u64{DEFAULT_SAMPLES})
            .help("number of measured rounds");
        auto const parsed = options.parse(invocation);
        if (parsed.is_err()) {
            gktl::reject(options, parsed.unwrap_err());
            return 1;
        }
        auto const &args = parsed.unwrap();
        auto const csv = args.get<bool>("csv");
        auto const samples = static_cast<usize>(args.get<u64>("samples"));
        if (samples == 0) {
            log::error("pagequeues.bench: samples must be > 0");
            return 1;
        }

        bench::Run const run("pagequeues.bench", args.get<bool>("all"));
        if (csv) {
            log::info("pagequeues.bench: csv,case,metric,unit,value");
        }

        if (run.measures("harvest-2m-leaf", bench::Needs::AnyMachine)) {
            if (auto const status = bench_harvest_2m_leaves(samples, csv); status != Status::Ok) {
                log::error("pagequeues.bench: harvest-2m-leaf failed: {}", to_string(status));
                return 1;
            }
        }
        if (run.measures("mark-accessed-512", bench::Needs::AnyMachine)) {
            if (auto const status = bench_mark_accessed(samples, csv); status != Status::Ok) {
                log::error("pagequeues.bench: mark-accessed-512 failed: {}", to_string(status));
                return 1;
            }
        }
        if (run.measures("rotate-fold-2048", bench::Needs::AnyMachine)) {
            if (auto const status = bench_rotate_fold(samples, csv); status != Status::Ok) {
                log::error("pagequeues.bench: rotate-fold-2048 failed: {}", to_string(status));
                return 1;
            }
        }
        if (run.measures("harvest-4k-anon-512", bench::Needs::AnyMachine)) {
            if (auto const status = bench_harvest_4k(false, 1, samples, csv, "harvest-4k-anon-512");
                status != Status::Ok) {
                log::error("pagequeues.bench: harvest-4k-anon-512 failed: {}", to_string(status));
                return 1;
            }
        }
        if (run.measures("harvest-4k-reclaim-512", bench::Needs::AnyMachine)) {
            if (auto const status =
                    bench_harvest_4k(true, 1, samples, csv, "harvest-4k-reclaim-512");
                status != Status::Ok) {
                log::error("pagequeues.bench: harvest-4k-reclaim-512 failed: {}",
                           to_string(status));
                return 1;
            }
        }
        if (run.measures("harvest-4k-reclaim-sparse-4", bench::Needs::AnyMachine)) {
            if (auto const status = bench_harvest_4k(true, SPARSE_HARVEST_STRIDE, samples, csv,
                                                     "harvest-4k-reclaim-sparse-4");
                status != Status::Ok) {
                log::error("pagequeues.bench: harvest-4k-reclaim-sparse-4 failed: {}",
                           to_string(status));
                return 1;
            }
        }
        if (run.measures("harvest-4k-idle-512", bench::Needs::AnyMachine)) {
            if (auto const status = bench_harvest_4k(false, 0, samples, csv, "harvest-4k-idle-512");
                status != Status::Ok) {
                log::error("pagequeues.bench: harvest-4k-idle-512 failed: {}", to_string(status));
                return 1;
            }
        }
        if (run.measures("reclaim-4k-unmapped-64", bench::Needs::AnyMachine)) {
            if (auto const status = bench_reclaim_4k(false, samples, csv, "reclaim-4k-unmapped-64");
                status != Status::Ok) {
                log::error("pagequeues.bench: reclaim-4k-unmapped-64 failed: {}",
                           to_string(status));
                return 1;
            }
        }
        if (run.measures("reclaim-4k-mapped-64", bench::Needs::AnyMachine)) {
            if (auto const status = bench_reclaim_4k(true, samples, csv, "reclaim-4k-mapped-64");
                status != Status::Ok) {
                log::error("pagequeues.bench: reclaim-4k-mapped-64 failed: {}", to_string(status));
                return 1;
            }
        }
        if (run.measures("dedup-zero-unmapped-64", bench::Needs::AnyMachine)) {
            if (auto const status =
                    bench_dedup_zero_4k(false, samples, csv, "dedup-zero-unmapped-64");
                status != Status::Ok) {
                log::error("pagequeues.bench: dedup-zero-unmapped-64 failed: {}",
                           to_string(status));
                return 1;
            }
        }
        if (run.measures("dedup-zero-mapped-64", bench::Needs::AnyMachine)) {
            if (auto const status = bench_dedup_zero_4k(true, samples, csv, "dedup-zero-mapped-64");
                status != Status::Ok) {
                log::error("pagequeues.bench: dedup-zero-mapped-64 failed: {}", to_string(status));
                return 1;
            }
        }
        return run.finish();
    }
} // namespace
} // namespace ours

GKTL_COMMAND(PageQueuesBench, "pagequeues.bench", ours::pagequeues_bench_command,
             "pagequeues.bench [csv] [samples=N] [all]: PageQueues harvest, mark_accessed, and "
             "aging fold timings");
