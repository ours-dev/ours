/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
//
// `handlelookup.bench`: what finding an object by a handle value costs, alone and with four CPUs at
// it at once (.agents/tasks/capability-merge/DESIGN.md, step 0).
//
//   table    HandleTable::get_dispatcher: the table's mutex, the checks, a reference taken
//   pinned   the same answer from a slot with a state word and no table lock (pinned_slot.hpp)
//   rcu      the table's checks on the live Handle inside an IrqRcuReadGuard: no lock, no
//            reference, nothing written that another CPU reads. A prototype of the reader only
//   bare     the same checks with no guard: what each lookup costs where one guard already
//            covers many, as a run of sends would
//   cap      CapTable::resolve and the quota check, what a ring does today; takes no reference
//   private  no lookup, only atomics on a line of the thread's own: how far four threads slow each
//            other down when they share nothing, which is all of it if the CPUs take turns
//
// Each scheme runs with one thread (`1t`), with four threads on a handle each (`4t-own`) and with
// four on one handle (`4t-same`). A sample is one round: the threads meet, each does `LOOKUPS`
// lookups, and the round's time, from the first to start to the last to finish, over `LOOKUPS` is
// the time one thread's lookup took.
//
// `grace` is the other side of `rcu`: what one irq_rcu_synchronize() costs, which is what
// releasing a closed handle would wait for.
//
//   handlelookup.bench [all] [csv] [samples=N]
//
// The numbers rest on caches passing between processors, so an emulator's are not hardware ones.
// Needs four CPUs.
#include <ours/cpu.hpp>
#include <ours/cpu_mask.hpp>
#include <ours/mm/alloc_flags.hpp>
#include <ours/object/handle_table.hpp>
#include <ours/object/vmo_dispatcher.hpp>
#include <ours/task/auto_preempt_disabler.hpp>
#include <ours/task/irq_rcu.hpp>
#include <ours/task/thread.hpp>
#include <ours/time/clock.hpp>

#include <atomic>

#include "pinned_slot.hpp"
#include <arch/spin_hint.hpp>
#include <bench/run.hpp>
#include <ecs_cap/capability.hpp>
#include <gktl/command.hpp>
#include <gktl/options.hpp>
#include <gktl/report.hpp>
#include <heap/new.hpp>
#include <logz4/log.hpp>

namespace ours {
namespace {
    using object::Dispatcher;
    using object::Handle;
    using object::HandleTable;
    using object::VmoDispatcher;
    using task::Thread;
    using time::SteadyClock;

    constexpr usize THREADS = 4;
    constexpr usize LOOKUPS = 2000;
    constexpr usize WARM_UP = 3;
    constexpr usize DEFAULT_SAMPLES = 30;
    constexpr usize MAX_SAMPLES = 1000;
    constexpr u64 PINNED_TABLE = 1;
    constexpr u64 SLOW_ROUND_NS = 20'000'000;
    constexpr usize GRACES = 100;

    constexpr auto POLL_INTERVAL = Milliseconds(10);
    constexpr auto GIVE_UP_AFTER = Seconds(300);

    enum class Scheme : u8 { Table, Pinned, Rcu, Bare, Cap, Private };

    struct alignas(64) Line {
        std::atomic<u64> value{0};
    };

    /// What the lookups look in. Built once and kept for every case.
    struct Fixture {
        ustl::Arc<HandleTable> table;
        Uandle values[THREADS];
        /// The arena slot each value decodes to, so that `rcu` starts where the decoding ends.
        u32 base_values[THREADS];
        KoId table_koid;
        bench::object::PinnedSlot<ustl::Arc<Dispatcher>> slots[THREADS];
        ecs_cap::QuotaLedger<16> quotas;
        ecs_cap::CapTable<64> caps;
        ecs_cap::CapSlotId cap_slots[THREADS];
        Line lines[THREADS];
    };

    struct Round {
        std::atomic<usize> arrived{0};
        std::atomic<usize> finished{0};
        std::atomic<usize> failures{0};
        Fixture *fixture;
        usize threads;
        usize rounds;
        bool same_handle;
        /// `threads * rounds` of each, written by the thread the row belongs to.
        u64 *begin_ns;
        u64 *end_ns;
    };

