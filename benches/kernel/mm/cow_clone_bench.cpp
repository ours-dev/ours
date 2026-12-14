/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
//
// `cowclone.bench`: microbenchmark for VmCowPages clone creation, leaf teardown,
// and single-CPU vs SMP contention across a shared COW clone hierarchy.
//
// Cases:
//   sparse-16m-clone              create a clone of a 16 MiB VMO holding 16 pages.
//   sparse-16m-destroy            destroy a clone leaf with a 16 MiB window over 16 pages.
//   sparse-64m-destroy            destroy a clone leaf with a 64 MiB window over 16 pages.
//   dense-256-destroy             destroy a clone leaf with a 1 MiB (256-page) dense window.
//   single-clone-private-read-256 1 CPU reading 256 private COW-forked pages on a shared tree.
//   smp-clone-private-read-256    all online CPUs reading disjoint private leaves on one tree.
//   single-clone-shared-fault-64  1 CPU read-faulting + COW-writing 64 shared ancestor pages.
//   smp-clone-shared-fault-64     all online CPUs read-faulting + COW-writing 64 shared pages.
//   smp-private-tree-fault-64     the same, each CPU on a tree of its own: nothing shared.
//   single-clone-lifecycle        1 CPU create_clone + destroy pairs on a branch of a shared tree.
//   smp-clone-lifecycle           all online CPUs create_clone + destroy on disjoint tree branches.
//
// With `mixed`, only the cases where one CPU clones and destroys without a
// pause while every other CPU times each of its page faults, one sample a
// fault. The churned branch is in the faulting CPUs' tree (`-same`) or in a
// tree of its own (`-other`, the control: the same work for the machine and no
// lock in common).
//   mixed-private-fault-churn-{other,same}  write faults on pages a clone has already copied.
//   mixed-shared-fault-churn-{other,same}   read faults on pages in the hidden node above.
#include <ours/arch/aspace_layout.hpp>
#include <ours/cpu.hpp>
#include <ours/mm/alloc_flags.hpp>
#include <ours/mm/vm_area.hpp>
#include <ours/mm/vm_aspace.hpp>
#include <ours/mm/vm_fault.hpp>
#include <ours/mm/vm_mapping.hpp>
#include <ours/mm/vm_object_paged.hpp>
#include <ours/task/thread.hpp>
#include <ours/time/clock.hpp>

#include <algorithm>
#include <array>
#include <atomic>

#include <cstring>

#include <arch/spin_hint.hpp>
#include <bench/run.hpp>
#include <gktl/command.hpp>
#include <gktl/options.hpp>
#include <gktl/report.hpp>
#include <heap/new.hpp>
#include <logz4/log.hpp>
#include <ustl/rc.hpp>
#include <ustl/result.hpp>

namespace ours {
namespace {
    constexpr usize DEFAULT_SAMPLES = 25;
    constexpr usize WARMUP_ROUNDS = 3;
    constexpr usize SPARSE_PAGES = 16;
    constexpr usize DENSE_PAGES = 256;
    constexpr usize SHARED_FAULT_PAGES = 64;
    constexpr usize FAULT_AROUND_STRIDE = 16;
    constexpr usize PRIVATE_READ_REPEATS = 8;
    constexpr usize LIFECYCLE_REPEATS = 4;
    constexpr usize MAX_WORKERS = 16;
    constexpr usize SIZE_16M = 4096 * PAGE_SIZE;
    constexpr usize SIZE_64M = 16384 * PAGE_SIZE;
    constexpr usize SIZE_1M = DENSE_PAGES * PAGE_SIZE;
    constexpr usize SHARED_FAULT_BYTES = SHARED_FAULT_PAGES * PAGE_SIZE;
    /// A faulting CPU of a mixed case maps its clone MIXED_PASSES times a round
    /// and faults once in each FAULT_AROUND_STRIDE pages of it.
    constexpr usize MIXED_PASSES = 4;
    constexpr usize MIXED_WINDOWS = DENSE_PAGES / FAULT_AROUND_STRIDE;
    constexpr usize MIXED_FAULTS = MIXED_PASSES * MIXED_WINDOWS;
    /// How many clone and destroy pairs of a round are sampled.
    constexpr usize MIXED_PAIRS = 256;

    class ScratchBuffer final {
      public:
        ScratchBuffer() = default;
        ~ScratchBuffer() {
            delete[] m_bytes;
        }
        ScratchBuffer(ScratchBuffer const &) = delete;
        auto operator=(ScratchBuffer const &) -> ScratchBuffer & = delete;

        [[nodiscard]]
        auto allocate(usize const size) -> bool {
            m_bytes = new (mm::ALLOC_KERNEL) u8[size];
            if (m_bytes == nullptr) {
                return false;
            }
            std::memset(m_bytes, 0x5A, size);
            m_size = size;
            return true;
        }

        [[nodiscard]]
        auto data() -> u8 * {
            return m_bytes;
        }

        [[nodiscard]]
        auto size() const -> usize {
            return m_size;
        }

      private:
        u8 *m_bytes = nullptr;
        usize m_size = 0;
    };

    enum class TeamFlags : u8 {
        /// Initial state before the leader thread's affinity is narrowed.
        None = 0,

        /// Set once the leader thread has been pinned to the first online CPU.
        LeaderPinned = 0_bit,
    };
    USTL_ENABLE_ENUM_BITMASK(TeamFlags);

    /// Pins the calling leader thread to the first online CPU and spawns one
    /// persistent peer thread per remaining online CPU so timed rounds execute
    /// without per-round thread creation or CPU oversubscription.
    class PinnedWorkerTeam final {
      public:
        using RoundFn = auto (*)(usize worker_id, void *ctx) -> Status;

        PinnedWorkerTeam() = default;
        ~PinnedWorkerTeam() {
            stop();
        }
        PinnedWorkerTeam(PinnedWorkerTeam const &) = delete;
        auto operator=(PinnedWorkerTeam const &) -> PinnedWorkerTeam & = delete;

