/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
//
// HandleRevoke: a badge on an object handle and its revocation, at the handle table, with a VMO as
// the object (.agents/tasks/capability-merge/DESIGN.md, step 1). The system calls above it are
// checked by the shell. Two tables stand for two processes: the server mints and keeps a handle
// with Destroy, and gives the client a copy without it.
#include <ours/mm/alloc_flags.hpp>
#include <ours/object/endpoint_dispatcher.hpp>
#include <ours/object/event_ring_dispatcher.hpp>
#include <ours/object/handle.hpp>
#include <ours/object/handle_table.hpp>
#include <ours/object/port_dispatcher.hpp>
#include <ours/object/vmo_dispatcher.hpp>
#include <ours/port.hpp>
#include <ours/task/thread.hpp>

#include <heap/new.hpp>
#include <ktest/ktest.hpp>

namespace ours {
namespace {
    using object::Dispatcher;
    using object::EndpointDispatcher;
    using object::EventRingDispatcher;
    using object::Handle;
    using object::HandleTable;
    using object::KernelHandle;
    using object::PortDispatcher;
    using object::PortObserver;
    using object::RevocationTarget;
    using object::SignalObserver;
    using object::VmoDispatcher;

    constexpr auto MINTED = Rights::Basic | Rights::Io | Rights::Destroy;
    constexpr auto GIVEN = Rights::Basic | Rights::Io;

    /// Counts how a wait ended.
    class CountingObserver final: public SignalObserver {
      public:
        auto on_match(Signals const) -> void override {
            matched += 1;
        }

        auto on_cancel(Signals const) -> void override {
            cancelled += 1;
        }

        u32 matched = 0;
        u32 cancelled = 0;
    };

    struct Rig {
        ustl::Arc<HandleTable> server;
        ustl::Arc<HandleTable> client;
        /// The server's own handle: unbadged, every right a VMO's first handle has.
        ours::Uandle vmo = ours::Uandle::Invalid;

        [[nodiscard]]
        auto make() -> bool {
            server = ustl::Arc<HandleTable>::adopt(new (mm::ALLOC_KERNEL) HandleTable());
            client = ustl::Arc<HandleTable>::adopt(new (mm::ALLOC_KERNEL) HandleTable());
            KernelHandle<VmoDispatcher> made;
            Rights rights = Rights::None;
            if (!server || !client ||
                VmoDispatcher::create_resident(PAGE_SIZE, made, rights) != Status::Ok) {
                return false;
            }
            auto handle = Handle::make(ustl::move(made), rights, Handle::Charge::Nobody);
            if (!handle) {
                return false;
            }
            vmo = server->add(ustl::move(handle));
            return true;
        }

        [[nodiscard]]
        auto mint(ours::Uandle const source, Rights const mask, u64 const badge,
                  ours::Uandle *const out) -> Status {
            ustl::Box<Handle> handle;
            auto const status = server->mint(source, mask, badge, &handle);
            if (status == Status::Ok) {
                *out = server->add(ustl::move(handle));
            }
            return status;
        }

        /// A copy of the server's |source| with |rights|, in the client's table.
        [[nodiscard]]
        auto give(ours::Uandle const source, Rights const rights) -> ours::Uandle {
            ustl::Box<Handle> handle;
            if (server->duplicate(source, rights, &handle) != Status::Ok) {
                return ours::Uandle::Invalid;
            }
            return client->add(ustl::move(handle));
        }
    };

    [[nodiscard]]
    auto use(HandleTable &table, ours::Uandle const value) -> Status {
        ustl::Arc<VmoDispatcher> found;
        return table.get_dispatcher<VmoDispatcher>(value, Rights::Read, &found);
    }

    [[nodiscard]]
    auto revoke(HandleTable &table, ours::Uandle const value) -> Status {
        RevocationTarget target;
        if (auto const status = table.get_revocable(value, &target); status != Status::Ok) {
            return status;
        }
        return target.revoke();
    }

    [[nodiscard]]
    auto rights_of(HandleTable &table, ours::Uandle const value) -> Rights {
        ustl::Arc<Dispatcher> found;
        Rights rights = Rights::None;
        auto _ = table.get_untyped(value, &found, &rights);
        return rights;
    }

