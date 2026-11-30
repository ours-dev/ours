/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
//
// `cowtakepages.bench`: microbenchmark for VmCowPages::take_pages_locked() on
// a copy-on-write clone with active user mappings.
//
// Cases:
//   take-64-1map   64-page clone mapped once (read-only) with all 64 pages
//                  faulted in before calling clone->take_pages().
//   take-64-4maps  64-page clone mapped into 4 distinct mappings with all 64
//                  pages faulted in across every mapping before take_pages().
//   take-64-8maps  64-page clone mapped into 8 distinct mappings before take_pages().
//   cow-fault-64   64 COW write faults on a mapped RW clone of a populated origin VMO.
#include <ours/arch/aspace_layout.hpp>
#include <ours/mm/alloc_flags.hpp>
#include <ours/mm/vm_area.hpp>
#include <ours/mm/vm_aspace.hpp>
#include <ours/mm/vm_mapping.hpp>
#include <ours/mm/vm_object_paged.hpp>
#include <ours/mm/vm_page_splice_list.hpp>
#include <ours/task/auto_preempt_disabler.hpp>
#include <ours/task/thread.hpp>
#include <ours/time/clock.hpp>

#include <array>

#include <bench/run.hpp>
#include <gktl/command.hpp>
#include <gktl/options.hpp>
#include <gktl/report.hpp>
#include <logz4/log.hpp>
#include <user_copy/user_copy.hpp>
#include <ustl/rc.hpp>

namespace ours {
namespace {
    constexpr usize DEFAULT_SAMPLES = 20;
    constexpr usize WARMUP_ROUNDS = 4;
    constexpr usize NUM_PAGES = 64;
    constexpr usize VMO_BYTES = NUM_PAGES * PAGE_SIZE;
    constexpr usize MAX_MAPPINGS = 8;

