/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
//
// `faultaround.bench`: microbenchmark for read-ahead fault-around in
// VmMapping::page_fault() and chunk-batched VmCowPages::Cursor::maybe_pages()
// in VmMapping::map_paged().
//
// Cases:
//   seq-read-256-lazy    sequential user_copy reads across 256 pre-committed
//                        pages mapped with MapOptions::Lazy (us and faults).
//   seq-write-256-lazy   sequential user_copy writes across 256 pre-committed
//                        owned pages mapped RW with MapOptions::Lazy.
//   seq-read-256-clone   sequential user_copy reads across 256 inherited pages
//                        of a COW clone mapped RW with MapOptions::Lazy.
//   map-resident-256     map_vmo(..., MapOptions::Resident) on a 256-page
//                        pre-committed VMO.
//   map-resident-sparse  map_vmo(..., MapOptions::Resident) on a 1024-page VMO
//                        with 16 scattered resident pages.
#include <ours/arch/aspace_layout.hpp>
#include <ours/mm/alloc_flags.hpp>
#include <ours/mm/vm_area.hpp>
#include <ours/mm/vm_aspace.hpp>
#include <ours/mm/vm_mapping.hpp>
#include <ours/mm/vm_object_paged.hpp>
#include <ours/task/auto_preempt_disabler.hpp>
#include <ours/task/thread.hpp>
#include <ours/time/clock.hpp>

#include <bench/run.hpp>
#include <gktl/command.hpp>
#include <gktl/options.hpp>
#include <gktl/report.hpp>
#include <logz4/log.hpp>
#include <user_copy/user_copy.hpp>
#include <ustl/rc.hpp>

namespace ours {
namespace {
    constexpr usize DEFAULT_SAMPLES = 25;
    constexpr usize WARMUP_ROUNDS = 3;
    constexpr usize SEQ_PAGES = 256;
    constexpr usize SEQ_BYTES = SEQ_PAGES * PAGE_SIZE;
    constexpr usize SPARSE_PAGES = 1024;
    constexpr usize SPARSE_BYTES = SPARSE_PAGES * PAGE_SIZE;

