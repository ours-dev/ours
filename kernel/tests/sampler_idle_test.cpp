/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
//
// SamplerIdle.EveryIdleStackIsUnwound: a sample of an idle CPU says how its idle
// thread got where it is, on every CPU, the boot CPU included.
//
// The sampler unwinds only on the stack the running thread records
// (Thread::kernel_stack()), so an idle thread that runs on any other stack
// leaves records of its pc alone.
//
// In the kernel, because the samples are of its own idle threads.
#include <ours/cpu.hpp>
#include <ours/sampler.hpp>
#include <ours/task/idle_power_thread.hpp>
#include <ours/task/thread.hpp>

#include <algorithm>
#include <span>

#include <cstddef>

#include <ktest/ktest.hpp>
#include <ktl/vec.hpp>
#include <sampler/session.hpp>

namespace ours {
namespace {
    constexpr auto PERIOD = Milliseconds(1);
    constexpr auto RECORDS_PER_CPU = usize{256};
    /// Some 200 ticks a CPU, of which one in an idle CPU is enough.
    constexpr auto SAMPLED_FOR = Milliseconds(200);
    /// The halt, the idle loop it is in, and who entered that loop.
    constexpr auto IDLE_DEPTH = usize{3};

    /// The dump, in the words its records are aligned to.
    using Dump = ktl::Vec<u64>;

    auto write_dump(void *const context, usize const offset, void const *const bytes,
                    usize const len) -> Status {
        auto &dump = *static_cast<Dump *>(context);
        auto const room = std::as_writable_bytes(std::span{dump.data(), dump.size()});
        auto const piece = std::span{static_cast<std::byte const *>(bytes), len};
        std::ranges::copy(piece, room.subspan(offset, len).begin());
        return Status::Ok;
    }

    KTEST(SamplerIdle, EveryIdleStackIsUnwound) {
        ustl::Box<sampler::Session> session;
        auto const created =
            sampler::Session::create({.period = PERIOD,
                                      .buffer_size = RECORDS_PER_CPU * sizeof(SamplerRecord),
                                      .targets = SamplerTargets::Kernel},
                                     &session);
        if (created == Status::AlreadyExists) {
            KTEST_SKIP("another session holds the claim");
        }
        ASSERT_OK(created);

        ASSERT_OK(session->start());
        auto _ = task::Thread::Current::sleep_for(SAMPLED_FOR, task::Interruptible::No);
        ASSERT_OK(session->stop());

        auto size = usize{0};
        ASSERT_OK(session->dump_size(&size));
        Dump dump;
        ASSERT_TRUE(dump.try_resize(size / sizeof(u64)).is_ok(), "room for the dump");
        ASSERT_OK(session->read({.context = &dump, .write = &write_dump}, size, &size));

        auto const words =
            std::span{dump.data(), dump.size()}.subspan(sizeof(SamplerDumpHeader) / sizeof(u64));
        auto const records = std::span{reinterpret_cast<SamplerRecord const *>(words.data()),
                                       words.size_bytes() / sizeof(SamplerRecord)};
        Cpu::online_mask().for_each([&](CpuNum const cpu) {
            auto const tid = task::IdlePowerThread::Current::get(cpu).thread().tid();
            auto num_idle = usize{0};
            auto num_shallow = usize{0};
            for (auto const &record: records) {
                if (record.cpu == cpu && record.tid == tid) {
                    num_idle += 1;
                    num_shallow += record.depth < IDLE_DEPTH ? 1 : 0;
                }
            }
            EXPECT_GT(num_idle, 0_usize, "cpu {} idled while it was sampled", cpu);
            EXPECT_EQ(num_shallow, 0_usize, "of cpu {}'s {} idle samples", cpu, num_idle);
        });
    }
} // namespace
} // namespace ours
