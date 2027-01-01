/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#include <ours/mm/alloc_flags.hpp>
#include <ours/object/channel_dispatcher.hpp>
#include <ours/object/dispatcher.hpp>
#include <ours/object/endpoint_dispatcher.hpp>
#include <ours/object/event_ring_dispatcher.hpp>
#include <ours/object/handle.hpp>
#include <ours/object/handle_table.hpp>
#include <ours/object/interrupt_dispatcher.hpp>
#include <ours/object/interrupt_event_dispatcher.hpp>
#include <ours/object/port_dispatcher.hpp>
#include <ours/object/types.hpp>
#include <ours/object/virtual_interrupt_dispatcher.hpp>
#include <ours/object/vmo_dispatcher.hpp>
#include <ours/port.hpp>

#include <type_traits>

#include <heap/new.hpp>
#include <ktest/ktest.hpp>

namespace ours {
namespace {
    using object::ChannelDispatcher;
    using object::Dispatcher;
    using object::DispatcherRegistry;
    using object::EndpointDispatcher;
    using object::EventRingDispatcher;
    using object::Handle;
    using object::HandleTable;
    using object::InterruptDispatcher;
    using object::InterruptEventDispatcher;
    using object::KernelHandle;
    using object::PortDispatcher;
    using object::RegisteredDispatcher;
    using object::VirtualInterruptDispatcher;
    using object::VmoDispatcher;

    static_assert(DispatcherRegistry::COUNT == 20);
    static_assert(DispatcherRegistry::type_of<VmoDispatcher>() == ObjectType::Vmo);
    static_assert(DispatcherRegistry::type_of<EventRingDispatcher>() == ObjectType::EventRing);
    static_assert(DispatcherRegistry::object_type_of(
                      DispatcherRegistry::kind_of<EventRingDispatcher>()) == ObjectType::EventRing);
    static_assert(std::is_same_v<DispatcherRegistry::ConcreteAt<std::to_underlying(
                                     DispatcherRegistry::kind_of<VmoDispatcher>())>,
                                 VmoDispatcher>);

    // Two classes, one ABI type, and a family that finds both.
    constexpr auto LINE_KIND = DispatcherRegistry::kind_of<InterruptEventDispatcher>();
    constexpr auto VIRTUAL_KIND = DispatcherRegistry::kind_of<VirtualInterruptDispatcher>();
    static_assert(LINE_KIND != VIRTUAL_KIND);
    static_assert(DispatcherRegistry::object_type_of(LINE_KIND) == ObjectType::Interrupt);
    static_assert(DispatcherRegistry::object_type_of(VIRTUAL_KIND) == ObjectType::Interrupt);
    static_assert(DispatcherRegistry::is_a<InterruptDispatcher>(LINE_KIND));
    static_assert(DispatcherRegistry::is_a<InterruptDispatcher>(VIRTUAL_KIND));
    static_assert(!DispatcherRegistry::is_a<VirtualInterruptDispatcher>(LINE_KIND));
    static_assert(!DispatcherRegistry::CONTAINS<InterruptDispatcher>);
    static_assert(RegisteredDispatcher<InterruptDispatcher>);

    // A plain reference is no holder, and does not become one by conversion.
    static_assert(!std::is_constructible_v<KernelHandle<VmoDispatcher>, ustl::Arc<VmoDispatcher>>);
    static_assert(!std::is_constructible_v<KernelHandle<Dispatcher>, ustl::Arc<VmoDispatcher>>);
    static_assert(!std::is_constructible_v<KernelHandle<VmoDispatcher>, VmoDispatcher *>);
    static_assert(!std::is_copy_constructible_v<KernelHandle<VmoDispatcher>>);
    static_assert(!std::is_constructible_v<KernelHandle<VmoDispatcher>, KernelHandle<Dispatcher>>);
    static_assert(std::is_constructible_v<KernelHandle<Dispatcher>, KernelHandle<VmoDispatcher>>);
    static_assert(RegisteredDispatcher<PortDispatcher>);
    static_assert(!RegisteredDispatcher<int>);

