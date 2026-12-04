/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
//
// `tlbshootdown.bench`: microbenchmark for SMP TLB shootdown scaling, multi-map
// COW write-permission stripping, single-page COW remap, and VMA placement.
//
// Cases:
//   smp-unmap-1            unmap 1 committed RW page with all online CPUs active in the aspace.
//   smp-unmap-16           unmap 16 committed RW pages with all online CPUs active.
//   smp-unmap-64           unmap 64 committed RW pages with all online CPUs active.
//   smp-unmap-256          unmap 256 committed RW pages with all online CPUs active.
//   smp-unmap-1024         unmap 1024 committed RW pages with all online CPUs active.
//   smp-clone-1map         clone a 64-page RW VMO mapped once with all online CPUs active.
//   smp-clone-4map         clone a 64-page RW VMO mapped 4 times with all online CPUs active.
//   smp-clone-8map         clone a 64-page RW VMO mapped 8 times with all online CPUs active.
//   local-cow-remap-64     64 COW write faults with only the calling CPU active in the aspace.
//   smp-cow-remap-64       64 COW write faults with all online CPUs active in the aspace.
//   vma-map-anywhere-16    map_vmo(Anywhere, Lazy) + unmap with 16 live mappings in the VMA.
//   vma-map-anywhere-512   map_vmo(Anywhere, Lazy) + unmap with 512 live mappings in the VMA.
//   vma-map-commit-64      map_vmo(Anywhere, Commit) + unmap of a 64-page resident VMO (1 CPU).
#include <ours/arch/aspace_layout.hpp>
#include <ours/cpu.hpp>
#include <ours/mm/alloc_flags.hpp>
#include <ours/mm/vm_area.hpp>
#include <ours/mm/vm_aspace.hpp>
#include <ours/mm/vm_mapping.hpp>
#include <ours/mm/vm_object_paged.hpp>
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
    constexpr usize DEFAULT_SAMPLES = 20;
    constexpr usize WARMUP_ROUNDS = 3;
    constexpr usize MAX_PEERS = 15;
    constexpr usize CLONE_PAGES = 64;
    constexpr usize CLONE_BYTES = CLONE_PAGES * PAGE_SIZE;
    constexpr usize MAX_CLONE_MAPS = 8;
    constexpr usize VMA_PAIR_ITERS = 64;
    constexpr usize VMA_ANCHOR_SMALL = 16;
    constexpr usize VMA_ANCHOR_LARGE = 512;

    auto emit_sample(bool const csv, char const *const case_name, char const *const metric,
                     char const *const unit, u64 const value) -> void {
        if (csv) {
            log::info("tlbshootdown.bench: csv,{},{},{},{}", case_name, metric, unit, value);
        }
    }

    auto attach_aspace(mm::VmAspace *const next) -> mm::VmAspace * {
        task::AutoPreemptDisabler no_preemption;
        auto *const thread = task::Thread::Current::get();
        auto *const previous = thread->aspace();
        thread->set_aspace(next);
        mm::VmAspace::switch_aspace(previous, next);
        return previous;
    }

    enum class GroupState : u8 {
        None = 0,

        /// Set once the calling thread's hard affinity has been narrowed.
        LeaderPinned = 0_bit,

        /// Set once the calling thread has switched into the target aspace.
        LeaderAttached = 1_bit,
    };
    USTL_ENABLE_ENUM_BITMASK(GroupState);

    /// Pins the calling thread to the first online CPU and spawns one helper
    /// thread on every remaining online CPU, each switched into |aspace| with
    /// interrupts enabled so every TLB shootdown reaches all online CPUs.
    class ActiveAspaceGroup final {
      public:
        ActiveAspaceGroup() = default;
        ~ActiveAspaceGroup() {
            stop();
        }
        ActiveAspaceGroup(ActiveAspaceGroup const &) = delete;
        auto operator=(ActiveAspaceGroup const &) -> ActiveAspaceGroup & = delete;

        [[nodiscard]]
        auto start(mm::VmAspace *const aspace) -> Status {
            auto const online = Cpu::online_mask();
            usize count = 0;
            std::array<CpuNum, MAX_PEERS + 1> cpus{};
            online.for_each([&](CpuNum const cpu) -> void {
                if (count < cpus.size()) {
                    cpus[count] = cpu;
                    ++count;
                }
            });
            if (count < 2) {
                return Status::NotSupported;
            }

            m_aspace = aspace;
            m_state |= GroupState::LeaderPinned;
            task::Thread::Current::get()->set_cpu_affinity_hard(CpuMask::of(cpus[0]));
            m_previous_leader_aspace = attach_aspace(aspace);
            m_state |= GroupState::LeaderAttached;

            m_ready.store(0, std::memory_order_relaxed);
            m_stop.store(false, std::memory_order_relaxed);
            m_peer_count = 0;

            for (usize i = 1; i < count; ++i) {
                auto *const worker = task::Thread::spawn(
                    "tlb-peer",
                    [](void *const self) -> i32 {
                        return static_cast<ActiveAspaceGroup *>(self)->peer_loop();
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
                    // Reaping a helper thread cannot fail on an infinite deadline.
                    auto _ = m_peers[i]->join(&rc, time::Deadline::infinite());
                    m_peers[i] = nullptr;
                }
                m_peer_count = 0;
            }
            if (!!(m_state & GroupState::LeaderAttached)) {
                attach_aspace(m_previous_leader_aspace);
                m_previous_leader_aspace = nullptr;
                m_state &= ~GroupState::LeaderAttached;
            }
            if (!!(m_state & GroupState::LeaderPinned)) {
                task::Thread::Current::get()->set_cpu_affinity_hard(cpu_possible_mask());
                m_state &= ~GroupState::LeaderPinned;
            }
        }

        [[nodiscard]]
        auto active_cpus() const -> usize {
            return m_peer_count + 1;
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
        std::array<task::Thread *, MAX_PEERS> m_peers{};
        usize m_peer_count = 0;
        std::atomic<usize> m_ready{0};
        std::atomic<bool> m_stop{false};
        GroupState m_state = GroupState::None;
    };

    auto fault_read_all(VirtAddr const base, usize const num_pages) -> Status {
        for (usize i = 0; i < num_pages; ++i) {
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

    auto fault_write_all(VirtAddr const base, usize const num_pages) -> Status {
        u32 const marker = 0x5A5A'0001U;
        for (usize i = 0; i < num_pages; ++i) {
            auto const va = base + i * PAGE_SIZE;
            while (true) {
                auto const copied =
                    user_copy::copy_to_user_capture_faults(va, &marker, sizeof(marker));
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

    auto bench_smp_unmap_scale(usize const samples, bool const csv) -> Status {
        if (Cpu::num_online_cpus() < 2) {
            log::info("tlbshootdown.bench: skip  smp-unmap-scale: needs >= 2 online CPUs");
            return Status::Ok;
        }

        ustl::Arc<mm::VmAspace> aspace;
        if (auto const status =
                mm::VmAspace::create(USER_ASPACE_BASE, USER_ASPACE_RESTRICTED_SIZE,
                                     mm::VmasKind::User, mm::VmasFlags::None, "tlb.unmap", &aspace);
            status != Status::Ok) {
            return status;
        }

        constexpr usize MAX_UNMAP_PAGES = 1024;
        ustl::Arc<mm::VmObjectPaged> vmo;
        if (auto const status = mm::VmObjectPaged::create(
                mm::ALLOC_USER, MAX_UNMAP_PAGES * PAGE_SIZE, mm::VmoFlags::Lazy, &vmo);
            status != Status::Ok) {
            // Best-effort cleanup on early failure.
            auto _ = aspace->destroy();
            return status;
        }
        if (auto const status = vmo->commit_range(0, MAX_UNMAP_PAGES * PAGE_SIZE);
            status != Status::Ok) {
            auto _ = aspace->destroy();
            return status;
        }

        ActiveAspaceGroup group;
        if (auto const status = group.start(aspace.as_ptr_mut()); status != Status::Ok) {
            auto _ = aspace->destroy();
            return status;
        }

        struct ScaleCase {
            usize pages;
            char const *name;
        };
        constexpr std::array<ScaleCase, 5> CASES{{
            {.pages = 1, .name = "smp-unmap-1"},
            {.pages = 16, .name = "smp-unmap-16"},
            {.pages = 64, .name = "smp-unmap-64"},
            {.pages = 256, .name = "smp-unmap-256"},
            {.pages = 1024, .name = "smp-unmap-1024"},
        }};

        auto const rw = mm::MmuFlags::Readable | mm::MmuFlags::Writable | mm::MmuFlags::User;
        auto status = Status::Ok;

        for (auto const &entry: CASES) {
            if (status != Status::Ok) {
                break;
            }
            usize const bytes = entry.pages * PAGE_SIZE;
            u64 total_ns = 0;

            for (usize round = 0; round < WARMUP_ROUNDS + samples; ++round) {
                auto mapped = aspace->root_vma()->map_vmo(VirtAddr::Anywhere, bytes, 0, rw,
                                                          mm::VmaFlags::PermMask, vmo,
                                                          mm::MapOptions::Commit, "unmap-target");
                if (mapped.is_err()) {
                    status = mapped.unwrap_err();
                    break;
                }
                auto const base = mapped.unwrap()->base();
                mapped = ustl::err(Status::Ok);

                auto const start = time::SteadyClock::now();
                status = aspace->root_vma()->unmap(base, bytes);
                auto const elapsed_ns = static_cast<u64>(
                    duration_cast<Nanoseconds>(time::SteadyClock::now() - start).count());
                if (status != Status::Ok) {
                    break;
                }
                if (round >= WARMUP_ROUNDS) {
                    total_ns += elapsed_ns;
                    emit_sample(csv, entry.name, "ns/unmap", "ns", elapsed_ns);
                }
            }

            if (status == Status::Ok && !csv) {
                log::info("tlbshootdown.bench: {} ({} CPUs, {} rounds): avg {} ns/unmap",
                          entry.name, group.active_cpus(), samples, total_ns / samples);
            }
        }

        group.stop();
        vmo = {};
        auto const closed = aspace->destroy();
        if (status == Status::Ok) {
            status = closed;
        }
        return status;
    }

    auto bench_smp_clone_multimap(usize const samples, bool const csv) -> Status {
        if (Cpu::num_online_cpus() < 2) {
            log::info("tlbshootdown.bench: skip  smp-clone-multimap: needs >= 2 online CPUs");
            return Status::Ok;
        }

        ustl::Arc<mm::VmAspace> aspace;
        if (auto const status =
                mm::VmAspace::create(USER_ASPACE_BASE, USER_ASPACE_RESTRICTED_SIZE,
                                     mm::VmasKind::User, mm::VmasFlags::None, "tlb.clone", &aspace);
            status != Status::Ok) {
            return status;
        }

        ActiveAspaceGroup group;
        if (auto const status = group.start(aspace.as_ptr_mut()); status != Status::Ok) {
            auto _ = aspace->destroy();
            return status;
        }

        struct CloneCase {
            usize maps;
            char const *name;
        };
        constexpr std::array<CloneCase, 3> CASES{{
            {.maps = 1, .name = "smp-clone-1map"},
            {.maps = 4, .name = "smp-clone-4map"},
            {.maps = 8, .name = "smp-clone-8map"},
        }};

        auto const rw = mm::MmuFlags::Readable | mm::MmuFlags::Writable | mm::MmuFlags::User;
        auto status = Status::Ok;

        for (auto const &entry: CASES) {
            if (status != Status::Ok) {
                break;
            }
            u64 total_ns = 0;

            for (usize round = 0; round < WARMUP_ROUNDS + samples && status == Status::Ok;
                 ++round) {
                ustl::Arc<mm::VmObjectPaged> origin;
                status = mm::VmObjectPaged::create(mm::ALLOC_USER, CLONE_BYTES, mm::VmoFlags::Lazy,
                                                   &origin);
                if (status != Status::Ok) {
                    break;
                }
                status = origin->commit_range(0, CLONE_BYTES);
                if (status != Status::Ok) {
                    break;
                }

                std::array<VirtAddr, MAX_CLONE_MAPS> bases{};
                usize mapped_count = 0;
                for (; mapped_count < entry.maps; ++mapped_count) {
                    auto mapped = aspace->root_vma()->map_vmo(VirtAddr::Anywhere, CLONE_BYTES, 0,
                                                              rw, mm::VmaFlags::PermMask, origin,
                                                              mm::MapOptions::Commit, "clone-map");
                    if (mapped.is_err()) {
                        status = mapped.unwrap_err();
                        break;
                    }
                    bases[mapped_count] = mapped.unwrap()->base();
                }

                ustl::Arc<mm::VmObjectPaged> clone;
                if (status == Status::Ok) {
                    auto const start = time::SteadyClock::now();
                    status = origin->create_clone(0, CLONE_BYTES, &clone);
                    auto const elapsed_ns = static_cast<u64>(
                        duration_cast<Nanoseconds>(time::SteadyClock::now() - start).count());
                    if (status == Status::Ok && round >= WARMUP_ROUNDS) {
                        total_ns += elapsed_ns;
                        emit_sample(csv, entry.name, "ns/clone", "ns", elapsed_ns);
                    }
                }

                clone = {};
                for (usize i = 0; i < mapped_count; ++i) {
                    // Clean up the mappings created for this round.
                    auto _ = aspace->root_vma()->unmap(bases[i], CLONE_BYTES);
                }
            }

            if (status == Status::Ok && !csv) {
                log::info("tlbshootdown.bench: {} ({} CPUs, {} rounds): avg {} ns/clone",
                          entry.name, group.active_cpus(), samples, total_ns / samples);
            }
        }

        group.stop();
        auto const closed = aspace->destroy();
        if (status == Status::Ok) {
            status = closed;
        }
        return status;
    }

    auto run_cow_remap_case(mm::VmAspace *const aspace, mm::VmObjectPaged *const origin,
                            usize const samples, bool const csv, char const *const case_name)
        -> Status {
        auto const rw = mm::MmuFlags::Readable | mm::MmuFlags::Writable | mm::MmuFlags::User;
        auto status = Status::Ok;
        u64 total_ns = 0;

        for (usize round = 0; round < WARMUP_ROUNDS + samples && status == Status::Ok; ++round) {
            ustl::Arc<mm::VmObjectPaged> clone;
            status = origin->create_clone(0, CLONE_BYTES, &clone);
            if (status != Status::Ok) {
                break;
            }

            auto mapped = aspace->root_vma()->map_vmo(VirtAddr::Anywhere, CLONE_BYTES, 0, rw,
                                                      mm::VmaFlags::PermMask, clone,
                                                      mm::MapOptions::Lazy, "cow-remap");
            if (mapped.is_err()) {
                status = mapped.unwrap_err();
                break;
            }
            auto const base = mapped.unwrap()->base();
            mapped = ustl::err(Status::Ok);

            status = fault_read_all(base, CLONE_PAGES);
            if (status == Status::Ok) {
                auto const start = time::SteadyClock::now();
                status = fault_write_all(base, CLONE_PAGES);
                auto const elapsed_ns = static_cast<u64>(
                    duration_cast<Nanoseconds>(time::SteadyClock::now() - start).count());
                if (status == Status::Ok && round >= WARMUP_ROUNDS) {
                    auto const per_fault = elapsed_ns / CLONE_PAGES;
                    total_ns += per_fault;
                    emit_sample(csv, case_name, "ns/fault", "ns", per_fault);
                }
            }

            // Tear down the round's clone mapping regardless of fault outcome.
            auto _ = aspace->root_vma()->unmap(base, CLONE_BYTES);
        }

        if (status == Status::Ok && !csv) {
            log::info("tlbshootdown.bench: {} ({} rounds): avg {} ns/fault", case_name, samples,
                      total_ns / samples);
        }
        return status;
    }

    auto bench_cow_remap(usize const samples, bool const csv) -> Status {
        ustl::Arc<mm::VmAspace> aspace;
        if (auto const status = mm::VmAspace::create(USER_ASPACE_BASE, USER_ASPACE_RESTRICTED_SIZE,
                                                     mm::VmasKind::User, mm::VmasFlags::None,
                                                     "tlb.cowremap", &aspace);
            status != Status::Ok) {
            return status;
        }

        ustl::Arc<mm::VmObjectPaged> origin;
        if (auto const status =
                mm::VmObjectPaged::create(mm::ALLOC_USER, CLONE_BYTES, mm::VmoFlags::Lazy, &origin);
            status != Status::Ok) {
            auto _ = aspace->destroy();
            return status;
        }
        for (usize i = 0; i < CLONE_PAGES; ++i) {
            u32 const word = static_cast<u32>(0x7700'0000U + i);
            if (auto const status = origin->write(&word, i * PAGE_SIZE, sizeof(word));
                status != Status::Ok) {
                auto _ = aspace->destroy();
                return status;
            }
        }

        auto status = Status::Ok;
        {
            auto *const previous = attach_aspace(aspace.as_ptr_mut());
            status = run_cow_remap_case(aspace.as_ptr_mut(), origin.as_ptr_mut(), samples, csv,
                                        "local-cow-remap-64");
            attach_aspace(previous);
        }

        if (status == Status::Ok) {
            if (Cpu::num_online_cpus() < 2) {
                log::info("tlbshootdown.bench: skip  smp-cow-remap-64: needs >= 2 online CPUs");
            } else {
                ActiveAspaceGroup group;
                status = group.start(aspace.as_ptr_mut());
                if (status == Status::Ok) {
                    status = run_cow_remap_case(aspace.as_ptr_mut(), origin.as_ptr_mut(), samples,
                                                csv, "smp-cow-remap-64");
                    group.stop();
                }
            }
        }

        origin = {};
        auto const closed = aspace->destroy();
        if (status == Status::Ok) {
            status = closed;
        }
        return status;
    }

    auto bench_vma_anywhere_anchors(usize const anchors, usize const samples, bool const csv,
                                    char const *const case_name) -> Status {
        ustl::Arc<mm::VmAspace> aspace;
        if (auto const status =
                mm::VmAspace::create(USER_ASPACE_BASE, USER_ASPACE_RESTRICTED_SIZE,
                                     mm::VmasKind::User, mm::VmasFlags::None, "tlb.vma", &aspace);
            status != Status::Ok) {
            return status;
        }

        ustl::Arc<mm::VmObjectPaged> vmo;
        if (auto const status =
                mm::VmObjectPaged::create(mm::ALLOC_USER, PAGE_SIZE, mm::VmoFlags::Lazy, &vmo);
            status != Status::Ok) {
            auto _ = aspace->destroy();
            return status;
        }

        auto *const anchor_bases = new (mm::ALLOC_KERNEL) VirtAddr[anchors];
        if (anchor_bases == nullptr) {
            auto _ = aspace->destroy();
            return Status::OutOfMem;
        }

        auto const ro = mm::MmuFlags::Readable | mm::MmuFlags::User;
        auto status = Status::Ok;
        usize created = 0;
        for (; created < anchors; ++created) {
            auto mapped = aspace->root_vma()->map_vmo(VirtAddr::Anywhere, PAGE_SIZE, 0, ro,
                                                      mm::VmaFlags::PermMask, vmo,
                                                      mm::MapOptions::Lazy, "anchor");
            if (mapped.is_err()) {
                status = mapped.unwrap_err();
                break;
            }
            anchor_bases[created] = mapped.unwrap()->base();
        }

        u64 total_ns = 0;
        for (usize round = 0; round < WARMUP_ROUNDS + samples && status == Status::Ok; ++round) {
            auto const start = time::SteadyClock::now();
            for (usize iter = 0; iter < VMA_PAIR_ITERS; ++iter) {
                auto mapped = aspace->root_vma()->map_vmo(VirtAddr::Anywhere, PAGE_SIZE, 0, ro,
                                                          mm::VmaFlags::PermMask, vmo,
                                                          mm::MapOptions::Lazy, "probe");
                if (mapped.is_err()) {
                    status = mapped.unwrap_err();
                    break;
                }
                auto const base = mapped.unwrap()->base();
                mapped = ustl::err(Status::Ok);
                status = aspace->root_vma()->unmap(base, PAGE_SIZE);
                if (status != Status::Ok) {
                    break;
                }
            }
            auto const elapsed_ns = static_cast<u64>(
                duration_cast<Nanoseconds>(time::SteadyClock::now() - start).count());
            if (status == Status::Ok && round >= WARMUP_ROUNDS) {
                auto const per_pair = elapsed_ns / VMA_PAIR_ITERS;
                total_ns += per_pair;
                emit_sample(csv, case_name, "ns/pair", "ns", per_pair);
            }
        }

        for (usize i = 0; i < created; ++i) {
            // Release all anchor mappings before destroying the scratch aspace.
            auto _ = aspace->root_vma()->unmap(anchor_bases[i], PAGE_SIZE);
        }
        delete[] anchor_bases;
        vmo = {};
        auto const closed = aspace->destroy();
        if (status == Status::Ok) {
            status = closed;
            if (!csv) {
                log::info("tlbshootdown.bench: {} ({} rounds): avg {} ns/pair", case_name, samples,
                          total_ns / samples);
            }
        }
        return status;
    }

    auto bench_vma_map_commit(usize const samples, bool const csv) -> Status {
        ustl::Arc<mm::VmAspace> aspace;
        if (auto const status = mm::VmAspace::create(USER_ASPACE_BASE, USER_ASPACE_RESTRICTED_SIZE,
                                                     mm::VmasKind::User, mm::VmasFlags::None,
                                                     "tlb.mapcommit", &aspace);
            status != Status::Ok) {
            return status;
        }

        ustl::Arc<mm::VmObjectPaged> vmo;
        if (auto const status =
                mm::VmObjectPaged::create(mm::ALLOC_USER, CLONE_BYTES, mm::VmoFlags::Lazy, &vmo);
            status != Status::Ok) {
            auto _ = aspace->destroy();
            return status;
        }
        if (auto const status = vmo->commit_range(0, CLONE_BYTES); status != Status::Ok) {
            auto _ = aspace->destroy();
            return status;
        }

        auto const rw = mm::MmuFlags::Readable | mm::MmuFlags::Writable | mm::MmuFlags::User;
        auto status = Status::Ok;
        u64 total_ns = 0;

        for (usize round = 0; round < WARMUP_ROUNDS + samples && status == Status::Ok; ++round) {
            auto const start = time::SteadyClock::now();
            auto mapped = aspace->root_vma()->map_vmo(VirtAddr::Anywhere, CLONE_BYTES, 0, rw,
                                                      mm::VmaFlags::PermMask, vmo,
                                                      mm::MapOptions::Commit, "commit-64");
            auto const elapsed_ns = static_cast<u64>(
                duration_cast<Nanoseconds>(time::SteadyClock::now() - start).count());
            if (mapped.is_err()) {
                status = mapped.unwrap_err();
                break;
            }
            auto const base = mapped.unwrap()->base();
            mapped = ustl::err(Status::Ok);
            status = aspace->root_vma()->unmap(base, CLONE_BYTES);
            if (status == Status::Ok && round >= WARMUP_ROUNDS) {
                total_ns += elapsed_ns;
                emit_sample(csv, "vma-map-commit-64", "ns/map", "ns", elapsed_ns);
            }
        }

        vmo = {};
        auto const closed = aspace->destroy();
        if (status == Status::Ok) {
            status = closed;
            if (!csv) {
                log::info("tlbshootdown.bench: vma-map-commit-64 ({} rounds): avg {} ns/map",
                          samples, total_ns / samples);
            }
        }
        return status;
    }

    auto tlb_shootdown_bench_command(gktl::Invocation const &invocation) -> int {
        auto options = gktl::Options{"tlbshootdown.bench"};
        options.add<bool>("all").help("run hardware-only metrics on an emulator too");
        options.add<bool>("csv").help("emit raw CSV samples for scripts/perf_stats.py");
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
            log::error("tlbshootdown.bench: samples must be > 0");
            return 1;
        }

        bench::Run const run("tlbshootdown.bench", args.get<bool>("all"));
        if (csv) {
            log::info("tlbshootdown.bench: csv,case,metric,unit,value");
        }

        if (run.measures("smp-unmap-scale", bench::Needs::AnyMachine)) {
            if (auto const status = bench_smp_unmap_scale(samples, csv); status != Status::Ok) {
                log::error("tlbshootdown.bench: smp-unmap-scale failed: {}", to_string(status));
                return 1;
            }
        }
        if (run.measures("smp-clone-multimap", bench::Needs::AnyMachine)) {
            if (auto const status = bench_smp_clone_multimap(samples, csv); status != Status::Ok) {
                log::error("tlbshootdown.bench: smp-clone-multimap failed: {}", to_string(status));
                return 1;
            }
        }
        if (run.measures("cow-remap", bench::Needs::AnyMachine)) {
            if (auto const status = bench_cow_remap(samples, csv); status != Status::Ok) {
                log::error("tlbshootdown.bench: cow-remap failed: {}", to_string(status));
                return 1;
            }
        }
        if (run.measures("vma-map-anywhere-16", bench::Needs::AnyMachine)) {
            if (auto const status = bench_vma_anywhere_anchors(VMA_ANCHOR_SMALL, samples, csv,
                                                               "vma-map-anywhere-16");
                status != Status::Ok) {
                log::error("tlbshootdown.bench: vma-map-anywhere-16 failed: {}", to_string(status));
                return 1;
            }
        }
        if (run.measures("vma-map-anywhere-512", bench::Needs::AnyMachine)) {
            if (auto const status = bench_vma_anywhere_anchors(VMA_ANCHOR_LARGE, samples, csv,
                                                               "vma-map-anywhere-512");
                status != Status::Ok) {
                log::error("tlbshootdown.bench: vma-map-anywhere-512 failed: {}",
                           to_string(status));
                return 1;
            }
        }
        if (run.measures("vma-map-commit-64", bench::Needs::AnyMachine)) {
            if (auto const status = bench_vma_map_commit(samples, csv); status != Status::Ok) {
                log::error("tlbshootdown.bench: vma-map-commit-64 failed: {}", to_string(status));
                return 1;
            }
        }
        return run.finish();
    }
} // namespace
} // namespace ours

GKTL_COMMAND(TlbShootdownBench, "tlbshootdown.bench", ours::tlb_shootdown_bench_command,
             "tlbshootdown.bench [csv] [samples=N] [all]: SMP TLB shootdown, COW remap, and VMA "
             "placement benchmark");
