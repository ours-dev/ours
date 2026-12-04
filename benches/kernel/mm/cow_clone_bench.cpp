/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
//
// `cowclone.bench`: microbenchmark for VmCowPages clone creation and leaf
// teardown (release_viewed_pages_locked) across sparse and dense windows.
//
// Cases:
//   sparse-16m-clone    create a clone of a 16 MiB VMO holding 16 pages.
//   sparse-16m-destroy  destroy a clone leaf with a 16 MiB window over 16 pages.
//   sparse-64m-destroy  destroy a clone leaf with a 64 MiB window over 16 pages.
//   dense-256-destroy   destroy a clone leaf with a 1 MiB (256-page) dense window.
#include <ours/mm/alloc_flags.hpp>
#include <ours/mm/vm_object_paged.hpp>
#include <ours/time/clock.hpp>

#include <bench/run.hpp>
#include <gktl/command.hpp>
#include <gktl/options.hpp>
#include <gktl/report.hpp>
#include <logz4/log.hpp>
#include <ustl/rc.hpp>

namespace ours {
namespace {
    constexpr usize DEFAULT_SAMPLES = 25;
    constexpr usize WARMUP_ROUNDS = 3;
    constexpr usize SPARSE_PAGES = 16;
    constexpr usize DENSE_PAGES = 256;

    auto emit_sample(bool const csv, char const *const case_name, char const *const metric,
                     char const *const unit, u64 const value) -> void {
        if (csv) {
            log::info("cowclone.bench: csv,{},{},{},{}", case_name, metric, unit, value);
        }
    }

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

    auto cow_clone_bench_command(gktl::Invocation const &invocation) -> int {
        auto options = gktl::Options{"cowclone.bench"};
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
            log::error("cowclone.bench: samples must be > 0");
            return 1;
        }

        bench::Run const run("cowclone.bench", args.get<bool>("all"));
        if (csv) {
            log::info("cowclone.bench: csv,case,metric,unit,value");
        }

        constexpr usize SIZE_16M = 4096 * PAGE_SIZE;
        constexpr usize SIZE_64M = 16384 * PAGE_SIZE;
        constexpr usize SIZE_1M = DENSE_PAGES * PAGE_SIZE;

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
        return run.finish();
    }
} // namespace
} // namespace ours

GKTL_COMMAND(CowCloneBench, "cowclone.bench", ours::cow_clone_bench_command,
             "cowclone.bench [csv] [samples=N] [all]: COW clone creation and leaf "
             "teardown latency across sparse and dense windows");
