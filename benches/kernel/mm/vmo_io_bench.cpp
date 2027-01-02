/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
//
// `vmoio.bench`: microbenchmark for VMO bulk read/write, sparse-hole reads, and
// bulk commit/teardown paths.
//
// Cases:
//   read-sparse-256         read 1 MiB (256 pages) from an untouched anonymous VMO.
//   fault-read-sparse-256   256 demand-read faults across an untouched 1 MiB anonymous VMO.
//   read-resident-256       read 1 MiB from a pre-committed anonymous VMO (1 CPU).
//   write-resident-256      write 1 MiB into a pre-committed anonymous VMO (1 CPU).
//   read-reclaimable-256    read 1 MiB from a supplied PageSource-backed VMO (1 CPU).
//   smp-read-resident-256   all online CPUs concurrently reading 1 MiB resident VMOs.
//   commit-1024             commit_range() of 1024 pages (4 MiB) on a fresh VMO.
//   destroy-1024            teardown (~VmCowPages) of a 1024-page committed VMO.
#include <ours/arch/aspace_layout.hpp>
#include <ours/cpu.hpp>
#include <ours/mm/alloc_flags.hpp>
#include <ours/mm/page_request.hpp>
#include <ours/mm/pmm.hpp>
#include <ours/mm/vm_area.hpp>
#include <ours/mm/vm_aspace.hpp>
#include <ours/mm/vm_fault.hpp>
#include <ours/mm/vm_mapping.hpp>
#include <ours/mm/vm_object_paged.hpp>
#include <ours/mm/vm_page_splice_list.hpp>
#include <ours/task/thread.hpp>
#include <ours/time/clock.hpp>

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

namespace ours {
namespace {
    constexpr usize DEFAULT_SAMPLES = 20;
    constexpr usize WARMUP_ROUNDS = 3;
    constexpr usize IO_PAGES = 256;
    constexpr usize IO_BYTES = IO_PAGES * PAGE_SIZE;
    constexpr usize BULK_PAGES = 1024;
    constexpr usize BULK_BYTES = BULK_PAGES * PAGE_SIZE;
    constexpr usize SMP_READ_REPEATS = 4;
    constexpr usize MAX_WORKERS = 16;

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
            std::memset(m_bytes, 0xA5, size);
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

    auto emit_sample(bool const csv, char const *const case_name, char const *const metric,
                     char const *const unit, u64 const value) -> void {
        if (csv) {
            log::info("vmoio.bench: csv,{},{},{},{}", case_name, metric, unit, value);
        }
    }

