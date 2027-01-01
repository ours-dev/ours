/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#include <ktest/assertions.hpp>
#include <ktest/thread_group.hpp>

#include <algorithm>

#include <heap/new.hpp>
#include <ours/mm/alloc_flags.hpp>
#include <ours/time/clock.hpp>

namespace ktest::internal {

using ours::Status;
using ours::task::Thread;
using ours::time::SteadyClock;

auto ThreadGroupBase::run_member(void *const arg) -> i32 {
    auto const &member = *static_cast<Member const *>(arg);
    return member.routine != nullptr ? member.routine(member.arg) : 0;
}

auto ThreadGroupBase::spawn(char const *const name, Thread::StartRoutine const routine,
                            void *const arg, ours::task::BaseProfile const &profile) -> Thread * {
    // The member's place before the thread, which could not be taken back.
    auto member = ustl::Box<Member>::adopt(
        new (ours::mm::ALLOC_KERNEL) Member{.routine = routine, .arg = arg, .thread = nullptr});
    if (!member || m_members.try_reserve(m_members.size() + 1).is_err()) {
        return nullptr;
    }
    auto *const thread = Thread::spawn(name, &run_member, member.as_ptr_mut(), profile);
    if (thread == nullptr) {
        return nullptr;
    }
    member->thread = thread;
    auto _ = m_members.try_push_back(ustl::move(member)); // reserved: cannot fail
    return thread;
}

auto ThreadGroupBase::spawn(char const *const name, Thread::StartRoutine const routine,
                            void *const arg, usize const priority) -> Thread * {
    return spawn(name, routine, arg, ours::task::BaseProfile{static_cast<i32>(priority)});
}

auto ThreadGroupBase::join(Thread *const thread, i32 *const retcode, ours::Duration const limit)
    -> Status {
    auto *const member = std::ranges::find_if(
        m_members, [thread](auto const &member) { return member->thread == thread; });
    if (member == m_members.end()) {
        framework_error("ThreadGroup::join() was given a thread that is not the group's");
        return Status::InvArgs;
    }
    auto const status = thread->join(retcode, ours::time::Deadline::at(SteadyClock::now() + limit));
    if (status == Status::Ok) {
        m_members.erase(member);
    }
    return status;
}

auto ThreadGroupBase::finish(Stop const stop) -> void {
    for (auto &member: m_members) {
        if (member->thread->is_state_initial()) {
            member->routine = nullptr;
            auto _ = member->thread->resume();
        }
    }

    auto const since = SteadyClock::now();
    auto told = false;
    while (!m_members.empty()) {
        stop.invoke(stop.callable);
        auto *const thread = (*m_members.back())->thread;
        auto const status = join(thread, nullptr, STOP_AGAIN_AFTER);
        if (status != Status::Ok && !told && SteadyClock::now() - since >= JOIN_LIMIT) {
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
