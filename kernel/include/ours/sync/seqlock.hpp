/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
///
/// Sequence locks: for data read far more often than it is written, where readers must never hold a
/// writer up. A writer bumps a counter on the way in and again on the way out, leaving it odd
/// meanwhile; a reader takes the counter before and after its read and keeps the result only if
/// both agree and neither was odd. Readers never write or block, but may have to read again.
///
/// The API takes the read and the write as functions, since every part of the counter protocol is
/// load-bearing. Three rules the type cannot enforce:
///
///   1. A read function must have no side effects: it runs on data a writer may be changing and
///      is run again afterwards. Compute and return; do not publish, take another lock, or
///      fault on what you see.
///   2. Writers must be serialised against each other. SeqCount does not do it: two overlapping
///      writers leave the counter even while the data is half written, which no reader can
///      detect. Use SeqCount only where something else guarantees a single writer; otherwise
///      use SeqLock, which carries the lock.
///   3. A writer must not be interruptible by a reader on the same CPU, which would spin on the
///      odd counter for a writer that cannot run until it returns. SeqLock keeps interrupts off
///      across the write; a bare SeqCount leaves it to you.
#ifndef OURS_SYNC_SEQLOCK_HPP
#define OURS_SYNC_SEQLOCK_HPP 1

#include <ours/assert.hpp>
#include <ours/lockdep.hpp>
#include <ours/sync/spin_lock.hpp>
#include <ours/types.hpp>

#include <atomic>
#include <concepts>
#include <type_traits>

#include <arch/interrupt.hpp>
#include <arch/spin_hint.hpp>
#include <ustl/function/invoke.hpp>

namespace ours::sync {
/// The counter on its own, for callers that already have a single writer.
class SeqCount {
    using Self = SeqCount;

  public:
    /// 32 bits, not 8: the counter moves twice per write, so a narrow one wraps in ordinary time
    /// and a reader delayed across a wrap would read the same value twice and conclude nothing
    /// happened.
    using Sequence = u32;

    constexpr SeqCount() : m_sequence(0) {}

    /// Runs |fn| until it sees a snapshot no writer cut into, and returns
    /// what that run produced. |fn| may run several times, and every run
    /// but the last is discarded -- see rule 1 above.
    template <typename F>
        requires std::invocable<F>
    auto read(F &&fn) const -> std::invoke_result_t<F> {
        using Result = std::invoke_result_t<F>;

        for (;;) {
            auto const start = read_begin();

            if constexpr (std::is_same_v<Result, void>) {
                ustl::function::invoke(fn);
                if (!read_retry(start)) {
                    return;
                }
            } else {
                Result result = ustl::function::invoke(fn);
                if (!read_retry(start)) {
                    return result;
                }
            }
        }
    }

    /// Runs |fn| with the counter held odd. Callers must ensure no other
    /// writer is running -- see rule 2 above.
    template <typename F>
        requires std::invocable<F>
    auto write(F &&fn) -> void {
        write_begin();
        ustl::function::invoke(fn);
        write_end();
    }

    /// For assertions. True while a writer sits between begin and end.
    auto is_writing() const -> bool {
        return (m_sequence.load(std::memory_order_relaxed) & 1) != 0;
    }

  private:
    SeqCount(SeqCount const &) = delete ("readers and the writer share one counter");
    auto operator=(SeqCount const &)
        -> SeqCount & = delete ("readers and the writer share one counter");

    auto read_begin() const -> Sequence {
        for (;;) {
            // Acquire: the read of the data must not be hoisted above this.
            auto const seq = m_sequence.load(std::memory_order_acquire);
            if ((seq & 1) == 0) {
                return seq;
            }

            arch::spin_hint();
        }
    }

    auto read_retry(Sequence start) const -> bool {
        // The mirror of the acquire above: the data read must not sink past this second look at the
        // counter.
        std::atomic_thread_fence(std::memory_order_acquire);
        return m_sequence.load(std::memory_order_relaxed) != start;
    }

    auto write_begin() -> void {
        auto const seq = m_sequence.load(std::memory_order_relaxed);

        // Catches overlapping writers (rule 2) when a second writer arrives while the first is
        // inside.
        DEBUG_ASSERT((seq & 1) == 0, "SeqCount: overlapping writers");

        m_sequence.store(seq + 1, std::memory_order_relaxed);
        std::atomic_thread_fence(std::memory_order_release);
    }

    auto write_end() -> void {
        // Release before the counter goes even, so a reader seeing the even value sees every write
        // before it.
        std::atomic_thread_fence(std::memory_order_release);
        m_sequence.store(m_sequence.load(std::memory_order_relaxed) + 1, std::memory_order_relaxed);
    }

    std::atomic<Sequence> m_sequence;
};

/// The counter with the writer's lock attached, which is what most call
/// sites want: it serialises writers and keeps interrupts off across the
/// write, so rules 2 and 3 are handled rather than delegated.
class SeqLock {
    using Self = SeqLock;

  public:
    using Sequence = SeqCount::Sequence;

    SeqLock() = default;

    /// Readers do not take the lock. That is the whole point of the type:
    /// a reader costs two counter loads and never delays a writer.
    template <typename F>
        requires std::invocable<F>
    auto read(F &&fn) const -> std::invoke_result_t<F> {
        return m_seq.read(static_cast<F &&>(fn));
    }

    template <typename F>
        requires std::invocable<F>
    auto write(F &&fn) -> void {
        // Interrupts stay off for the whole write, not merely for the lock (rule 3).
        Guard guard{m_lock, IrqSave};

        m_seq.write(static_cast<F &&>(fn));
    }

    auto is_writing() const -> bool {
        return m_seq.is_writing();
    }

  private:
    SeqLock(SeqLock const &) = delete ("a lock is the one object all its users share");
    auto operator=(SeqLock const &)
        -> SeqLock & = delete ("a lock is the one object all its users share");

    SeqCount m_seq;
    Lock<SpinLock> m_lock{lock_class<struct SeqLockSpinLock, lockdep::ValidationOptions::Leaf>};
};

} // namespace ours::sync

#endif // #ifndef OURS_SYNC_SEQLOCK_HPP