    struct Worker {
        Round *round;
        usize index;
    };

    /// What HandleTable::lookup_locked checks, with no lock and no reference taken. Sound only
    /// where the slot's reuse and the object's release wait for the reader, which nothing does
    /// yet; here nothing is ever closed.
    [[nodiscard]]
    auto read_unlocked(Fixture const &fixture, usize const which) -> bool {
        auto *const handle = Handle::from_base_value(fixture.base_values[which]);
        if (handle == nullptr || handle->table_koid() != fixture.table_koid ||
            handle->is_revoked() || !handle->has_rights(Rights::Read)) {
            return false;
        }
        return handle->dispatcher()->is<VmoDispatcher>();
    }

    template <Scheme S>
    [[nodiscard]]
    auto look_up(Fixture &fixture, usize const which, usize const self) -> bool {
        if constexpr (S == Scheme::Table) {
            auto found = ustl::Arc<VmoDispatcher>();
            return fixture.table->get_dispatcher<VmoDispatcher>(fixture.values[which], Rights::Read,
                                                                &found) == Status::Ok;
        } else if constexpr (S == Scheme::Pinned) {
            auto found = ustl::Arc<VmoDispatcher>();
            // A closer must never wait for a reader that is not running.
            task::AutoPreemptDisabler const pinned_while_running;
            auto &slot = fixture.slots[which];
            if (!slot.pin(1)) {
                return false;
            }
            if (slot.table == PINNED_TABLE &&
                (slot.rights & static_cast<u32>(Rights::Read)) != 0u) {
                found = Dispatcher::downcast<VmoDispatcher>(slot.object);
            }
            slot.unpin();
            return static_cast<bool>(found);
        } else if constexpr (S == Scheme::Rcu) {
            task::IrqRcuReadGuard const guard;
            return read_unlocked(fixture, which);
        } else if constexpr (S == Scheme::Bare) {
            return read_unlocked(fixture, which);
        } else if constexpr (S == Scheme::Cap) {
            auto const cap = fixture.caps.resolve(fixture.cap_slots[which], ecs_cap::Rights::Send);
            return cap.has_value() && fixture.quotas.is_active(cap->quota);
        } else {
            auto &line = fixture.lines[self].value;
            line.fetch_add(1, std::memory_order_acq_rel);
            line.fetch_add(1, std::memory_order_acq_rel);
            return true;
        }
    }

    /// Aligned so that the loop does not straddle a page of the emulator's translation.
    template <Scheme S>
    [[gnu::noinline, gnu::aligned(256)]]
    auto do_lookups(Fixture &fixture, usize const which, usize const self) -> usize {
        usize failed = 0;
        for (usize i = 0; i < LOOKUPS; ++i) {
            if (!look_up<S>(fixture, which, self)) {
                ++failed;
            }
        }
        return failed;
    }

    template <Scheme S>
    auto worker_routine(void *const arg) -> i32 {
        auto &worker = *static_cast<Worker *>(arg);
        auto &round = *worker.round;
        auto const which = round.same_handle ? 0 : worker.index;
        for (usize r = 0; r < round.rounds; ++r) {
            round.arrived.fetch_add(1, std::memory_order_acq_rel);
            while (round.arrived.load(std::memory_order_acquire) < round.threads * (r + 1)) {
                arch::spin_hint();
            }
            auto const at = r * round.threads + worker.index;
            round.begin_ns[at] = static_cast<u64>(SteadyClock::now().time_since_epoch().count());
            auto const failed = do_lookups<S>(*round.fixture, which, worker.index);
            round.end_ns[at] = static_cast<u64>(SteadyClock::now().time_since_epoch().count());
            round.failures.fetch_add(failed, std::memory_order_relaxed);
        }
        round.finished.fetch_add(1, std::memory_order_release);
        return 0;
    }

