/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#include <ours/assert.hpp>
#include <ours/cpu.hpp>
#include <ours/cpu_hotplug_hook.hpp>
#include <ours/cpu_mask.hpp>
#include <ours/mm/cpu_local.hpp>
#include <ours/sync/rcu.hpp>
#include <ours/task/thread.hpp>
#include <ours/task/wait_queue.hpp>

#include <atomic>

#include <arch/interrupt.hpp>
#include <arch/spin_hint.hpp>

namespace ours::sync {
namespace detail {
    /// Per-CPU read-side state packed into one lock-free 64-bit word on its own
    /// cache line:
    ///   bits [63:16] - global epoch observed when the outermost read entered;
    ///   bits [15:0]  - current read-side nesting depth (0 when inactive).
    ///
    /// Written only by its own CPU (normal threads with preemption disabled and
    /// reentrant hard-IRQ handlers via atomic CAS / fetch_sub); read by writers
    /// driving a grace period.
    struct alignas(64) CpuRcu {
        static constexpr u32 DEPTH_BITS = 16;
        static constexpr u64 DEPTH_MASK = (u64{1} << DEPTH_BITS) - 1;

        std::atomic<u64> state{0};

        [[nodiscard]]
        static constexpr auto depth_of(u64 const raw) -> u64 {
            return raw & DEPTH_MASK;
        }

        [[nodiscard]]
        static constexpr auto epoch_of(u64 const raw) -> u64 {
            return raw >> DEPTH_BITS;
        }

        [[nodiscard]]
        static constexpr auto pack(u64 const epoch, u64 const depth) -> u64 {
            return (epoch << DEPTH_BITS) | (depth & DEPTH_MASK);
        }
    };
} // namespace detail

namespace {
    using detail::CpuRcu;
    using mm::CpuLocal;

    CPU_LOCAL
    constinit CpuRcu PER_CPU_RCU{};

    /// Short spin budget before falling back to sleeping backoff so sub-microsecond
    /// read sections complete without scheduler overhead.
    constexpr usize SPIN_ITERS = 64;
    constexpr Duration INITIAL_BACKOFF = Microseconds(50);
    constexpr Duration MAX_BACKOFF = Milliseconds(1);

    /// Coordinates global epoch advancement and coalesces concurrent
    /// rcu_synchronize() callers onto a single driver per grace period.
    class RcuCoordinator final {
      public:
        RcuCoordinator() = default;
        RcuCoordinator(RcuCoordinator const &) = delete;
        auto operator=(RcuCoordinator const &) -> RcuCoordinator & = delete;

        [[nodiscard]]
        auto epoch() const -> std::atomic<u64> const & {
            return m_epoch;
        }

        auto synchronize() -> void {
            struct SyncState {
                RcuCoordinator *self;
                u64 target = 0;
                u64 my_gp = 0;
                bool done = false;
                bool is_driver = false;
            };
            SyncState s{.self = this};

            auto const park_check = [&s]() -> ustl::Option<Status> {
                auto *const self = s.self;
                if (s.target == 0) {
                    // Any grace period already in flight started before this caller's
                    // retract(), so we must wait for the next grace period to start
                    // after we arrive. Callers arriving during GP k share target k+1.
                    s.target = self->m_started_gp + 1;
                }
                if (self->m_completed_gp >= s.target) {
                    s.done = true;
                    return Status::Ok;
                }
                if (!self->m_gp_running) {
                    self->m_gp_running = true;
                    self->m_started_gp += 1;
                    s.my_gp = self->m_started_gp;
                    s.is_driver = true;
                    return Status::Ok;
                }
                return ustl::none();
            };

            for (;;) {
                s.done = false;
                s.is_driver = false;
                auto const status = m_wq.park_thread(
                    task::Thread::Current::get(), time::Deadline::infinite(),
                    task::ThreadSignals::None, task::Interruptible::No, park_check);
                DEBUG_ASSERT(status == Status::Ok);

                if (s.done) {
                    return;
                }
                if (!s.is_driver) {
                    continue;
                }

                drive_grace_period();

                auto const finish = [this, gp = s.my_gp]() -> void {
                    m_completed_gp = gp;
                    m_gp_running = false;
                };
                m_wq.notify_all_with(Status::Ok, finish);

                if (s.my_gp >= s.target) {
                    return;
                }
            }
        }

