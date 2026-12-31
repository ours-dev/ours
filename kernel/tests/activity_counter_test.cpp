/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
//
// The counters a running kernel's activity is read from: each moves at the event
// its name says, and an interrupt is not counted where none can arrive. System
// calls are checked from user space, by counters_checks.
#include <ours/arch/aspace_layout.hpp>
#include <ours/mm/alloc_flags.hpp>
#include <ours/mm/object_cache.hpp>
#include <ours/mm/vm_area.hpp>
#include <ours/mm/vm_aspace.hpp>
#include <ours/mm/vm_mapping.hpp>
#include <ours/mm/vm_object_paged.hpp>
#include <ours/object/channel_dispatcher.hpp>
#include <ours/object/message_packet.hpp>
#include <ours/object/port_dispatcher.hpp>
#include <ours/sync/mutex.hpp>
#include <ours/sync/rwlock.hpp>
#include <ours/task/auto_preempt_disabler.hpp>
#include <ours/task/thread.hpp>
#include <ours/time/clock.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <span>
#include <string_view>

#include <arch/auto_interrupt_disabler.hpp>
#include <arch/spin_hint.hpp>
#include <gktl/counter.hpp>
#include <ktest/ktest.hpp>
#include <user_copy/user_copy.hpp>

namespace ours {
namespace {
    constexpr auto PAUSE = Milliseconds(5);

    /// The descriptor of the counter called |name|, or null when this kernel links none.
    [[nodiscard]]
    auto find_counter(std::string_view const name) -> gktl::Counter::Descriptor const * {
        auto const all = gktl::Counter::descriptors();
        auto const found = std::ranges::find_if(
            all, [name](auto const &each) { return std::string_view{each.name} == name; });
        return found == all.end() ? nullptr : &*found;
    }

    /// How far a counter has moved, over all CPUs, since this was made. One this kernel does not
    /// link has not moved.
    class Moved final {
      public:
        explicit Moved(std::string_view const name)
            : m_counter(find_counter(name)), m_before(read()) {}

        [[nodiscard]]
        auto by() -> isize {
            return read() - m_before;
        }

      private:
        auto read() -> isize {
            return m_counter == nullptr ? 0 : gktl::Counter{m_counter}.sum_across_all_cpus();
        }

        gktl::Counter::Descriptor const *m_counter;
        isize m_before;
    };

    /// Has a second thread wait for |lock| while this one holds it, for PAUSE after the second
    /// has said it is about to ask.
    template <typename Lock>
    auto contend(Lock &lock) -> bool {
        struct Contender {
            Lock &lock;
            std::atomic<bool> asks{false};
        };
        Contender contender{lock};

        lock.acquire();
        auto *const thread = task::Thread::spawn(
            "counter-waiter",
            [](void *const arg) TA_NO_THREAD_SAFETY_ANALYSIS -> i32 {
                auto &self = *static_cast<Contender *>(arg);
                self.asks.store(true, std::memory_order_release);
                self.lock.acquire();
                self.lock.release();
                return 0;
            },
            &contender, task::DEFAULT_PRIORITY);
        if (thread == nullptr) {
            lock.release();
            return false;
        }
        auto _ = thread->resume();
        while (!contender.asks.load(std::memory_order_acquire)) {
            auto _ = task::Thread::Current::sleep_for(PAUSE, task::Interruptible::No);
        }
        auto _ = task::Thread::Current::sleep_for(PAUSE, task::Interruptible::No);
        lock.release();
        i32 rc = 0;
        return thread->join(&rc, time::Deadline::infinite()) == Status::Ok;
    }

    KTEST(ActivityCounter, SleepingSwitchesAwayAndBack) {
        auto const *const descriptor = find_counter("schedule.context_switches");
        ASSERT_TRUE(descriptor != nullptr, "the kernel counts context switches");
        gktl::Counter switches{descriptor};

        auto const before = switches.sum_across_all_cpus();
        auto _ = task::Thread::Current::sleep_for(PAUSE, task::Interruptible::No);
        EXPECT_GE(switches.sum_across_all_cpus() - before, isize(2),
                  "one switch away from the sleeper and one back to it");
    }

    KTEST(ActivityCounter, TheTimerThatEndsASleepIsAnInterrupt) {
        auto const *const descriptor = find_counter("irq.interrupts");
        ASSERT_TRUE(descriptor != nullptr, "the kernel counts interrupts");
        gktl::Counter interrupts{descriptor};

        auto const before = interrupts.sum_across_all_cpus();
        auto _ = task::Thread::Current::sleep_for(PAUSE, task::Interruptible::No);
        EXPECT_GE(interrupts.sum_across_all_cpus() - before, isize(1));
    }