    KTEST(HandleRevoke, AMintStampsABadgeAndGivesNoMint) {
        Rig rig;
        ASSERT_TRUE(rig.make(), "make two tables and a VMO");

        auto badged = ours::Uandle::Invalid;
        ASSERT_TRUE(rig.mint(rig.vmo, MINTED | Rights::Mint, 7, &badged) == Status::Ok, "mint");
        EXPECT_TRUE(rights_of(*rig.server, badged) == MINTED, "Mint does not survive a badge");

        auto other = ours::Uandle::Invalid;
        EXPECT_TRUE(rig.mint(badged, Rights::SameRights, 9, &other) == Status::AccessDenied,
                    "a badged handle is not badged again");
        auto const no_mint = rig.give(rig.vmo, Rights::Basic | Rights::Io);
        ustl::Box<Handle> refused;
        EXPECT_TRUE(rig.client->mint(no_mint, Rights::SameRights, 9, &refused) ==
                        Status::AccessDenied,
                    "a badge needs Mint");
        auto const no_duplicate = rig.give(rig.vmo, Rights::Read);
        EXPECT_TRUE(rig.client->mint(no_duplicate, Rights::SameRights, 0, &refused) ==
                        Status::AccessDenied,
                    "a plain copy needs Duplicate");
        EXPECT_TRUE(rig.mint(rig.vmo, Rights::SameRights | Rights::Read, 9, &other) ==
                        Status::InvArgs,
                    "SameRights stands alone");
        EXPECT_TRUE(rig.mint(ours::Uandle::Invalid, Rights::SameRights, 9, &other) ==
                        Status::BadHandle,
                    "no source");

        auto copy = ours::Uandle::Invalid;
        ASSERT_TRUE(rig.mint(badged, Rights::SameRights, 0, &copy) == Status::Ok, "copy");
        ASSERT_TRUE(revoke(*rig.server, badged) == Status::Ok, "revoke");
        EXPECT_TRUE(use(*rig.server, copy) == Status::BadHandle, "a copy keeps the badge");
    }

    KTEST(HandleRevoke, RevokingCutsOffEveryHandleOfTheBadgeAndNoOther) {
        Rig rig;
        ASSERT_TRUE(rig.make(), "make two tables and a VMO");
        auto seven = ours::Uandle::Invalid;
        auto eight = ours::Uandle::Invalid;
        ASSERT_TRUE(rig.mint(rig.vmo, MINTED, 7, &seven) == Status::Ok, "mint badge 7");
        ASSERT_TRUE(rig.mint(rig.vmo, MINTED, 8, &eight) == Status::Ok, "mint badge 8");
        auto const given = rig.give(seven, GIVEN);
        ASSERT_TRUE(use(*rig.client, given) == Status::Ok, "the client's copy works");

        EXPECT_TRUE(revoke(*rig.client, given) == Status::AccessDenied, "revoking needs Destroy");
        EXPECT_TRUE(revoke(*rig.server, rig.vmo) == Status::InvArgs, "nothing to revoke");
        ASSERT_TRUE(revoke(*rig.server, seven) == Status::Ok, "revoke badge 7");

        EXPECT_TRUE(use(*rig.server, seven) == Status::BadHandle, "the server's badged handle");
        EXPECT_TRUE(use(*rig.client, given) == Status::BadHandle, "the client's copy");
        ustl::Box<Handle> refused;
        EXPECT_TRUE(rig.client->duplicate(given, Rights::SameRights, &refused) == Status::BadHandle,
                    "no copy of a revoked handle");
        EXPECT_TRUE(revoke(*rig.server, seven) == Status::BadHandle, "revoked once");
        EXPECT_TRUE(use(*rig.server, rig.vmo) == Status::Ok, "the source is untouched");
        EXPECT_TRUE(use(*rig.server, eight) == Status::Ok, "another badge is untouched");

        EXPECT_TRUE(static_cast<bool>(rig.client->close(given)), "a revoked handle closes");
        EXPECT_TRUE(static_cast<bool>(rig.server->close(seven)), "a revoked handle closes");
    }

    KTEST(HandleRevoke, ARevokedHandleGivenAwayIsConsumedAndRefused) {
        Rig rig;
        ASSERT_TRUE(rig.make(), "make two tables and a VMO");
        auto badged = ours::Uandle::Invalid;
        ASSERT_TRUE(rig.mint(rig.vmo, MINTED, 7, &badged) == Status::Ok, "mint");
        auto const given = rig.give(badged, GIVEN);
        ASSERT_TRUE(revoke(*rig.server, badged) == Status::Ok, "revoke");

        EXPECT_TRUE(!rig.client->remove(given), "nothing is handed out");
        EXPECT_TRUE(!rig.client->close(given), "and the value is gone");

        ustl::Box<Handle> taken[1];
        EXPECT_TRUE(rig.server->remove_for_transfer(&badged, 1, nullptr, taken) ==
                        Status::BadHandle,
                    "a write refuses it");
        EXPECT_TRUE(static_cast<bool>(taken[0]), "and takes it, as it takes every handle");
    }