    static_assert(!std::is_polymorphic_v<Dispatcher>);
    static_assert(!std::is_polymorphic_v<VmoDispatcher>);
    static_assert(!std::is_polymorphic_v<ChannelDispatcher>);
    static_assert(!std::is_polymorphic_v<EventRingDispatcher>);
    static_assert(!std::is_polymorphic_v<PortDispatcher>);
    static_assert(!std::is_polymorphic_v<InterruptDispatcher>);
    static_assert(!std::is_polymorphic_v<InterruptEventDispatcher>);
    static_assert(!std::is_polymorphic_v<VirtualInterruptDispatcher>);

    KTEST(Dispatcher, TypePredicatesAndNonOwningCasts) {
        KernelHandle<VmoDispatcher> made;
        Rights rights = Rights::None;
        ASSERT_EQ(VmoDispatcher::create_resident(PAGE_SIZE, made, rights), Status::Ok);

        ustl::Arc<Dispatcher> base = made.dispatcher();
        made.reset();
        ASSERT_TRUE(static_cast<bool>(base));
        EXPECT_EQ(base.use_count(), 1u);

        EXPECT_EQ(base->type(), ObjectType::Vmo);
        EXPECT_TRUE(base->is<VmoDispatcher>());
        EXPECT_FALSE(base->is<PortDispatcher>());

        Dispatcher const &const_ref = *base;
        auto const *as_vmo = const_ref.as<VmoDispatcher>();
        EXPECT_NE(as_vmo, nullptr);
        EXPECT_EQ(static_cast<void const *>(as_vmo), static_cast<void const *>(base.as_ptr()));
        EXPECT_EQ(const_ref.as<PortDispatcher>(), nullptr);

        auto *as_vmo_mut = base->as_mut<VmoDispatcher>();
        EXPECT_EQ(static_cast<void *>(as_vmo_mut), static_cast<void *>(base.as_ptr_mut()));
        EXPECT_EQ(base->as_mut<PortDispatcher>(), nullptr);
        EXPECT_EQ(base.use_count(), 1u);
    }

    KTEST(Dispatcher, DowncastLvalueAndRvalueRefcounts) {
        ustl::Arc<Dispatcher> empty;
        EXPECT_FALSE(static_cast<bool>(Dispatcher::downcast<VmoDispatcher>(empty)));
        EXPECT_FALSE(static_cast<bool>(Dispatcher::downcast<VmoDispatcher>(ustl::move(empty))));

        KernelHandle<VmoDispatcher> made;
        Rights rights = Rights::None;
        ASSERT_EQ(VmoDispatcher::create_resident(PAGE_SIZE, made, rights), Status::Ok);

        ustl::Arc<Dispatcher> base = made.dispatcher();
        made.reset();
        ASSERT_EQ(base.use_count(), 1u);

        EXPECT_FALSE(static_cast<bool>(Dispatcher::downcast<PortDispatcher>(base)));
        EXPECT_EQ(base.use_count(), 1u);

        {
            auto typed = Dispatcher::downcast<VmoDispatcher>(base);
            ASSERT_TRUE(static_cast<bool>(typed));
            EXPECT_EQ(base.use_count(), 2u);
            EXPECT_EQ(typed.use_count(), 2u);
        }
        EXPECT_EQ(base.use_count(), 1u);

        // Failed rvalue downcast leaves the source reference intact.
        auto wrong = Dispatcher::downcast<PortDispatcher>(ustl::move(base));
        EXPECT_FALSE(static_cast<bool>(wrong));
        ASSERT_TRUE(static_cast<bool>(
            base)); // NOLINT(bugprone-use-after-move) -- failed downcast leaves source intact
        EXPECT_EQ(base.use_count(), 1u);

        // Successful rvalue downcast transfers ownership with zero refcount churn.
        auto moved = Dispatcher::downcast<VmoDispatcher>(ustl::move(base));
        EXPECT_FALSE(static_cast<bool>(
            base)); // NOLINT(bugprone-use-after-move) -- verifies moved-from Arc is empty
        ASSERT_TRUE(static_cast<bool>(moved));
        EXPECT_EQ(moved.use_count(), 1u);
    }

