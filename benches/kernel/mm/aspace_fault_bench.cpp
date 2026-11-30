/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
//
// `aspacefault.bench`: single-CPU and SMP VmAspace page-fault and mapping-lookup
// concurrency benchmark.
//
// Cases:
//   single-fault-64          1 CPU faulting 64 fresh pages (Write|User, no Absent flag).
//   single-absent-64         1 CPU faulting 64 fresh pages (Absent|Write|User, hardware #PF shape).
//   smp-fault-disjoint-vmos  all online CPUs concurrently faulting 64 fresh pages
//                            each in disjoint VMOs mapped into one shared VmAspace.
//   smp-fault-split-pt       all online CPUs concurrently faulting 64 fresh pages
//                            each in disjoint 2 MiB-separated VMOs (distinct level-1 PTs,
//                            Absent|Write|User).
//   smp-fault-resident-pt    all online CPUs concurrently faulting 64 pre-committed pages
//                            each in disjoint 2 MiB-separated VMOs (isolates PageTable lock
//                            concurrency from PMM/PageQueues).
//   smp-find-mapping         all online CPUs concurrently running 2000
//                            VmAspace::find_mapping() lookups on one shared VmAspace.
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

#include <array>
#include <atomic>

#include <arch/spin_hint.hpp>
#include <bench/run.hpp>
#include <gktl/command.hpp>
#include <gktl/options.hpp>
#include <gktl/report.hpp>
#include <logz4/log.hpp>
#include <ustl/rc.hpp>

namespace ours {
namespace {
    constexpr usize DEFAULT_SAMPLES = 20;
    constexpr usize WARMUP_ROUNDS = 3;
    constexpr usize FAULT_PAGES = 64;
    constexpr usize FAULT_BYTES = FAULT_PAGES * PAGE_SIZE;
    constexpr usize FIND_MAPPINGS = 16;
    constexpr usize FIND_ITERS = 2000;
    constexpr usize MAX_WORKERS = 16;

    auto emit_sample(bool const csv, char const *const case_name, char const *const metric,
                     char const *const unit, u64 const value) -> void {
        if (csv) {
            log::info("aspacefault.bench: csv,{},{},{},{}", case_name, metric, unit, value);
        }
    }

    auto bench_single_fault(usize const samples, bool const csv, mm::VmFault::Cause const cause,
                            char const *const case_name) -> Status {
        ustl::Arc<mm::VmAspace> aspace;
        if (auto const status = mm::VmAspace::create(USER_ASPACE_BASE, USER_ASPACE_RESTRICTED_SIZE,
                                                     mm::VmasKind::User, mm::VmasFlags::None,
                                                     "aspacefault.single", &aspace);
            status != Status::Ok) {
            return status;
        }

        auto const rw = mm::MmuFlags::Readable | mm::MmuFlags::Writable | mm::MmuFlags::User;

        u64 total_ns = 0;
        auto status = Status::Ok;
        for (usize round = 0; round < WARMUP_ROUNDS + samples && status == Status::Ok; ++round) {
            ustl::Arc<mm::VmObjectPaged> vmo;
            status =
                mm::VmObjectPaged::create(mm::ALLOC_USER, FAULT_BYTES, mm::VmoFlags::Lazy, &vmo);
            if (status != Status::Ok) {
                break;
            }
            auto mapped = aspace->root_vma()->map_vmo(VirtAddr::Anywhere, FAULT_BYTES, 0, rw,
                                                      mm::VmaFlags::PermMask, vmo,
                                                      mm::MapOptions::Lazy, "single-vmo");
            if (mapped.is_err()) {
                status = mapped.unwrap_err();
                break;
            }
            auto const base = mapped.unwrap()->base();

            auto const start = time::SteadyClock::now();
            for (usize i = 0; i < FAULT_PAGES; ++i) {
                status = aspace->soft_fault(base + i * PAGE_SIZE, cause);
                if (status != Status::Ok) {
                    break;
                }
            }
            auto const elapsed_ns = static_cast<u64>(
                duration_cast<Nanoseconds>(time::SteadyClock::now() - start).count());

            auto _ = aspace->root_vma()->unmap(base, FAULT_BYTES);
            if (status == Status::Ok && round >= WARMUP_ROUNDS) {
                auto const per_fault = elapsed_ns / FAULT_PAGES;
                total_ns += per_fault;
                emit_sample(csv, case_name, "ns/fault", "ns", per_fault);
            }
        }

        auto _ = aspace->destroy();
        if (status == Status::Ok && !csv) {
            log::info("aspacefault.bench: {} ({} rounds): avg {} ns/fault", case_name, samples,
                      total_ns / samples);
        }
        return status;
    }