    auto make_reclaimable_vmo(usize const num_pages, ustl::Arc<mm::VmObjectPaged> *const out_vmo)
        -> Status {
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

        mm::VmPageSpliceList pages(num_pages);
        for (usize i = 0; i < num_pages; ++i) {
            auto frame = mm::alloc_frames(mm::ALLOC_KERNEL | mm::Gaf::Zero, 0);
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

        if (auto const status = vmo->supply_pages(0, num_pages * PAGE_SIZE, &pages,
                                                  mm::VmObjectPaged::SupplyOptions::Default);
            status != Status::Ok) {
            return status;
        }
        *out_vmo = std::move(vmo);
        return Status::Ok;
    }

    auto bench_read_sparse(ScratchBuffer &buf, usize const samples, bool const csv) -> Status {
        u64 total_ns = 0;
        for (usize round = 0; round < WARMUP_ROUNDS + samples; ++round) {
            ustl::Arc<mm::VmObjectPaged> vmo;
            if (auto const status =
                    mm::VmObjectPaged::create(mm::ALLOC_USER, IO_BYTES, mm::VmoFlags::Lazy, &vmo);
                status != Status::Ok) {
                return status;
            }

            auto const start = time::SteadyClock::now();
            auto const status = vmo->read(buf.data(), 0, buf.size());
            auto const elapsed_ns = static_cast<u64>(
                duration_cast<Nanoseconds>(time::SteadyClock::now() - start).count());
            if (status != Status::Ok) {
                return status;
            }
            if (round >= WARMUP_ROUNDS) {
                total_ns += elapsed_ns;
                emit_sample(csv, "read-sparse-256", "ns/256pages", "ns", elapsed_ns);
                emit_sample(csv, "read-sparse-256-pages", "pages", "count",
                            static_cast<u64>(vmo->committed_pages(0, IO_BYTES)));
            }
        }
        if (!csv) {
            log::info("vmoio.bench: read-sparse-256 ({} rounds): avg {} ns/256pages", samples,
                      total_ns / samples);
        }
        return Status::Ok;
    }

    auto bench_fault_read_sparse(usize const samples, bool const csv) -> Status {
        ustl::Arc<mm::VmAspace> aspace;
        if (auto const status = mm::VmAspace::create(USER_ASPACE_BASE, USER_ASPACE_RESTRICTED_SIZE,
                                                     mm::VmasKind::User, mm::VmasFlags::None,
                                                     "vmoio.readfault", &aspace);
            status != Status::Ok) {
            return status;
        }

        auto const rw = mm::MmuFlags::Readable | mm::MmuFlags::Writable | mm::MmuFlags::User;
        auto const read_cause = mm::VmFault::Cause::Absent | mm::VmFault::Cause::User;
        u64 total_ns = 0;
        auto status = Status::Ok;

        for (usize round = 0; round < WARMUP_ROUNDS + samples; ++round) {
            ustl::Arc<mm::VmObjectPaged> vmo;
            status = mm::VmObjectPaged::create(mm::ALLOC_USER, IO_BYTES, mm::VmoFlags::Lazy, &vmo);
            if (status != Status::Ok) {
                break;
            }
            auto mapped = aspace->root_vma()->map_vmo(VirtAddr::Anywhere, IO_BYTES, 0, rw,
                                                      mm::VmaFlags::PermMask, vmo,
                                                      mm::MapOptions::Lazy, "sparse-read-fault");
            if (mapped.is_err()) {
                status = mapped.unwrap_err();
                break;
            }
            auto const base = mapped.unwrap()->base();
            mapped = ustl::err(Status::Ok);

            auto const start = time::SteadyClock::now();
            for (usize p = 0; p < IO_PAGES; ++p) {
                status = aspace->soft_fault(base + p * PAGE_SIZE, read_cause);
                if (status != Status::Ok) {
                    break;
                }
            }
            auto const elapsed_ns = static_cast<u64>(
                duration_cast<Nanoseconds>(time::SteadyClock::now() - start).count());
            auto const committed = static_cast<u64>(vmo->committed_pages(0, IO_BYTES));
            auto _ = aspace->root_vma()->unmap(base, IO_BYTES);
            if (status != Status::Ok) {
                break;
            }
            if (round >= WARMUP_ROUNDS) {
                total_ns += elapsed_ns;
                emit_sample(csv, "fault-read-sparse-256", "ns/256pages", "ns", elapsed_ns);
                emit_sample(csv, "fault-read-sparse-256-pages", "pages", "count", committed);
            }
        }

        auto const closed = aspace->destroy();
        if (status == Status::Ok) {
            status = closed;
            if (!csv) {
                log::info("vmoio.bench: fault-read-sparse-256 ({} rounds): avg {} ns/256pages",
                          samples, total_ns / samples);
            }
        }
        return status;
    }

    auto bench_resident_io(ScratchBuffer &buf, usize const samples, bool const csv) -> Status {
        ustl::Arc<mm::VmObjectPaged> vmo;
        if (auto const status =
                mm::VmObjectPaged::create(mm::ALLOC_USER, IO_BYTES, mm::VmoFlags::Lazy, &vmo);
            status != Status::Ok) {
            return status;
        }
        if (auto const status = vmo->commit_range(0, IO_BYTES); status != Status::Ok) {
            return status;
        }

        u64 read_total_ns = 0;
        u64 write_total_ns = 0;
        for (usize round = 0; round < WARMUP_ROUNDS + samples; ++round) {
            auto const read_start = time::SteadyClock::now();
            if (auto const status = vmo->read(buf.data(), 0, buf.size()); status != Status::Ok) {
                return status;
            }
            auto const read_ns = static_cast<u64>(
                duration_cast<Nanoseconds>(time::SteadyClock::now() - read_start).count());

            auto const write_start = time::SteadyClock::now();
            if (auto const status = vmo->write(buf.data(), 0, buf.size()); status != Status::Ok) {
                return status;
            }
            auto const write_ns = static_cast<u64>(
                duration_cast<Nanoseconds>(time::SteadyClock::now() - write_start).count());

            if (round >= WARMUP_ROUNDS) {
                read_total_ns += read_ns;
                write_total_ns += write_ns;
                emit_sample(csv, "read-resident-256", "ns/256pages", "ns", read_ns);
                emit_sample(csv, "write-resident-256", "ns/256pages", "ns", write_ns);
            }
        }
        if (!csv) {
            log::info("vmoio.bench: read-resident-256  ({} rounds): avg {} ns/256pages", samples,
                      read_total_ns / samples);
            log::info("vmoio.bench: write-resident-256 ({} rounds): avg {} ns/256pages", samples,
                      write_total_ns / samples);
        }
        return Status::Ok;
    }

    auto bench_reclaimable_read(ScratchBuffer &buf, usize const samples, bool const csv) -> Status {
        ustl::Arc<mm::VmObjectPaged> vmo;
        if (auto const status = make_reclaimable_vmo(IO_PAGES, &vmo); status != Status::Ok) {
            return status;
        }

        u64 total_ns = 0;
        for (usize round = 0; round < WARMUP_ROUNDS + samples; ++round) {
            auto const start = time::SteadyClock::now();
            if (auto const status = vmo->read(buf.data(), 0, buf.size()); status != Status::Ok) {
                return status;
            }
            auto const elapsed_ns = static_cast<u64>(
                duration_cast<Nanoseconds>(time::SteadyClock::now() - start).count());
            if (round >= WARMUP_ROUNDS) {
                total_ns += elapsed_ns;
                emit_sample(csv, "read-reclaimable-256", "ns/256pages", "ns", elapsed_ns);
            }
        }
        if (!csv) {
            log::info("vmoio.bench: read-reclaimable-256 ({} rounds): avg {} ns/256pages", samples,
                      total_ns / samples);
        }
        return Status::Ok;
    }

    struct SmpReadWorkerArg final {
        mm::VmObjectPaged *vmo = nullptr;
        u8 *buffer = nullptr;
        usize bytes = 0;
        std::atomic<usize> *ready = nullptr;
        std::atomic<bool> *go = nullptr;
        std::atomic<bool> *failed = nullptr;
    };

    auto smp_read_worker(void *const raw) -> i32 {
        auto *const arg = static_cast<SmpReadWorkerArg *>(raw);
        arg->ready->fetch_add(1, std::memory_order_release);
        while (!arg->go->load(std::memory_order_acquire)) {
            arch::spin_hint();
        }
        for (usize rep = 0; rep < SMP_READ_REPEATS; ++rep) {
            if (arg->vmo->read(arg->buffer, 0, arg->bytes) != Status::Ok) {
                arg->failed->store(true, std::memory_order_relaxed);
                return 1;
            }
        }
        return 0;
    }

    auto bench_smp_resident_read(usize const samples, bool const csv) -> Status {
        usize const num_cpus = std::min(Cpu::num_online_cpus(), MAX_WORKERS);
        if (num_cpus < 2) {
            log::info("vmoio.bench: skip  smp-read-resident-256: needs >= 2 online CPUs");
            return Status::Ok;
        }

        std::array<ustl::Arc<mm::VmObjectPaged>, MAX_WORKERS> vmos{};
        std::array<ScratchBuffer, MAX_WORKERS> buffers{};
        for (usize i = 0; i < num_cpus; ++i) {
            if (!buffers[i].allocate(IO_BYTES)) {
                return Status::OutOfMem;
            }
            if (auto const status = mm::VmObjectPaged::create(mm::ALLOC_USER, IO_BYTES,
                                                              mm::VmoFlags::Lazy, &vmos[i]);
                status != Status::Ok) {
                return status;
            }
            if (auto const status = vmos[i]->commit_range(0, IO_BYTES); status != Status::Ok) {
                return status;
            }
        }

        u64 total_ns = 0;
        for (usize round = 0; round < WARMUP_ROUNDS + samples; ++round) {
            std::atomic<usize> ready{0};
            std::atomic<bool> go{false};
            std::atomic<bool> failed{false};
            std::array<SmpReadWorkerArg, MAX_WORKERS> args{};
            std::array<task::Thread *, MAX_WORKERS> workers{};

            usize spawned = 0;
            auto status = Status::Ok;
            for (; spawned < num_cpus; ++spawned) {
                args[spawned] = SmpReadWorkerArg{
                    .vmo = vmos[spawned].as_ptr_mut(),
                    .buffer = buffers[spawned].data(),
                    .bytes = IO_BYTES,
                    .ready = &ready,
                    .go = &go,
                    .failed = &failed,
                };
                auto *const worker = task::Thread::spawn("vmo-read", &smp_read_worker,
                                                         &args[spawned], task::DEFAULT_PRIORITY);
                if (worker == nullptr) {
                    status = Status::OutOfMem;
                    break;
                }
                workers[spawned] = worker;
                // Newly spawned thread transitions cleanly to runnable here.
                auto _ = worker->resume();
            }

            if (status != Status::Ok) {
                go.store(true, std::memory_order_release);
                for (usize i = 0; i < spawned; ++i) {
                    i32 rc = 0;
                    auto _ = workers[i]->join(&rc, time::Deadline::infinite());
                }
                return status;
            }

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
                return Status::InternalError;
            }
            if (round >= WARMUP_ROUNDS) {
                auto const per_read = elapsed_ns / (num_cpus * SMP_READ_REPEATS);
                total_ns += per_read;
                emit_sample(csv, "smp-read-resident-256", "ns/256pages", "ns", per_read);
            }
        }

        if (!csv) {
            log::info("vmoio.bench: smp-read-resident-256 ({} CPUs, {} rounds): avg {} ns/256pages",
                      num_cpus, samples, total_ns / samples);
        }
        return Status::Ok;
    }

