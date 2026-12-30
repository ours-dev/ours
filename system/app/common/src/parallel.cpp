/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#include <ours/signals.hpp>

#include <string_view>
#include <utility>

#include <app/parallel.hpp>
#include <ort/debug.hpp>
#include <ort/startup.hpp>

namespace app::detail {
using ours::Signals;
using ours::Status;
using ours::Uandle;
using ours::VirtAddr;

namespace {
    constexpr auto STACK_SIZE = usize{64} << 10;
    constexpr auto GUARD_SIZE = usize{4096};
} // namespace

auto Crew::start(Entry const entry, usize const shared, usize const worker) -> Status {
    auto stack = MappedBuffer::create(m_vma, GUARD_SIZE + STACK_SIZE);
    if (stack.is_err()) {
        return stack.unwrap_err();
    }
    auto const bottom = reinterpret_cast<usize>(stack->bytes().data());
    // Part of a mapping, so nothing else is put there: running off the stack's end faults instead
    // of writing into whatever lies below.
    if (auto const status = ours::vma_unmap(m_vma, VirtAddr{bottom}, GUARD_SIZE);
        status != Status::Ok) {
        return status;
    }
    constexpr auto NAME = std::string_view{"worker"};
    auto thread = Uandle::Invalid;
    if (auto const status = ours::thread_create(ort::process_self(), NAME.data(), NAME.size(),
                                                ours::ThreadCreateOptions::None, &thread);
        status != Status::Ok) {
        return status;
    }
    // SysV: 16-byte aligned before the call that would have pushed a return address.
    auto const top = VirtAddr{bottom + stack->bytes().size() - sizeof(usize)};
    if (auto const status = ours::thread_start(thread, VirtAddr{reinterpret_cast<usize>(entry)},
                                               top, shared, worker);
        status != Status::Ok) {
        auto _ = ours::uandle_close(thread);
        return status;
    }
    m_members[m_size] = ustl::some(Member{.thread = thread, .stack = std::move(stack).unwrap()});
    m_size += 1;
    return Status::Ok;
}

Crew::~Crew() {
    for (auto &member: m_members) {
        if (member.is_none()) {
            break;
        }
        // Terminated comes once the thread has left the process, so its stack can go after.
        auto seen = Signals::None;
        if (auto const status = ours::object_wait_one(member->thread, Signals::Terminated,
                                                      ours::INSTANT_INFINITE, &seen);
            status != Status::Ok) {
            // The thread may still be using this frame and its stack: there is no going on.
            auto _ = ort::debug_line({"app: cannot wait for a worker: ", ours::to_string(status)});
            ours::process_exit(-1);
        }
        auto _ = ours::uandle_close(member->thread);
    }
}
} // namespace app::detail