    struct FaultWorkerArg final {
        mm::VmAspace *aspace = nullptr;
        VirtAddr base{};
        mm::VmFault::Cause cause{};
        std::atomic<usize> *ready = nullptr;
        std::atomic<bool> *go = nullptr;
        std::atomic<bool> *failed = nullptr;
    };

    auto fault_worker(void *const raw) -> i32 {
        auto *const arg = static_cast<FaultWorkerArg *>(raw);

        arg->ready->fetch_add(1, std::memory_order_release);
        while (!arg->go->load(std::memory_order_acquire)) {
            arch::spin_hint();
        }

        for (usize i = 0; i < FAULT_PAGES; ++i) {
            if (arg->aspace->soft_fault(arg->base + i * PAGE_SIZE, arg->cause) != Status::Ok) {
                arg->failed->store(true, std::memory_order_relaxed);
                return 1;
            }
        }
        return 0;
    }

    auto bench_smp_fault_disjoint(usize const samples, bool const csv,
                                  mm::VmFault::Cause const cause, bool const separate_pts,
                                  bool const precommit, char const *const case_name) -> Status {
        usize const num_cpus = std::min(Cpu::num_online_cpus(), MAX_WORKERS);
        if (num_cpus < 2) {
            log::info("aspacefault.bench: skip  {}: needs >= 2 online CPUs", case_name);
            return Status::Ok;
        }

        ustl::Arc<mm::VmAspace> aspace;
        if (auto const status = mm::VmAspace::create(USER_ASPACE_BASE, USER_ASPACE_RESTRICTED_SIZE,
                                                     mm::VmasKind::User, mm::VmasFlags::None,
                                                     "aspacefault.smp", &aspace);
            status != Status::Ok) {
            return status;
        }

        auto const rw = mm::MmuFlags::Readable | mm::MmuFlags::Writable | mm::MmuFlags::User;
        constexpr usize PT_STRIDE = 512 * PAGE_SIZE;
        u64 total_ns = 0;
        auto status = Status::Ok;

        std::array<ustl::Arc<mm::VmObjectPaged>, MAX_WORKERS> resident_vmos{};
        if (precommit) {
            for (usize i = 0; i < num_cpus; ++i) {
                status = mm::VmObjectPaged::create(mm::ALLOC_USER, FAULT_BYTES, mm::VmoFlags::Lazy,
                                                   &resident_vmos[i]);
                if (status != Status::Ok) {
                    break;
                }
                status = resident_vmos[i]->commit_range(0, FAULT_BYTES);
                if (status != Status::Ok) {
                    break;
                }
            }
        }

        for (usize round = 0; round < WARMUP_ROUNDS + samples && status == Status::Ok; ++round) {
            std::array<VirtAddr, MAX_WORKERS> bases{};
            usize mapped_count = 0;
            for (; mapped_count < num_cpus; ++mapped_count) {
                ustl::Arc<mm::VmObjectPaged> vmo;
                if (precommit) {
                    vmo = resident_vmos[mapped_count];
                } else {
                    status = mm::VmObjectPaged::create(mm::ALLOC_USER, FAULT_BYTES,
                                                       mm::VmoFlags::Lazy, &vmo);
                    if (status != Status::Ok) {
                        break;
                    }
                }
                auto target = VirtAddr::Anywhere;
                if (separate_pts) {
                    target = USER_ASPACE_BASE + (mapped_count + 1) * PT_STRIDE;
                }
                auto mapped =
                    aspace->root_vma()->map_vmo(target, FAULT_BYTES, 0, rw, mm::VmaFlags::PermMask,
                                                vmo, mm::MapOptions::Lazy, "smp-vmo");
                if (mapped.is_err()) {
                    status = mapped.unwrap_err();
                    break;
                }
                bases[mapped_count] = mapped.unwrap()->base();
            }

            if (status == Status::Ok) {
                std::atomic<usize> ready{0};
                std::atomic<bool> go{false};
                std::atomic<bool> failed{false};
                std::array<FaultWorkerArg, MAX_WORKERS> args{};
                std::array<task::Thread *, MAX_WORKERS> workers{};

                usize spawned = 0;
                for (; spawned < num_cpus; ++spawned) {
                    args[spawned] = FaultWorkerArg{
                        .aspace = aspace.as_ptr_mut(),
                        .base = bases[spawned],
                        .cause = cause,
                        .ready = &ready,
                        .go = &go,
                        .failed = &failed,
                    };
                    auto *const thread = task::Thread::spawn(
                        "aspace-fault", &fault_worker, &args[spawned], task::DEFAULT_PRIORITY);
                    if (thread == nullptr) {
                        status = Status::OutOfMem;
                        break;
                    }
                    workers[spawned] = thread;
                    auto _ = thread->resume();
                }

                if (status == Status::Ok) {
                    while (ready.load(std::memory_order_acquire) < num_cpus) {
                        arch::spin_hint();
                    }
                    auto const start = time::SteadyClock::now();
                    go.store(true, std::memory_order_release);

                    for (usize i = 0; i < num_cpus; ++i) {
                        i32 rc = 0;
                        auto _ = workers[i]->join(&rc, time::Deadline::infinite());
                    }
                    auto const elapsed_ns = static_cast<u64>(
                        duration_cast<Nanoseconds>(time::SteadyClock::now() - start).count());
                    if (failed.load(std::memory_order_relaxed)) {
                        status = Status::OutOfMem;
                    } else if (round >= WARMUP_ROUNDS) {
                        auto const per_fault = elapsed_ns / (num_cpus * FAULT_PAGES);
                        total_ns += per_fault;
                        emit_sample(csv, case_name, "ns/fault", "ns", per_fault);
                    }
                } else {
                    go.store(true, std::memory_order_release);
                    for (usize i = 0; i < spawned; ++i) {
                        i32 rc = 0;
                        auto _ = workers[i]->join(&rc, time::Deadline::infinite());
                    }
                }
            }

            for (usize i = 0; i < mapped_count; ++i) {
                auto _ = aspace->root_vma()->unmap(bases[i], FAULT_BYTES);
            }
        }

        auto _ = aspace->destroy();
        if (status == Status::Ok && !csv) {
            log::info("aspacefault.bench: {} ({} CPUs, {} rounds): avg {} ns/fault", case_name,
                      num_cpus, samples, total_ns / samples);
        }
        return status;
    }