    auto bench_commit_destroy(usize const samples, bool const csv) -> Status {
        u64 commit_total_ns = 0;
        u64 destroy_total_ns = 0;

        for (usize round = 0; round < WARMUP_ROUNDS + samples; ++round) {
            ustl::Arc<mm::VmObjectPaged> vmo;
            if (auto const status =
                    mm::VmObjectPaged::create(mm::ALLOC_USER, BULK_BYTES, mm::VmoFlags::Lazy, &vmo);
                status != Status::Ok) {
                return status;
            }

            auto const commit_start = time::SteadyClock::now();
            auto const status = vmo->commit_range(0, BULK_BYTES);
            auto const commit_ns = static_cast<u64>(
                duration_cast<Nanoseconds>(time::SteadyClock::now() - commit_start).count());
            if (status != Status::Ok) {
                return status;
            }

            auto const destroy_start = time::SteadyClock::now();
            vmo = {};
            auto const destroy_ns = static_cast<u64>(
                duration_cast<Nanoseconds>(time::SteadyClock::now() - destroy_start).count());

            if (round >= WARMUP_ROUNDS) {
                commit_total_ns += commit_ns;
                destroy_total_ns += destroy_ns;
                emit_sample(csv, "commit-1024", "ns/1024pages", "ns", commit_ns);
                emit_sample(csv, "destroy-1024", "ns/1024pages", "ns", destroy_ns);
            }
        }
        if (!csv) {
            log::info("vmoio.bench: commit-1024  ({} rounds): avg {} ns/1024pages", samples,
                      commit_total_ns / samples);
            log::info("vmoio.bench: destroy-1024 ({} rounds): avg {} ns/1024pages", samples,
                      destroy_total_ns / samples);
        }
        return Status::Ok;
    }