      private:
        auto drive_grace_period() -> void {
            // Advance global epoch before scanning so new readers observe epoch > target
            // and never starve this grace period.
            auto const target_epoch = m_epoch.fetch_add(1, std::memory_order_seq_cst);

            // Full store-buffering fence between prior retracts and reading Cpu::online_mask() /
            // per-CPU states; pairs with the reader's seq_cst fence after depth 0 -> 1 and with
            // Cpu::set_state(Online, true)'s seq_cst CAS on joining CPUs.
            std::atomic_thread_fence(std::memory_order_seq_cst);

            auto pending = Cpu::online_mask();
            auto const clear_done = [&pending, target_epoch]() -> void {
                auto const to_check = pending;
                to_check.for_each([&pending, target_epoch](CpuNum const cpu) {
                    auto const raw =
                        CpuLocal::access(PER_CPU_RCU, cpu).state.load(std::memory_order_acquire);
                    if (CpuRcu::depth_of(raw) == 0 || CpuRcu::epoch_of(raw) > target_epoch) {
                        pending.set(cpu, false);
                    }
                });
            };

            clear_done();
            if (pending.none()) {
                return;
            }

            for (usize i = 0; i < SPIN_ITERS; ++i) {
                arch::spin_hint();
                clear_done();
                if (pending.none()) {
                    return;
                }
            }

            auto backoff = INITIAL_BACKOFF;
            while (pending.any()) {
                auto const _ = task::Thread::Current::sleep_for(backoff, task::Interruptible::No);
                clear_done();
                if (backoff < MAX_BACKOFF) {
                    backoff = backoff * 2;
                    if (backoff > MAX_BACKOFF) {
                        backoff = MAX_BACKOFF;
                    }
                }
            }
        }

        alignas(64) std::atomic<u64> m_epoch{1};
        task::WaitQueue m_wq;
        u64 m_started_gp{0};
        u64 m_completed_gp{0};
        bool m_gp_running{false};
    };

    [[clang::no_destroy]]
    RcuCoordinator COORDINATOR;

    auto rcu_cpu_offline() -> void {
        auto const raw = CpuLocal::access(PER_CPU_RCU).state.load(std::memory_order_relaxed);
        DEBUG_ASSERT(CpuRcu::depth_of(raw) == 0,
                     "CPU going offline with active RCU read section (depth={})",
                     CpuRcu::depth_of(raw));
    }

    CPU_HOTPLUG_HOOK(Rcu, CpuHotplugLevel::Ipi, rcu_cpu_offline, nullptr);
} // namespace

namespace detail {
    auto rcu_read_enter() -> CpuRcu * {
        auto &slot = CpuLocal::access(PER_CPU_RCU);
        auto cur = slot.state.load(std::memory_order_relaxed);
        for (;;) {
            auto const depth = CpuRcu::depth_of(cur);
            if (depth != 0) {
                DEBUG_ASSERT(depth < CpuRcu::DEPTH_MASK, "RCU read guard nesting overflow");
                if (slot.state.compare_exchange_weak(cur, cur + 1, std::memory_order_relaxed,
                                                     std::memory_order_relaxed)) {
                    return &slot;
                }
                continue;
            }

            auto const epoch = COORDINATOR.epoch().load(std::memory_order_acquire);
            auto const desired = CpuRcu::pack(epoch, 1);
            if (slot.state.compare_exchange_weak(cur, desired, std::memory_order_acq_rel,
                                                 std::memory_order_relaxed)) {
                // Full fence orders the depth 0 -> 1 store before any RCU pointer load inside
                // this read section, pairing with drive_grace_period()'s seq_cst fence.
                std::atomic_thread_fence(std::memory_order_seq_cst);
                return &slot;
            }
        }
    }

    auto rcu_read_exit(CpuRcu *const slot) -> void {
        DEBUG_ASSERT(slot == &CpuLocal::access(PER_CPU_RCU),
                     "RcuReadGuard migrated across CPUs before exit");
        auto const prev = slot->state.fetch_sub(1, std::memory_order_release);
        DEBUG_ASSERT(CpuRcu::depth_of(prev) > 0, "RcuReadGuard depth underflow");
    }
} // namespace detail

auto rcu_synchronize() -> void {
    // Checked in release builds too: calling synchronize from inside a read section or atomic
    // context would deadlock or return while a local reader still holds a pointer.
    ASSERT(!arch::irqs_disabled());
    ASSERT(task::Thread::Current::preemption_state().is_preemption_enabled());
    DEBUG_ASSERT(!task::Thread::Current::get()->is_idle_thread());
    DEBUG_ASSERT(
        CpuRcu::depth_of(CpuLocal::access(PER_CPU_RCU).state.load(std::memory_order_relaxed)) == 0,
        "rcu_synchronize() called inside an RcuReadGuard");

    COORDINATOR.synchronize();
}
} // namespace ours::sync