    struct FindWorkerArg final {
        mm::VmAspace *aspace = nullptr;
        VirtAddr const *bases = nullptr;
        usize count = 0;
        usize seed = 0;
        std::atomic<usize> *ready = nullptr;
        std::atomic<bool> *go = nullptr;
        std::atomic<bool> *failed = nullptr;
    };

    auto find_worker(void *const raw) -> i32 {
        auto *const arg = static_cast<FindWorkerArg *>(raw);
        arg->ready->fetch_add(1, std::memory_order_release);
        while (!arg->go->load(std::memory_order_acquire)) {
            arch::spin_hint();
        }

        for (usize i = 0; i < FIND_ITERS; ++i) {
            auto const va = arg->bases[(i + arg->seed) % arg->count];
            ustl::Arc<mm::VmMapping> found;
            if (arg->aspace->find_mapping(va, &found) != Status::Ok || !found) {
                arg->failed->store(true, std::memory_order_relaxed);
                return 1;
            }
        }
        return 0;
    }

    auto bench_smp_find_mapping(usize const samples, bool const csv) -> Status {
        usize const num_cpus = std::min(Cpu::num_online_cpus(), MAX_WORKERS);
        if (num_cpus < 2) {
            log::info("aspacefault.bench: skip  smp-find-mapping: needs >= 2 online CPUs");
            return Status::Ok;
        }

        ustl::Arc<mm::VmAspace> aspace;
        if (auto const status = mm::VmAspace::create(USER_ASPACE_BASE, USER_ASPACE_RESTRICTED_SIZE,
                                                     mm::VmasKind::User, mm::VmasFlags::None,
                                                     "aspacefault.find", &aspace);
            status != Status::Ok) {
            return status;
        }

        auto const ro = mm::MmuFlags::Readable | mm::MmuFlags::User;
        std::array<VirtAddr, FIND_MAPPINGS> bases{};
        auto status = Status::Ok;
        for (usize i = 0; i < FIND_MAPPINGS; ++i) {
            ustl::Arc<mm::VmObjectPaged> vmo;
            status = mm::VmObjectPaged::create(mm::ALLOC_USER, PAGE_SIZE, mm::VmoFlags::Lazy, &vmo);
            if (status != Status::Ok) {
                break;
            }
            auto mapped = aspace->root_vma()->map_vmo(VirtAddr::Anywhere, PAGE_SIZE, 0, ro,
                                                      mm::VmaFlags::PermMask, vmo,
                                                      mm::MapOptions::Lazy, "find-vmo");
            if (mapped.is_err()) {
                status = mapped.unwrap_err();
                break;
            }
            bases[i] = mapped.unwrap()->base();
        }

        u64 total_ns = 0;
        for (usize round = 0; round < WARMUP_ROUNDS + samples && status == Status::Ok; ++round) {
            std::atomic<usize> ready{0};
            std::atomic<bool> go{false};
            std::atomic<bool> failed{false};
            std::array<FindWorkerArg, MAX_WORKERS> args{};
            std::array<task::Thread *, MAX_WORKERS> workers{};

            usize spawned = 0;
            for (; spawned < num_cpus; ++spawned) {
                args[spawned] = FindWorkerArg{
                    .aspace = aspace.as_ptr_mut(),
                    .bases = bases.data(),
                    .count = FIND_MAPPINGS,
                    .seed = spawned * 3,
                    .ready = &ready,
                    .go = &go,
                    .failed = &failed,
                };
                auto *const thread = task::Thread::spawn("aspace-find", &find_worker,
                                                         &args[spawned], task::DEFAULT_PRIORITY);
                if (thread == nullptr) {
                    status = Status::OutOfMem;
                    break;
                }
                workers[spawned] = thread;
                auto _ = thread->resume();
            }

            if (status == Status::Ok) {
                while (ready.load(std::memory_order_acquire) < num_cpus) {
                    arch::spin_hint();
                }
                auto const start = time::SteadyClock::now();
                go.store(true, std::memory_order_release);

                for (usize i = 0; i < num_cpus; ++i) {
                    i32 rc = 0;
                    auto _ = workers[i]->join(&rc, time::Deadline::infinite());
                }
                auto const elapsed_ns = static_cast<u64>(
                    duration_cast<Nanoseconds>(time::SteadyClock::now() - start).count());
                if (failed.load(std::memory_order_relaxed)) {
                    status = Status::InternalError;
                } else if (round >= WARMUP_ROUNDS) {
                    auto const per_lookup = elapsed_ns / (num_cpus * FIND_ITERS);
                    total_ns += per_lookup;
                    emit_sample(csv, "smp-find-mapping", "ns/lookup", "ns", per_lookup);
                }
            } else {
                go.store(true, std::memory_order_release);
                for (usize i = 0; i < spawned; ++i) {
                    i32 rc = 0;
                    auto _ = workers[i]->join(&rc, time::Deadline::infinite());
                }
            }
        }

        auto _ = aspace->destroy();
        if (status == Status::Ok && !csv) {
            log::info("aspacefault.bench: smp-find-mapping ({} CPUs, {} rounds): avg {} ns/lookup",
                      num_cpus, samples, total_ns / samples);
        }
        return status;
    }