        [[nodiscard]]
        auto start() -> Status {
            auto const online = Cpu::online_mask();
            usize count = 0;
            std::array<CpuNum, MAX_WORKERS> cpus{};
            online.for_each([&](CpuNum const cpu) -> void {
                if (count < cpus.size()) {
                    cpus[count] = cpu;
                    ++count;
                }
            });
            if (count < 2) {
                return Status::NotSupported;
            }

            m_flags |= TeamFlags::LeaderPinned;
            task::Thread::Current::get()->set_cpu_affinity_hard(CpuMask::of(cpus[0]));

            m_ready.store(0, std::memory_order_relaxed);
            m_stop.store(false, std::memory_order_relaxed);
            m_arm_epoch.store(0, std::memory_order_relaxed);
            m_go_epoch.store(0, std::memory_order_relaxed);
            m_next_epoch = 1;
            m_peer_count = 0;

            for (usize i = 1; i < count; ++i) {
                auto &slot = m_slots[m_peer_count];
                slot.team = this;
                slot.worker_id = i;
                auto *const worker = task::Thread::spawn(
                    "cow-bench",
                    [](void *const raw) -> i32 {
                        auto *const s = static_cast<PeerSlot *>(raw);
                        return s->team->peer_loop(s->worker_id);
                    },
                    &slot, task::DEFAULT_PRIORITY);
                if (worker == nullptr) {
                    stop();
                    return Status::OutOfMem;
                }
                worker->set_cpu_affinity_hard(CpuMask::of(cpus[i]));
                slot.thread = worker;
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
                    // Reaping a persistent helper thread cannot fail on an infinite deadline.
                    auto _ = m_slots[i].thread->join(&rc, time::Deadline::infinite());
                    m_slots[i].thread = nullptr;
                }
                m_peer_count = 0;
            }
            if (!!(m_flags & TeamFlags::LeaderPinned)) {
                task::Thread::Current::get()->set_cpu_affinity_hard(cpu_possible_mask());
                m_flags &= ~TeamFlags::LeaderPinned;
            }
        }

        [[nodiscard]]
        auto num_workers() const -> usize {
            return m_peer_count + 1;
        }

        [[nodiscard]]
        auto run_round(RoundFn const fn, void *const ctx) -> ustl::Result<u64, Status> {
            m_fn = fn;
            m_ctx = ctx;
            m_failed.store(false, std::memory_order_relaxed);
            m_armed.store(0, std::memory_order_relaxed);
            m_done.store(0, std::memory_order_relaxed);

            usize const epoch = m_next_epoch;
            ++m_next_epoch;
            m_arm_epoch.store(epoch, std::memory_order_release);

            while (m_armed.load(std::memory_order_acquire) < m_peer_count) {
                arch::spin_hint();
            }

            auto const start = time::SteadyClock::now();
            m_go_epoch.store(epoch, std::memory_order_release);

            if (fn(0, ctx) != Status::Ok) {
                m_failed.store(true, std::memory_order_relaxed);
            }

            while (m_done.load(std::memory_order_acquire) < m_peer_count) {
                arch::spin_hint();
            }
            auto const elapsed_ns = static_cast<u64>(
                duration_cast<Nanoseconds>(time::SteadyClock::now() - start).count());

            if (m_failed.load(std::memory_order_relaxed)) {
                return ustl::err(Status::InternalError);
            }
            return ustl::ok(elapsed_ns);
        }

      private:
        struct PeerSlot final {
            PinnedWorkerTeam *team = nullptr;
            usize worker_id = 0;
            task::Thread *thread = nullptr;
        };

        auto peer_loop(usize const worker_id) -> i32 {
            usize expected_epoch = 1;
            m_ready.fetch_add(1, std::memory_order_release);
            while (true) {
                usize arm = m_arm_epoch.load(std::memory_order_acquire);
                while (arm < expected_epoch) {
                    if (m_stop.load(std::memory_order_acquire)) {
                        return 0;
                    }
                    arch::spin_hint();
                    arm = m_arm_epoch.load(std::memory_order_acquire);
                }
                if (m_stop.load(std::memory_order_acquire)) {
                    return 0;
                }

                m_armed.fetch_add(1, std::memory_order_release);
                while (m_go_epoch.load(std::memory_order_acquire) < expected_epoch) {
                    arch::spin_hint();
                }

                if (m_fn(worker_id, m_ctx) != Status::Ok) {
                    m_failed.store(true, std::memory_order_relaxed);
                }
                m_done.fetch_add(1, std::memory_order_release);
                ++expected_epoch;
            }
        }

        std::array<PeerSlot, MAX_WORKERS> m_slots{};
        usize m_peer_count = 0;
        usize m_next_epoch = 1;
        RoundFn m_fn = nullptr;
        void *m_ctx = nullptr;
        std::atomic<usize> m_ready{0};
        std::atomic<usize> m_arm_epoch{0};
        std::atomic<usize> m_go_epoch{0};
        std::atomic<usize> m_armed{0};
        std::atomic<usize> m_done{0};
        std::atomic<bool> m_failed{false};
        std::atomic<bool> m_stop{false};
        TeamFlags m_flags = TeamFlags::None;
    };

    auto emit_sample(bool const csv, char const *const case_name, char const *const metric,
                     char const *const unit, u64 const value) -> void {
        if (csv) {
            log::info("cowclone.bench: csv,{},{},{},{}", case_name, metric, unit, value);
        }
    }