    KTEST(ActivityCounter, NoInterruptIsCountedWhereNoneArrives) {
        auto const *const descriptor = find_counter("irq.interrupts");
        ASSERT_TRUE(descriptor != nullptr, "the kernel counts interrupts");
        gktl::Counter const interrupts{descriptor};

        // Off for longer than a tick: what is pending stays pending.
        arch::AutoInterruptDisabler const irq;
        auto const before = interrupts.get();
        auto const until = time::SteadyClock::now() + PAUSE;
        while (time::SteadyClock::now() < until) {
            arch::spin_hint();
        }
        EXPECT_EQ(interrupts.get(), before);
    }

    KTEST(ActivityCounter, AFaultIsCountedOnce) {
        auto const *const descriptor = find_counter("mem.page_faults");
        ASSERT_TRUE(descriptor != nullptr, "the kernel counts page faults");
        gktl::Counter const faults{descriptor};

        // A capturing copy from an address nothing maps: one fault, handed back unresolved.
        auto byte = u8{};
        arch::AutoInterruptDisabler const irq;
        auto const before = faults.get();
        auto const result =
            user_copy::copy_from_user_capture_faults(&byte, USER_ASPACE_BASE, sizeof(byte));
        auto const counted = faults.get() - before;
        EXPECT_TRUE(result.fault.is_some(), "the copy faulted");
        EXPECT_EQ(counted, isize(1));
    }

    KTEST(ActivityCounter, AnObjectCacheCountsWhichPathServedIt) {
        ustl::Arc<mm::MemCache> cache;
        ASSERT_EQ(mm::MemCache::create("ktest:counted", 64, 0, mm::MemCache::Options::None, &cache),
                  Status::Ok);

        // A new cache has no slab, so its first object comes from the slow path.
        Moved slow{"mem.object_cache.allocate.slow_path"};
        auto *const first = cache->allocate(mm::ALLOC_KERNEL);
        ASSERT_NE(first, nullptr);
        EXPECT_GE(slow.by(), isize(1));

        // The rest of that slab is this CPU's, and with interrupts off nothing else allocates here.
        // The slab may be another CPU's if this thread has moved, and then |again| brings one.
        auto *const again = cache->allocate(mm::ALLOC_KERNEL);
        ASSERT_NE(again, nullptr);
        auto const *const taken = find_counter("mem.object_cache.allocate.fast_path");
        auto const *const given = find_counter("mem.object_cache.free.fast_path");
        ASSERT_TRUE(taken != nullptr && given != nullptr);
        isize allocated = 0;
        isize freed = 0;
        {
            arch::AutoInterruptDisabler const irq;
            auto const taken_before = gktl::Counter{taken}.get();
            auto const given_before = gktl::Counter{given}.get();
            cache->free(cache->allocate(mm::ALLOC_KERNEL));
            allocated = gktl::Counter{taken}.get() - taken_before;
            freed = gktl::Counter{given}.get() - given_before;
        }
        EXPECT_EQ(allocated, isize(1));
        EXPECT_EQ(freed, isize(1));
        cache->free(again);
        cache->free(first);
    }

    KTEST(ActivityCounter, AnObjectOfAFullSlabIsFreedByTheSlowPath) {
        // One object to a slab: full once allocated, so no CPU's active slab.
        ustl::Arc<mm::MemCache> cache;
        ASSERT_EQ(mm::MemCache::create("ktest:one-each", PAGE_SIZE, 0, mm::MemCache::Options::None,
                                       &cache),
                  Status::Ok);
        auto *const object = cache->allocate(mm::ALLOC_KERNEL);
        ASSERT_NE(object, nullptr);

        Moved slow{"mem.object_cache.free.slow_path"};
        cache->free(object);
        EXPECT_GE(slow.by(), isize(1));
    }

    KTEST(ActivityCounter, AContendedMutexSaysHowLongItWasWaitedFor) {
        Moved contended{"sync.mutex.contended"};
        Moved waited{"sync.mutex.wait_ns"};
        sync::Mutex mutex;
        ASSERT_TRUE(contend(mutex));
        EXPECT_GE(contended.by(), isize(1));
        // Half, for what the waiter took between saying it asks and asking.
        EXPECT_GE(waited.by(), isize(Duration(PAUSE).count() / 2));
    }