    auto aspace_fault_bench_command(gktl::Invocation const &invocation) -> int {
        auto options = gktl::Options{"aspacefault.bench"};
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
            log::error("aspacefault.bench: samples must be > 0");
            return 1;
        }

        bench::Run const run("aspacefault.bench", args.get<bool>("all"));
        if (csv) {
            log::info("aspacefault.bench: csv,case,metric,unit,value");
        }

        auto const write_cause = mm::VmFault::Cause::Write | mm::VmFault::Cause::User;
        auto const absent_cause =
            mm::VmFault::Cause::Absent | mm::VmFault::Cause::Write | mm::VmFault::Cause::User;

        if (run.measures("single-fault-64", bench::Needs::AnyMachine)) {
            if (auto const status =
                    bench_single_fault(samples, csv, write_cause, "single-fault-64");
                status != Status::Ok) {
                log::error("aspacefault.bench: single-fault-64 failed: {}", to_string(status));
                return 1;
            }
        }
        if (run.measures("single-absent-64", bench::Needs::AnyMachine)) {
            if (auto const status =
                    bench_single_fault(samples, csv, absent_cause, "single-absent-64");
                status != Status::Ok) {
                log::error("aspacefault.bench: single-absent-64 failed: {}", to_string(status));
                return 1;
            }
        }
        if (run.measures("smp-fault-disjoint-vmos", bench::Needs::AnyMachine)) {
            if (auto const status = bench_smp_fault_disjoint(samples, csv, write_cause, false,
                                                             false, "smp-fault-disjoint-vmos");
                status != Status::Ok) {
                log::error("aspacefault.bench: smp-fault-disjoint-vmos failed: {}",
                           to_string(status));
                return 1;
            }
        }
        if (run.measures("smp-fault-split-pt", bench::Needs::AnyMachine)) {
            if (auto const status = bench_smp_fault_disjoint(samples, csv, absent_cause, true,
                                                             false, "smp-fault-split-pt");
                status != Status::Ok) {
                log::error("aspacefault.bench: smp-fault-split-pt failed: {}", to_string(status));
                return 1;
            }
        }
        if (run.measures("smp-fault-resident-pt", bench::Needs::AnyMachine)) {
            if (auto const status = bench_smp_fault_disjoint(samples, csv, absent_cause, true, true,
                                                             "smp-fault-resident-pt");
                status != Status::Ok) {
                log::error("aspacefault.bench: smp-fault-resident-pt failed: {}",
                           to_string(status));
                return 1;
            }
        }
        if (run.measures("smp-find-mapping", bench::Needs::AnyMachine)) {
            if (auto const status = bench_smp_find_mapping(samples, csv); status != Status::Ok) {
                log::error("aspacefault.bench: smp-find-mapping failed: {}", to_string(status));
                return 1;
            }
        }
        return run.finish();
    }
} // namespace
} // namespace ours

GKTL_COMMAND(AspaceFaultBench, "aspacefault.bench", ours::aspace_fault_bench_command,
             "aspacefault.bench [csv] [samples=N] [all]: single-CPU and SMP VmAspace fault "
             "and lookup concurrency benchmark");