    KTEST(HandleRevoke, RevokingEndsTheWaitsMadeThroughTheBadgeOnly) {
        Rig rig;
        ASSERT_TRUE(rig.make(), "make two tables and a VMO");
        auto badged = ours::Uandle::Invalid;
        ASSERT_TRUE(rig.mint(rig.vmo, MINTED, 7, &badged) == Status::Ok, "mint");
        auto const given = rig.give(badged, GIVEN);

        KernelHandle<PortDispatcher> port;
        Rights port_rights = Rights::None;
        ASSERT_TRUE(PortDispatcher::create(PortCreateOptions::None, &port, &port_rights) ==
                        Status::Ok,
                    "make a port");
        auto port_ref = port.dispatcher();
        auto port_handle = Handle::make(ustl::move(port), port_rights, Handle::Charge::Nobody);
        ASSERT_TRUE(static_cast<bool>(port_handle), "make the port's handle");
        auto const port_value = rig.client->add(ustl::move(port_handle));

        CountingObserver through_given;
        CountingObserver through_source;
        ustl::Arc<Dispatcher> object;
        ASSERT_TRUE(rig.client->attach_observer(given, &through_given, Signals::User0, &object) ==
                        Status::Ok,
                    "wait through the client's copy");
        ASSERT_TRUE(rig.server->attach_observer(rig.vmo, &through_source, Signals::User0,
                                                &object) == Status::Ok,
                    "wait through the source");
        ASSERT_TRUE(rig.client->attach_port_observer(given, port_value, 1, Signals::User0,
                                                     WaitAsyncOptions::None) == Status::Ok,
                    "a port wait through the client's copy");

        ASSERT_TRUE(revoke(*rig.server, badged) == Status::Ok, "revoke");
        EXPECT_TRUE(through_given.cancelled == 1, "the badged wait ends");
        EXPECT_TRUE(through_source.cancelled == 0, "the other stays");

        object->update_state(Signals::None, Signals::User0);
        EXPECT_TRUE(through_given.matched == 0, "the ended wait hears nothing");
        EXPECT_TRUE(through_source.matched == 1, "the other hears the signal");
        PortPacket packet{};
        EXPECT_TRUE(port_ref->dequeue(time::Deadline::passed(), &packet) == Status::TimeOut,
                    "no packet");
        object->update_state(Signals::User0, Signals::None);
    }

    KTEST(HandleRevoke, AWaitThroughARevokedHandleIsRefusedThoughTheSignalIsUp) {
        // The window between a handle's lookup and its wait, in which another thread revokes the
        // badge: the lookup is behind us, so the object is what has to say no.
        Rig rig;
        ASSERT_TRUE(rig.make(), "make two tables and a VMO");
        KernelHandle<PortDispatcher> port;
        Rights rights = Rights::None;
        ASSERT_OK(PortDispatcher::create(PortCreateOptions::None, &port, &rights));
        auto badged = ours::Uandle::Invalid;
        ASSERT_OK(rig.mint(rig.vmo, MINTED, 7, &badged));
        ustl::Box<Handle> looked_up;
        ASSERT_OK(rig.server->duplicate(badged, Rights::SameRights, &looked_up));
        auto &object = *looked_up->dispatcher();
        object.update_state(Signals::None, Signals::User0);

        CountingObserver before;
        EXPECT_OK(object.attach_observer(&before, *looked_up, Signals::User0));
        EXPECT_EQ(before.matched, 1u, "the signal is up: a wait is told at once");

        ASSERT_OK(revoke(*rig.server, badged));
        CountingObserver after;
        EXPECT_EQ(object.attach_observer(&after, *looked_up, Signals::User0), Status::BadHandle);
        EXPECT_EQ(after.matched + after.cancelled, 0u, "a refused wait is told nothing");

        auto refused = ustl::Box<PortObserver>::from_raw(
            new (mm::ALLOC_KERNEL) PortObserver(port.dispatcher(), &object, 1, Signals::User0));
        ASSERT_TRUE(static_cast<bool>(refused), "make a port's observer");
        EXPECT_EQ(object.attach_port_observer(refused.as_ptr_mut(), *port.dispatcher(), *looked_up,
                                              Signals::User0),
                  Status::BadHandle);
        PortPacket packet{};
        EXPECT_EQ(port.dispatcher()->dequeue(time::Deadline::passed(), &packet), Status::TimeOut,
                  "the port stays empty");
        object.update_state(Signals::User0, Signals::None);
    }