    auto emit_sample(bool const csv, char const *const case_name, char const *const metric,
                     char const *const unit, u64 const value) -> void {
        if (csv) {
            log::info("cowtakepages.bench: csv,{},{},{},{}", case_name, metric, unit, value);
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
        u32 const marker = 0xCAFE'0001U;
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

    auto bench_cow_write_faults(usize const samples, bool const csv) -> Status {
        ustl::Arc<mm::VmAspace> aspace;
        if (auto const status = mm::VmAspace::create(USER_ASPACE_BASE, USER_ASPACE_RESTRICTED_SIZE,
                                                     mm::VmasKind::User, mm::VmasFlags::None,
                                                     "cowtakepages.bench", &aspace);
            status != Status::Ok) {
            return status;
        }

        ustl::Arc<mm::VmObjectPaged> origin;
        if (auto const status =
                mm::VmObjectPaged::create(mm::ALLOC_USER, VMO_BYTES, mm::VmoFlags::Lazy, &origin);
            status != Status::Ok) {
            auto _ = aspace->destroy();
            return status;
        }

        for (usize i = 0; i < NUM_PAGES; ++i) {
            u32 const word = static_cast<u32>(0x4200'0000U + i);
            if (auto const status = origin->write(&word, i * PAGE_SIZE, sizeof(word));
                status != Status::Ok) {
                auto _ = aspace->destroy();
                return status;
            }
        }

        auto *const previous = attach_aspace(aspace.as_ptr_mut());
        auto const rw = mm::MmuFlags::Readable | mm::MmuFlags::Writable | mm::MmuFlags::User;

        auto status = Status::Ok;
        u64 total_ns = 0;
        for (usize round = 0; round < WARMUP_ROUNDS + samples && status == Status::Ok; ++round) {
            ustl::Arc<mm::VmObjectPaged> clone;
            status = origin->create_clone(0, VMO_BYTES, &clone);
            if (status != Status::Ok) {
                break;
            }

            auto mapped = aspace->root_vma()->map_vmo(VirtAddr::Anywhere, VMO_BYTES, 0, rw,
                                                      mm::VmaFlags::PermMask, clone,
                                                      mm::MapOptions::Lazy, "cowtakepages.bench");
            if (mapped.is_err()) {
                status = mapped.unwrap_err();
                break;
            }
            auto mapping = mapped.unwrap();
            status = fault_read_all(mapping->base(), NUM_PAGES);
            if (status == Status::Ok) {
                auto const start = time::SteadyClock::now();
                status = fault_write_all(mapping->base(), NUM_PAGES);
                auto const elapsed_ns = static_cast<u64>(
                    duration_cast<Nanoseconds>(time::SteadyClock::now() - start).count());
                if (status == Status::Ok && round >= WARMUP_ROUNDS) {
                    auto const ns_per_fault = elapsed_ns / NUM_PAGES;
                    total_ns += ns_per_fault;
                    emit_sample(csv, "cow-fault-64", "ns/fault", "ns", ns_per_fault);
                }
            }
            auto _ = aspace->root_vma()->unmap(mapping->base(), VMO_BYTES);
        }

        attach_aspace(previous);
        auto _ = aspace->destroy();
        if (status == Status::Ok && !csv) {
            log::info("cowtakepages.bench: cow-fault-64 ({} rounds): avg {} ns/fault", samples,
                      total_ns / samples);
        }
        return status;
    }

    auto bench_take_mapped_clone(usize const num_mappings, usize const samples, bool const csv,
                                 char const *const case_name) -> Status {
        ustl::Arc<mm::VmAspace> aspace;
        if (auto const status = mm::VmAspace::create(USER_ASPACE_BASE, USER_ASPACE_RESTRICTED_SIZE,
                                                     mm::VmasKind::User, mm::VmasFlags::None,
                                                     "cowtakepages.bench", &aspace);
            status != Status::Ok) {
            return status;
        }

        ustl::Arc<mm::VmObjectPaged> origin;
        if (auto const status =
                mm::VmObjectPaged::create(mm::ALLOC_USER, VMO_BYTES, mm::VmoFlags::Lazy, &origin);
            status != Status::Ok) {
            auto _ = aspace->destroy();
            return status;
        }

        // Populate every page in the origin VMO once so every clone inherits
        // 64 committed shared pages through the hidden parent.
        for (usize i = 0; i < NUM_PAGES; ++i) {
            u32 const word = static_cast<u32>(0x4200'0000U + i);
            if (auto const status = origin->write(&word, i * PAGE_SIZE, sizeof(word));
                status != Status::Ok) {
                auto _ = aspace->destroy();
                return status;
            }
        }

        auto *const previous = attach_aspace(aspace.as_ptr_mut());
        auto const ro = mm::MmuFlags::Readable | mm::MmuFlags::User;

        auto status = Status::Ok;
        u64 total_us = 0;
        for (usize round = 0; round < WARMUP_ROUNDS + samples && status == Status::Ok; ++round) {
            ustl::Arc<mm::VmObjectPaged> clone;
            status = origin->create_clone(0, VMO_BYTES, &clone);
            if (status != Status::Ok) {
                break;
            }

            std::array<ustl::Arc<mm::VmMapping>, MAX_MAPPINGS> mappings{};
            usize mapped_count = 0;
            for (; mapped_count < num_mappings; ++mapped_count) {
                auto mapped = aspace->root_vma()->map_vmo(
                    VirtAddr::Anywhere, VMO_BYTES, 0, ro, mm::VmaFlags::PermMask, clone,
                    mm::MapOptions::Lazy, "cowtakepages.bench");
                if (mapped.is_err()) {
                    status = mapped.unwrap_err();
                    break;
                }
                mappings[mapped_count] = mapped.unwrap();
                status = fault_read_all(mappings[mapped_count]->base(), NUM_PAGES);
                if (status != Status::Ok) {
                    ++mapped_count;
                    break;
                }
            }

            if (status == Status::Ok) {
                mm::VmPageSpliceList pages(NUM_PAGES);
                auto const start = time::SteadyClock::now();
                status = clone->take_pages(0, VMO_BYTES, &pages);
                auto const elapsed_us = static_cast<u64>(
                    duration_cast<Microseconds>(time::SteadyClock::now() - start).count());
                if (status == Status::Ok && round >= WARMUP_ROUNDS) {
                    total_us += elapsed_us;
                    emit_sample(csv, case_name, "us/take64", "us", elapsed_us);
                }
            }

            for (usize i = 0; i < mapped_count; ++i) {
                auto _ = aspace->root_vma()->unmap(mappings[i]->base(), VMO_BYTES);
            }
        }

        attach_aspace(previous);
        auto _ = aspace->destroy();
        if (status == Status::Ok && !csv) {
            log::info("cowtakepages.bench: {} ({} rounds): avg {} us/take64", case_name, samples,
                      total_us / samples);
        }
        return status;
    }

    auto cow_take_pages_bench_command(gktl::Invocation const &invocation) -> int {
        auto options = gktl::Options{"cowtakepages.bench"};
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
            log::error("cowtakepages.bench: samples must be > 0");
            return 1;
        }

        bench::Run const run("cowtakepages.bench", args.get<bool>("all"));
        if (csv) {
            log::info("cowtakepages.bench: csv,case,metric,unit,value");
        }

        if (run.measures("take-64-1map", bench::Needs::AnyMachine)) {
            if (auto const status = bench_take_mapped_clone(1, samples, csv, "take-64-1map");
                status != Status::Ok) {
                log::error("cowtakepages.bench: take-64-1map failed: {}", to_string(status));
                return 1;
            }
        }
        if (run.measures("take-64-4maps", bench::Needs::AnyMachine)) {
            if (auto const status = bench_take_mapped_clone(4, samples, csv, "take-64-4maps");
                status != Status::Ok) {
                log::error("cowtakepages.bench: take-64-4maps failed: {}", to_string(status));
                return 1;
            }
        }
        if (run.measures("take-64-8maps", bench::Needs::AnyMachine)) {
            if (auto const status = bench_take_mapped_clone(8, samples, csv, "take-64-8maps");
                status != Status::Ok) {
                log::error("cowtakepages.bench: take-64-8maps failed: {}", to_string(status));
                return 1;
            }
        }
        if (run.measures("cow-fault-64", bench::Needs::AnyMachine)) {
            if (auto const status = bench_cow_write_faults(samples, csv); status != Status::Ok) {
                log::error("cowtakepages.bench: cow-fault-64 failed: {}", to_string(status));
                return 1;
            }
        }
        return run.finish();
    }
} // namespace
} // namespace ours

GKTL_COMMAND(CowTakePagesBench, "cowtakepages.bench", ours::cow_take_pages_bench_command,
             "cowtakepages.bench [csv] [samples=N] [all]: COW clone take_pages latency with "
             "active mappings");