    KTEST(ActivityCounter, AFreeMutexIsNotCountedAsContended) {
        auto const *const descriptor = find_counter("sync.mutex.contended");
        ASSERT_TRUE(descriptor != nullptr, "the kernel counts contended mutexes");
        gktl::Counter const contended{descriptor};

        sync::Mutex mutex;
        task::AutoPreemptDisabler const no_preemption;
        auto const before = contended.get();
        mutex.acquire();
        mutex.release();
        EXPECT_EQ(contended.get(), before);
    }

    KTEST(ActivityCounter, AContendedRwLockSaysHowLongItWasWaitedFor) {
        Moved contended{"sync.rwlock.contended"};
        Moved waited{"sync.rwlock.wait_ns"};
        sync::RwLock lock;
        ASSERT_TRUE(contend(lock));
        EXPECT_GE(contended.by(), isize(1));
        EXPECT_GE(waited.by(), isize(Duration(PAUSE).count() / 2));
    }

    KTEST(ActivityCounter, AMessageIsCountedWithItsBytes) {
        using object::ChannelDispatcher;
        object::KernelHandle<ChannelDispatcher> end0;
        object::KernelHandle<ChannelDispatcher> end1;
        auto rights = Rights::None;
        ASSERT_EQ(ChannelDispatcher::create(&end0, &end1, &rights), Status::Ok);
        constexpr std::array<u8, 48> BYTES{};
        ustl::Box<object::MessagePacket> message;
        ASSERT_EQ(object::MessagePacket::create(std::span{BYTES}, nullptr, 0, &message),
                  Status::Ok);

        Moved messages{"channel.messages"};
        Moved bytes{"channel.bytes"};
        ASSERT_EQ(end0.dispatcher()->write(ustl::move(message)), Status::Ok);
        EXPECT_GE(messages.by(), isize(1));
        EXPECT_GE(bytes.by(), isize(BYTES.size()));
    }

    KTEST(ActivityCounter, AQueuedPacketIsCounted) {
        using object::PortDispatcher;
        object::KernelHandle<PortDispatcher> port;
        auto rights = Rights::None;
        ASSERT_EQ(PortDispatcher::create(PortCreateOptions::None, &port, &rights), Status::Ok);

        Moved packets{"port.packets"};
        ASSERT_EQ(port.dispatcher()->queue_user(PortPacket{}), Status::Ok);
        EXPECT_GE(packets.by(), isize(1));
    }

    KTEST(ActivityCounter, AnUnmapUnderARunningThreadIsAShootdown) {
        using mm::MmuFlags;
        ustl::Arc<mm::VmAspace> aspace;
        ASSERT_EQ(mm::VmAspace::create(USER_ASPACE_BASE, USER_ASPACE_RESTRICTED_SIZE,
                                       mm::VmasKind::User, mm::VmasFlags::None, "counted", &aspace),
                  Status::Ok);
        ustl::Arc<mm::VmObjectPaged> vmo;
        ASSERT_EQ(mm::VmObjectPaged::create(mm::ALLOC_USER, PAGE_SIZE, mm::VmoFlags::Lazy, &vmo),
                  Status::Ok);
        auto mapped = aspace->root_vma()->map_vmo(
            VirtAddr::Anywhere, PAGE_SIZE, 0,
            MmuFlags::Readable | MmuFlags::Writable | MmuFlags::User, mm::VmaFlags::PermMask, vmo,
            mm::MapOptions::Commit, "counted");
        ASSERT_TRUE(mapped.is_ok());
        auto const base = mapped.unwrap()->base();
        mapped = ustl::err(Status::Ok);

        auto const run_in = [](mm::VmAspace *const next) -> mm::VmAspace * {
            task::AutoPreemptDisabler const no_preemption;
            auto *const thread = task::Thread::Current::get();
            auto *const previous = thread->aspace();
            thread->set_aspace(next);
            mm::VmAspace::switch_aspace(previous, next);
            return previous;
        };
        auto *const previous = run_in(aspace.as_ptr_mut());
        Moved shootdowns{"mem.tlb.shootdowns"};
        Moved waited{"mem.tlb.shootdown_ns"};
        auto const unmapped = aspace->root_vma()->unmap(base, PAGE_SIZE);
        auto const counted = shootdowns.by();
        auto const spent = waited.by();
        auto _ = run_in(previous);

        EXPECT_EQ(unmapped, Status::Ok);
        EXPECT_GE(counted, isize(1));
        EXPECT_GE(spent, isize(1));
        vmo = {};
        EXPECT_EQ(aspace->destroy(), Status::Ok);
    }
} // namespace
} // namespace ours
