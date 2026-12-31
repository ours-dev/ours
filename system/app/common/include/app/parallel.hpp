/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef APP_PARALLEL_HPP
#define APP_PARALLEL_HPP 1

#include <ours/status.hpp>
#include <ours/types.hpp>
#include <ours/vdso.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <concepts>

#include <app/mapped_buffer.hpp>
#include <ustl/option.hpp>

namespace app {
/// The most threads parallel_for() uses, the calling one among them.
inline constexpr auto MAX_WORKERS = usize{16};

/// The stack of each thread that parallel_for() starts.
///
/// A page of it takes memory once it is touched, so what is not needed costs addresses alone.
inline constexpr auto WORKER_STACK_SIZE = usize{128} << 10;

namespace detail {
    /// The threads one parallel_for() started. They use its frame, so the destructor waits for
    /// each of them to end.
    class Crew final {
      public:
        /// A thread's first function: |shared| and |worker| as start() was given them. It ends in
        /// ours::thread_exit().
        using Entry = auto (*)(usize shared, usize worker) -> void;

        /// |vma| is this process's root region, where the stacks go.
        explicit Crew(ours::Uandle const vma) : m_vma(vma) {}

        Crew(Crew const &) = delete;
        auto operator=(Crew const &) -> Crew & = delete;
        ~Crew();

        /// Starts one more thread at |entry|.
        ///
        /// Returns:
        ///   - What the kernel answers when it has no room for a stack or a thread. Nothing is left
        ///     of the attempt.
        ///
        /// Pre:
        ///   - Fewer than MAX_WORKERS - 1 have been started.
        [[nodiscard]]
        auto start(Entry entry, usize shared, usize worker) -> ours::Status;

        /// How many have been started.
        [[nodiscard]]
        auto size() const -> usize {
            return m_size;
        }

      private:
        struct Member {
            ours::Uandle thread;
            MappedBuffer stack;
        };

        ours::Uandle m_vma;
        std::array<ustl::Option<Member>, MAX_WORKERS - 1> m_members{};
        usize m_size = 0;
    };
} // namespace detail

/// Calls work(task, worker) once for each |task| in [0, tasks), on up to |workers| threads at a
/// time, the calling one among them, and returns when every call has.
///
/// Behavior: a thread takes the lowest task nobody has as it finishes one, so tasks need not be
/// equal. |worker| is below MAX_WORKERS and no two calls running at once have the same, so it can
/// name memory of a thread's own. A thread that cannot be started leaves its part to the others.
/// |vma| is this process's root region (HandleType::VmaRoot).
///
/// Returns:
///   - How many threads there were, at least 1: fewer than |workers| when there are fewer tasks,
///     past MAX_WORKERS, or when the kernel had no room for more.
///
/// Pre:
///   - |work| makes no fsio call, since fsio is for one thread. The stack it needs is less than
///     WORKER_STACK_SIZE, and less than the calling thread has left.
///   - Two calls of |work| may run at once.
///
/// Post:
///   - What |work| wrote is there for the caller to read.
template <typename Work>
    requires std::invocable<Work const &, usize, usize>
auto parallel_for(ours::Uandle const vma, usize const tasks, usize const workers, Work const &work)
    -> usize {
    struct Shared {
        Work const &work;
        usize tasks;
        std::atomic<usize> next = 0;

        auto run(usize const worker) -> void {
            // Relaxed: the counter only deals out the tasks. The kernel orders a thread's start
            // after what the caller wrote, and its end before the caller goes on.
            for (auto task = next.fetch_add(1, std::memory_order_relaxed); task < tasks;
                 task = next.fetch_add(1, std::memory_order_relaxed)) {
                work(task, worker);
            }
        }
    };
    auto shared = Shared{.work = work, .tasks = tasks};
    auto const entry = [](usize const word, usize const worker) -> void {
        reinterpret_cast<Shared *>(word)->run(worker);
        ours::thread_exit();
    };
    auto const wanted = std::min({tasks, workers, MAX_WORKERS});
    auto crew = detail::Crew{vma};
    for (auto worker = usize{1}; worker < wanted; ++worker) {
        if (crew.start(entry, reinterpret_cast<usize>(&shared), worker) != ours::Status::Ok) {
            break;
        }
    }
    shared.run(0);
    return crew.size() + 1;
}
} // namespace app

#endif // #ifndef APP_PARALLEL_HPP
