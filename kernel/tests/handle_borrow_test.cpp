/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
//
// HandleBorrow: a handle read with no lock and no reference while its table is one thread's, and
// the table shared before a second thread can take a handle out of it
// (.agents/tasks/handle-lockfree-lookup/DESIGN.md).
#include <ours/arch/aspace_layout.hpp>
#include <ours/cpu.hpp>
#include <ours/cpu_mask.hpp>
#include <ours/mm/alloc_flags.hpp>
#include <ours/object/handle.hpp>
#include <ours/object/handle_table.hpp>
#include <ours/object/job_dispatcher.hpp>
#include <ours/object/process_dispatcher.hpp>
#include <ours/object/thread_dispatcher.hpp>
#include <ours/object/vma_dispatcher.hpp>
#include <ours/object/vmo_dispatcher.hpp>
#include <ours/task/irq_rcu.hpp>
#include <ours/task/thread.hpp>
#include <ours/time/clock.hpp>

#include <atomic>

#include <arch/spin_hint.hpp>
#include <heap/new.hpp>
#include <ktest/ktest.hpp>

namespace ours {
namespace {
    using object::Handle;
    using object::HandleTable;
    using object::KernelHandle;
    using object::VmoDispatcher;
    using task::IrqRcuReadGuard;
    using task::Thread;

    /// How long the borrower keeps its section after share() is about to be called.
    constexpr auto HOLD = Milliseconds(50);
    constexpr auto LOST_AFTER = Seconds(5);

    struct Rig {
        ustl::Arc<HandleTable> table;
        ustl::Arc<VmoDispatcher> vmo;
        ours::Uandle value = ours::Uandle::Invalid;

        [[nodiscard]]
        auto make() -> bool {
            table = ustl::Arc<HandleTable>::adopt(new (mm::ALLOC_KERNEL) HandleTable());
            KernelHandle<VmoDispatcher> made;
            Rights rights = Rights::None;
            if (!table || VmoDispatcher::create_paged(PAGE_SIZE, made, rights) != Status::Ok) {
                return false;
            }
            vmo = made.dispatcher();
            auto handle = Handle::make_uncharged(made.release(), rights);
            if (!handle) {
                return false;
            }
            value = table->add(ustl::move(handle));
            return true;
        }
    };

    /// What a borrow of |value| finds, and whether the table let one be made.
    struct Borrowed {
        bool allowed = false;
        object::Dispatcher const *object = nullptr;
    };

    auto borrow(HandleTable const &table, ours::Uandle const value) -> Borrowed {
        IrqRcuReadGuard const guard;
        Borrowed found;
        found.allowed = table.may_borrow(guard);
        if (found.allowed) {
            if (auto *const handle = table.borrow(guard, value); handle != nullptr) {
                found.object = handle->dispatcher().as_ptr();
            }
        }
        return found;
    }

    KTEST(HandleBorrow, FindsWhatTheLockedLookupFindsAndAddsNoReference) {
        Rig rig;
        ASSERT_TRUE(rig.make(), "a table with a VMO");
        Rig other;
        ASSERT_TRUE(other.make(), "and another");

        auto const references = rig.vmo.use_count();
        auto const found = borrow(*rig.table, rig.value);
        EXPECT_TRUE(found.allowed && found.object == rig.vmo.as_ptr(), "the object is found");
        EXPECT_EQ(rig.vmo.use_count(), references, "with no reference added");

        EXPECT_NULL(borrow(*rig.table, other.value).object, "not another table's value");
        EXPECT_NULL(borrow(*rig.table, ours::Uandle::Invalid).object, "nor a value of no handle");
        auto const closed = rig.table->close(rig.value);
        EXPECT_NULL(borrow(*rig.table, rig.value).object, "nor a closed one");
    }

    KTEST(HandleBorrow, ASharedTableIsNotBorrowed) {
        Rig rig;
        ASSERT_TRUE(rig.make(), "a table with a VMO");
        EXPECT_TRUE(!rig.table->is_shared(), "a new table is one thread's");

        rig.table->share();
        rig.table->share();
        EXPECT_TRUE(rig.table->is_shared() && !borrow(*rig.table, rig.value).allowed,
                    "after share() nothing is borrowed");
        ustl::Arc<VmoDispatcher> found;
        EXPECT_TRUE(rig.table->get_dispatcher<VmoDispatcher>(rig.value, Rights::Read, &found) ==
                        Status::Ok,
                    "and the locked lookup finds it as before");
    }