    KTEST(Dispatcher, HandleTableTypeAndRightsOrdering) {
        auto table = ustl::Arc<HandleTable>::adopt(new (mm::ALLOC_KERNEL) HandleTable());
        ASSERT_TRUE(static_cast<bool>(table));

        KernelHandle<VmoDispatcher> made;
        Rights rights = Rights::None;
        ASSERT_EQ(VmoDispatcher::create_resident(PAGE_SIZE, made, rights), Status::Ok);
        auto handle = Handle::make(ustl::move(made), Rights::Basic, Handle::Charge::Nobody);
        ASSERT_TRUE(static_cast<bool>(handle));
        auto const uandle = table->add(ustl::move(handle));

        // BadType takes precedence over AccessDenied.
        ustl::Arc<PortDispatcher> port;
        EXPECT_EQ(table->get_dispatcher(uandle, Rights::Write, &port), Status::BadType);
        EXPECT_FALSE(static_cast<bool>(port));

        // Correct type with missing right yields AccessDenied.
        ustl::Arc<VmoDispatcher> vmo;
        EXPECT_EQ(table->get_dispatcher(uandle, Rights::Write, &vmo), Status::AccessDenied);
        EXPECT_FALSE(static_cast<bool>(vmo));

        // remove_as<Wrong> leaves the handle in the table.
        ustl::Box<Handle> removed;
        EXPECT_EQ(table->remove_as<PortDispatcher>(uandle, &removed), Status::BadType);
        EXPECT_FALSE(static_cast<bool>(removed));

        EXPECT_EQ(table->remove_as<VmoDispatcher>(uandle, &removed), Status::Ok);
        EXPECT_TRUE(static_cast<bool>(removed));
    }

    KTEST(Dispatcher, StaticLifecycleDispatch) {
        // Default no-op hooks on a plain solo dispatcher (VmoDispatcher).
        {
            KernelHandle<VmoDispatcher> made;
            Rights rights = Rights::None;
            ASSERT_EQ(VmoDispatcher::create_resident(PAGE_SIZE, made, rights), Status::Ok);
            ustl::Arc<Dispatcher> base = made.dispatcher();
            EXPECT_EQ(base->related_koid(), 0u);
            EXPECT_FALSE(static_cast<bool>(base->mint_target()));
            made.reset();
        }

        // Peered dispatcher (ChannelDispatcher): related_koid + on_zero_handles peer notification.
        {
            KernelHandle<ChannelDispatcher> end0;
            KernelHandle<ChannelDispatcher> end1;
            Rights rights = Rights::None;
            ASSERT_EQ(ChannelDispatcher::create(&end0, &end1, &rights), Status::Ok);

            ustl::Arc<Dispatcher> base0 = end0.dispatcher();
            ustl::Arc<Dispatcher> base1 = end1.dispatcher();
            EXPECT_EQ(base0->related_koid(), base1->koid());
            EXPECT_EQ(base1->related_koid(), base0->koid());

            end0.reset();
            EXPECT_TRUE(!!(base1->signals() & Signals::PeerClosed));
        }

        // EventRingDispatcher: mint_target + related_koid + teardown on_zero_handles.
        {
            KernelHandle<EndpointDispatcher> endpoint_kh;
            Rights ep_rights = Rights::None;
            ASSERT_EQ(EndpointDispatcher::create(&endpoint_kh, &ep_rights), Status::Ok);
            auto endpoint = endpoint_kh.dispatcher();

            KernelHandle<VmoDispatcher> vmo_kh;
            Rights vmo_rights = Rights::None;
            ASSERT_EQ(VmoDispatcher::create_resident(PAGE_SIZE, vmo_kh, vmo_rights), Status::Ok);
            auto backing_vmo = vmo_kh.dispatcher()->paged();

            u64 torn_down_id = 0;
            KernelHandle<EventRingDispatcher> ring_kh;
            Rights ring_rights = Rights::None;
            ASSERT_EQ(EventRingDispatcher::create(
                          42u, ustl::move(endpoint_kh), backing_vmo,
                          [](void *const ctx, u64 const ring_id) -> void {
                              *static_cast<u64 *>(ctx) = ring_id;
                          },
                          &torn_down_id, &ring_kh, &ring_rights),
                      Status::Ok);

            ustl::Arc<Dispatcher> ring_base = ring_kh.dispatcher();
            EXPECT_EQ(ring_base->related_koid(), endpoint->koid());
            auto target = ring_base->mint_target();
            ASSERT_TRUE(static_cast<bool>(target));
            EXPECT_EQ(target->koid(), endpoint->koid());

            ring_kh.reset();
            EXPECT_EQ(torn_down_id, 42u);
        }

        // VirtualInterruptDispatcher: static InterruptDispatcher dispatch through Dispatcher base.
        {
            KernelHandle<InterruptDispatcher> irq_kh;
            Rights irq_rights = Rights::None;
            ASSERT_EQ(
                VirtualInterruptDispatcher::create(&irq_kh, &irq_rights, InterruptOptions::Virtual),
                Status::Ok);
            ustl::Arc<Dispatcher> irq_base = irq_kh.dispatcher();
            auto *const irq = irq_base->as_mut<InterruptDispatcher>();
            ASSERT_NE(irq, nullptr);
            ASSERT_EQ(irq->trigger(12345), Status::Ok);
            Instant ts = 0;
            ASSERT_EQ(irq->wait(&ts), Status::Ok);
            EXPECT_EQ(ts, 12345);
            EXPECT_NE(irq_base->as<VirtualInterruptDispatcher>(), nullptr);
            EXPECT_EQ(irq_base->as<InterruptEventDispatcher>(), nullptr);
            irq_kh.reset();
            EXPECT_EQ(irq->wait(&ts), Status::Cancelled);
        }
    }

