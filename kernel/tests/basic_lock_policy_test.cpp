/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
//
// BasicLockPolicy: what a Guard makes of the CPU for each option, seen from
// inside the lock.
//
// A lock that writes down whether interrupts and preemption are on when it is
// acquired and when it is released is held once with each option. The state
// has to be changed before the one and put back only after the other, and the
// CPU be as it was once the Guard is gone.
//
// Not covered here: that preemption comes back on before interrupts do, which
// shows only to a reschedule that waited for it.
#include <ours/lockdep.hpp>
#include <ours/sync/basic_lock_policy.hpp>
#include <ours/task/thread.hpp>

#include <type_traits>

#include <arch/auto_interrupt_disabler.hpp>
#include <arch/interrupt.hpp>
#include <ktest/ktest.hpp>

namespace ours {
/// Named, for the declarations a Guard only ever looks up.
namespace basic_lock_policy_test {
    struct CpuSeen {
        bool irqs_off = arch::irqs_disabled();
        bool preemption_off = !task::Thread::Current::preemption_state().is_preemption_enabled();

        auto operator==(CpuSeen const &) const -> bool = default;
    };

    class TA_CAPABILITY("ProbeLock") ProbeLock {
      public:
        TA_ACQUIRE()
        TA_NO_THREAD_SAFETY_ANALYSIS auto acquire() -> void {
            at_acquire = CpuSeen{};
        }

        TA_RELEASE()
        TA_NO_THREAD_SAFETY_ANALYSIS auto release() -> void {
            at_release = CpuSeen{};
        }

        CpuSeen at_acquire;
        CpuSeen at_release;
    };

    LOCK_DEP_TRAITS(ProbeLock, lockdep::ValidationOptions::None)

    template <typename Tag>
    auto lockdep_policy(ProbeLock *, Tag *) -> sync::BasicLockPolicy<ProbeLock, Tag{}>;

} // namespace basic_lock_policy_test

namespace {
    using basic_lock_policy_test::CpuSeen;
    using basic_lock_policy_test::ProbeLock;

    /// Holds a lock with |Option|, and expects |held| at both ends of the hold and the CPU as it was
    /// after it.
    template <auto Option>
    auto expect_held_as(char const *name, CpuSeen const held) -> void {
        lockdep::Lock<ProbeLock> lock{lockdep::lock_class<struct ProbeLockClass>};
        auto const before = CpuSeen{};
        {
            // Written out: a Guard takes NoOption by being given no option.
            Guard<ProbeLock, Option> const guard{lock};
        }
        auto const after = CpuSeen{};

        EXPECT_TRUE(lock.lock().at_acquire == held, "{}: the state is changed before the acquire",
                    name);
        EXPECT_TRUE(lock.lock().at_release == held, "{}: and put back only after the release",
                    name);
        EXPECT_TRUE(after == before, "{}: and the CPU is as it was", name);
    }

    KTEST(BasicLockPolicy, AnOptionIsInForceForTheWholeHold) {
        expect_held_as<lockdep::NoOption>("NoOption", {false, false});
        expect_held_as<IrqSave>("IrqSave", {true, false});
        expect_held_as<PreemptDisable>("PreemptDisable", {false, true});
        expect_held_as<IrqSaveAndPreemptDisable>("IrqSaveAndPreemptDisable", {true, true});
    }

    KTEST(BasicLockPolicy, InterruptsThatWereOffStayOff) {
        arch::AutoInterruptDisabler const no_interrupts;
        expect_held_as<sync::NoIrqSave>("NoIrqSave", {true, false});
        expect_held_as<IrqSave>("IrqSave", {true, false});
        expect_held_as<IrqSaveAndPreemptDisable>("IrqSaveAndPreemptDisable", {true, true});
    }

    template <auto Option>
    using ValidationGuardOf = sync::BasicLockPolicy<ProbeLock, Option>::ValidationGuard;

    static_assert(std::is_same_v<ValidationGuardOf<PreemptDisable>, arch::AutoInterruptDisabler>,
                  "an option that leaves interrupts on turns them off to record the lock");
    static_assert(std::is_same_v<ValidationGuardOf<IrqSave>, lockdep::NullValidationGuard>);
    static_assert(std::is_trivially_copyable_v<sync::CpuState<IrqSaveAndPreemptDisable>>,
                  "Guard::take() carries the state to another Guard");
} // namespace
} // namespace ours