    auto vmo_io_bench_command(gktl::Invocation const &invocation) -> int {
        auto options = gktl::Options{"vmoio.bench"};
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
            log::error("vmoio.bench: samples must be > 0");
            return 1;
        }

        ScratchBuffer scratch;
        if (!scratch.allocate(IO_BYTES)) {
            log::error("vmoio.bench: failed to allocate {} bytes of scratch memory", IO_BYTES);
            return 1;
        }

        bench::Run const run("vmoio.bench", args.get<bool>("all"));
        if (csv) {
            log::info("vmoio.bench: csv,case,metric,unit,value");
        }

        if (run.measures("read-sparse-256", bench::Needs::AnyMachine)) {
            if (auto const status = bench_read_sparse(scratch, samples, csv);
                status != Status::Ok) {
                log::error("vmoio.bench: read-sparse-256 failed: {}", to_string(status));
                return 1;
            }
        }
        if (run.measures("fault-read-sparse-256", bench::Needs::AnyMachine)) {
            if (auto const status = bench_fault_read_sparse(samples, csv); status != Status::Ok) {
                log::error("vmoio.bench: fault-read-sparse-256 failed: {}", to_string(status));
                return 1;
            }
        }
        if (run.measures("resident-io-256", bench::Needs::AnyMachine)) {
            if (auto const status = bench_resident_io(scratch, samples, csv);
                status != Status::Ok) {
                log::error("vmoio.bench: resident-io-256 failed: {}", to_string(status));
                return 1;
            }
        }
        if (run.measures("read-reclaimable-256", bench::Needs::AnyMachine)) {
            if (auto const status = bench_reclaimable_read(scratch, samples, csv);
                status != Status::Ok) {
                log::error("vmoio.bench: read-reclaimable-256 failed: {}", to_string(status));
                return 1;
            }
        }
        if (run.measures("smp-read-resident-256", bench::Needs::AnyMachine)) {
            if (auto const status = bench_smp_resident_read(samples, csv); status != Status::Ok) {
                log::error("vmoio.bench: smp-read-resident-256 failed: {}", to_string(status));
                return 1;
            }
        }
        if (run.measures("commit-destroy-1024", bench::Needs::AnyMachine)) {
            if (auto const status = bench_commit_destroy(samples, csv); status != Status::Ok) {
                log::error("vmoio.bench: commit-destroy-1024 failed: {}", to_string(status));
                return 1;
            }
        }
        return run.finish();
    }
} // namespace
} // namespace ours

GKTL_COMMAND(VmoIoBench, "vmoio.bench", ours::vmo_io_bench_command,
             "vmoio.bench [csv] [samples=N] [all]: VMO bulk read/write, sparse read, and "
             "commit/destroy benchmark");