    /// Two ends of a channel: the second sees PeerClosed when, and only when, the first has lost its
    /// last holder.
    struct Ends {
        KernelHandle<ChannelDispatcher> held;
        KernelHandle<ChannelDispatcher> witness;
        Rights rights = Rights::None;

        [[nodiscard]]
        auto make() -> bool {
            return ChannelDispatcher::create(&held, &witness, &rights) == Status::Ok;
        }

        [[nodiscard]]
        auto first_is_gone() -> bool {
            return !!(witness.dispatcher()->signals() & Signals::PeerClosed);
        }
    };

    KTEST(Dispatcher, TheKernelsHolderIsCountedLikeAHandle) {
        Ends ends;
        ASSERT_TRUE(ends.make(), "make a channel");
        auto end = ends.held.dispatcher();
        EXPECT_EQ(end->handle_count(), 1u, "a new object has its creator's holder");

        auto second = Handle::make_from_existing(end, ends.rights, Handle::Charge::Nobody);
        ASSERT_TRUE(static_cast<bool>(second), "one more handle");
        EXPECT_EQ(end->handle_count(), 2u);

        ends.held.reset();
        EXPECT_FALSE(ends.first_is_gone(), "a handle is left: the object has not lost its holder");
        second.reset();
        EXPECT_TRUE(ends.first_is_gone(), "the last holder goes, and the object is told");
        EXPECT_EQ(end->handle_count(), 0u);
        EXPECT_FALSE(
            static_cast<bool>(Handle::make_from_existing(end, ends.rights, Handle::Charge::Nobody)),
            "an object that lost its last holder gets no other");
    }

    KTEST(Dispatcher, AHandleDroppedOnAFailureLeavesALiveObjectAlone) {
        Ends ends;
        ASSERT_TRUE(ends.make(), "make a channel");
        auto const live = Handle::make(ustl::move(ends.held), ends.rights, Handle::Charge::Nobody);
        ASSERT_TRUE(static_cast<bool>(live), "the kernel's holder becomes a handle");
        EXPECT_EQ(live->dispatcher()->handle_count(), 1u, "in its place, not beside it");

        // What bti_pin and uandle_duplicate do when the value cannot be written out.
        {
            auto const copy = Handle::clone(*live, ends.rights);
            auto const other = Handle::make_from_existing(live->dispatcher(), ends.rights);
            EXPECT_EQ(live->dispatcher()->handle_count(), 3u);
        }
        EXPECT_EQ(live->dispatcher()->handle_count(), 1u);
        EXPECT_FALSE(ends.first_is_gone(), "the object is not told of them");
    }

    KTEST(Dispatcher, AMovedHolderIsOneHolder) {
        Ends ends;
        ASSERT_TRUE(ends.make(), "make a channel");
        auto end = ends.held.dispatcher();
        KernelHandle<Dispatcher> wider = ustl::move(ends.held);
        EXPECT_EQ(end->handle_count(), 1u);
        KernelHandle<Dispatcher> target;
        target = ustl::move(wider);
        EXPECT_EQ(end->handle_count(), 1u);
        EXPECT_FALSE(ends.first_is_gone());
        target = {};
        EXPECT_TRUE(ends.first_is_gone(), "an assignment over the last holder drops it");
    }
} // namespace
} // namespace ours