    [[nodiscard]]
    auto build_fixture(Fixture &fixture) -> bool {
        fixture.table = ustl::Arc<HandleTable>::adopt(new (mm::ALLOC_KERNEL) HandleTable());
        auto const root = fixture.quotas.create_root(16);
        if (!fixture.table || !root.has_value()) {
            return false;
        }
        for (usize i = 0; i < THREADS; ++i) {
            object::KernelHandle<VmoDispatcher> vmo;
            Rights rights = Rights::None;
            if (VmoDispatcher::create_resident(PAGE_SIZE, vmo, rights) != Status::Ok) {
                return false;
            }
            ustl::Arc<Dispatcher> dispatcher = vmo.dispatcher();
            auto handle = Handle::make(ustl::move(vmo), rights, Handle::Charge::Nobody);
            if (!handle) {
                return false;
            }
            fixture.base_values[i] = handle->base_value();
            fixture.values[i] = fixture.table->add(ustl::move(handle));
            fixture.table_koid = Handle::from_base_value(fixture.base_values[i])->table_koid();
            fixture.slots[i].install(dispatcher, PINNED_TABLE, static_cast<u32>(rights), 1);
            auto const cap = fixture.caps.insert(
                ecs_cap::Capability::make(ecs_cap::PrimitiveKind::EventRing, ecs_cap::Rights::Send,
                                          static_cast<u32>(i), 1, *root));
            if (!cap.has_value()) {
                return false;
            }
            fixture.cap_slots[i] = *cap;
        }
        return true;
    }

    template <Scheme S>
    [[nodiscard]]
    auto run_case(Fixture &fixture, char const *const name, usize const threads,
                  bool const same_handle, usize const samples, bool const csv) -> bool {
        auto const rounds = WARM_UP + samples;
        auto *const round = new (mm::ALLOC_KERNEL) Round{};
        auto *const workers = new (mm::ALLOC_KERNEL) Worker[THREADS]{};
        auto *const begin_ns = new (mm::ALLOC_KERNEL) u64[threads * rounds]{};
        auto *const end_ns = new (mm::ALLOC_KERNEL) u64[threads * rounds]{};
        if (round == nullptr || workers == nullptr || begin_ns == nullptr || end_ns == nullptr) {
            log::error("handlelookup.bench: {}: no memory", name);
            return false;
        }
        round->fixture = &fixture;
        round->threads = threads;
        round->rounds = rounds;
        round->same_handle = same_handle;
        round->begin_ns = begin_ns;
        round->end_ns = end_ns;

        for (usize i = 0; i < threads; ++i) {
            workers[i] = Worker{.round = round, .index = i};
            auto *const thread = Thread::spawn("handlelookup-bench", worker_routine<S>, &workers[i],
                                               task::DEFAULT_PRIORITY);
            if (thread == nullptr) {
                log::error("handlelookup.bench: {}: could not start the threads", name);
                return false;
            }
            thread->set_cpu_affinity_hard(CpuMask::of(static_cast<CpuNum>(i)));
            auto _ = thread->detach();
            auto _ = thread->resume();
        }

        auto const started = SteadyClock::now();
        while (round->finished.load(std::memory_order_acquire) < threads) {
            if (SteadyClock::now() - started > GIVE_UP_AFTER) {
                log::error("handlelookup.bench: {}: did not finish; leaking the state", name);
                return false;
            }
            auto _ = Thread::Current::sleep_for(POLL_INTERVAL, task::Interruptible::No);
        }

        for (usize r = WARM_UP; r < rounds; ++r) {
            auto first = begin_ns[r * threads];
            auto last = end_ns[r * threads];
            for (usize i = 1; i < threads; ++i) {
                auto const at = r * threads + i;
                if (begin_ns[at] < first) {
                    first = begin_ns[at];
                }
                if (end_ns[at] > last) {
                    last = end_ns[at];
                }
            }
            // A round this long is not the lookups' own time: say which thread was away.
            if (last - first > SLOW_ROUND_NS) {
                for (usize i = 0; i < threads; ++i) {
                    auto const at = r * threads + i;
                    log::info(
                        "handlelookup.bench: slow: {} round {} thread {}: from {} us to {} us",
                        name, r, i, (begin_ns[at] - first) / 1000, (end_ns[at] - first) / 1000);
                }
            }
            auto const milli_ns = (last - first) * 1000 / LOOKUPS;
            if (csv) {
                log::info("handlelookup.bench: csv: {},ns/lookup,ns,{}.{:03}", name,
                          milli_ns / 1000, milli_ns % 1000);
            }
        }
        auto const failures = round->failures.load(std::memory_order_relaxed);
        if (failures != 0) {
            log::error("handlelookup.bench: {}: {} lookups failed", name, failures);
        }

        delete[] begin_ns;
        delete[] end_ns;
        delete[] workers;
        delete round;
        return failures == 0;
    }