    struct Holder {
        HandleTable *table = nullptr;
        ours::Uandle value = ours::Uandle::Invalid;
        std::atomic<bool> holding{false};
        std::atomic<bool> sharing{false};
        std::atomic<bool> left{false};
    };

    auto hold_a_borrow(void *const arg) -> i32 {
        auto &holder = *static_cast<Holder *>(arg);
        IrqRcuReadGuard const guard;
        if (!holder.table->may_borrow(guard) || !holder.table->borrow(guard, holder.value)) {
            return 1;
        }
        holder.holding.store(true, std::memory_order_release);
        auto const give_up = time::SteadyClock::now() + LOST_AFTER;
        while (!holder.sharing.load(std::memory_order_acquire) &&
               time::SteadyClock::now() < give_up) {
            arch::spin_hint();
        }
        auto const leave_at = time::SteadyClock::now() + HOLD;
        while (time::SteadyClock::now() < leave_at) {
            arch::spin_hint();
        }
        holder.left.store(true, std::memory_order_release);
        return 0;
    }

    KTEST(HandleBorrow, ShareWaitsForABorrowOpenOnAnotherCpu) {
        if (Cpu::online_mask().count() < 2) {
            KTEST_SKIP("needs two CPUs");
        }
        Rig rig;
        ASSERT_TRUE(rig.make(), "a table with a VMO");
        Holder holder;
        holder.table = rig.table.as_ptr_mut();
        holder.value = rig.value;

        auto const self = Cpu::id();
        auto elsewhere = Cpu::online_mask();
        elsewhere.set(self, false);
        auto *const thread =
            Thread::spawn("handle-borrow", hold_a_borrow, &holder, task::DEFAULT_PRIORITY);
        ASSERT_TRUE(thread != nullptr, "a borrower");
        thread->set_cpu_affinity_hard(elsewhere);
        auto _ = thread->resume();

        auto const give_up = time::SteadyClock::now() + LOST_AFTER;
        while (!holder.holding.load(std::memory_order_acquire) &&
               time::SteadyClock::now() < give_up) {
            auto _ = Thread::Current::sleep_for(Milliseconds(1), task::Interruptible::No);
        }
        EXPECT_TRUE(holder.holding.load(std::memory_order_acquire), "the borrow is open");

        holder.sharing.store(true, std::memory_order_release);
        rig.table->share();
        EXPECT_TRUE(holder.left.load(std::memory_order_acquire),
                    "share() returns only after the borrow ended");
        EXPECT_TRUE(thread->join(nullptr, time::Deadline::at(time::SteadyClock::now() +
                                                             LOST_AFTER)) == Status::Ok,
                    "the borrower ends");
    }

    KTEST(HandleBorrow, ALaterThreadSharesItsProcessesTable) {
        KernelHandle<object::ProcessDispatcher> process;
        KernelHandle<object::VmaDispatcher> root_vma;
        Rights process_rights = Rights::None;
        Rights vma_rights = Rights::None;
        ASSERT_TRUE(object::ProcessDispatcher::create(object::JobDispatcher::root_job(),
                                                      "handle-borrow", process, process_rights,
                                                      root_vma, vma_rights) == Status::Ok,
                    "a process");
        auto &table = process.dispatcher()->handle_table();
        KernelHandle<object::ThreadDispatcher> thread;
        ASSERT_TRUE(object::ThreadDispatcher::create(process.dispatcher(), "second", &thread) ==
                        Status::Ok,
                    "a thread");
        EXPECT_TRUE(!table.is_shared(), "one thread's table");

        // Refused, the process not running: the table is shared before that is looked at.
        EXPECT_TRUE(thread.dispatcher()->start({.entry = VirtAddr{USER_ASPACE_BASE}}, false) ==
                        Status::BadState,
                    "a later thread of a process with none");
        EXPECT_TRUE(table.is_shared(), "shared before the thread could run");
    }
} // namespace
} // namespace ours
