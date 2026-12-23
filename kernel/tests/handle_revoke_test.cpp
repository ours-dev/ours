/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
//
// HandleRevoke: a badge on an object handle and its revocation, at the handle table, with a VMO as
// the object (.agents/tasks/capability-merge/DESIGN.md, step 1). The system calls above it are
// checked by the shell. Two tables stand for two processes: the server mints and keeps a handle
// with Destroy, and gives the client a copy without it.
#include <ours/mm/alloc_flags.hpp>
#include <ours/object/handle.hpp>
#include <ours/object/handle_table.hpp>
#include <ours/object/port_dispatcher.hpp>
#include <ours/object/vmo_dispatcher.hpp>
#include <ours/port.hpp>

#include <heap/new.hpp>
#include <ktest/ktest.hpp>

namespace ours {
namespace {
    using object::Dispatcher;
    using object::Handle;
    using object::HandleTable;
    using object::KernelHandle;
    using object::PortDispatcher;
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
            auto handle = Handle::make_uncharged(made.release(), rights);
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
        auto port_handle = Handle::make_uncharged(port.release(), port_rights);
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
        EXPECT_TRUE(port_ref->dequeue(Instant{}, &packet) == Status::TimeOut, "no packet");
        object->update_state(Signals::User0, Signals::None);
    }
} // namespace
} // namespace ours