    /// Revokes the badge of a handle while another CPU keeps starting waits through it, on an object
    /// whose signal is up.
    struct RevokeRace {
        ustl::Box<Handle> handle;
        ustl::Arc<PortDispatcher> port;
        std::atomic<bool> is_running{false};
        std::atomic<bool> is_revoked{false};
        /// Waits that were started after the revocation was over, and accepted.
        std::atomic<u32> late{0};
    };

    auto waits_routine(void *const arg) -> i32 {
        auto &race = *static_cast<RevokeRace *>(arg);
        auto &object = *race.handle->dispatcher();
        for (;;) {
            auto const was_revoked = race.is_revoked.load(std::memory_order_acquire);
            auto *const observer =
                new (mm::ALLOC_KERNEL) PortObserver(race.port, &object, 1, Signals::User0);
            if (observer == nullptr) {
                return -1;
            }
            auto const status =
                object.attach_port_observer(observer, *race.port, *race.handle, Signals::User0);
            if (status == Status::Ok) {
                if (was_revoked) {
                    race.late.fetch_add(1, std::memory_order_relaxed);
                }
                // Queued at once, and the observer goes with its packet.
                PortPacket packet{};
                auto _ = race.port->dequeue(time::Deadline::passed(), &packet);
            } else {
                auto const refused = ustl::Box<PortObserver>::from_raw(observer);
            }
            race.is_running.store(true, std::memory_order_release);
            if (was_revoked) {
                return status == Status::BadHandle ? 0 : -1;
            }
        }
    }

    KTEST(HandleRevoke, NoWaitGetsThroughOnceARevocationIsOver) {
        constexpr usize ROUNDS = 100;
        for (usize round = 0; round < ROUNDS; ++round) {
            Rig rig;
            ASSERT_TRUE(rig.make(), "make two tables and a VMO");
            KernelHandle<PortDispatcher> port;
            Rights rights = Rights::None;
            ASSERT_OK(PortDispatcher::create(PortCreateOptions::None, &port, &rights));
            auto badged = ours::Uandle::Invalid;
            ASSERT_OK(rig.mint(rig.vmo, MINTED, 7, &badged));
            RevokeRace race;
            race.port = port.dispatcher();
            ASSERT_OK(rig.server->duplicate(badged, Rights::SameRights, &race.handle));
            race.handle->dispatcher()->update_state(Signals::None, Signals::User0);

            auto *const thread =
                task::Thread::spawn("revoke-race", waits_routine, &race, task::DEFAULT_PRIORITY);
            ASSERT_NONNULL(thread, "start the waiting thread");
            auto _ = thread->resume();
            while (!race.is_running.load(std::memory_order_acquire)) {
                task::Thread::Current::yield();
            }
            auto const revoked = revoke(*rig.server, badged);
            race.is_revoked.store(true, std::memory_order_release);
            i32 answer = -1;
            auto const joined = thread->join(&answer, time::Deadline::infinite());
            ASSERT_OK(joined);
            EXPECT_OK(revoked);
            EXPECT_EQ(answer, 0, "the first wait started after the revocation is refused");
            EXPECT_EQ(race.late.load(), 0u);
            PortPacket packet{};
            EXPECT_EQ(race.port->dequeue(time::Deadline::passed(), &packet), Status::TimeOut);
            race.handle->dispatcher()->update_state(Signals::User0, Signals::None);
        }
    }