    [[nodiscard]]
    auto make_populated_vmo(usize const vmo_bytes, usize const num_pages,
                            ustl::Arc<mm::VmObjectPaged> *const out) -> Status {
        ustl::Arc<mm::VmObjectPaged> vmo;
        if (auto const status =
                mm::VmObjectPaged::create(mm::ALLOC_USER, vmo_bytes, mm::VmoFlags::Lazy, &vmo);
            status != Status::Ok) {
            return status;
        }
        usize const total_pages = vmo_bytes / PAGE_SIZE;
        usize const stride = total_pages / num_pages;
        for (usize i = 0; i < num_pages; ++i) {
            u32 const word = static_cast<u32>(0xC000'0000U + i);
            if (auto const status = vmo->write(&word, i * stride * PAGE_SIZE, sizeof(word));
                status != Status::Ok) {
                return status;
            }
        }
        *out = ustl::move(vmo);
        return Status::Ok;
    }

    [[nodiscard]]
    auto fork_private_pages(mm::VmObjectPaged &clone, usize const num_pages, u32 const tag)
        -> Status {
        for (usize i = 0; i < num_pages; ++i) {
            u32 const word = tag + static_cast<u32>(i);
            if (auto const status = clone.write(&word, i * PAGE_SIZE, sizeof(word));
                status != Status::Ok) {
                return status;
            }
        }
        return Status::Ok;
    }

    [[nodiscard]]
    auto bench_clone_and_destroy(usize const vmo_bytes, usize const num_pages, usize const samples,
                                 bool const csv, bool const measure_clone,
                                 char const *const case_name) -> Status {
        ustl::Arc<mm::VmObjectPaged> origin;
        if (auto const status = make_populated_vmo(vmo_bytes, num_pages, &origin);
            status != Status::Ok) {
            return status;
        }
        // Keep one permanent sibling clone so the hidden parent persists across
        // rounds and every timed clone/destroy exercises the hidden-ancestor
        // share-count path directly.
        ustl::Arc<mm::VmObjectPaged> anchor;
        if (auto const status = origin->create_clone(0, vmo_bytes, &anchor); status != Status::Ok) {
            return status;
        }

        u64 total_us = 0;
        for (usize round = 0; round < WARMUP_ROUNDS + samples; ++round) {
            ustl::Arc<mm::VmObjectPaged> clone;
            u64 elapsed_us = 0;
            if (measure_clone) {
                auto const start = time::SteadyClock::now();
                auto const status = origin->create_clone(0, vmo_bytes, &clone);
                elapsed_us = static_cast<u64>(
                    duration_cast<Microseconds>(time::SteadyClock::now() - start).count());
                if (status != Status::Ok) {
                    return status;
                }
                clone.reset();
            } else {
                if (auto const status = origin->create_clone(0, vmo_bytes, &clone);
                    status != Status::Ok) {
                    return status;
                }
                auto const start = time::SteadyClock::now();
                clone.reset();
                elapsed_us = static_cast<u64>(
                    duration_cast<Microseconds>(time::SteadyClock::now() - start).count());
            }

            if (round >= WARMUP_ROUNDS) {
                total_us += elapsed_us;
                emit_sample(csv, case_name, "us/op", "us", elapsed_us);
            }
        }

        if (!csv) {
            log::info("cowclone.bench: {} ({} rounds): avg {} us/op", case_name, samples,
                      total_us / samples);
        }
        return Status::Ok;
    }

    [[nodiscard]]
    auto bench_single_private_read(usize const samples, bool const csv) -> Status {
        ustl::Arc<mm::VmObjectPaged> origin;
        if (auto const status = make_populated_vmo(SIZE_1M, DENSE_PAGES, &origin);
            status != Status::Ok) {
            return status;
        }
        ustl::Arc<mm::VmObjectPaged> anchor;
        if (auto const status = origin->create_clone(0, SIZE_1M, &anchor); status != Status::Ok) {
            return status;
        }
        ustl::Arc<mm::VmObjectPaged> clone;
        if (auto const status = origin->create_clone(0, SIZE_1M, &clone); status != Status::Ok) {
            return status;
        }
        if (auto const status = fork_private_pages(*clone, DENSE_PAGES, 0xD000'0000U);
            status != Status::Ok) {
            return status;
        }

        ScratchBuffer buffer;
        if (!buffer.allocate(SIZE_1M)) {
            return Status::OutOfMem;
        }

        u64 total_ns = 0;
        for (usize round = 0; round < WARMUP_ROUNDS + samples; ++round) {
            auto const start = time::SteadyClock::now();
            for (usize rep = 0; rep < PRIVATE_READ_REPEATS; ++rep) {
                if (auto const status = clone->read(buffer.data(), 0, buffer.size());
                    status != Status::Ok) {
                    return status;
                }
            }
            auto const elapsed_ns = static_cast<u64>(
                duration_cast<Nanoseconds>(time::SteadyClock::now() - start).count());
            if (round >= WARMUP_ROUNDS) {
                auto const per_read = elapsed_ns / PRIVATE_READ_REPEATS;
                total_ns += per_read;
                emit_sample(csv, "single-clone-private-read-256", "ns/256pages", "ns", per_read);
            }
        }

        if (!csv) {
            log::info("cowclone.bench: single-clone-private-read-256 ({} rounds): avg {} "
                      "ns/256pages",
                      samples, total_ns / samples);
        }
        return Status::Ok;
    }

    struct PrivateReadContext final {
        std::array<ustl::Arc<mm::VmObjectPaged>, MAX_WORKERS> clones{};
        std::array<ScratchBuffer, MAX_WORKERS> buffers{};
    };

    [[nodiscard]]
    auto bench_smp_private_read(usize const samples, bool const csv) -> Status {
        if (Cpu::num_online_cpus() < 2) {
            log::info("cowclone.bench: skip  smp-clone-private-read-256: needs >= 2 online CPUs");
            return Status::Ok;
        }

        ustl::Arc<mm::VmObjectPaged> origin;
        if (auto const status = make_populated_vmo(SIZE_1M, DENSE_PAGES, &origin);
            status != Status::Ok) {
            return status;
        }
        ustl::Arc<mm::VmObjectPaged> anchor;
        if (auto const status = origin->create_clone(0, SIZE_1M, &anchor); status != Status::Ok) {
            return status;
        }

        PinnedWorkerTeam team;
        if (auto const status = team.start(); status != Status::Ok) {
            return status;
        }
        usize const num_workers = team.num_workers();

        PrivateReadContext ctx;
        for (usize i = 0; i < num_workers; ++i) {
            if (!ctx.buffers[i].allocate(SIZE_1M)) {
                return Status::OutOfMem;
            }
            if (auto const status = origin->create_clone(0, SIZE_1M, &ctx.clones[i]);
                status != Status::Ok) {
                return status;
            }
            auto const tag = static_cast<u32>(0xD100'0000U + (i << 16U));
            if (auto const status = fork_private_pages(*ctx.clones[i], DENSE_PAGES, tag);
                status != Status::Ok) {
                return status;
            }
        }

        u64 total_ns = 0;
        for (usize round = 0; round < WARMUP_ROUNDS + samples; ++round) {
            auto const res = team.run_round(
                [](usize const worker_id, void *const raw) -> Status {
                    auto *const c = static_cast<PrivateReadContext *>(raw);
                    auto &buf = c->buffers[worker_id];
                    auto &vmo = c->clones[worker_id];
                    for (usize rep = 0; rep < PRIVATE_READ_REPEATS; ++rep) {
                        if (auto const status = vmo->read(buf.data(), 0, buf.size());
                            status != Status::Ok) {
                            return status;
                        }
                    }
                    return Status::Ok;
                },
                &ctx);
            if (res.is_err()) {
                return res.unwrap_err();
            }
            if (round >= WARMUP_ROUNDS) {
                auto const per_read = res.unwrap() / (num_workers * PRIVATE_READ_REPEATS);
                total_ns += per_read;
                emit_sample(csv, "smp-clone-private-read-256", "ns/256pages", "ns", per_read);
            }
        }

        if (!csv) {
            log::info("cowclone.bench: smp-clone-private-read-256 ({} CPUs, {} rounds): avg {} "
                      "ns/256pages",
                      num_workers, samples, total_ns / samples);
        }
        return Status::Ok;
    }

    [[nodiscard]]
    auto fault_shared_then_cow(mm::VmAspace &aspace, VirtAddr const base) -> Status {
        constexpr auto READ_CAUSE = mm::VmFault::Cause::Absent | mm::VmFault::Cause::User;
        constexpr auto WRITE_CAUSE = mm::VmFault::Cause::Write | mm::VmFault::Cause::User;

        for (usize page = 0; page < SHARED_FAULT_PAGES; page += FAULT_AROUND_STRIDE) {
            if (auto const status = aspace.soft_fault(base + page * PAGE_SIZE, READ_CAUSE);
                status != Status::Ok) {
                return status;
            }
        }
        for (usize page = 0; page < SHARED_FAULT_PAGES; ++page) {
            if (auto const status = aspace.soft_fault(base + page * PAGE_SIZE, WRITE_CAUSE);
                status != Status::Ok) {
                return status;
            }
        }
        return Status::Ok;
    }

    [[nodiscard]]
    auto bench_single_shared_fault(usize const samples, bool const csv) -> Status {
        ustl::Arc<mm::VmObjectPaged> origin;
        if (auto const status = make_populated_vmo(SHARED_FAULT_BYTES, SHARED_FAULT_PAGES, &origin);
            status != Status::Ok) {
            return status;
        }
        ustl::Arc<mm::VmObjectPaged> anchor;
        if (auto const status = origin->create_clone(0, SHARED_FAULT_BYTES, &anchor);
            status != Status::Ok) {
            return status;
        }

        ustl::Arc<mm::VmAspace> aspace;
        if (auto const status = mm::VmAspace::create(USER_ASPACE_BASE, USER_ASPACE_RESTRICTED_SIZE,
                                                     mm::VmasKind::User, mm::VmasFlags::None,
                                                     "cowclone.single", &aspace);
            status != Status::Ok) {
            return status;
        }

        constexpr auto RW_USER =
            mm::MmuFlags::Readable | mm::MmuFlags::Writable | mm::MmuFlags::User;
        u64 total_ns = 0;
        auto status = Status::Ok;
        for (usize round = 0; round < WARMUP_ROUNDS + samples && status == Status::Ok; ++round) {
            ustl::Arc<mm::VmObjectPaged> clone;
            status = origin->create_clone(0, SHARED_FAULT_BYTES, &clone);
            if (status != Status::Ok) {
                break;
            }
            auto mapped = aspace->root_vma()->map_vmo(VirtAddr::Anywhere, SHARED_FAULT_BYTES, 0,
                                                      RW_USER, mm::VmaFlags::PermMask, clone,
                                                      mm::MapOptions::Lazy, "cow-fault");
            if (mapped.is_err()) {
                status = mapped.unwrap_err();
                break;
            }
            auto const base = mapped.unwrap()->base();

            auto const start = time::SteadyClock::now();
            status = fault_shared_then_cow(*aspace, base);
            auto const elapsed_ns = static_cast<u64>(
                duration_cast<Nanoseconds>(time::SteadyClock::now() - start).count());

            // Tearing down the mapping at the end of the round cannot recover from failure.
            auto _ = aspace->root_vma()->unmap(base, SHARED_FAULT_BYTES);
            if (status == Status::Ok && round >= WARMUP_ROUNDS) {
                total_ns += elapsed_ns;
                emit_sample(csv, "single-clone-shared-fault-64", "ns/64pages", "ns", elapsed_ns);
            }
        }

        // Address space teardown at benchmark exit is best-effort cleanup.
        auto _ = aspace->destroy();
        if (status == Status::Ok && !csv) {
            log::info("cowclone.bench: single-clone-shared-fault-64 ({} rounds): avg {} ns/64pages",
                      samples, total_ns / samples);
        }
        return status;
    }

    struct SharedFaultContext final {
        std::array<ustl::Arc<mm::VmAspace>, MAX_WORKERS> aspaces{};
        std::array<VirtAddr, MAX_WORKERS> bases{};
    };

    /// Whether the workers of an SMP fault round clone one origin, so every
    /// clone hangs under the same hidden node and takes the same tree lock, or
    /// each clones an origin of its own, so no two workers share a node, a lock
    /// or a page. The second is the best the first could be made to do if the
    /// shared hidden node cost nothing: what a per-node lock aims at.
    enum class TreeSharing : u8 {
        Shared,
        PerWorker,
    };

    [[nodiscard]]
    auto smp_fault_case_name(TreeSharing const sharing) -> char const * {
        if (sharing == TreeSharing::PerWorker) {
            return "smp-private-tree-fault-64";
        }
        return "smp-clone-shared-fault-64";
    }

    [[nodiscard]]
    auto bench_smp_fault(usize const samples, bool const csv, TreeSharing const sharing) -> Status {
        auto const case_name = smp_fault_case_name(sharing);
        if (Cpu::num_online_cpus() < 2) {
            log::info("cowclone.bench: skip  {}: needs >= 2 online CPUs", case_name);
            return Status::Ok;
        }

        PinnedWorkerTeam team;
        if (auto const status = team.start(); status != Status::Ok) {
            return status;
        }
        usize const num_workers = team.num_workers();

        // One origin and one permanent sibling clone per tree. The sibling keeps
        // the origin's pages in a hidden node, so a timed clone hangs under it as
        // the first case's does.
        usize num_trees = 1;
        if (sharing == TreeSharing::PerWorker) {
            num_trees = num_workers;
        }
        std::array<ustl::Arc<mm::VmObjectPaged>, MAX_WORKERS> origins{};
        std::array<ustl::Arc<mm::VmObjectPaged>, MAX_WORKERS> anchors{};
        for (usize tree = 0; tree < num_trees; ++tree) {
            if (auto const status =
                    make_populated_vmo(SHARED_FAULT_BYTES, SHARED_FAULT_PAGES, &origins[tree]);
                status != Status::Ok) {
                return status;
            }
            if (auto const status =
                    origins[tree]->create_clone(0, SHARED_FAULT_BYTES, &anchors[tree]);
                status != Status::Ok) {
                return status;
            }
        }

        SharedFaultContext ctx;
        auto status = Status::Ok;
        usize created_aspaces = 0;
        for (; created_aspaces < num_workers; ++created_aspaces) {
            status = mm::VmAspace::create(USER_ASPACE_BASE, USER_ASPACE_RESTRICTED_SIZE,
                                          mm::VmasKind::User, mm::VmasFlags::None, "cowclone.smp",
                                          &ctx.aspaces[created_aspaces]);
            if (status != Status::Ok) {
                break;
            }
        }

        constexpr auto RW_USER =
            mm::MmuFlags::Readable | mm::MmuFlags::Writable | mm::MmuFlags::User;
        u64 total_ns = 0;
        for (usize round = 0; round < WARMUP_ROUNDS + samples && status == Status::Ok; ++round) {
            std::array<ustl::Arc<mm::VmObjectPaged>, MAX_WORKERS> clones{};
            usize mapped_count = 0;
            for (; mapped_count < num_workers; ++mapped_count) {
                status = origins[mapped_count % num_trees]->create_clone(0, SHARED_FAULT_BYTES,
                                                                         &clones[mapped_count]);
                if (status != Status::Ok) {
                    break;
                }
                auto mapped = ctx.aspaces[mapped_count]->root_vma()->map_vmo(
                    VirtAddr::Anywhere, SHARED_FAULT_BYTES, 0, RW_USER, mm::VmaFlags::PermMask,
                    clones[mapped_count], mm::MapOptions::Lazy, "cow-smp-fault");
                if (mapped.is_err()) {
                    status = mapped.unwrap_err();
                    break;
                }
                ctx.bases[mapped_count] = mapped.unwrap()->base();
            }

            if (status == Status::Ok) {
                auto const res = team.run_round(
                    [](usize const worker_id, void *const raw) -> Status {
                        auto *const c = static_cast<SharedFaultContext *>(raw);
                        return fault_shared_then_cow(*c->aspaces[worker_id], c->bases[worker_id]);
                    },
                    &ctx);
                if (res.is_err()) {
                    status = res.unwrap_err();
                } else if (round >= WARMUP_ROUNDS) {
                    auto const per_clone = res.unwrap() / num_workers;
                    total_ns += per_clone;
                    emit_sample(csv, case_name, "ns/64pages", "ns", per_clone);
                }
            }

            for (usize i = 0; i < mapped_count; ++i) {
                // Tearing down per-round mappings is best-effort cleanup.
                auto _ = ctx.aspaces[i]->root_vma()->unmap(ctx.bases[i], SHARED_FAULT_BYTES);
            }
        }

        team.stop();
        for (usize i = 0; i < created_aspaces; ++i) {
            // Address space teardown at benchmark exit is best-effort cleanup.
            auto _ = ctx.aspaces[i]->destroy();
        }

        if (status == Status::Ok && !csv) {
            log::info("cowclone.bench: {} ({} CPUs, {} rounds): avg {} ns/64pages", case_name,
                      num_workers, samples, total_ns / samples);
        }
        return status;
    }

    struct LifecycleContext final {
        std::array<ustl::Arc<mm::VmObjectPaged>, MAX_WORKERS> branches{};
        std::array<ustl::Arc<mm::VmObjectPaged>, MAX_WORKERS> anchors{};
    };

    [[nodiscard]]
    auto setup_lifecycle_branches(usize const count, ustl::Arc<mm::VmObjectPaged> *const out_base,
                                  LifecycleContext *const out_ctx) -> Status {
        ustl::Arc<mm::VmObjectPaged> base;
        if (auto const status = make_populated_vmo(SIZE_16M, SPARSE_PAGES, &base);
            status != Status::Ok) {
            return status;
        }
        for (usize i = 0; i < count; ++i) {
            if (auto const status = base->create_clone(0, SIZE_16M, &out_ctx->branches[i]);
                status != Status::Ok) {
                return status;
            }
            u32 const word = static_cast<u32>(0xE000'0000U + i);
            if (auto const status = out_ctx->branches[i]->write(&word, 0, sizeof(word));
                status != Status::Ok) {
                return status;
            }
            if (auto const status =
                    out_ctx->branches[i]->create_clone(0, SIZE_16M, &out_ctx->anchors[i]);
                status != Status::Ok) {
                return status;
            }
        }
        *out_base = ustl::move(base);
        return Status::Ok;
    }

    [[nodiscard]]
    auto run_lifecycle_burst(mm::VmObjectPaged &branch) -> Status {
        for (usize rep = 0; rep < LIFECYCLE_REPEATS; ++rep) {
            ustl::Arc<mm::VmObjectPaged> clone;
            if (auto const status = branch.create_clone(0, SIZE_16M, &clone);
                status != Status::Ok) {
                return status;
            }
            clone.reset();
        }
        return Status::Ok;
    }

    [[nodiscard]]
    auto bench_single_lifecycle(usize const samples, bool const csv) -> Status {
        ustl::Arc<mm::VmObjectPaged> base;
        LifecycleContext ctx;
        if (auto const status = setup_lifecycle_branches(1, &base, &ctx); status != Status::Ok) {
            return status;
        }

        u64 total_ns = 0;
        for (usize round = 0; round < WARMUP_ROUNDS + samples; ++round) {
            auto const start = time::SteadyClock::now();
            if (auto const status = run_lifecycle_burst(*ctx.branches[0]); status != Status::Ok) {
                return status;
            }
            auto const elapsed_ns = static_cast<u64>(
                duration_cast<Nanoseconds>(time::SteadyClock::now() - start).count());
            if (round >= WARMUP_ROUNDS) {
                auto const per_pair = elapsed_ns / LIFECYCLE_REPEATS;
                total_ns += per_pair;
                emit_sample(csv, "single-clone-lifecycle", "ns/pair", "ns", per_pair);
            }
        }

        if (!csv) {
            log::info("cowclone.bench: single-clone-lifecycle ({} rounds): avg {} ns/pair", samples,
                      total_ns / samples);
        }
        return Status::Ok;
    }

    [[nodiscard]]
    auto bench_smp_lifecycle(usize const samples, bool const csv) -> Status {
        if (Cpu::num_online_cpus() < 2) {
            log::info("cowclone.bench: skip  smp-clone-lifecycle: needs >= 2 online CPUs");
            return Status::Ok;
        }

        PinnedWorkerTeam team;
        if (auto const status = team.start(); status != Status::Ok) {
            return status;
        }
        usize const num_workers = team.num_workers();

        ustl::Arc<mm::VmObjectPaged> base;
        LifecycleContext ctx;
        if (auto const status = setup_lifecycle_branches(num_workers, &base, &ctx);
            status != Status::Ok) {
            return status;
        }

        u64 total_ns = 0;
        for (usize round = 0; round < WARMUP_ROUNDS + samples; ++round) {
            auto const res = team.run_round(
                [](usize const worker_id, void *const raw) -> Status {
                    auto *const c = static_cast<LifecycleContext *>(raw);
                    return run_lifecycle_burst(*c->branches[worker_id]);
                },
                &ctx);
            if (res.is_err()) {
                return res.unwrap_err();
            }
            if (round >= WARMUP_ROUNDS) {
                auto const per_pair = res.unwrap() / (num_workers * LIFECYCLE_REPEATS);
                total_ns += per_pair;
                emit_sample(csv, "smp-clone-lifecycle", "ns/pair", "ns", per_pair);
            }
        }

        if (!csv) {
            log::info("cowclone.bench: smp-clone-lifecycle ({} CPUs, {} rounds): avg {} ns/pair",
                      num_workers, samples, total_ns / samples);
        }
        return Status::Ok;
    }

    /// Which fault the timed CPUs of a mixed case take.
    enum class FaultKind : u8 {
        /// A write to a page the clone has already copied: the clone's own node
        /// holds all the fault needs.
        Private,

        /// A read of a page the clone still sees in the hidden node above it.
        Shared,
    };

    /// Whose tree the churning CPU of a mixed case clones and destroys in.
    enum class ChurnTree : u8 {
        /// A tree nobody faults in: the control.
        Other,

        /// The tree the faulting CPUs' clones are in.
        Same,
    };

    /// An origin of DENSE_PAGES pages and one permanent clone of it, so the
    /// pages stay in a hidden node however many other clones come and go.
    struct Tree final {
        ustl::Arc<mm::VmObjectPaged> origin;
        ustl::Arc<mm::VmObjectPaged> anchor;
    };

    struct MixedContext final {
        std::array<ustl::Arc<mm::VmAspace>, MAX_WORKERS> aspaces{};
        std::array<ustl::Arc<mm::VmObjectPaged>, MAX_WORKERS> clones{};
        std::array<std::array<u64, MIXED_FAULTS>, MAX_WORKERS> fault_ns{};
        std::array<u64, MIXED_PAIRS> pair_ns{};
        ustl::Arc<mm::VmObjectPaged> churned;
        usize num_pairs = 0;
        usize num_faulters = 0;
        FaultKind kind = FaultKind::Private;
        std::atomic<bool> churning{false};
        std::atomic<usize> faulters_done{0};
    };

    [[nodiscard]]
    auto make_tree(Tree &out) -> Status {
        if (auto const status = make_populated_vmo(SIZE_1M, DENSE_PAGES, &out.origin);
            status != Status::Ok) {
            return status;
        }
        return out.origin->create_clone(0, SIZE_1M, &out.anchor);
    }

    [[nodiscard]]
    auto run_mixed_faults(MixedContext &ctx, usize const worker_id) -> Status {
        constexpr auto RW_USER =
            mm::MmuFlags::Readable | mm::MmuFlags::Writable | mm::MmuFlags::User;
        auto cause =
            mm::VmFault::Cause::Write | mm::VmFault::Cause::Absent | mm::VmFault::Cause::User;
        if (ctx.kind == FaultKind::Shared) {
            cause = mm::VmFault::Cause::Absent | mm::VmFault::Cause::User;
        }

        auto &aspace = *ctx.aspaces[worker_id];
        usize taken = 0;
        for (usize pass = 0; pass < MIXED_PASSES; ++pass) {
            auto mapped = aspace.root_vma()->map_vmo(VirtAddr::Anywhere, SIZE_1M, 0, RW_USER,
                                                     mm::VmaFlags::PermMask, ctx.clones[worker_id],
                                                     mm::MapOptions::Lazy, "cow-mixed");
            if (mapped.is_err()) {
                return mapped.unwrap_err();
            }
            auto const base = mapped.unwrap()->base();

            auto status = Status::Ok;
            for (usize window = 0; window < MIXED_WINDOWS && status == Status::Ok; ++window) {
                auto const va = base + window * FAULT_AROUND_STRIDE * PAGE_SIZE;
                auto const start = time::SteadyClock::now();
                status = aspace.soft_fault(va, cause);
                ctx.fault_ns[worker_id][taken] = static_cast<u64>(
                    duration_cast<Nanoseconds>(time::SteadyClock::now() - start).count());
                ++taken;
            }
            // Tearing down the mapping of a pass cannot recover from failure.
            auto _ = aspace.root_vma()->unmap(base, SIZE_1M);
            if (status != Status::Ok) {
                return status;
            }
        }
        return Status::Ok;
    }

    /// Clones and destroys until every faulting CPU is done. |churning| is set
    /// after the first pair whatever came of it: the faulting CPUs wait for it.
    [[nodiscard]]
    auto run_mixed_churn(MixedContext &ctx) -> Status {
        auto status = Status::Ok;
        do {
            auto const start = time::SteadyClock::now();
            ustl::Arc<mm::VmObjectPaged> clone;
            status = ctx.churned->create_clone(0, SIZE_1M, &clone);
            clone.reset();
            auto const elapsed_ns = static_cast<u64>(
                duration_cast<Nanoseconds>(time::SteadyClock::now() - start).count());
            if (status == Status::Ok && ctx.num_pairs < MIXED_PAIRS) {
                ctx.pair_ns[ctx.num_pairs] = elapsed_ns;
                ++ctx.num_pairs;
            }
            ctx.churning.store(true, std::memory_order_release);
        } while (status == Status::Ok &&
                 ctx.faulters_done.load(std::memory_order_acquire) < ctx.num_faulters);
        return status;
    }

    [[nodiscard]]
    auto mixed_worker(usize const worker_id, void *const raw) -> Status {
        auto &ctx = *static_cast<MixedContext *>(raw);
        if (worker_id == 0) {
            return run_mixed_churn(ctx);
        }
        while (!ctx.churning.load(std::memory_order_acquire)) {
            arch::spin_hint();
        }
        auto const status = run_mixed_faults(ctx, worker_id);
        ctx.faulters_done.fetch_add(1, std::memory_order_release);
        return status;
    }

    [[nodiscard]]
    auto mixed_case_name(FaultKind const kind, ChurnTree const churn_tree) -> char const * {
        if (kind == FaultKind::Private) {
            if (churn_tree == ChurnTree::Other) {
                return "mixed-private-fault-churn-other";
            }
            return "mixed-private-fault-churn-same";
        }
        if (churn_tree == ChurnTree::Other) {
            return "mixed-shared-fault-churn-other";
        }
        return "mixed-shared-fault-churn-same";
    }

    /// The clones, address spaces and churned branch of one mixed case.
    [[nodiscard]]
    auto setup_mixed(MixedContext &ctx, Tree &measured, Tree &other, ChurnTree const churn_tree)
        -> Status {
        if (auto const status = make_tree(measured); status != Status::Ok) {
            return status;
        }
        if (auto const status = make_tree(other); status != Status::Ok) {
            return status;
        }
        for (usize i = 1; i <= ctx.num_faulters; ++i) {
            if (auto const status = measured.origin->create_clone(0, SIZE_1M, &ctx.clones[i]);
                status != Status::Ok) {
                return status;
            }
            if (ctx.kind == FaultKind::Private) {
                auto const tag = static_cast<u32>(0xD200'0000U + (i << 16U));
                if (auto const status = fork_private_pages(*ctx.clones[i], DENSE_PAGES, tag);
                    status != Status::Ok) {
                    return status;
                }
            }
            if (auto const status = mm::VmAspace::create(
                    USER_ASPACE_BASE, USER_ASPACE_RESTRICTED_SIZE, mm::VmasKind::User,
                    mm::VmasFlags::None, "cowclone.mixed", &ctx.aspaces[i]);
                status != Status::Ok) {
                return status;
            }
        }

        // The churned branch holds one page of its own and has no clone that
        // stays: each pair makes a hidden node above it and merges it back.
        auto *tree = &other;
        if (churn_tree == ChurnTree::Same) {
            tree = &measured;
        }
        if (auto const status = tree->origin->create_clone(0, SIZE_1M, &ctx.churned);
            status != Status::Ok) {
            return status;
        }
        u32 const word = 0xD300'0000U;
        return ctx.churned->write(&word, 0, sizeof(word));
    }

    [[nodiscard]]
    auto run_mixed_rounds(MixedContext &ctx, PinnedWorkerTeam &team, usize const samples,
                          bool const csv, char const *const case_name) -> Status {
        u64 total_ns = 0;
        u64 max_ns = 0;
        u64 num_faults = 0;
        for (usize round = 0; round < WARMUP_ROUNDS + samples; ++round) {
            ctx.num_pairs = 0;
            ctx.churning.store(false, std::memory_order_relaxed);
            ctx.faulters_done.store(0, std::memory_order_relaxed);
            if (auto const res = team.run_round(mixed_worker, &ctx); res.is_err()) {
                return res.unwrap_err();
            }
            if (round < WARMUP_ROUNDS) {
                continue;
            }
            for (usize i = 1; i <= ctx.num_faulters; ++i) {
                for (auto const ns: ctx.fault_ns[i]) {
                    emit_sample(csv, case_name, "ns/fault", "ns", ns);
                    total_ns += ns;
                    max_ns = std::max(max_ns, ns);
                    ++num_faults;
                }
            }
            for (usize i = 0; i < ctx.num_pairs; ++i) {
                emit_sample(csv, case_name, "ns/pair", "ns", ctx.pair_ns[i]);
            }
        }

        if (!csv) {
            log::info("cowclone.bench: {} ({} faulting CPUs, {} rounds): avg {} max {} ns/fault",
                      case_name, ctx.num_faulters, samples, total_ns / num_faults, max_ns);
        }
        return Status::Ok;
    }

    [[nodiscard]]
    auto bench_mixed_load(usize const samples, bool const csv, FaultKind const kind,
                          ChurnTree const churn_tree) -> Status {
        auto const case_name = mixed_case_name(kind, churn_tree);
        if (Cpu::num_online_cpus() < 2) {
            log::info("cowclone.bench: skip  {}: needs >= 2 online CPUs", case_name);
            return Status::Ok;
        }

        PinnedWorkerTeam team;
        if (auto const status = team.start(); status != Status::Ok) {
            return status;
        }
        // Too large for a kernel stack.
        auto *const ctx = new (mm::ALLOC_KERNEL) MixedContext;
        if (ctx == nullptr) {
            return Status::OutOfMem;
        }
        ctx->kind = kind;
        ctx->num_faulters = team.num_workers() - 1;

        Tree measured;
        Tree other;
        auto status = setup_mixed(*ctx, measured, other, churn_tree);
        if (status == Status::Ok) {
            status = run_mixed_rounds(*ctx, team, samples, csv, case_name);
        }

        team.stop();
        for (auto &aspace: ctx->aspaces) {
            if (aspace) {
                // Address space teardown at benchmark exit is best-effort cleanup.
                auto _ = aspace->destroy();
            }
        }
        delete ctx;
        return status;
    }

    [[nodiscard]]
    auto run_mixed_cases(bench::Run const &run, usize const samples, bool const csv) -> Status {
        for (auto const kind: {FaultKind::Private, FaultKind::Shared}) {
            for (auto const churn_tree: {ChurnTree::Other, ChurnTree::Same}) {
                auto const case_name = mixed_case_name(kind, churn_tree);
                if (!run.measures(case_name, bench::Needs::AnyMachine)) {
                    continue;
                }
                if (auto const status = bench_mixed_load(samples, csv, kind, churn_tree);
                    status != Status::Ok) {
                    log::error("cowclone.bench: {} failed: {}", case_name, to_string(status));
                    return status;
                }
            }
        }
        return Status::Ok;
    }

    auto cow_clone_bench_command(gktl::Invocation const &invocation) -> int {
        auto options = gktl::Options{"cowclone.bench"};
        options.add<bool>("all").help("run hardware-only metrics on an emulator too");
        options.add<bool>("csv").help("emit raw CSV samples for scripts/perf_stats.py");
        options.add<bool>("mixed").help("run only the faults against clone and destroy cases");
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
            log::error("cowclone.bench: samples must be > 0");
            return 1;
        }

        bench::Run const run("cowclone.bench", args.get<bool>("all"));
        if (csv) {
            log::info("cowclone.bench: csv,case,metric,unit,value");
        }

        if (args.get<bool>("mixed")) {
            if (run_mixed_cases(run, samples, csv) != Status::Ok) {
                return 1;
            }
            return run.finish();
        }

        if (run.measures("sparse-16m-clone", bench::Needs::AnyMachine)) {
            if (auto const status = bench_clone_and_destroy(SIZE_16M, SPARSE_PAGES, samples, csv,
                                                            true, "sparse-16m-clone");
                status != Status::Ok) {
                log::error("cowclone.bench: sparse-16m-clone failed: {}", to_string(status));
                return 1;
            }
        }
        if (run.measures("sparse-16m-destroy", bench::Needs::AnyMachine)) {
            if (auto const status = bench_clone_and_destroy(SIZE_16M, SPARSE_PAGES, samples, csv,
                                                            false, "sparse-16m-destroy");
                status != Status::Ok) {
                log::error("cowclone.bench: sparse-16m-destroy failed: {}", to_string(status));
                return 1;
            }
        }
        if (run.measures("sparse-64m-destroy", bench::Needs::AnyMachine)) {
            if (auto const status = bench_clone_and_destroy(SIZE_64M, SPARSE_PAGES, samples, csv,
                                                            false, "sparse-64m-destroy");
                status != Status::Ok) {
                log::error("cowclone.bench: sparse-64m-destroy failed: {}", to_string(status));
                return 1;
            }
        }
        if (run.measures("dense-256-destroy", bench::Needs::AnyMachine)) {
            if (auto const status = bench_clone_and_destroy(SIZE_1M, DENSE_PAGES, samples, csv,
                                                            false, "dense-256-destroy");
                status != Status::Ok) {
                log::error("cowclone.bench: dense-256-destroy failed: {}", to_string(status));
                return 1;
            }
        }
        if (run.measures("single-clone-private-read-256", bench::Needs::AnyMachine)) {
            if (auto const status = bench_single_private_read(samples, csv); status != Status::Ok) {
                log::error("cowclone.bench: single-clone-private-read-256 failed: {}",
                           to_string(status));
                return 1;
            }
        }
        if (run.measures("smp-clone-private-read-256", bench::Needs::AnyMachine)) {
            if (auto const status = bench_smp_private_read(samples, csv); status != Status::Ok) {
                log::error("cowclone.bench: smp-clone-private-read-256 failed: {}",
                           to_string(status));
                return 1;
            }
        }
        if (run.measures("single-clone-shared-fault-64", bench::Needs::AnyMachine)) {
            if (auto const status = bench_single_shared_fault(samples, csv); status != Status::Ok) {
                log::error("cowclone.bench: single-clone-shared-fault-64 failed: {}",
                           to_string(status));
                return 1;
            }
        }
        if (run.measures("smp-clone-shared-fault-64", bench::Needs::AnyMachine)) {
            if (auto const status = bench_smp_fault(samples, csv, TreeSharing::Shared);
                status != Status::Ok) {
                log::error("cowclone.bench: smp-clone-shared-fault-64 failed: {}",
                           to_string(status));
                return 1;
            }
        }
        if (run.measures("smp-private-tree-fault-64", bench::Needs::AnyMachine)) {
            if (auto const status = bench_smp_fault(samples, csv, TreeSharing::PerWorker);
                status != Status::Ok) {
                log::error("cowclone.bench: smp-private-tree-fault-64 failed: {}",
                           to_string(status));
                return 1;
            }
        }
        if (run.measures("single-clone-lifecycle", bench::Needs::AnyMachine)) {
            if (auto const status = bench_single_lifecycle(samples, csv); status != Status::Ok) {
                log::error("cowclone.bench: single-clone-lifecycle failed: {}", to_string(status));
                return 1;
            }
        }
        if (run.measures("smp-clone-lifecycle", bench::Needs::AnyMachine)) {
            if (auto const status = bench_smp_lifecycle(samples, csv); status != Status::Ok) {
                log::error("cowclone.bench: smp-clone-lifecycle failed: {}", to_string(status));
                return 1;
            }
        }
        return run.finish();
    }
} // namespace
} // namespace ours

GKTL_COMMAND(CowCloneBench, "cowclone.bench", ours::cow_clone_bench_command,
             "cowclone.bench [csv] [mixed] [samples=N] [all]: COW clone lifecycle and SMP "
             "shared-tree contention benchmark");
