/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef OURS_TASK_IRQ_RCU_HPP
#define OURS_TASK_IRQ_RCU_HPP 1

#include <ours/assert.hpp>
#include <ours/task/auto_preempt_disabler.hpp>
#include <ours/task/thread.hpp>

#include <atomic>

#include <arch/auto_interrupt_disabler.hpp>
#include <arch/interrupt.hpp>
#include <ustl/util/noncopyable.hpp>

namespace ours::task {
/// Read-copy-update for state read with interrupts off and removed rarely: the interrupt
/// controllers' directory (.agents/tasks/irq-multi-arch/DESIGN.md, "Reclaiming a removed domain").
///
/// A reader runs with interrupts off from the moment it loads a pointer to the last time it uses
/// what the pointer names, in an IrqRcuReadGuard or in an interrupt handler. A writer that wants to
/// free something unlinks it first (IrqRcuPointer::retract() or its own list), calls
/// irq_rcu_synchronize(), and frees after it returns.
///
/// That is safe because irq_rcu_synchronize() runs a function on every online CPU through an
/// inter-processor interrupt and returns once they all have, and an interrupt is not taken with
/// interrupts off: each CPU takes it when no reader is open on it, so every reader is wholly before
/// that instant and done with the object, or wholly after it and finds the unlinked object gone.
/// There is no counter and no report from the scheduler.
///
/// So a read is short and never blocks: no sleeping, no allocation that can wait, no copy from user
/// memory, no mutex. It is also never switched out: a read that wakes another thread on this CPU
/// would otherwise be parked in the middle when the preemption count falls to zero, so the guard
/// holds preemption off as well, for a thread; at boot, before the first thread exists, there is
/// none to hold. A handler has both off by its gate and its preamble.
///
/// A CPU reads only while it is in the online mask, since the rendezvous asks the online CPUs; the
/// reads outside it, on the way into and out of a CPU's life, must not touch what this protects.

/// A read of what irq_rcu_synchronize() protects: interrupts are off on this
/// CPU for the guard's life. Nests, and is legal with interrupts already off
/// (a handler, or inside a spin lock), in which case it changes nothing.
class IrqRcuReadGuard final {
  public:
    enum class Defer {};

    IrqRcuReadGuard() : IrqRcuReadGuard(Defer{}) {
        open();
    }

    /// A guard that protects nothing until open(), for a function that reads on only some of
    /// its paths.
    explicit IrqRcuReadGuard(Defer)
        : m_irqs(arch::AutoInterruptDisabler::Defer{}), m_preempt(AutoPreemptDisabler::Defer) {}

    /// Begins the read, which lasts as long as the guard. Does nothing to one already open.
    auto open() -> void {
        m_irqs.disable();
        // After interrupts are off, so the current thread cannot change under the check; before the
        // first thread there is none.
        if (Thread::Current::get() != nullptr) {
            m_preempt.disable();
        }
    }

    /// Ends the read early. Nothing found under it is used after this.
    auto close() -> void {
        m_preempt.enable();
        m_irqs.reenable();
    }

    USTL_NO_MOVEABLE_AND_COPYABLE(IrqRcuReadGuard);
    ~IrqRcuReadGuard() = default;

  private:
    /// Declared in this order on purpose: members are destroyed last first, so a reschedule that
    /// waited for the read to end is delivered with interrupts still off and nothing left open.
    arch::AutoInterruptDisabler m_irqs;
    AutoPreemptDisabler m_preempt;
};

/// Returns once every read that began before the call has ended, so every pointer a writer
/// retracted before the call is no longer in use.
///
/// Thread context, interrupts and preemption on, no spin lock held, not inside a guard, not on an
/// idle thread, and not under cpu_hotplug_lock(), which it takes: all asserted. A Dpc callback must
/// not call it either (by convention), since take_cpu_offline() waits for a running Dpc with that
/// lock held; a CPU hotplug hook runs with interrupts off, which the assert catches. It waits for
/// the longest span with interrupts off on any online CPU, as a TLB shootdown does, and holds the
/// hotplug lock as long, so nothing that can run under that lock may wait for it.
///
/// For a CPU that joins while it runs, the argument rests on the full fence between the writer's
/// retract and its read of the online mask, and the joining CPU's store of its bit being ordered
/// before its first read (Cpu::set_state()): either the mask read sees the bit and the CPU is
/// asked, or the CPU's read sees the retract. The hotplug lock and the second read of the mask only
/// narrow what can change during the call.
auto irq_rcu_synchronize() -> void;

/// A pointer to a thing readers find through it, which a writer installs
/// into an empty pointer and removes with retract() and
/// irq_rcu_synchronize(). Writers are serialised by their caller.
template <typename T>
class IrqRcuPointer final {
  public:
    /// Makes |object| what readers find, in a pointer that holds nothing. Its
    /// contents are written before the call: the release is what lets a
    /// reader that finds the pointer see them.
    auto publish(T *const object) -> void {
        DEBUG_ASSERT(m_object.load(std::memory_order_relaxed) == nullptr);
        m_object.store(object, std::memory_order_release);
    }

    /// What readers find now, for a reader in |guard|.
    [[nodiscard]]
    auto read(IrqRcuReadGuard const &) const -> T * {
        return read_with_irqs_off();
    }

    /// What readers find now, for an interrupt handler or any other code
    /// that has interrupts off by being where it is, with no guard to show.
    [[nodiscard]]
    auto read_with_irqs_off() const -> T * {
        DEBUG_ASSERT(arch::irqs_disabled());
        return m_object.load(std::memory_order_acquire);
    }

    /// Makes readers that begin from now on find nothing, and returns what
    /// they found until now. The caller owns the answer from here but may not
    /// free it until irq_rcu_synchronize() has returned.
    [[nodiscard]]
    auto retract() -> T * {
        return m_object.exchange(nullptr, std::memory_order_acq_rel);
    }

  private:
    std::atomic<T *> m_object{nullptr};
};
} // namespace ours::task

#endif // #ifndef OURS_TASK_IRQ_RCU_HPP