    template <Scheme S>
    [[nodiscard]]
    auto run_scheme(Fixture &fixture, char const *const one, char const *const own,
                    char const *const same, usize const samples, bool const csv) -> bool {
        return run_case<S>(fixture, one, 1, false, samples, csv) &&
               run_case<S>(fixture, own, THREADS, false, samples, csv) &&
               run_case<S>(fixture, same, THREADS, true, samples, csv);
    }

    /// One sample is GRACES grace periods in a row, from this thread.
    auto run_grace(usize const samples, bool const csv) -> void {
        for (usize r = 0; r < WARM_UP + samples; ++r) {
            auto const begin = SteadyClock::now();
            for (usize i = 0; i < GRACES; ++i) {
                task::irq_rcu_synchronize();
            }
            auto const spent = static_cast<u64>((SteadyClock::now() - begin).count()) / u64{GRACES};
            if (csv && r >= WARM_UP) {
                log::info("handlelookup.bench: csv: grace,ns/grace,ns,{}", spent);
            }
        }
    }

    auto handle_lookup_bench(gktl::Invocation const &invocation) -> int {
        auto options = gktl::Options{"handlelookup.bench"};
        options.add<bool>("all").help("run the hardware-only metrics on an emulator too");
        options.add<bool>("csv").help("print the samples as CSV rows");
        options.add<usize>("samples")
            .defaults_to(usize{DEFAULT_SAMPLES})
            .help("how many rounds are kept per case");
        auto const parsed = options.parse(invocation);
        if (parsed.is_err()) {
            gktl::reject(options, parsed.unwrap_err());
            return 1;
        }
        auto const values = parsed.unwrap();
        auto const samples = values.get<usize>("samples");
        if (samples == 0 || samples > MAX_SAMPLES) {
            log::error("handlelookup.bench: samples takes a number from 1 to {}", MAX_SAMPLES);
            gktl::print_usage(options);
            return 1;
        }
        auto const run = bench::Run("handlelookup.bench", values.get<bool>("all"));
        if (!run.measures("ns/lookup", bench::Needs::Hardware)) {
            return run.finish();
        }
        if (Cpu::online_mask().count() < THREADS) {
            log::error("handlelookup.bench: needs {} CPUs", THREADS);
            return 1;
        }

        auto *const fixture = new (mm::ALLOC_KERNEL) Fixture{};
        if (fixture == nullptr || !build_fixture(*fixture)) {
            log::error("handlelookup.bench: could not build the handles");
            return 1;
        }
        auto const csv = values.get<bool>("csv");
        auto const ok = run_scheme<Scheme::Private>(*fixture, "private-1t", "private-4t-own",
                                                    "private-4t-same", samples, csv) &&
                        run_scheme<Scheme::Cap>(*fixture, "cap-1t", "cap-4t-own", "cap-4t-same",
                                                samples, csv) &&
                        run_scheme<Scheme::Table>(*fixture, "table-1t", "table-4t-own",
                                                  "table-4t-same", samples, csv) &&
                        run_scheme<Scheme::Pinned>(*fixture, "pinned-1t", "pinned-4t-own",
                                                   "pinned-4t-same", samples, csv) &&
                        run_scheme<Scheme::Rcu>(*fixture, "rcu-1t", "rcu-4t-own", "rcu-4t-same",
                                                samples, csv) &&
                        run_scheme<Scheme::Bare>(*fixture, "bare-1t", "bare-4t-own", "bare-4t-same",
                                                 samples, csv);
        if (!ok) {
            return 1;
        }
        run_grace(samples, csv);
        auto _ = fixture->table->clean();
        delete fixture;
        return run.finish();
    }
} // namespace
} // namespace ours

GKTL_COMMAND(
    HandleLookupBench, "handlelookup.bench", ours::handle_lookup_bench,
    "handlelookup.bench [all] [csv] [samples=N]: what finding an object by a handle costs, "
    "with one and four CPUs");
