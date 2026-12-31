/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#include "host_threads.hpp"

#include <ours/vdso.hpp>

#include <map>
#include <memory>
#include <utility>

#include <pthread.h>

namespace fake {
auto threads() -> Threads & {
    static auto THREADS = Threads{};
    return THREADS;
}

namespace {
    struct Start {
        app::detail::Crew::Entry entry;
        usize shared;
        usize worker;
    };

    /// The threads that run, by the handles a crew has for them. Only the thread that calls
    /// parallel_for() uses it.
    auto running() -> std::map<ours::Uandle, pthread_t> & {
        static auto RUNNING = std::map<ours::Uandle, pthread_t>{};
        return RUNNING;
    }
} // namespace
} // namespace fake

namespace app {
using ours::Status;
using ours::Uandle;

auto MappedBuffer::create(Uandle const vma, usize const size)
    -> ustl::Result<MappedBuffer, Status> {
    if (size == 0) {
        return ustl::err(Status::InvArgs);
    }
    return ustl::ok(MappedBuffer{vma, {std::make_unique<u8[]>(size).release(), size}});
}

MappedBuffer::MappedBuffer(MappedBuffer &&other) noexcept
    : m_vma(other.m_vma), m_bytes(std::exchange(other.m_bytes, {})) {}

auto MappedBuffer::operator=(MappedBuffer &&other) noexcept -> MappedBuffer & {
    std::swap(m_vma, other.m_vma);
    std::swap(m_bytes, other.m_bytes);
    return *this;
}

MappedBuffer::~MappedBuffer() {
    unmap();
}

auto MappedBuffer::unmap() -> void {
    auto const _ = std::unique_ptr<u8[]>{m_bytes.data()};
}

namespace detail {
    auto Crew::start(Entry const entry, usize const shared, usize const worker) -> Status {
        if (fake::threads().on_start) {
            fake::threads().on_start();
        }
        if (m_size == fake::threads().room) {
            return Status::NoMemory;
        }
        // The entry never returns, so it gives this back first.
        auto start = std::make_unique<fake::Start>(entry, shared, worker);
        auto const run = [](void *const word) -> void * {
            auto const [entry, shared, worker] =
                *std::unique_ptr<fake::Start>{static_cast<fake::Start *>(word)};
            entry(shared, worker);
            return nullptr;
        };
        auto thread = pthread_t{};
        if (pthread_create(&thread, nullptr, run, start.get()) != 0) {
            return Status::NoResource;
        }
        auto _ = start.release();
        auto const handle = static_cast<Uandle>(m_size + 1);
        fake::running().emplace(handle, thread);
        m_members[m_size] =
            ustl::some(Member{.thread = handle, .stack = MappedBuffer::create(m_vma, 1).unwrap()});
        m_size += 1;
        return Status::Ok;
    }

    Crew::~Crew() {
        for (auto const &[handle, thread]: fake::running()) {
            pthread_join(thread, nullptr);
        }
        fake::running().clear();
    }
} // namespace detail
} // namespace app

auto ours::thread_exit() -> void {
    pthread_exit(nullptr);
}
