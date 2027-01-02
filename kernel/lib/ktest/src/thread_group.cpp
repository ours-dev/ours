/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#include <ktest/assertions.hpp>
#include <ktest/thread_group.hpp>

#include <algorithm>

#include <ours/time/clock.hpp>

namespace ktest::internal {

using ours::Status;
using ours::task::Thread;
using ours::time::SteadyClock;

auto ThreadGroupBase::spawn(char const *const name, Thread::StartRoutine const routine,
                            void *const arg, ours::task::BaseProfile const &profile) -> Thread * {
    // The thread's place before the thread, so that there is none without one.
    if (m_threads.try_reserve(m_threads.size() + 1).is_err()) {
        return nullptr;
    }
    auto *const thread = Thread::spawn(name, routine, arg, profile);
    if (thread == nullptr) {
        return nullptr;
    }
    auto _ = m_threads.try_push_back(thread); // reserved: cannot fail
    return thread;
}

auto ThreadGroupBase::spawn(char const *const name, Thread::StartRoutine const routine,
                            void *const arg, usize const priority) -> Thread * {
    return spawn(name, routine, arg, ours::task::BaseProfile{static_cast<i32>(priority)});
}

auto ThreadGroupBase::join(Thread *const thread, i32 *const retcode, ours::Duration const limit)
    -> Status {
    auto *const member = std::ranges::find(m_threads, thread);
    if (member == m_threads.end()) {
        framework_error("ThreadGroup::join() was given a thread that is not the group's");
        return Status::InvArgs;
    }
    auto const deadline = [&] {
        if (limit <= ours::Duration::zero()) {
            return ours::time::Deadline::passed();
        }
        auto const now = SteadyClock::now();
        if (limit >= ours::INFINITE_TIME - now) {
            return ours::time::Deadline::infinite();
        }
        return ours::time::Deadline::at(now + limit);
    }();
    auto const status = thread->join(retcode, deadline);
    if (status == Status::Ok) {
        m_threads.erase(member);
    } else if (status != Status::TimeOut) {
        framework_error("ThreadGroup::join() failed to join a thread (detached or non-joinable)");
        m_threads.erase(member);
    }
    return status;
}

auto ThreadGroupBase::finish(Stop const stop) -> void {
    for (auto *const thread: m_threads) {
        if (thread->is_state_initial()) {
            auto _ = thread->kill();
        }
    }

    auto const since = SteadyClock::now();
    auto told = false;
    while (!m_threads.empty()) {
        stop.invoke(stop.callable);
        auto *const thread = *m_threads.back();
        auto const status = join(thread, nullptr, STOP_AGAIN_AFTER);
        if (status != Status::TimeOut) {
            continue;
        }
        if (!told && SteadyClock::now() - since >= JOIN_LIMIT) {
            told = true;
            char storage[MESSAGE_ROOM];
            auto buffer = make_buffer(storage, sizeof(storage));
            append(buffer, "a thread has not ended since it was told to: ");
            append(buffer, thread->name());
            record_failure(m_location, internal::finish(buffer));
        }
    }
}

} // namespace ktest::internal