    auto emit_sample(bool const csv, char const *const case_name, char const *const metric,
                     char const *const unit, u64 const value) -> void {
        if (csv) {
            log::info("faultaround.bench: csv,{},{},{},{}", case_name, metric, unit, value);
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

    auto touch_pages(VirtAddr const base, usize const num_pages, bool const write,
                     u64 *const out_faults) -> Status {
        u64 faults = 0;
        u32 value = 0x5A5A'0001U;
        for (usize i = 0; i < num_pages; ++i) {
            auto const va = base + i * PAGE_SIZE;
            while (true) {
                UserCopyCaptureResult copied{};
                if (write) {
                    copied = user_copy::copy_to_user_capture_faults(va, &value, sizeof(value));
                } else {
                    copied = user_copy::copy_from_user_capture_faults(&value, va, sizeof(value));
                }
                if (copied.fault.is_none()) {
                    if (copied.status != Status::Ok) {
                        return copied.status;
                    }
                    break;
                }
                ++faults;
                auto const status =
                    task::Thread::Current::soft_fault(copied.fault->va, copied.fault->cause);
                if (status != Status::Ok) {
                    return status;
                }
            }
        }
        *out_faults = faults;
        return Status::Ok;
    }

    auto bench_seq_faults(usize const samples, bool const csv, bool const write, bool const cloned,
                          char const *const case_name) -> Status {
        ustl::Arc<mm::VmAspace> aspace;
        if (auto const status = mm::VmAspace::create(USER_ASPACE_BASE, USER_ASPACE_RESTRICTED_SIZE,
                                                     mm::VmasKind::User, mm::VmasFlags::None,
                                                     "faultaround.seq", &aspace);
            status != Status::Ok) {
            return status;
        }

        ustl::Arc<mm::VmObjectPaged> origin;
        if (auto const status =
                mm::VmObjectPaged::create(mm::ALLOC_USER, SEQ_BYTES, mm::VmoFlags::Lazy, &origin);
            status != Status::Ok) {
            auto _ = aspace->destroy();
            return status;
        }
        if (auto const status = origin->commit_range(0, SEQ_BYTES); status != Status::Ok) {
            auto _ = aspace->destroy();
            return status;
        }

        ustl::Arc<mm::VmObjectPaged> target = origin;
        if (cloned) {
            if (auto const status = origin->create_clone(0, SEQ_BYTES, &target);
                status != Status::Ok) {
                auto _ = aspace->destroy();
                return status;
            }
        }

        auto *const previous = attach_aspace(aspace.as_ptr_mut());
        auto const rw = mm::MmuFlags::Readable | mm::MmuFlags::Writable | mm::MmuFlags::User;

        u64 total_us = 0;
        u64 last_faults = 0;
        auto status = Status::Ok;
        for (usize round = 0; round < WARMUP_ROUNDS + samples && status == Status::Ok; ++round) {
            auto mapped = aspace->root_vma()->map_vmo(VirtAddr::Anywhere, SEQ_BYTES, 0, rw,
                                                      mm::VmaFlags::PermMask, target,
                                                      mm::MapOptions::Lazy, "faultaround.seq");
            if (mapped.is_err()) {
                status = mapped.unwrap_err();
                break;
            }
            auto const base = mapped.unwrap()->base();

            u64 faults = 0;
            auto const start = time::SteadyClock::now();
            status = touch_pages(base, SEQ_PAGES, write, &faults);
            auto const elapsed_us = static_cast<u64>(
                duration_cast<Microseconds>(time::SteadyClock::now() - start).count());

            auto _ = aspace->root_vma()->unmap(base, SEQ_BYTES);
            if (status == Status::Ok && round >= WARMUP_ROUNDS) {
                total_us += elapsed_us;
                last_faults = faults;
                emit_sample(csv, case_name, "us/256pg", "us", elapsed_us);
                emit_sample(csv, case_name, "faults/256pg", "faults", faults);
            }
        }

        attach_aspace(previous);
        auto _ = aspace->destroy();
        if (status == Status::Ok && !csv) {
            log::info("faultaround.bench: {} ({} rounds): avg {} us/256pg ({} faults)", case_name,
                      samples, total_us / samples, last_faults);
        }
        return status;
    }

    auto bench_map_resident(usize const samples, bool const csv, bool const sparse,
                            char const *const case_name) -> Status {
        ustl::Arc<mm::VmAspace> aspace;
        if (auto const status = mm::VmAspace::create(USER_ASPACE_BASE, USER_ASPACE_RESTRICTED_SIZE,
                                                     mm::VmasKind::User, mm::VmasFlags::None,
                                                     "faultaround.map", &aspace);
            status != Status::Ok) {
            return status;
        }

        usize vmo_bytes = SEQ_BYTES;
        if (sparse) {
            vmo_bytes = SPARSE_BYTES;
        }
        ustl::Arc<mm::VmObjectPaged> vmo;
        if (auto const status =
                mm::VmObjectPaged::create(mm::ALLOC_USER, vmo_bytes, mm::VmoFlags::Lazy, &vmo);
            status != Status::Ok) {
            auto _ = aspace->destroy();
            return status;
        }

        if (sparse) {
            for (usize i = 0; i < SPARSE_PAGES; i += 64) {
                if (auto const status = vmo->commit_range(i * PAGE_SIZE, PAGE_SIZE);
                    status != Status::Ok) {
                    auto _ = aspace->destroy();
                    return status;
                }
            }
        } else {
            if (auto const status = vmo->commit_range(0, vmo_bytes); status != Status::Ok) {
                auto _ = aspace->destroy();
                return status;
            }
        }

        auto const rw = mm::MmuFlags::Readable | mm::MmuFlags::Writable | mm::MmuFlags::User;
        u64 total_us = 0;
        auto status = Status::Ok;
        for (usize round = 0; round < WARMUP_ROUNDS + samples && status == Status::Ok; ++round) {
            auto const start = time::SteadyClock::now();
            auto mapped = aspace->root_vma()->map_vmo(VirtAddr::Anywhere, vmo_bytes, 0, rw,
                                                      mm::VmaFlags::PermMask, vmo,
                                                      mm::MapOptions::Resident, "faultaround.res");
            auto const elapsed_us = static_cast<u64>(
                duration_cast<Microseconds>(time::SteadyClock::now() - start).count());
            if (mapped.is_err()) {
                status = mapped.unwrap_err();
                break;
            }
            auto const base = mapped.unwrap()->base();
            auto _ = aspace->root_vma()->unmap(base, vmo_bytes);
            if (round >= WARMUP_ROUNDS) {
                total_us += elapsed_us;
                emit_sample(csv, case_name, "us/map", "us", elapsed_us);
            }
        }

        auto _ = aspace->destroy();
        if (status == Status::Ok && !csv) {
            log::info("faultaround.bench: {} ({} rounds): avg {} us/map", case_name, samples,
                      total_us / samples);
        }
        return status;
    }

    auto fault_around_bench_command(gktl::Invocation const &invocation) -> int {
        auto options = gktl::Options{"faultaround.bench"};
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
            log::error("faultaround.bench: samples must be > 0");
            return 1;
        }

        bench::Run const run("faultaround.bench", args.get<bool>("all"));
        if (csv) {
            log::info("faultaround.bench: csv,case,metric,unit,value");
        }

        if (run.measures("seq-read-256-lazy", bench::Needs::AnyMachine)) {
            if (auto const status =
                    bench_seq_faults(samples, csv, false, false, "seq-read-256-lazy");
                status != Status::Ok) {
                log::error("faultaround.bench: seq-read-256-lazy failed: {}", to_string(status));
                return 1;
            }
        }
        if (run.measures("seq-write-256-lazy", bench::Needs::AnyMachine)) {
            if (auto const status =
                    bench_seq_faults(samples, csv, true, false, "seq-write-256-lazy");
                status != Status::Ok) {
                log::error("faultaround.bench: seq-write-256-lazy failed: {}", to_string(status));
                return 1;
            }
        }
        if (run.measures("seq-read-256-clone", bench::Needs::AnyMachine)) {
            if (auto const status =
                    bench_seq_faults(samples, csv, false, true, "seq-read-256-clone");
                status != Status::Ok) {
                log::error("faultaround.bench: seq-read-256-clone failed: {}", to_string(status));
                return 1;
            }
        }
        if (run.measures("map-resident-256", bench::Needs::AnyMachine)) {
            if (auto const status = bench_map_resident(samples, csv, false, "map-resident-256");
                status != Status::Ok) {
                log::error("faultaround.bench: map-resident-256 failed: {}", to_string(status));
                return 1;
            }
        }
        if (run.measures("map-resident-sparse", bench::Needs::AnyMachine)) {
            if (auto const status = bench_map_resident(samples, csv, true, "map-resident-sparse");
                status != Status::Ok) {
                log::error("faultaround.bench: map-resident-sparse failed: {}", to_string(status));
                return 1;
            }
        }
        return run.finish();
    }
} // namespace
} // namespace ours

GKTL_COMMAND(FaultAroundBench, "faultaround.bench", ours::fault_around_bench_command,
             "faultaround.bench [csv] [samples=N] [all]: sequential fault-around and "
             "resident map_paged batching benchmark");