    KTEST(HandleRevoke, MintingARingYieldsItsEndpointAndClosingRunsTeardown) {
        auto table = ustl::Arc<HandleTable>::adopt(new (mm::ALLOC_KERNEL) HandleTable());
        ASSERT_TRUE(static_cast<bool>(table), "make a handle table");

        KernelHandle<VmoDispatcher> vmo;
        Rights vmo_rights = Rights::None;
        ASSERT_TRUE(VmoDispatcher::create_resident(PAGE_SIZE, vmo, vmo_rights) == Status::Ok,
                    "make backing VMO");

        KernelHandle<EndpointDispatcher> endpoint;
        Rights endpoint_rights = Rights::None;
        ASSERT_TRUE(EndpointDispatcher::create(&endpoint, &endpoint_rights) == Status::Ok,
                    "make ring endpoint");
        auto const endpoint_koid = endpoint.dispatcher()->koid();

        u64 torn_down_id = 0;
        u32 teardown_count = 0;
        struct TeardownState {
            u64 *id;
            u32 *count;
        } state{&torn_down_id, &teardown_count};
        auto const on_teardown = [](void *const ctx, u64 const id) -> void {
            auto *const s = static_cast<TeardownState *>(ctx);
            *s->id = id;
            *s->count += 1;
        };

        constexpr u64 RING_ID = 0x1'0000'0003ull;
        KernelHandle<EventRingDispatcher> ring;
        Rights ring_rights = Rights::None;
        ASSERT_TRUE(EventRingDispatcher::create(RING_ID, ustl::move(endpoint),
                                                vmo.dispatcher()->paged(), on_teardown, &state,
                                                &ring, &ring_rights) == Status::Ok,
                    "make ring dispatcher");
        EXPECT_TRUE(ring.dispatcher()->related_koid() == endpoint_koid,
                    "ring relates to its endpoint");

        auto ring_handle = Handle::make(ustl::move(ring), ring_rights, Handle::Charge::Nobody);
        ASSERT_TRUE(static_cast<bool>(ring_handle), "make ring handle");
        auto const ring_val = table->add(ustl::move(ring_handle));

        // Duplicating a ring handle keeps the receiving end.
        ustl::Box<Handle> dup_box;
        ASSERT_TRUE(table->duplicate(ring_val, Rights::SameRights, &dup_box) == Status::Ok,
                    "duplicate ring");
        auto const dup_val = table->add(ustl::move(dup_box));
        ustl::Arc<EventRingDispatcher> found_ring;
        EXPECT_TRUE(table->get_dispatcher<EventRingDispatcher>(dup_val, Rights::Read,
                                                               &found_ring) == Status::Ok,
                    "duplicate is still a ring");

        // Minting from a ring handle, badged or unbadged, yields its endpoint.
        ustl::Box<Handle> badged_box;
        ASSERT_TRUE(table->mint(ring_val, Rights::Write | Rights::Destroy, 42, &badged_box) ==
                        Status::Ok,
                    "mint badged endpoint from ring");
        auto const badged_val = table->add(ustl::move(badged_box));
        ustl::Arc<EndpointDispatcher> found_ep;
        EXPECT_TRUE(table->get_dispatcher<EndpointDispatcher>(badged_val, Rights::Write,
                                                              &found_ep) == Status::Ok,
                    "badged mint yields endpoint");
        EXPECT_TRUE(found_ep->koid() == endpoint_koid, "minted handle names the ring's endpoint");
        EXPECT_TRUE(table->get_dispatcher<EventRingDispatcher>(badged_val, Rights::Read,
                                                               &found_ring) == Status::BadType,
                    "minted endpoint is not a ring");

        ustl::Box<Handle> plain_box;
        ASSERT_TRUE(table->mint(ring_val, Rights::Write, 0, &plain_box) == Status::Ok,
                    "mint unbadged endpoint from ring");
        auto const plain_val = table->add(ustl::move(plain_box));
        EXPECT_TRUE(table->get_dispatcher<EndpointDispatcher>(plain_val, Rights::Write,
                                                              &found_ep) == Status::Ok,
                    "unbadged mint also yields endpoint");

        // Unbadged ring handles refuse revocation (D7).
        EXPECT_TRUE(revoke(*table, ring_val) == Status::InvArgs, "unbadged ring refuses revoke");

        // Closing the receiving ring handles tears down the ring even while minted endpoint handles
        // remain open (D2).
        EXPECT_TRUE(static_cast<bool>(table->close(dup_val)), "close duplicate ring handle");
        EXPECT_TRUE(teardown_count == 0, "teardown waits for the last ring handle");
        EXPECT_TRUE(static_cast<bool>(table->close(ring_val)), "close last ring handle");
        EXPECT_TRUE(teardown_count == 1 && torn_down_id == RING_ID,
                    "last ring handle runs teardown while endpoints stay alive");
        EXPECT_TRUE(table->get_dispatcher<EndpointDispatcher>(badged_val, Rights::Write,
                                                              &found_ep) == Status::Ok,
                    "endpoint handle stays valid after ring closes");
    }
} // namespace
} // namespace ours
