/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#include <ours/cpu.hpp>
#include <ours/cpu_mask.hpp>
#include <ours/event_ring.hpp>
#include <ours/interrupt.hpp>
#include <ours/irq/mod.hpp>
#include <ours/lockdep.hpp>
#include <ours/mm/alloc_flags.hpp>
#include <ours/object/endpoint_dispatcher.hpp>
#include <ours/object/event_ring_dispatcher.hpp>
#include <ours/object/handle.hpp>
#include <ours/object/handle_table.hpp>
#include <ours/object/interrupt_dispatcher.hpp>
#include <ours/object/interrupt_event_dispatcher.hpp>
#include <ours/object/port_dispatcher.hpp>
#include <ours/object/timer_dispatcher.hpp>
#include <ours/object/virtual_interrupt_dispatcher.hpp>
#include <ours/object/vmo_dispatcher.hpp>
#include <ours/platform/pc/isa.hpp>
#include <ours/rights.hpp>
#include <ours/signals.hpp>
#include <ours/status.hpp>
#include <ours/sync/event.hpp>
#include <ours/task/auto_preempt_disabler.hpp>
#include <ours/task/scheduler.hpp>
#include <ours/task/thread.hpp>
#include <ours/time/clock.hpp>
#include <ours/types.hpp>
#include <ours/vmo.hpp>

#include <array>
#include <atomic>
#include <utility>

#include <arch/spin_hint.hpp>
#include <heap/new.hpp>
#include <kernel/kernel/irq/mod_test_access.hpp>
#include <ktest/ktest.hpp>
#include <ktest/thread_group.hpp>
#include <logz4/log.hpp>
#include <ustl/option.hpp>

namespace ours {
namespace {
    using object::Dispatcher;
    using object::EndpointDispatcher;
    using object::EventRingDispatcher;
    using object::Handle;
    using object::HandleTable;
    using object::InterruptDispatcher;
    using object::InterruptEventDispatcher;
    using object::KernelHandle;
    using object::PortDispatcher;
    using object::VirtualInterruptDispatcher;
    using object::VmoDispatcher;
    using task::Thread;

    constexpr KoId SERVER_DOMAIN = 0xE710'0001ull;
    constexpr KoId CLIENT_DOMAIN = 0xE710'0002ull;

    using SharedPage = SharedRingPage<EVENT_RING_CAPACITY>;

    /// What event_ring_create does, short of the handles, with where the kernel sees the queues.
    auto make_ring(ustl::Arc<HandleTable> receiver, EventRingCreateOptions const options,
                   KernelHandle<EventRingDispatcher> *const ring, Rights *const ring_rights,
                   KernelHandle<VmoDispatcher> *const memory, Rights *const memory_rights,
                   SharedPage **const page) -> Status {
        auto made = EventRingDispatcher::create(std::move(receiver), options);
        if (!made) {
            return made.unwrap_err();
        }
        *page = reinterpret_cast<SharedPage *>(&made->ring.dispatcher()->view().sq_ctrl());
        *ring = std::move(made->ring);
        *ring_rights = made->ring_rights;
        *memory = std::move(made->memory);
        *memory_rights = made->memory_rights;
        return Status::Ok;
    }

    /// What event_ring_enter does for a program whose handles are in |table|.
    auto enter_ring(ustl::Arc<HandleTable> table, ours::Uandle const handle, u32 const max_submit,
                    EventRingEnterOptions const options, Instant const deadline,
                    u32 *const submitted, u32 *const cq_ready) -> Status {
        ustl::Arc<EventRingDispatcher> ring;
        if (auto const status = table->get_dispatcher(handle, Rights::Read, &ring);
            status != Status::Ok) {
            return status;
        }
        EventRingDispatcher::Progress done;
        auto const status = ring->enter(std::move(table), handle, max_submit, options,
                                        time::Deadline::from_instant(deadline), &done);
        *submitted = done.num_submitted;
        *cq_ready = done.num_ready;
        return status;
    }

    auto enter_ring(ustl::Arc<HandleTable> table, ours::Uandle const handle, u32 const max_submit,
                    EventRingEnterOptions const options, u32 *const submitted, u32 *const cq_ready)
        -> Status {
        return enter_ring(std::move(table), handle, max_submit, options, INSTANT_INFINITE,
                          submitted, cq_ready);
    }

    /// Queues an interrupt's completion that no slot was set aside for.
    auto post_irq(HandleTable &table, ours::Uandle const handle, u64 const vector,
                  u64 const timestamp) -> Status {
        ustl::Arc<EventRingDispatcher> ring;
        if (auto const status = table.get_dispatcher(handle, Rights::Read, &ring);
            status != Status::Ok) {
            return status;
        }
        CompletionEntry cqe{.kind = CompletionKind::IrqFired,
                            .inline_size = sizeof(timestamp),
                            .sender_badge = vector};
        std::memcpy(cqe.payload.data(), &timestamp, sizeof(timestamp));
        return ring->post(cqe);
    }

    struct EchoReq {
        u64 lhs = 0;
        u64 rhs = 0;
    };

    struct EchoResp {
        u64 sum = 0;
        u64 echoed_badge = 0;
    };

    /// What a ring found on its completion queue.
    struct Answers {
        usize count = 0;
        std::array<CompletionEntry, EVENT_RING_CAPACITY> at{};
    };

    template <typename Endpoint>
    auto take_answers(Endpoint &ep) -> Answers {
        Answers got{};
        auto _ = ep.drain_cq(EVENT_RING_CAPACITY,
                             [&](CompletionEntry const &cqe) { got.at[got.count++] = cqe; });
        return got;
    }

    /// Handle tables for server and client test peers, plus helpers for creating rings,
    /// endpoints, and badged handles in kernel tests.
    struct DomainTables {
        ustl::Arc<HandleTable> server;
        ustl::Arc<HandleTable> client;

        ~DomainTables() {
            if (client) {
                auto _ = client->clean();
            }
            if (server) {
                auto _ = server->clean();
            }
        }

        auto open() -> Status {
            server = ustl::Arc<HandleTable>::adopt(new (mm::ALLOC_KERNEL) HandleTable());
            client = ustl::Arc<HandleTable>::adopt(new (mm::ALLOC_KERNEL) HandleTable());
            if (!server || !client) {
                return Status::NoMemory;
            }
            return Status::Ok;
        }

        [[nodiscard]]
        auto table_arc_for(KoId const domain) -> ustl::Arc<HandleTable> const & {
            return domain == SERVER_DOMAIN ? server : client;
        }

        [[nodiscard]]
        auto table_for(KoId const domain) -> HandleTable & {
            return domain == SERVER_DOMAIN ? *server : *client;
        }

        auto create_ring(KoId const domain, EventRingCreateOptions const options,
                         ours::Uandle *const ring_out, KernelHandle<VmoDispatcher> *const vmo_out,
                         Rights *const vmo_rights_out, SharedPage **const page_out) -> Status {
            KernelHandle<EventRingDispatcher> ring_kh;
            Rights ring_rights = Rights::None;
            if (auto const st = make_ring(table_arc_for(domain), options, &ring_kh, &ring_rights,
                                          vmo_out, vmo_rights_out, page_out);
                st != Status::Ok) {
                return st;
            }
            auto handle = Handle::make(std::move(ring_kh), ring_rights, Handle::Charge::Nobody);
            if (!handle) {
                return Status::NoResource;
            }
            *ring_out = table_for(domain).add(std::move(handle));
            return Status::Ok;
        }

        auto make_endpoint(KoId const domain, ours::Uandle *const out) -> Status {
            KernelHandle<EndpointDispatcher> made;
            Rights rights = Rights::None;
            if (auto const st = EndpointDispatcher::create(&made, &rights); st != Status::Ok) {
                return st;
            }
            auto handle = Handle::make(std::move(made), rights, Handle::Charge::Nobody);
            if (!handle) {
                return Status::NoResource;
            }
            *out = table_for(domain).add(std::move(handle));
            return Status::Ok;
        }

        auto make_virtual_irq(KoId const domain, Rights const rights_mask, ours::Uandle *const out)
            -> Status {
            KernelHandle<InterruptDispatcher> made;
            Rights rights = Rights::None;
            if (auto const st =
                    VirtualInterruptDispatcher::create(&made, &rights, InterruptOptions::Virtual);
                st != Status::Ok) {
                return st;
            }
            if (rights_mask != Rights::SameRights) {
                rights = rights & rights_mask;
            }
            auto handle = Handle::make(std::move(made), rights, Handle::Charge::Nobody);
            if (!handle) {
                return Status::NoResource;
            }
            *out = table_for(domain).add(std::move(handle));
            return Status::Ok;
        }

        auto make_physical_irq(KoId const domain, VIrqNum const line,
                               InterruptOptions const options, ours::Uandle *const out) -> Status {
            KernelHandle<InterruptDispatcher> made;
            Rights rights = Rights::None;
            if (auto const st = InterruptEventDispatcher::create(&made, &rights, line, options);
                st != Status::Ok) {
                return st;
            }
            auto handle = Handle::make(std::move(made), rights, Handle::Charge::Nobody);
            if (!handle) {
                return Status::NoResource;
            }
            *out = table_for(domain).add(std::move(handle));
            return Status::Ok;
        }

        /// Mints a badged handle from |source| in |from| and places a copy in |to|. If |kept| is
        /// non-null, keeps a revocable handle with `Rights::Destroy` in |from|.
        auto give(HandleTable &from, ours::Uandle const source, Rights const given_rights,
                  u64 const badge, HandleTable &to, ours::Uandle *const kept = nullptr)
            -> ours::Uandle {
            ustl::Box<Handle> minted;
            auto const mint_rights =
                kept != nullptr
                    ? (given_rights | Rights::Duplicate | Rights::Transfer | Rights::Destroy)
                    : given_rights;
            if (from.mint(source, mint_rights, badge, &minted) != Status::Ok) {
                return ours::Uandle::Invalid;
            }
            if (kept == nullptr) {
                return to.add(std::move(minted));
            }
            auto const own = from.add(std::move(minted));
            *kept = own;
            ustl::Box<Handle> dup;
            if (from.duplicate(own, given_rights, &dup) != Status::Ok) {
                return ours::Uandle::Invalid;
            }
            return to.add(std::move(dup));
        }

        auto revoke_badge(HandleTable &table, ours::Uandle const target_handle,
                          ours::Uandle const notify_ring = ours::Uandle::Invalid) -> Status {
            object::RevocationTarget target;
            if (auto const st = table.get_revocable(target_handle, &target); st != Status::Ok) {
                return st;
            }
            ustl::Arc<EventRingDispatcher> notify_disp;
            if (notify_ring != ours::Uandle::Invalid) {
                if (auto const st = table.get_dispatcher(notify_ring, Rights::Read, &notify_disp);
                    st != Status::Ok) {
                    return st;
                }
            }
            auto const badge = target.badge->value();
            auto const st = target.revoke();
            if (st != Status::Ok || !notify_disp) {
                return st;
            }
            return notify_disp->post(
                CompletionEntry{.kind = CompletionKind::BadgeRevoked, .sender_badge = badge});
        }
    };

    /// A server ring, and a client ring holding a badged send handle to its built-in endpoint:
    /// what every test of how a call ends starts from.
    struct CallPair {
        static constexpr u64 BADGE = 0xCA11'BAD6Eull;

        DomainTables tables{};
        ours::Uandle server_cap = ours::Uandle::Invalid;
        ours::Uandle client_cap = ours::Uandle::Invalid;
        ours::Uandle send = ours::Uandle::Invalid;
        KernelHandle<VmoDispatcher> server_vmo;
        KernelHandle<VmoDispatcher> client_vmo;
        SharedPage *server_page = nullptr;
        SharedPage *client_page = nullptr;

        auto open() -> Status {
            if (auto const st = tables.open(); st != Status::Ok) {
                return st;
            }
            Rights rights = Rights::None;
            if (auto const st = tables.create_ring(SERVER_DOMAIN, EventRingCreateOptions::None,
                                                   &server_cap, &server_vmo, &rights, &server_page);
                st != Status::Ok) {
                return st;
            }
            if (auto const st = tables.create_ring(CLIENT_DOMAIN, EventRingCreateOptions::None,
                                                   &client_cap, &client_vmo, &rights, &client_page);
                st != Status::Ok) {
                return st;
            }
            send = tables.give(*tables.server, server_cap, Rights::Write, BADGE, *tables.client);
            return send != ours::Uandle::Invalid ? Status::Ok : Status::NoResource;
        }

        [[nodiscard]]
        auto server() const {
            return ours::EventRingView{*server_page, server_cap};
        }

        [[nodiscard]]
        auto client() const {
            return ours::EventRingView{*client_page, client_cap};
        }

        /// Queues a call to |target|, answered on the client ring.
        [[nodiscard]]
        auto call(ours::Uandle const target, u32 const corr) const -> bool {
            return client()
                .push_sq(SubmissionEntry::make_send(target, client_cap, /*ordinal=*/1, corr,
                                                    EchoReq{.lhs = 1, .rhs = 2}))
                .has_value();
        }

        /// Returns how many queued entries the kernel took.
        static auto enter(ustl::Arc<HandleTable> const &table, ours::Uandle const ring) -> u32 {
            u32 submitted = 0;
            u32 cq_ready = 0;
            auto _ = enter_ring(table, ring, EVENT_RING_CAPACITY, EventRingEnterOptions::None,
                                &submitted, &cq_ready);
            return submitted;
        }

        [[nodiscard]]
        auto enter_server() const -> u32 {
            return enter(tables.server, server_cap);
        }

        [[nodiscard]]
        auto enter_client() const -> u32 {
            return enter(tables.client, client_cap);
        }
    };

    auto is_failure(CompletionEntry const &cqe, u32 const corr, Status const status) -> bool {
        return cqe.kind == CompletionKind::RpcResponse && cqe.correlation_id == corr &&
               cqe.status == static_cast<u8>(status) && cqe.inline_size == 0 &&
               cqe.reply == ours::Uandle::Invalid;
    }

    KTEST(EventRing, PinnedSharedVmoAndCrossDomainBadgedRpc) {
        DomainTables tables;
        ASSERT_OK(tables.open());

        ours::Uandle server_cap = ours::Uandle::Invalid;
        KernelHandle<VmoDispatcher> server_vmo;
        Rights server_vmo_rights = Rights::None;
        SharedPage *server_page = nullptr;
        ASSERT_OK(tables.create_ring(SERVER_DOMAIN, EventRingCreateOptions::None, &server_cap,
                                     &server_vmo, &server_vmo_rights, &server_page));
        ASSERT_NE(ours::Uandle::Invalid, server_cap);
        ASSERT_NONNULL(server_page);
        EXPECT_EQ(EVENT_RING_VMO_BYTES, server_vmo.dispatcher()->size());

        // Pinned EventRing VMOs refuse decommit and resize so shared physical frames never move.
        EXPECT_EQ(Status::BadState,
                  server_vmo.dispatcher()->op_range(VmoOp::Decommit, 0, EVENT_RING_VMO_BYTES));
        EXPECT_EQ(Status::NotSupported,
                  server_vmo.dispatcher()->set_size(2 * EVENT_RING_VMO_BYTES));

        ours::Uandle client_cap = ours::Uandle::Invalid;
        KernelHandle<VmoDispatcher> client_vmo;
        Rights client_vmo_rights = Rights::None;
        SharedPage *client_page = nullptr;
        ASSERT_OK(tables.create_ring(CLIENT_DOMAIN, EventRingCreateOptions::None, &client_cap,
                                     &client_vmo, &client_vmo_rights, &client_page));
        ASSERT_NONNULL(client_page);

        // Server mints a one-way badged Endpoint handle from its ring for the client domain.
        constexpr u64 ALICE_BADGE = 0xA11CEull;
        auto const client_send_cap =
            tables.give(*tables.server, server_cap, Rights::Write, ALICE_BADGE, *tables.client);
        ASSERT_NE(ours::Uandle::Invalid, client_send_cap);

        // Client cannot forge or alter its kernel-stamped sender badge because Mint was stripped,
        // and cannot enter a minted endpoint handle as a ring (D2).
        ustl::Box<Handle> forged;
        EXPECT_EQ(Status::AccessDenied,
                  tables.client->mint(client_send_cap, Rights::Write, 0xFA4Eull, &forged));
        u32 submitted = 0;
        u32 cq_ready = 0;
        EXPECT_EQ(Status::BadType, enter_ring(tables.client, client_send_cap, 0,
                                              EventRingEnterOptions::None, &submitted, &cq_ready));

        ours::EventRingView client_ep{*client_page, client_cap};
        ours::EventRingView server_ep{*server_page, server_cap};

        ASSERT_TRUE(client_ep
                        .push_sq(SubmissionEntry::make_send(client_send_cap, client_ep.handle(),
                                                            /*ordinal=*/7, /*correlation_id=*/99,
                                                            EchoReq{.lhs = 19, .rhs = 23}))
                        .has_value());

        ASSERT_OK(enter_ring(tables.client, client_cap, 16, EventRingEnterOptions::None, &submitted,
                             &cq_ready));
        EXPECT_EQ(1u, submitted);
        EXPECT_EQ(0u, cq_ready);

        ASSERT_OK(enter_ring(tables.server, server_cap, 0, EventRingEnterOptions::None, &submitted,
                             &cq_ready));
        EXPECT_EQ(0u, submitted);
        EXPECT_EQ(1u, cq_ready);

        ours::Uandle captured_reply = ours::Uandle::Invalid;
        auto const server_drained =
            server_ep.drain_cq(16, [&](CompletionEntry const &cqe) {
                EXPECT_EQ(CompletionKind::RpcRequest, cqe.kind);
                EXPECT_EQ(ALICE_BADGE, cqe.sender_badge);
                EXPECT_EQ(7ull, cqe.ordinal);
                EXPECT_EQ(99u, cqe.correlation_id);
                captured_reply = cqe.reply;
                auto const req = cqe.read_inline<EchoReq>();
                ASSERT_TRUE(req.has_value());
                EchoResp const resp{
                    .sum = req->lhs + req->rhs,
                    .echoed_badge = cqe.sender_badge,
                };
                EXPECT_TRUE(server_ep
                                .push_sq(SubmissionEntry::make_reply(cqe.reply, cqe.ordinal,
                                                                     cqe.correlation_id, resp))
                                .has_value());
            });
        ASSERT_TRUE(server_drained.has_value());
        EXPECT_EQ(1u, *server_drained);

        // Push a duplicate replay of the same one-shot reply handle; only the first may route.
        ASSERT_TRUE(server_ep
                        .push_sq(SubmissionEntry::make_reply(
                            captured_reply, /*ordinal=*/7, /*correlation_id=*/99,
                            EchoResp{.sum = 999, .echoed_badge = 0}))
                        .has_value());

        ASSERT_OK(enter_ring(tables.server, server_cap, 16, EventRingEnterOptions::None, &submitted,
                             &cq_ready));
        EXPECT_EQ(1u, submitted);

        EchoResp observed{};
        auto const client_drained = client_ep.drain_cq(16, [&](CompletionEntry const &cqe) {
            EXPECT_EQ(CompletionKind::RpcResponse, cqe.kind);
            EXPECT_EQ(99u, cqe.correlation_id);
            auto const resp = cqe.read_inline<EchoResp>();
            ASSERT_TRUE(resp.has_value());
            observed = *resp;
        });
        ASSERT_TRUE(client_drained.has_value());
        EXPECT_EQ(1u, *client_drained);
        EXPECT_EQ(42ull, observed.sum);
        EXPECT_EQ(ALICE_BADGE, observed.echoed_badge);
    }

    KTEST(EventRing, ZeroCopyFrameSliceBorrowingAndSessionRevocation) {
        DomainTables tables;
        ASSERT_OK(tables.open());

        ours::Uandle server_cap = ours::Uandle::Invalid;
        KernelHandle<VmoDispatcher> server_vmo;
        Rights server_rights = Rights::None;
        SharedPage *server_page = nullptr;
        ASSERT_OK(tables.create_ring(SERVER_DOMAIN, EventRingCreateOptions::None, &server_cap,
                                     &server_vmo, &server_rights, &server_page));

        ours::Uandle client_cap = ours::Uandle::Invalid;
        KernelHandle<VmoDispatcher> client_vmo;
        Rights client_rights = Rights::None;
        SharedPage *client_page = nullptr;
        ASSERT_OK(tables.create_ring(CLIENT_DOMAIN, EventRingCreateOptions::None, &client_cap,
                                     &client_vmo, &client_rights, &client_page));

        // Mint a badged session handle in SERVER_DOMAIN (keeping Destroy) and hand a Write-only
        // duplicate to CLIENT_DOMAIN.
        constexpr u64 BOB_BADGE = 0xB0Bull;
        ours::Uandle server_session_cap = ours::Uandle::Invalid;
        auto const client_send_cap = tables.give(*tables.server, server_cap, Rights::Write,
                                                 BOB_BADGE, *tables.client, &server_session_cap);
        ASSERT_NE(ours::Uandle::Invalid, client_send_cap);

        // Allocate a bulk payload VMO in CLIENT_DOMAIN directly as a HandleTable object handle.
        KernelHandle<VmoDispatcher> bulk_vmo_disp;
        Rights bulk_rights = Rights::None;
        ASSERT_OK(VmoDispatcher::create_resident(EVENT_RING_VMO_BYTES, bulk_vmo_disp, bulk_rights));
        constexpr u64 MAGIC_PAYLOAD = 0xC0DE'CAFE'1234'5678ull;
        constexpr u64 SLICE_OFFSET = 128;
        ASSERT_OK(
            bulk_vmo_disp.dispatcher()->write(&MAGIC_PAYLOAD, SLICE_OFFSET, sizeof(MAGIC_PAYLOAD)));
        auto bulk_vmo_handle =
            Handle::make(std::move(bulk_vmo_disp), bulk_rights, Handle::Charge::Nobody);
        ASSERT_TRUE(static_cast<bool>(bulk_vmo_handle));
        auto const client_vmo_h = tables.client->add(std::move(bulk_vmo_handle));

        ours::EventRingView client_ep{*client_page, client_cap};
        ours::EventRingView server_ep{*server_page, server_cap};

        ASSERT_TRUE(client_ep
                        .push_sq(SubmissionEntry::make_frame_slice_send(
                            client_send_cap, client_ep.handle(), client_vmo_h, SLICE_OFFSET,
                            sizeof(MAGIC_PAYLOAD), /*ordinal=*/11, /*correlation_id=*/501))
                        .has_value());

        u32 submitted = 0;
        u32 cq_ready = 0;
        ASSERT_OK(enter_ring(tables.client, client_cap, 16, EventRingEnterOptions::None, &submitted,
                             &cq_ready));
        EXPECT_EQ(1u, submitted);

        ours::Uandle borrowed_ro_cap = ours::Uandle::Invalid;
        ours::Uandle pending_reply = ours::Uandle::Invalid;
        auto const drained = server_ep.drain_cq(16, [&](CompletionEntry const &cqe) {
            EXPECT_EQ(CompletionKind::RpcRequest, cqe.kind);
            EXPECT_EQ(PayloadMode::FrameSlice, cqe.mode);
            EXPECT_EQ(BOB_BADGE, cqe.sender_badge);
            pending_reply = cqe.reply;
            auto const slice = cqe.read_frame_slice();
            ASSERT_TRUE(slice.has_value());
            EXPECT_EQ(SLICE_OFFSET, slice->offset);
            EXPECT_EQ(sizeof(MAGIC_PAYLOAD), slice->length);
            borrowed_ro_cap = slice->frame;
        });
        ASSERT_TRUE(drained.has_value());
        EXPECT_EQ(1u, *drained);

        // Server receives a real read-only VmoDispatcher handle (Read|Map), with Write, Transfer,
        // and Duplicate stripped.
        ustl::Arc<VmoDispatcher> borrowed_vmo;
        ours::Rights granted_rights = ours::Rights::None;
        ASSERT_OK(tables.server->get_dispatcher_with_rights(borrowed_ro_cap, ours::Rights::Read,
                                                            &borrowed_vmo, &granted_rights));
        EXPECT_EQ(ours::Rights::Read | ours::Rights::Map, granted_rights);
        u64 observed_payload = 0;
        ASSERT_OK(borrowed_vmo->read(&observed_payload, SLICE_OFFSET, sizeof(observed_payload)));
        EXPECT_EQ(MAGIC_PAYLOAD, observed_payload);
        EXPECT_EQ(Status::AccessDenied, tables.server->get_dispatcher(
                                            borrowed_ro_cap, ours::Rights::Write, &borrowed_vmo));
        EXPECT_EQ(
            Status::AccessDenied,
            tables.server->get_dispatcher(borrowed_ro_cap, ours::Rights::Transfer, &borrowed_vmo));
        EXPECT_EQ(
            Status::AccessDenied,
            tables.server->get_dispatcher(borrowed_ro_cap, ours::Rights::Duplicate, &borrowed_vmo));

        // Revoking the badged session handle invalidates client_send_cap, cancels the pending
        // one-shot reply handle, and posts BadgeRevoked onto server_ring.
        ASSERT_OK(tables.revoke_badge(*tables.server, server_session_cap, server_cap));

        u64 revoked_notice_badge = 0;
        auto const notice_drained = server_ep.drain_cq(16, [&](CompletionEntry const &cqe) {
            EXPECT_EQ(CompletionKind::BadgeRevoked, cqe.kind);
            revoked_notice_badge = cqe.sender_badge;
        });
        ASSERT_TRUE(notice_drained.has_value());
        EXPECT_EQ(1u, *notice_drained);
        EXPECT_EQ(BOB_BADGE, revoked_notice_badge);

        // The call the revoked badge still had pending ends here, not when the server replies.
        u32 cancelled = 0;
        ASSERT_TRUE(client_ep
                        .drain_cq(16,
                                  [&](CompletionEntry const &cqe) {
                                      if (is_failure(cqe, 501, Status::Cancelled)) {
                                          ++cancelled;
                                      }
                                  })
                        .has_value());
        EXPECT_EQ(1u, cancelled);

        // Attempting to reply to the swept reply handle now drops cleanly without delivery.
        ASSERT_TRUE(server_ep
                        .push_sq(SubmissionEntry::make_reply(pending_reply, /*ordinal=*/11,
                                                             /*correlation_id=*/501, u64{1}))
                        .has_value());
        ASSERT_OK(enter_ring(tables.server, server_cap, 16, EventRingEnterOptions::None, &submitted,
                             &cq_ready));
        EXPECT_EQ(0u, submitted);

        // Closing the borrowed VMO handle drops it cleanly from SERVER_DOMAIN's table.
        borrowed_vmo.reset();
        ASSERT_TRUE(static_cast<bool>(tables.server->close(borrowed_ro_cap)));
        EXPECT_EQ(Status::BadHandle, tables.server->get_dispatcher(
                                         borrowed_ro_cap, ours::Rights::Read, &borrowed_vmo));
    }

    KTEST(EventRing, UnifiedIrqDeliveryAndCorruptedRingDefense) {
        DomainTables tables;
        ASSERT_OK(tables.open());

        ours::Uandle ring_cap = ours::Uandle::Invalid;
        KernelHandle<VmoDispatcher> ring_vmo;
        Rights vmo_rights = Rights::None;
        SharedPage *ring_page = nullptr;
        ASSERT_OK(tables.create_ring(SERVER_DOMAIN, EventRingCreateOptions::None, &ring_cap,
                                     &ring_vmo, &vmo_rights, &ring_page));

        ASSERT_OK(post_irq(*tables.server, ring_cap, /*irq_vector=*/42,
                           /*timestamp=*/987'654'321ull));

        u32 submitted = 0;
        u32 cq_ready = 0;
        ASSERT_OK(enter_ring(tables.server, ring_cap, 0, EventRingEnterOptions::None, &submitted,
                             &cq_ready));
        EXPECT_EQ(1u, cq_ready);

        ours::EventRingView ep{*ring_page, ring_cap};
        u64 irq_ts = 0;
        u64 irq_vec = 0;
        auto const drained = ep.drain_cq(16, [&](CompletionEntry const &cqe) {
            EXPECT_EQ(CompletionKind::IrqFired, cqe.kind);
            irq_vec = cqe.sender_badge;
            irq_ts = cqe.read_inline<u64>().value_or(0u);
        });
        ASSERT_TRUE(drained.has_value());
        EXPECT_EQ(1u, *drained);
        EXPECT_EQ(42ull, irq_vec);
        EXPECT_EQ(987'654'321ull, irq_ts);

        // Simulate untrusted shared-memory tampering pushing SQ tail past capacity.
        auto const saved_sq_head = ring_page->sq_ctrl.head.load(std::memory_order_relaxed);
        ring_page->sq_ctrl.tail.store(static_cast<u32>(EVENT_RING_CAPACITY + 5),
                                      std::memory_order_release);
        EXPECT_EQ(Status::BadState, enter_ring(tables.server, ring_cap, 16,
                                               EventRingEnterOptions::None, &submitted, &cq_ready));
        ring_page->sq_ctrl.tail.store(saved_sq_head, std::memory_order_release);

        // Simulate untrusted shared-memory tampering altering kernel-owned CQ tail.
        auto const saved_cq_tail = ring_page->cq_ctrl.tail.load(std::memory_order_relaxed);
        ring_page->cq_ctrl.tail.store(saved_cq_tail + 7u, std::memory_order_release);
        EXPECT_EQ(Status::BadState, enter_ring(tables.server, ring_cap, 0,
                                               EventRingEnterOptions::None, &submitted, &cq_ready));
        EXPECT_EQ(Status::BadState, post_irq(*tables.server, ring_cap, 43, 123ull));
        ring_page->cq_ctrl.tail.store(saved_cq_tail, std::memory_order_release);

        ASSERT_OK(enter_ring(tables.server, ring_cap, 16, EventRingEnterOptions::None, &submitted,
                             &cq_ready));
        EXPECT_EQ(0u, submitted);
        EXPECT_EQ(0u, cq_ready);
    }

    KTEST(EventRing, InBandCapabilityTransferAndFullCqRollback) {
        DomainTables tables;
        ASSERT_OK(tables.open());

        ours::Uandle listener_cap = ours::Uandle::Invalid;
        KernelHandle<VmoDispatcher> listener_vmo;
        Rights listener_rights = Rights::None;
        SharedPage *listener_page = nullptr;
        ASSERT_OK(tables.create_ring(SERVER_DOMAIN, EventRingCreateOptions::None, &listener_cap,
                                     &listener_vmo, &listener_rights, &listener_page));

        ours::Uandle session_ring_cap = ours::Uandle::Invalid;
        KernelHandle<VmoDispatcher> session_vmo;
        Rights session_rights = Rights::None;
        SharedPage *session_page = nullptr;
        ASSERT_OK(tables.create_ring(SERVER_DOMAIN, EventRingCreateOptions::None, &session_ring_cap,
                                     &session_vmo, &session_rights, &session_page));

        ours::Uandle client_cap = ours::Uandle::Invalid;
        KernelHandle<VmoDispatcher> client_vmo;
        Rights client_rights = Rights::None;
        SharedPage *client_page = nullptr;
        ASSERT_OK(tables.create_ring(CLIENT_DOMAIN, EventRingCreateOptions::None, &client_cap,
                                     &client_vmo, &client_rights, &client_page));

        auto const client_to_listener =
            tables.give(*tables.server, listener_cap, Rights::Write, 0xCA11ull, *tables.client);
        ASSERT_NE(ours::Uandle::Invalid, client_to_listener);

        // Client creates a VMO handle and transfers Read+Write authority in-band to SERVER_DOMAIN.
        KernelHandle<VmoDispatcher> payload_vmo;
        Rights payload_rights = Rights::None;
        ASSERT_OK(
            VmoDispatcher::create_resident(EVENT_RING_VMO_BYTES, payload_vmo, payload_rights));
        constexpr u64 SEED = 0x1122'3344'5566'7788ull;
        ASSERT_OK(payload_vmo.dispatcher()->write(&SEED, 0, sizeof(SEED)));
        auto payload_vmo_arc = payload_vmo.dispatcher();
        auto client_vmo_h_box =
            Handle::make(std::move(payload_vmo), payload_rights, Handle::Charge::Nobody);
        ASSERT_TRUE(static_cast<bool>(client_vmo_h_box));
        auto const client_vmo_h = tables.client->add(std::move(client_vmo_h_box));

        ours::EventRingView client_ep{*client_page, client_cap};
        ours::EventRingView listener_ep{*listener_page, listener_cap};
        ours::EventRingView session_ep{*session_page, session_ring_cap};

        ASSERT_TRUE(client_ep
                        .push_sq(SubmissionEntry::make_handle_transfer_send(
                            client_to_listener, client_ep.handle(),
                            HandleTransferDesc::single(client_vmo_h, HandleTransferOp::Duplicate,
                                                       ours::Rights::Read | ours::Rights::Write,
                                                       static_cast<u8>(0x42u)),
                            /*ordinal=*/300, /*correlation_id=*/77))
                        .has_value());

        u32 submitted = 0;
        u32 cq_ready = 0;
        ASSERT_OK(enter_ring(tables.client, client_cap, 16, EventRingEnterOptions::None, &submitted,
                             &cq_ready));
        EXPECT_EQ(1u, submitted);

        ours::Uandle reply_tok = ours::Uandle::Invalid;
        ours::Uandle server_rw_vmo = ours::Uandle::Invalid;
        auto const req_drained = listener_ep.drain_cq(16, [&](CompletionEntry const &cqe) {
            EXPECT_EQ(PayloadMode::HandleTransfer, cqe.mode);
            reply_tok = cqe.reply;
            auto const xfer = cqe.read_handle_transfer();
            ASSERT_TRUE(xfer.has_value());
            EXPECT_EQ(0x42u, xfer->user_tag);
            server_rw_vmo = xfer->handles[0];
        });
        ASSERT_TRUE(req_drained.has_value());
        EXPECT_EQ(1u, *req_drained);

        // Server resolves the transferred Read+Write VmoDispatcher handle and mutates it in place.
        ustl::Arc<VmoDispatcher> resolved_vmo;
        ASSERT_OK(tables.server->get_dispatcher(
            server_rw_vmo, ours::Rights::Read | ours::Rights::Write, &resolved_vmo));
        constexpr u64 UPDATED = 0x99AA'BBCC'DDEE'FF00ull;
        ASSERT_OK(resolved_vmo->write(&UPDATED, 0, sizeof(UPDATED)));

        // Fill client_ep's CQ as far as anything but the pending call's answer can: the slot kept
        // for that answer stays free.
        for (usize i = 0; i + 1u < EVENT_RING_CAPACITY; ++i) {
            ASSERT_OK(post_irq(*tables.client, client_cap, 100u + i, 5000ull + i));
        }
        EXPECT_EQ(Status::ShouldWait, post_irq(*tables.client, client_cap, 200u, 5200ull));

        // A reply that cannot be delivered -- it transfers a handle that names nothing -- leaves
        // reply_tok as it was.
        auto const nothing_desc = HandleTransferDesc::mint_badged(
            ours::Uandle::Invalid, ours::Rights::Write, 0x5E55ull, static_cast<u8>(0x84u));
        ASSERT_TRUE(listener_ep
                        .push_sq(SubmissionEntry::make_handle_transfer_reply(
                            reply_tok, nothing_desc, /*ordinal=*/300, /*correlation_id=*/77))
                        .has_value());
        ASSERT_OK(enter_ring(tables.server, listener_cap, 16, EventRingEnterOptions::None,
                             &submitted, &cq_ready));
        EXPECT_EQ(0u, submitted);

        auto const session_reply_desc = HandleTransferDesc::mint_badged(
            session_ring_cap, ours::Rights::Write, 0x5E55ull, static_cast<u8>(0x84u));
        ASSERT_TRUE(listener_ep
                        .push_sq(SubmissionEntry::make_handle_transfer_reply(
                            reply_tok, session_reply_desc, /*ordinal=*/300, /*correlation_id=*/77))
                        .has_value());
        ASSERT_OK(enter_ring(tables.server, listener_cap, 16, EventRingEnterOptions::None,
                             &submitted, &cq_ready));
        EXPECT_EQ(1u, submitted);

        ours::Uandle client_session_send = ours::Uandle::Invalid;
        ASSERT_TRUE(client_ep
                        .drain_cq(EVENT_RING_CAPACITY,
                                  [&](CompletionEntry const &cqe) {
                                      if (cqe.kind == CompletionKind::RpcResponse) {
                                          auto const xfer = cqe.read_handle_transfer();
                                          ASSERT_TRUE(xfer.has_value());
                                          EXPECT_EQ(0x84u, xfer->user_tag);
                                          client_session_send = xfer->handles[0];
                                      }
                                  })
                        .has_value());
        ASSERT_NE(ours::Uandle::Invalid, client_session_send);

        u64 observed_vmo_word = 0;
        ASSERT_OK(payload_vmo_arc->read(&observed_vmo_word, 0, sizeof(observed_vmo_word)));
        EXPECT_EQ(UPDATED, observed_vmo_word);

        // Send a one-way message over the in-band delegated session capability!
        ASSERT_TRUE(client_ep
                        .push_sq(SubmissionEntry::make_one_way(client_session_send, /*ordinal=*/301,
                                                               /*correlation_id=*/1, u64{777ull}))
                        .has_value());
        ASSERT_OK(enter_ring(tables.client, client_cap, 16, EventRingEnterOptions::None, &submitted,
                             &cq_ready));
        EXPECT_EQ(1u, submitted);

        u64 session_badge = 0;
        ASSERT_TRUE(
            session_ep
                .drain_cq(16, [&](CompletionEntry const &cqe) { session_badge = cqe.sender_badge; })
                .has_value());
        EXPECT_EQ(0x5E55ull, session_badge);
    }

    struct WaiterArgs {
        ustl::Arc<HandleTable> table{};
        ours::Uandle ring_cap = ours::Uandle::Invalid;
        sync::Event about_to_enter{};
        std::atomic<u32> cq_ready{0};
        std::atomic<Status> status{Status::InternalError};
    };

    auto ring_waiter_thread(void *const arg) -> i32 {
        auto &w = *static_cast<WaiterArgs *>(arg);
        u32 submitted = 0;
        u32 ready = 0;
        w.about_to_enter.signal();
        auto const st = enter_ring(w.table, w.ring_cap, /*max_submit=*/0,
                                   EventRingEnterOptions::Wait, &submitted, &ready);
        w.cq_ready.store(ready, std::memory_order_relaxed);
        w.status.store(st, std::memory_order_release);
        return 0;
    }

    KTEST(EventRing, BlockingWaitWakeupAndTeardownCancellation) {
        DomainTables tables;
        ASSERT_OK(tables.open());

        ours::Uandle server_cap = ours::Uandle::Invalid;
        KernelHandle<VmoDispatcher> server_vmo;
        Rights server_rights = Rights::None;
        SharedPage *server_page = nullptr;
        ASSERT_OK(tables.create_ring(SERVER_DOMAIN, EventRingCreateOptions::None, &server_cap,
                                     &server_vmo, &server_rights, &server_page));

        ours::Uandle client_cap = ours::Uandle::Invalid;
        KernelHandle<VmoDispatcher> client_vmo;
        Rights client_rights = Rights::None;
        SharedPage *client_page = nullptr;
        ASSERT_OK(tables.create_ring(CLIENT_DOMAIN, EventRingCreateOptions::None, &client_cap,
                                     &client_vmo, &client_rights, &client_page));

        auto const client_send =
            tables.give(*tables.server, server_cap, Rights::Write, 0xABCDull, *tables.client);
        ASSERT_NE(ours::Uandle::Invalid, client_send);

        // 1. Spawn a server thread blocking in enter_ring(EventRingEnterOptions::Wait) on an empty CQ.
        WaiterArgs wake_case{.table = tables.server, .ring_cap = server_cap};
        WaiterArgs cancel_case{.table = tables.server, .ring_cap = server_cap};
        // Closing the ring cancels every wait on it.
        ktest::ThreadGroup threads{[&] { auto _ = tables.server->close(server_cap); }};
        auto *const t1 =
            threads.spawn("er-wait-wake", &ring_waiter_thread, &wake_case, task::DEFAULT_PRIORITY);
        ASSERT_NONNULL(t1);
        auto _ = t1->resume();
        ASSERT_OK(wake_case.about_to_enter.wait());
        auto _ = Thread::Current::sleep_for(Milliseconds(5), task::Interruptible::No);

        // Client submits an RPC from CLIENT_DOMAIN (proving m_lock is NOT held by the sleeper!).
        ours::EventRingView client_ep{*client_page, client_cap};
        ours::EventRingView server_ep{*server_page, server_cap};
        ASSERT_TRUE(client_ep
                        .push_sq(SubmissionEntry::make_one_way(client_send, /*ordinal=*/9,
                                                               /*correlation_id=*/1, u64{1234ull}))
                        .has_value());
        u32 submitted = 0;
        u32 cq_ready = 0;
        ASSERT_OK(enter_ring(tables.client, client_cap, 16, EventRingEnterOptions::None, &submitted,
                             &cq_ready));
        EXPECT_EQ(1u, submitted);

        i32 retcode = 0;
        ASSERT_OK(threads.join(t1, &retcode, Seconds(3)));
        EXPECT_EQ(Status::Ok, wake_case.status.load(std::memory_order_acquire));
        EXPECT_EQ(1u, wake_case.cq_ready.load(std::memory_order_relaxed));
        ASSERT_TRUE(server_ep.drain_cq(16, [](CompletionEntry const &) {}).has_value());

        // 2. Spawn a second waiter on an empty CQ, then close the last handle to server_cap and
        // confirm the parked thread wakes cleanly with Status::Cancelled!
        auto *const t2 = threads.spawn("er-wait-cancel", &ring_waiter_thread, &cancel_case,
                                       task::DEFAULT_PRIORITY);
        ASSERT_NONNULL(t2);
        auto _ = t2->resume();
        ASSERT_OK(cancel_case.about_to_enter.wait());
        auto _ = Thread::Current::sleep_for(Milliseconds(5), task::Interruptible::No);

        ASSERT_TRUE(static_cast<bool>(tables.server->close(server_cap)));
        ASSERT_OK(threads.join(t2, &retcode, Seconds(3)));
        EXPECT_EQ(Status::Cancelled, cancel_case.status.load(std::memory_order_acquire));
    }

    KTEST(EventRing, CapImportVmoAndRingBridge) {
        DomainTables tables;
        ASSERT_OK(tables.open());

        ours::Uandle server_cap = ours::Uandle::Invalid;
        KernelHandle<VmoDispatcher> server_vmo;
        Rights server_rights = Rights::None;
        SharedPage *server_page = nullptr;
        ASSERT_OK(tables.create_ring(SERVER_DOMAIN, EventRingCreateOptions::None, &server_cap,
                                     &server_vmo, &server_rights, &server_page));

        // Passing a duplicate of the ring handle (without Destroy) to CLIENT_DOMAIN makes
        // CLIENT_DOMAIN the active receiver once it enters the ring (D4/D8), so in-band
        // HandleTransfer sent by SERVER_DOMAIN lands in CLIENT_DOMAIN (and requires Grant).
        u32 submitted = 0;
        u32 cq_ready = 0;
        ustl::Box<Handle> worker_ring_h;
        ASSERT_OK(tables.server->duplicate(server_cap,
                                           Rights::Read | Rights::Write | Rights::Transfer |
                                               Rights::Duplicate | Rights::Mint,
                                           &worker_ring_h));
        auto const worker_ring_cap = tables.client->add(std::move(worker_ring_h));
        ASSERT_OK(enter_ring(tables.client, worker_ring_cap, 0, EventRingEnterOptions::None,
                             &submitted, &cq_ready));

        auto const server_send =
            tables.give(*tables.server, server_cap, Rights::Write, 0, *tables.server);
        ASSERT_NE(ours::Uandle::Invalid, server_send);

        ours::Uandle sup_ring_cap = ours::Uandle::Invalid;
        KernelHandle<VmoDispatcher> sup_ring_vmo;
        Rights sup_ring_rights = Rights::None;
        SharedPage *sup_ring_page = nullptr;
        ASSERT_OK(tables.create_ring(SERVER_DOMAIN, EventRingCreateOptions::None, &sup_ring_cap,
                                     &sup_ring_vmo, &sup_ring_rights, &sup_ring_page));

        ours::Uandle no_grant_hw = ours::Uandle::Invalid;
        ASSERT_OK(
            tables.make_virtual_irq(SERVER_DOMAIN, Rights::Read | Rights::Duplicate, &no_grant_hw));
        ours::Uandle grantable_hw = ours::Uandle::Invalid;
        ASSERT_OK(tables.make_virtual_irq(
            SERVER_DOMAIN, Rights::Read | Rights::Write | Rights::Transfer | Rights::Duplicate,
            &grantable_hw));

        ours::EventRingView sup_ep{*sup_ring_page, sup_ring_cap};
        ours::EventRingView worker_ep{*server_page, worker_ring_cap};

        // Without Transfer, delegating to a ring whose active receiver is CLIENT_DOMAIN is refused.
        ASSERT_TRUE(sup_ep
                        .push_sq(SubmissionEntry::make_handle_transfer_one_way(
                            server_send,
                            HandleTransferDesc::single(no_grant_hw, HandleTransferOp::Duplicate,
                                                       ours::Rights::Read, static_cast<u8>(0u)),
                            /*ordinal=*/55, /*correlation_id=*/1))
                        .has_value());
        ASSERT_OK(enter_ring(tables.server, sup_ring_cap, 16, EventRingEnterOptions::None,
                             &submitted, &cq_ready));
        EXPECT_EQ(0u, submitted);

        // With Transfer, the delegated InterruptDispatcher installs in CLIENT_DOMAIN and binds!
        ASSERT_TRUE(sup_ep
                        .push_sq(SubmissionEntry::make_handle_transfer_one_way(
                            server_send,
                            HandleTransferDesc::single(grantable_hw, HandleTransferOp::Duplicate,
                                                       ours::Rights::Read | ours::Rights::Write,
                                                       static_cast<u8>(0u)),
                            /*ordinal=*/56, /*correlation_id=*/2))
                        .has_value());
        ASSERT_OK(enter_ring(tables.server, sup_ring_cap, 16, EventRingEnterOptions::None,
                             &submitted, &cq_ready));
        EXPECT_EQ(1u, submitted);

        ours::Uandle worker_hw_slot = ours::Uandle::Invalid;
        ASSERT_TRUE(worker_ep
                        .drain_cq(16,
                                  [&](CompletionEntry const &cqe) {
                                      auto const xfer = cqe.read_handle_transfer();
                                      ASSERT_TRUE(xfer.has_value());
                                      worker_hw_slot = xfer->handles[0];
                                  })
                        .has_value());
        ASSERT_TRUE((worker_hw_slot != ours::Uandle::Invalid));
        ASSERT_TRUE(worker_ep
                        .push_sq(SubmissionEntry::make_interrupt_bind(worker_hw_slot,
                                                                      worker_ep.handle(), 0x99ull))
                        .has_value());
        ASSERT_OK(enter_ring(tables.client, worker_ring_cap, 16, EventRingEnterOptions::None,
                             &submitted, &cq_ready));
        EXPECT_EQ(1u, submitted);
    }

    KTEST(EventRing, PhysicalAndVirtualHwTokenSqeLifecycle) {
        DomainTables tables;
        ASSERT_OK(tables.open());

        ours::Uandle ring_cap = ours::Uandle::Invalid;
        KernelHandle<VmoDispatcher> ring_vmo;
        Rights ring_rights = Rights::None;
        SharedPage *ring_page = nullptr;
        ASSERT_OK(tables.create_ring(SERVER_DOMAIN, EventRingCreateOptions::None, &ring_cap,
                                     &ring_vmo, &ring_rights, &ring_page));
        ours::EventRingView ep{*ring_page, ring_cap};

        // 1. Virtual InterruptDispatcher: pre-bind coalescing, Bind flush, in-flight coalescing,
        // and Ack.
        ours::Uandle virt_hw = ours::Uandle::Invalid;
        ASSERT_OK(tables.make_virtual_irq(SERVER_DOMAIN, Rights::SameRights, &virt_hw));
        auto const virt_slot = virt_hw;

        ASSERT_TRUE(
            ep.push_sq(SubmissionEntry::make_interrupt_trigger(virt_slot, 1111ull)).has_value());
        ASSERT_TRUE(
            ep.push_sq(SubmissionEntry::make_interrupt_bind(virt_slot, ep.handle(), 0x77ull))
                .has_value());
        u32 submitted = 0;
        u32 cq_ready = 0;
        ASSERT_OK(enter_ring(tables.server, ring_cap, 16, EventRingEnterOptions::None, &submitted,
                             &cq_ready));
        EXPECT_EQ(2u, submitted);
        EXPECT_EQ(1u, cq_ready);

        u64 seen_vec = 0;
        u64 seen_ts = 0;
        ASSERT_TRUE(ep.drain_cq(16, [&](CompletionEntry const &cqe) {
                          EXPECT_EQ(CompletionKind::IrqFired, cqe.kind);
                          seen_vec = cqe.sender_badge;
                          seen_ts = cqe.read_inline<u64>().value_or(0u);
                      }).has_value());
        EXPECT_EQ(0x77ull, seen_vec);
        EXPECT_EQ(1111ull, seen_ts);

        // Two triggers while in-flight coalesce into the earlier timestamp until Ack arrives.
        ASSERT_TRUE(
            ep.push_sq(SubmissionEntry::make_interrupt_trigger(virt_slot, 2222ull)).has_value());
        ASSERT_TRUE(
            ep.push_sq(SubmissionEntry::make_interrupt_trigger(virt_slot, 3333ull)).has_value());
        ASSERT_OK(enter_ring(tables.server, ring_cap, 16, EventRingEnterOptions::None, &submitted,
                             &cq_ready));
        EXPECT_EQ(2u, submitted);
        EXPECT_EQ(0u, cq_ready);

        ASSERT_TRUE(ep.push_sq(SubmissionEntry::make_interrupt_ack(virt_slot)).has_value());
        ASSERT_OK(enter_ring(tables.server, ring_cap, 16, EventRingEnterOptions::None, &submitted,
                             &cq_ready));
        EXPECT_EQ(1u, submitted);
        EXPECT_EQ(1u, cq_ready);
        seen_ts = 0;
        ASSERT_TRUE(ep.drain_cq(16, [&](CompletionEntry const &cqe) {
                          seen_ts = cqe.read_inline<u64>().value_or(0u);
                      }).has_value());
        EXPECT_EQ(2222ull, seen_ts);

        ASSERT_TRUE(ep.push_sq(SubmissionEntry::make_interrupt_ack(virt_slot)).has_value());
        ASSERT_OK(enter_ring(tables.server, ring_cap, 16, EventRingEnterOptions::None, &submitted,
                             &cq_ready));
        EXPECT_EQ(1u, submitted);
        EXPECT_EQ(0u, cq_ready);

        // 2. Physical InterruptEventDispatcher on ISA_IRQ_SERIAL2: Oneshot level-triggered IO-APIC
        // masking, Ack unmasking via finalize_oneshot, and restoration to Edge+Masked on close.
        auto const timer_line = platform::pc::isa_irq_line(platform::pc::ISA_IRQ_PIT);
        auto const free_line = platform::pc::isa_irq_line(platform::pc::ISA_IRQ_SERIAL2);
        ours::Uandle bad_hw = ours::Uandle::Invalid;
        EXPECT_EQ(Status::AccessDenied,
                  tables.make_physical_irq(SERVER_DOMAIN, timer_line, InterruptOptions::ModeDefault,
                                           &bad_hw));

        ours::Uandle phys_hw = ours::Uandle::Invalid;
        ASSERT_OK(tables.make_physical_irq(SERVER_DOMAIN, free_line,
                                           InterruptOptions::ModeLevelHigh, &phys_hw));
        auto const phys_slot = phys_hw;

        ASSERT_TRUE(
            ep.push_sq(SubmissionEntry::make_interrupt_bind(phys_slot, ep.handle(), 0x33ull))
                .has_value());
        ASSERT_OK(enter_ring(tables.server, ring_cap, 16, EventRingEnterOptions::None, &submitted,
                             &cq_ready));
        EXPECT_EQ(1u, submitted);
        auto mask_state = irq::is_masked_for_test(free_line);
        EXPECT_TRUE(mask_state.is_ok() && !*mask_state);

        // Dispatch two hard interrupts before Ack: first delivers CQE and holds line masked; second
        // coalesces while keeping line masked.
        {
            task::AutoPreemptDisabler const no_preemption;
            EXPECT_EQ(irq::IrqReturn::WakeThread, irq::handle_irq_for_test(free_line));
        }
        mask_state = irq::is_masked_for_test(free_line);
        EXPECT_TRUE(mask_state.is_ok() && *mask_state);
        {
            task::AutoPreemptDisabler const no_preemption;
            EXPECT_EQ(irq::IrqReturn::WakeThread, irq::handle_irq_for_test(free_line));
        }

        u32 phys_cqe_count = 0;
        ASSERT_TRUE(ep.drain_cq(16, [&](CompletionEntry const &cqe) {
                          EXPECT_EQ(CompletionKind::IrqFired, cqe.kind);
                          EXPECT_EQ(0x33ull, cqe.sender_badge);
                          EXPECT_GT(cqe.read_inline<u64>().value_or(0u), 0ull);
                          ++phys_cqe_count;
                      }).has_value());
        EXPECT_EQ(1u, phys_cqe_count);

        // First Ack flushes the coalesced interrupt and keeps the level line masked.
        ASSERT_TRUE(ep.push_sq(SubmissionEntry::make_interrupt_ack(phys_slot)).has_value());
        ASSERT_OK(enter_ring(tables.server, ring_cap, 16, EventRingEnterOptions::None, &submitted,
                             &cq_ready));
        EXPECT_EQ(1u, submitted);
        EXPECT_EQ(1u, cq_ready);
        mask_state = irq::is_masked_for_test(free_line);
        EXPECT_TRUE(mask_state.is_ok() && *mask_state);
        ASSERT_TRUE(ep.drain_cq(16, [](CompletionEntry const &) {}).has_value());

        // Second Ack with nothing pending calls finalize_oneshot and unmasks the physical line.
        ASSERT_TRUE(ep.push_sq(SubmissionEntry::make_interrupt_ack(phys_slot)).has_value());
        ASSERT_OK(enter_ring(tables.server, ring_cap, 16, EventRingEnterOptions::None, &submitted,
                             &cq_ready));
        EXPECT_EQ(1u, submitted);
        mask_state = irq::is_masked_for_test(free_line);
        EXPECT_TRUE(mask_state.is_ok() && !*mask_state);

        // Unbind and close, then restore free_line to Edge + ActiveHigh + Masked for subsequent
        // IRQ suites.
        ASSERT_TRUE(ep.push_sq(SubmissionEntry::make_interrupt_unbind(phys_slot)).has_value());
        ASSERT_OK(enter_ring(tables.server, ring_cap, 16, EventRingEnterOptions::None, &submitted,
                             &cq_ready));
        EXPECT_EQ(1u, submitted);
        ASSERT_TRUE(static_cast<bool>(tables.server->close(phys_hw)));

        ours::Uandle edge_restore = ours::Uandle::Invalid;
        ASSERT_OK(tables.make_physical_irq(SERVER_DOMAIN, free_line, InterruptOptions::ModeEdgeHigh,
                                           &edge_restore));
        ASSERT_TRUE(static_cast<bool>(tables.server->close(edge_restore)));

        auto const restored_mode = irq::trigger_mode(free_line);
        mask_state = irq::is_masked_for_test(free_line);
        EXPECT_TRUE(restored_mode.is_ok() && *restored_mode == irq::TriggerMode::Edge);
        EXPECT_TRUE(mask_state.is_ok() && *mask_state);
    }

    KTEST(EventRing, EndpointMpmcWorkersHotRebindAndMultiPageCapacity) {

        DomainTables tables;
        ASSERT_OK(tables.open());
        ours::Uandle ep_slot = ours::Uandle::Invalid;
        ASSERT_OK(tables.make_endpoint(SERVER_DOMAIN, &ep_slot));

        // Allocate two 64-entry (3-page contiguous 12 KiB VMO) worker rings + one control ring.
        ours::Uandle w0_cap = ours::Uandle::Invalid;
        KernelHandle<VmoDispatcher> w0_vmo;
        Rights w0_rights = Rights::None;
        SharedPage *w0_base = nullptr;
        ASSERT_OK(tables.create_ring(SERVER_DOMAIN, EventRingCreateOptions::Cap64, &w0_cap, &w0_vmo,
                                     &w0_rights, &w0_base));
        EXPECT_EQ(event_ring_vmo_bytes_for_capacity(64), w0_vmo.dispatcher()->size());

        ours::Uandle w1_cap = ours::Uandle::Invalid;
        KernelHandle<VmoDispatcher> w1_vmo;
        Rights w1_rights = Rights::None;
        SharedPage *w1_base = nullptr;
        ASSERT_OK(tables.create_ring(SERVER_DOMAIN, EventRingCreateOptions::Cap64, &w1_cap, &w1_vmo,
                                     &w1_rights, &w1_base));

        ours::Uandle client_cap = ours::Uandle::Invalid;
        KernelHandle<VmoDispatcher> client_vmo;
        Rights client_rights = Rights::None;
        SharedPage *client_base = nullptr;
        ASSERT_OK(tables.create_ring(CLIENT_DOMAIN, EventRingCreateOptions::Cap64, &client_cap,
                                     &client_vmo, &client_rights, &client_base));

        ours::EventRingView w0_ring{w0_base, 64, w0_cap};
        ours::EventRingView w1_ring{w1_base, 64, w1_cap};
        ours::EventRingView client_ring{client_base, 64, client_cap};

        // Attach both worker rings to the logical Endpoint via SQEs.
        ASSERT_TRUE(
            w0_ring.push_sq(SubmissionEntry::make_endpoint_attach(ep_slot, w0_ring.handle()))
                .has_value());
        ASSERT_TRUE(
            w0_ring.push_sq(SubmissionEntry::make_endpoint_attach(ep_slot, w1_ring.handle()))
                .has_value());
        u32 submitted = 0;
        u32 cq_ready = 0;
        ASSERT_OK(enter_ring(tables.server, w0_cap, 8, EventRingEnterOptions::None, &submitted,
                             &cq_ready));
        EXPECT_EQ(2u, submitted);

        // Grant two badged client handles whose low bits hash to worker 0 and worker 1.
        auto const c_even = tables.give(*tables.server, ep_slot, Rights::Write | Rights::Transfer,
                                        0x200ull, *tables.client);
        auto const c_odd = tables.give(*tables.server, ep_slot, Rights::Write | Rights::Transfer,
                                       0x201ull, *tables.client);
        ASSERT_NE(ours::Uandle::Invalid, c_even);
        ASSERT_NE(ours::Uandle::Invalid, c_odd);

        // Push 20 pipelined requests (> 16 default capacity, exercising Cap64!) across both badges.
        for (u32 i = 0; i < 20; ++i) {
            auto const dst_tok = ((i & 1u) == 0u) ? c_even : c_odd;
            ASSERT_TRUE(
                client_ring
                    .push_sq(SubmissionEntry::make_send(dst_tok, client_ring.handle(),
                                                        /*ordinal=*/400, /*correlation_id=*/i + 1u,
                                                        EchoReq{.lhs = i, .rhs = 100}))
                    .has_value());
        }
        ASSERT_OK(enter_ring(tables.client, client_cap, 32, EventRingEnterOptions::None, &submitted,
                             &cq_ready));
        EXPECT_EQ(20u, submitted);

        u32 w0_count = 0;
        u32 w1_count = 0;
        auto service_worker = [&](ours::EventRingView &w_ring, ours::Uandle const w_cap,
                                  u32 &counter) {
            auto const drained = w_ring.drain_cq(32, [&](CompletionEntry const &cqe) {
                ++counter;
                auto const req = cqe.read_inline<EchoReq>().value_or(EchoReq{});
                EXPECT_TRUE(
                    w_ring
                        .push_sq(SubmissionEntry::make_reply(
                            cqe.reply, cqe.ordinal, cqe.correlation_id,
                            EchoResp{.sum = req.lhs + req.rhs, .echoed_badge = cqe.sender_badge}))
                        .has_value());
            });
            ASSERT_TRUE(drained.has_value());
            u32 w_sub = 0;
            u32 w_rdy = 0;
            ASSERT_OK(
                enter_ring(tables.server, w_cap, 32, EventRingEnterOptions::None, &w_sub, &w_rdy));
            EXPECT_EQ(*drained, w_sub);
        };
        service_worker(w0_ring, w0_cap, w0_count);
        service_worker(w1_ring, w1_cap, w1_count);
        EXPECT_EQ(10u, w0_count);
        EXPECT_EQ(10u, w1_count);

        u32 replies_seen = 0;
        ASSERT_TRUE(client_ring
                        .drain_cq(32,
                                  [&](CompletionEntry const &cqe) {
                                      EXPECT_EQ(CompletionKind::RpcResponse, cqe.kind);
                                      ++replies_seen;
                                  })
                        .has_value());
        EXPECT_EQ(20u, replies_seen);

        // Simulate worker crash / replacement: detach w1, close w0, attach a fresh w2 ring, and
        // verify existing client handles route seamlessly to w2 without re-granting!
        ASSERT_TRUE(
            w0_ring.push_sq(SubmissionEntry::make_endpoint_detach(ep_slot, w1_ring.handle()))
                .has_value());
        ASSERT_OK(enter_ring(tables.server, w0_cap, 4, EventRingEnterOptions::None, &submitted,
                             &cq_ready));
        EXPECT_EQ(1u, submitted);
        ASSERT_TRUE(static_cast<bool>(tables.server->close(w0_cap)));

        ours::Uandle w2_cap = ours::Uandle::Invalid;
        KernelHandle<VmoDispatcher> w2_vmo;
        Rights w2_rights = Rights::None;
        SharedPage *w2_base = nullptr;
        ASSERT_OK(tables.create_ring(SERVER_DOMAIN, EventRingCreateOptions::None, &w2_cap, &w2_vmo,
                                     &w2_rights, &w2_base));
        ours::EventRingView w2_ep{*w2_base, w2_cap};
        ASSERT_TRUE(w2_ep.push_sq(SubmissionEntry::make_endpoint_attach(ep_slot, w2_ep.handle()))
                        .has_value());
        ASSERT_OK(enter_ring(tables.server, w2_cap, 4, EventRingEnterOptions::None, &submitted,
                             &cq_ready));
        EXPECT_EQ(1u, submitted);

        ASSERT_TRUE(
            client_ring
                .push_sq(SubmissionEntry::make_one_way(c_odd, /*ordinal=*/401,
                                                       /*correlation_id=*/99, u64{0xCAFEull}))
                .has_value());
        ASSERT_OK(enter_ring(tables.client, client_cap, 4, EventRingEnterOptions::None, &submitted,
                             &cq_ready));
        EXPECT_EQ(1u, submitted);

        u64 hot_rebound_badge = 0;
        ASSERT_TRUE(
            w2_ep
                .drain_cq(8,
                          [&](CompletionEntry const &cqe) { hot_rebound_badge = cqe.sender_badge; })
                .has_value());
        EXPECT_EQ(0x201ull, hot_rebound_badge);
    }

    KTEST(EventRing, RevokingAnEndpointBadgeCancelsItsPendingCalls) {
        CallPair pair;
        ASSERT_OK(pair.open());
        ours::Uandle endpoint = ours::Uandle::Invalid;
        ASSERT_OK(pair.tables.make_endpoint(SERVER_DOMAIN, &endpoint));
        auto server = pair.server();
        auto client = pair.client();
        ASSERT_TRUE(server.push_sq(SubmissionEntry::make_endpoint_attach(endpoint, pair.server_cap))
                        .has_value());
        ASSERT_EQ(1u, pair.enter_server());

        auto kept_seven = ours::Uandle::Invalid;
        auto const seven =
            pair.tables.give(*pair.tables.server, endpoint, Rights::Write | Rights::Transfer, 7,
                             *pair.tables.client, &kept_seven);
        auto const eight =
            pair.tables.give(*pair.tables.server, endpoint, Rights::Write | Rights::Transfer, 8,
                             *pair.tables.client);
        ASSERT_TRUE(pair.call(seven, 1));
        ASSERT_TRUE(pair.call(eight, 2));
        ASSERT_EQ(2u, pair.enter_client());
        auto const requests = take_answers(server);
        ASSERT_EQ(2u, requests.count);
        EXPECT_EQ(7u, requests.at[0].sender_badge);
        EXPECT_EQ(8u, requests.at[1].sender_badge);

        ASSERT_OK(pair.tables.revoke_badge(*pair.tables.server, kept_seven));

        auto const cancelled = take_answers(client);
        ASSERT_EQ(1u, cancelled.count);
        EXPECT_TRUE(is_failure(cancelled.at[0], 1, Status::Cancelled));

        // The other badge's call is still pending, and is answered.
        for (auto const &request: {requests.at[0], requests.at[1]}) {
            ASSERT_TRUE(server
                            .push_sq(SubmissionEntry::make_reply(request.reply, request.ordinal,
                                                                 request.correlation_id, u64{0}))
                            .has_value());
        }
        auto _ = pair.enter_server();
        auto const answered = take_answers(client);
        ASSERT_EQ(1u, answered.count);
        EXPECT_EQ(2u, answered.at[0].correlation_id);
        EXPECT_EQ(static_cast<u8>(Status::Ok), answered.at[0].status);

        ASSERT_TRUE(pair.call(seven, 3));
        EXPECT_EQ(0u, pair.enter_client());
        auto const refused = take_answers(client);
        ASSERT_EQ(1u, refused.count);
        EXPECT_TRUE(is_failure(refused.at[0], 3, Status::BadHandle));
        EXPECT_EQ(0u, take_answers(server).count);
    }

    KTEST(EventRing, ASendThroughAHandleNeedsAnEndpointAndWrite) {
        CallPair pair;
        ASSERT_OK(pair.open());
        ours::Uandle endpoint = ours::Uandle::Invalid;
        ASSERT_OK(pair.tables.make_endpoint(SERVER_DOMAIN, &endpoint));
        auto client = pair.client();

        ustl::Box<Handle> reading;
        ASSERT_OK(
            pair.tables.server->duplicate(endpoint, Rights::Read | Rights::Transfer, &reading));
        auto const no_write = pair.tables.client->add(std::move(reading));
        ASSERT_TRUE(pair.call(no_write, 1));
        EXPECT_EQ(0u, pair.enter_client());
        auto const denied = take_answers(client);
        ASSERT_EQ(1u, denied.count);
        EXPECT_TRUE(is_failure(denied.at[0], 1, Status::AccessDenied));

        KernelHandle<VmoDispatcher> vmo;
        Rights vmo_rights = Rights::None;
        ASSERT_OK(VmoDispatcher::create_resident(PAGE_SIZE, vmo, vmo_rights));
        auto memory = Handle::make(std::move(vmo), vmo_rights, Handle::Charge::Nobody);
        ASSERT_TRUE(static_cast<bool>(memory));
        auto const not_an_endpoint = pair.tables.client->add(std::move(memory));
        ASSERT_TRUE(pair.call(not_an_endpoint, 2));
        EXPECT_EQ(0u, pair.enter_client());
        auto const wrong = take_answers(client);
        ASSERT_EQ(1u, wrong.count);
        EXPECT_TRUE(is_failure(wrong.at[0], 2, Status::BadType));
    }

    struct WaitSendArgs {
        ustl::Arc<HandleTable> table{};
        ours::Uandle ring_cap = ours::Uandle::Invalid;
        sync::Event started{};
        std::atomic<u32> submitted{0};
        std::atomic<Status> status{Status::InternalError};
    };

    auto ring_wait_send_thread(void *const arg) -> i32 {
        auto &w = *static_cast<WaitSendArgs *>(arg);
        u32 sub = 0;
        u32 rdy = 0;
        w.started.signal();
        auto const st = enter_ring(w.table, w.ring_cap, /*max_submit=*/16,
                                   EventRingEnterOptions::WaitSend, INSTANT_INFINITE, &sub, &rdy);
        w.submitted.store(sub, std::memory_order_relaxed);
        w.status.store(st, std::memory_order_release);
        return 0;
    }

    KTEST(EventRing, ReservedAsyncIrqUnderRpcFloodInPlaceBackpressureAndWaitSend) {
        DomainTables tables;
        ASSERT_OK(tables.open());

        ours::Uandle server_cap = ours::Uandle::Invalid;
        KernelHandle<VmoDispatcher> server_vmo;
        Rights server_rights = Rights::None;
        SharedPage *server_page = nullptr;
        ASSERT_OK(tables.create_ring(SERVER_DOMAIN, EventRingCreateOptions::None, &server_cap,
                                     &server_vmo, &server_rights, &server_page));

        ours::Uandle client_cap = ours::Uandle::Invalid;
        KernelHandle<VmoDispatcher> client_vmo;
        Rights client_rights = Rights::None;
        SharedPage *client_page = nullptr;
        ASSERT_OK(tables.create_ring(CLIENT_DOMAIN, EventRingCreateOptions::None, &client_cap,
                                     &client_vmo, &client_rights, &client_page));

        auto const client_send =
            tables.give(*tables.server, server_cap, Rights::Write, 0x700ull, *tables.client);
        ASSERT_NE(ours::Uandle::Invalid, client_send);

        ours::Uandle virt_hw = ours::Uandle::Invalid;
        ASSERT_OK(tables.make_virtual_irq(SERVER_DOMAIN, Rights::SameRights, &virt_hw));

        ours::EventRingView server_ep{*server_page, server_cap};
        ours::EventRingView client_ep{*client_page, client_cap};

        // Bind 1 Oneshot HwToken onto the 16-slot server ring -> 1 reserved async slot, leaving
        // exactly 15 unreserved user RPC slots.
        auto const hw_slot = virt_hw;
        ASSERT_TRUE(
            server_ep
                .push_sq(SubmissionEntry::make_interrupt_bind(hw_slot, server_ep.handle(), 0x88ull))
                .has_value());
        u32 submitted = 0;
        u32 cq_ready = 0;
        ASSERT_OK(enter_ring(tables.server, server_cap, 4, EventRingEnterOptions::None, &submitted,
                             &cq_ready));
        EXPECT_EQ(1u, submitted);

        // Deadline timeout check on an empty CQ with EventRingEnterOptions::Wait.
        auto const past_deadline = static_cast<Instant>(
            (time::SteadyClock::now() + Milliseconds(2)).time_since_epoch().count());
        EXPECT_EQ(Status::TimeOut,
                  enter_ring(tables.server, server_cap, 0, EventRingEnterOptions::Wait,
                             past_deadline, &submitted, &cq_ready));

        // Client floods all 16 SQ slots toward server_ring.
        for (u32 i = 0; i < EVENT_RING_CAPACITY; ++i) {
            ASSERT_TRUE(client_ep
                            .push_sq(SubmissionEntry::make_one_way(client_send, /*ordinal=*/500,
                                                                   /*correlation_id=*/i + 1u,
                                                                   static_cast<u64>(i + 10u)))
                            .has_value());
        }
        ASSERT_OK(enter_ring(tables.client, client_cap, 16, EventRingEnterOptions::None, &submitted,
                             &cq_ready));
        // Exactly 15 user RPCs fit; the 16th remains intact in place at client sq_ctrl.head!
        EXPECT_EQ(15u, submitted);
        EXPECT_EQ(15u, client_page->sq_ctrl.head.load(std::memory_order_acquire));
        EXPECT_EQ(16u, client_page->sq_ctrl.tail.load(std::memory_order_acquire));

        // Non-blocking / immediate-deadline WaitSend times out while preserving the 16th SQE.
        EXPECT_EQ(Status::TimeOut,
                  enter_ring(tables.client, client_cap, 16, EventRingEnterOptions::WaitSend,
                             /*deadline=*/0, &submitted, &cq_ready));
        EXPECT_EQ(0u, submitted);
        EXPECT_EQ(15u, client_page->sq_ctrl.head.load(std::memory_order_acquire));

        // Fire the bound HwToken while user RPCs have 100% saturated their 15-slot quota: the IRQ
        // MUST land in its pre-reserved 16th CQ slot with zero dropped interrupts!
        ASSERT_TRUE(
            server_ep.push_sq(SubmissionEntry::make_interrupt_trigger(hw_slot, 0x9999'1234ull))
                .has_value());
        ASSERT_OK(enter_ring(tables.server, server_cap, 4, EventRingEnterOptions::None, &submitted,
                             &cq_ready));
        EXPECT_EQ(1u, submitted);
        EXPECT_EQ(16u, cq_ready);

        // Spawn a sender thread blocked in WaitSend waiting for server CQ room.
        WaitSendArgs ws{.table = tables.client, .ring_cap = client_cap};
        // It waits for room in the server's ring, and goes on waiting while that is open.
        ktest::ThreadGroup threads{[&] { auto _ = tables.server->close(server_cap); }};
        auto *const sender =
            threads.spawn("er-wait-send", &ring_wait_send_thread, &ws, task::DEFAULT_PRIORITY);
        ASSERT_NONNULL(sender);
        auto _ = sender->resume();
        ASSERT_OK(ws.started.wait());
        auto _ = Thread::Current::sleep_for(Milliseconds(5), task::Interruptible::No);

        // Server drains all 16 CQEs (15 RPCs + 1 IrqFired) and re-enters kernel to wake WaitSend!
        u32 rpc_seen = 0;
        u32 irq_seen = 0;
        ASSERT_TRUE(server_ep
                        .drain_cq(16,
                                  [&](CompletionEntry const &cqe) {
                                      if (cqe.kind == CompletionKind::IrqFired) {
                                          EXPECT_EQ(0x88ull, cqe.sender_badge);
                                          EXPECT_EQ(0x9999'1234ull,
                                                    cqe.read_inline<u64>().value_or(0u));
                                          ++irq_seen;
                                      } else {
                                          ++rpc_seen;
                                      }
                                  })
                        .has_value());
        EXPECT_EQ(15u, rpc_seen);
        EXPECT_EQ(1u, irq_seen);
        ASSERT_OK(enter_ring(tables.server, server_cap, 0, EventRingEnterOptions::None, &submitted,
                             &cq_ready));

        i32 retcode = 0;
        ASSERT_OK(threads.join(sender, &retcode, Seconds(3)));
        EXPECT_EQ(Status::Ok, ws.status.load(std::memory_order_acquire));
        EXPECT_EQ(1u, ws.submitted.load(std::memory_order_relaxed));
        EXPECT_EQ(16u, client_page->sq_ctrl.head.load(std::memory_order_acquire));

        u64 last_val = 0;
        ASSERT_TRUE(server_ep
                        .drain_cq(4,
                                  [&](CompletionEntry const &cqe) {
                                      last_val = cqe.read_inline<u64>().value_or(0u);
                                  })
                        .has_value());
        EXPECT_EQ(25ull, last_val);
    }

    KTEST(EventRing, TimerDispatcherAndAtomicSqeChain) {
        DomainTables tables;
        ASSERT_OK(tables.open());

        ours::Uandle server_cap = ours::Uandle::Invalid;
        KernelHandle<VmoDispatcher> server_vmo;
        Rights server_rights = Rights::None;
        SharedPage *server_page = nullptr;
        ASSERT_OK(tables.create_ring(SERVER_DOMAIN, EventRingCreateOptions::None, &server_cap,
                                     &server_vmo, &server_rights, &server_page));

        ours::Uandle client_cap = ours::Uandle::Invalid;
        KernelHandle<VmoDispatcher> client_vmo;
        Rights client_rights = Rights::None;
        SharedPage *client_page = nullptr;
        ASSERT_OK(tables.create_ring(CLIENT_DOMAIN, EventRingCreateOptions::None, &client_cap,
                                     &client_vmo, &client_rights, &client_page));

        ours::EventRingView server_ep{*server_page, server_cap};
        ours::EventRingView client_ep{*client_page, client_cap};

        // 1. TimerDispatcher: ArmAbsolute fires CompletionKind::TimerExpired and asserts
        // Signals::Signaled; Arm + Cancel disarms; closing the last handle while armed cancels
        // and releases its reserved ring credit.
        KernelHandle<object::TimerDispatcher> timer_kh;
        Rights timer_rights = Rights::None;
        ASSERT_OK(object::TimerDispatcher::create(&timer_kh, &timer_rights));
        auto timer_ref = timer_kh.dispatcher();
        auto timer_handle = Handle::make(std::move(timer_kh), timer_rights, Handle::Charge::Nobody);
        ASSERT_TRUE(static_cast<bool>(timer_handle));
        auto const timer_slot = tables.server->add(std::move(timer_handle));
        ASSERT_NE(ours::Uandle::Invalid, timer_slot);

        auto const fire_at = static_cast<Instant>(
            (time::SteadyClock::now() + Milliseconds(4)).time_since_epoch().count());
        auto const wait_limit = static_cast<Instant>(
            (time::SteadyClock::now() + Seconds(2)).time_since_epoch().count());

        ASSERT_TRUE(server_ep
                        .push_sq(SubmissionEntry::make_timer_arm(
                            timer_slot, server_ep.handle(), /*timer_badge=*/0x5150ull, fire_at))
                        .has_value());
        u32 submitted = 0;
        u32 cq_ready = 0;
        ASSERT_OK(enter_ring(tables.server, server_cap, 4, EventRingEnterOptions::Wait, wait_limit,
                             &submitted, &cq_ready));
        EXPECT_EQ(1u, submitted);
        EXPECT_EQ(1u, cq_ready);
        // The signal follows the completion, from a Dpc.
        for (u32 tries = 0; !(timer_ref->signals() & Signals::Signaled) && tries < 1000; ++tries) {
            auto _ = Thread::Current::sleep_for(Milliseconds(1), task::Interruptible::No);
        }
        EXPECT_NE(Signals::None, timer_ref->signals() & Signals::Signaled);

        u64 timer_badge_seen = 0;
        u64 timer_ts_seen = 0;
        ASSERT_TRUE(server_ep
                        .drain_cq(4,
                                  [&](CompletionEntry const &cqe) {
                                      EXPECT_EQ(CompletionKind::TimerExpired, cqe.kind);
                                      timer_badge_seen = cqe.sender_badge;
                                      timer_ts_seen = cqe.read_inline<u64>().value_or(0u);
                                  })
                        .has_value());
        EXPECT_EQ(0x5150ull, timer_badge_seen);
        EXPECT_GE(timer_ts_seen, static_cast<u64>(fire_at));

        auto const far_future = static_cast<Instant>(
            (time::SteadyClock::now() + Seconds(30)).time_since_epoch().count());
        ASSERT_TRUE(server_ep
                        .push_sq(SubmissionEntry::make_timer_arm(timer_slot, server_ep.handle(),
                                                                 0x5151ull, far_future))
                        .has_value());
        ASSERT_TRUE(server_ep.push_sq(SubmissionEntry::make_timer_cancel(timer_slot)).has_value());
        ASSERT_OK(enter_ring(tables.server, server_cap, 4, EventRingEnterOptions::None, &submitted,
                             &cq_ready));
        EXPECT_EQ(2u, submitted);
        EXPECT_EQ(0u, cq_ready);
        EXPECT_EQ(Signals::None, timer_ref->signals() & Signals::Signaled);

        // 2. Arm timer on the 16-slot ring, saturate the 15 unreserved slots, verify the 16th is
        // backpressured, then close the last timer handle and confirm credit is immediately freed.
        auto const client_to_server =
            tables.give(*tables.server, server_cap, Rights::Write, 0xCA77ull, *tables.client);
        ASSERT_NE(ours::Uandle::Invalid, client_to_server);

        ASSERT_TRUE(server_ep
                        .push_sq(SubmissionEntry::make_timer_arm(timer_slot, server_ep.handle(),
                                                                 0x5152ull, far_future))
                        .has_value());
        ASSERT_OK(enter_ring(tables.server, server_cap, 4, EventRingEnterOptions::None, &submitted,
                             &cq_ready));
        EXPECT_EQ(1u, submitted);

        for (u32 i = 0; i < 16u; ++i) {
            ASSERT_TRUE(
                client_ep
                    .push_sq(SubmissionEntry::make_one_way(client_to_server, /*ordinal=*/1u, i, i))
                    .has_value());
        }
        ASSERT_OK(enter_ring(tables.client, client_cap, 16, EventRingEnterOptions::None, &submitted,
                             &cq_ready));
        EXPECT_EQ(15u, submitted);

        auto closed_timer = tables.server->close(timer_slot);
        ASSERT_TRUE(static_cast<bool>(closed_timer));
        closed_timer.reset();
        timer_ref.reset();

        ASSERT_OK(enter_ring(tables.client, client_cap, 16, EventRingEnterOptions::None, &submitted,
                             &cq_ready));
        EXPECT_EQ(1u, submitted);

        ASSERT_TRUE(server_ep.drain_cq(16, [](CompletionEntry const &) {}).has_value());

        // 3. SQE_FLAG_CHAIN: all-or-nothing multi-handle transaction (including Move rollback).

        KernelHandle<VmoDispatcher> vmo1;
        KernelHandle<VmoDispatcher> vmo2;
        Rights r1 = Rights::None;
        Rights r2 = Rights::None;
        ASSERT_OK(VmoDispatcher::create_resident(EVENT_RING_VMO_BYTES, vmo1, r1));
        ASSERT_OK(VmoDispatcher::create_resident(EVENT_RING_VMO_BYTES, vmo2, r2));
        auto h1 = Handle::make(std::move(vmo1), r1, Handle::Charge::Nobody);
        auto h2 = Handle::make(std::move(vmo2), r2, Handle::Charge::Nobody);
        ASSERT_TRUE(static_cast<bool>(h1));
        ASSERT_TRUE(static_cast<bool>(h2));
        auto const f1 = tables.client->add(std::move(h1));
        auto const f2 = tables.client->add(std::move(h2));

        // Chain [Move(f1) (CHAIN), bogus handle]: entire transaction MUST roll back (0 CQEs!)
        // and return f1 intact to CLIENT_DOMAIN's handle table.
        ASSERT_TRUE(
            client_ep
                .push_sq(SubmissionEntry::make_handle_transfer_one_way(
                             client_to_server,
                             HandleTransferDesc::single(f1, HandleTransferOp::Move,
                                                        ours::Rights::Read, static_cast<u8>(1u)),
                             /*ordinal=*/600, /*correlation_id=*/1)
                             .with_chain())
                .has_value());
        ASSERT_TRUE(client_ep
                        .push_sq(SubmissionEntry::make_handle_transfer_one_way(
                            client_to_server,
                            HandleTransferDesc::single(ours::Uandle::Invalid,
                                                       HandleTransferOp::Move, ours::Rights::Read,
                                                       /*tag=*/2),
                            /*ordinal=*/600, /*correlation_id=*/2))
                        .has_value());
        ASSERT_OK(enter_ring(tables.client, client_cap, 8, EventRingEnterOptions::None, &submitted,
                             &cq_ready));
        EXPECT_EQ(0u, submitted);
        ASSERT_OK(enter_ring(tables.server, server_cap, 0, EventRingEnterOptions::None, &submitted,
                             &cq_ready));
        EXPECT_EQ(0u, cq_ready);
        ustl::Arc<VmoDispatcher> restored_vmo;
        ASSERT_OK(tables.client->get_dispatcher(f1, Rights::Read | Rights::Write, &restored_vmo));
        restored_vmo.reset();

        // Chain [Move(f1) (CHAIN), Duplicate(f2)]: both commit atomically in order!
        ASSERT_TRUE(
            client_ep
                .push_sq(SubmissionEntry::make_handle_transfer_one_way(
                             client_to_server,
                             HandleTransferDesc::single(f1, HandleTransferOp::Move,
                                                        ours::Rights::Read, static_cast<u8>(11u)),
                             /*ordinal=*/601, /*correlation_id=*/11)
                             .with_chain())
                .has_value());
        ASSERT_TRUE(client_ep
                        .push_sq(SubmissionEntry::make_handle_transfer_one_way(
                            client_to_server,
                            HandleTransferDesc::single(f2, HandleTransferOp::Duplicate,
                                                       ours::Rights::Read | ours::Rights::Write,
                                                       static_cast<u8>(22u)),
                            /*ordinal=*/601, /*correlation_id=*/22))
                        .has_value());
        ASSERT_OK(enter_ring(tables.client, client_cap, 8, EventRingEnterOptions::None, &submitted,
                             &cq_ready));
        EXPECT_EQ(2u, submitted);
        EXPECT_EQ(Status::BadHandle,
                  tables.client->get_dispatcher(f1, Rights::Read, &restored_vmo));
        ASSERT_OK(tables.client->get_dispatcher(f2, Rights::Read, &restored_vmo));

        u32 xfer_tags = 0;
        ASSERT_TRUE(server_ep
                        .drain_cq(8,
                                  [&](CompletionEntry const &cqe) {
                                      auto const xfer = cqe.read_handle_transfer();
                                      ASSERT_TRUE(xfer.has_value());
                                      xfer_tags = xfer_tags * 100u + xfer->user_tag;
                                  })
                        .has_value());
        EXPECT_EQ(1122u, xfer_tags);
    }

    // A chain that fails after one of its sends has minted a reply handle rolls that handle back.
    // Both sites here find the failure while looking at the reply slots of the ring the first send
    // minted on, so the rollback must not run with that ring's lock held.
    KTEST(EventRing, ClosingTheServerRingAnswersItsPendingCallsWithPeerClosed) {
        CallPair pair;
        ASSERT_OK(pair.open());
        ASSERT_TRUE(pair.call(pair.send, 1));
        ASSERT_TRUE(pair.call(pair.send, 2));
        ASSERT_EQ(2u, pair.enter_client());

        ASSERT_TRUE(static_cast<bool>(pair.tables.server->close(pair.server_cap)));

        auto client = pair.client();
        auto const got = take_answers(client);
        ASSERT_EQ(2u, got.count);
        EXPECT_TRUE(is_failure(got.at[0], 1, Status::PeerClosed));
        EXPECT_TRUE(is_failure(got.at[1], 2, Status::PeerClosed));
    }

    KTEST(EventRing, ClosingAReplyHandleAnswersTheCallWithCancelled) {
        CallPair pair;
        ASSERT_OK(pair.open());
        ASSERT_TRUE(pair.call(pair.send, 7));
        ASSERT_EQ(1u, pair.enter_client());
        auto server = pair.server();
        auto const request = take_answers(server);
        ASSERT_EQ(1u, request.count);

        ASSERT_OK(EventRingDispatcher::cancel_reply(*pair.tables.server, request.at[0].reply));

        auto client = pair.client();
        auto const got = take_answers(client);
        ASSERT_EQ(1u, got.count);
        EXPECT_TRUE(is_failure(got.at[0], 7, Status::Cancelled));
    }

    KTEST(EventRing, ARefusedSendStillAnswersTheCaller) {
        CallPair pair;
        ASSERT_OK(pair.open());
        auto server = pair.server();
        auto client = pair.client();
        auto const nothing = ours::Uandle::Invalid;

        ASSERT_TRUE(pair.call(nothing, 1));
        EXPECT_EQ(0u, pair.enter_client());
        auto const unknown = take_answers(client);
        ASSERT_EQ(1u, unknown.count);
        EXPECT_TRUE(is_failure(unknown.at[0], 1, Status::BadHandle));

        // A refused chain answers each of its calls, and delivers none of them.
        ASSERT_TRUE(
            client
                .push_sq(SubmissionEntry::make_send(pair.send, pair.client_cap, 1, 2, EchoReq{})
                             .with_chain())
                .has_value());
        ASSERT_TRUE(pair.call(nothing, 3));
        EXPECT_EQ(0u, pair.enter_client());
        auto const chain = take_answers(client);
        ASSERT_EQ(2u, chain.count);
        EXPECT_TRUE(is_failure(chain.at[0], 2, Status::Cancelled));
        EXPECT_TRUE(is_failure(chain.at[1], 3, Status::BadHandle));
        EXPECT_EQ(0u, take_answers(server).count);

        ASSERT_TRUE(static_cast<bool>(pair.tables.server->close(pair.server_cap)));
        ASSERT_TRUE(pair.call(pair.send, 4));
        EXPECT_EQ(0u, pair.enter_client());
        auto const closed = take_answers(client);
        ASSERT_EQ(1u, closed.count);
        EXPECT_TRUE(is_failure(closed.at[0], 4, Status::PeerClosed));
    }

    KTEST(EventRing, CallsBeyondTheReplyRingsRoomStayQueued) {
        CallPair pair;
        ASSERT_OK(pair.open());
        auto server = pair.server();
        auto client = pair.client();

        // Each call keeps one slot of the client's completion queue for its answer, and one slot
        // is never given to calls, so the last of these has to wait.
        for (u32 i = 0; i < EVENT_RING_CAPACITY; ++i) {
            ASSERT_TRUE(pair.call(pair.send, i + 1u));
        }
        ASSERT_EQ(EVENT_RING_CAPACITY - 1u, pair.enter_client());
        auto const requests = take_answers(server);
        ASSERT_EQ(EVENT_RING_CAPACITY - 1u, requests.count);

        // Nothing else can take the kept slots, so an answer is never held back.
        ASSERT_OK(post_irq(*pair.tables.client, pair.client_cap, 1, 1));
        EXPECT_EQ(Status::ShouldWait, post_irq(*pair.tables.client, pair.client_cap, 2, 2));
        for (usize i = 0; i < requests.count; ++i) {
            ASSERT_TRUE(
                server.push_sq(SubmissionEntry::make_reply(requests.at[i].reply, 1, 0, EchoResp{}))
                    .has_value());
        }
        EXPECT_EQ(EVENT_RING_CAPACITY - 1u, pair.enter_server());
        EXPECT_EQ(EVENT_RING_CAPACITY, take_answers(client).count);

        EXPECT_EQ(1u, pair.enter_client());
        EXPECT_EQ(1u, take_answers(server).count);
    }

    KTEST(EventRing, CallsSentOverUndrainedAnswersAreAnsweredToo) {
        CallPair pair;
        ASSERT_OK(pair.open());
        auto server = pair.server();
        auto client = pair.client();

        // The server takes every request the kernel let through and answers it.
        auto const serve = [&]() -> u32 {
            auto const requests = take_answers(server);
            for (usize i = 0; i < requests.count; ++i) {
                auto _ = server.push_sq(
                    SubmissionEntry::make_reply(requests.at[i].reply, 1, 0, EchoResp{}));
            }
            return pair.enter_server();
        };

        // The client drains nothing between the two rounds, so the answers of the first still fill
        // its queue when the calls of the second are made.
        u32 taken = 0;
        for (u32 round = 0; round < 2; ++round) {
            for (u32 i = 0; i < EVENT_RING_CAPACITY - 1u; ++i) {
                ASSERT_TRUE(pair.call(pair.send, taken + i + 1u));
            }
            auto const sent = pair.enter_client();
            ASSERT_EQ(sent, serve());
            taken += sent;
        }

        // However many calls the kernel took, each has an answer.
        u32 answered = 0;
        for (u32 pass = 0; pass < 4; ++pass) {
            answered += static_cast<u32>(take_answers(client).count);
            taken += pair.enter_client();
            auto _ = serve();
        }
        EXPECT_EQ(taken, answered);
    }

    KTEST(EventRing, CallsSentOverUndrainedMessagesAreAnswered) {
        constexpr u32 MESSAGES = 10;
        CallPair pair;
        ASSERT_OK(pair.open());
        auto server = pair.server();
        auto client = pair.client();

        for (u32 i = 0; i < MESSAGES; ++i) {
            ASSERT_OK(post_irq(*pair.tables.client, pair.client_cap, i, i));
        }
        for (u32 i = 0; i < EVENT_RING_CAPACITY; ++i) {
            ASSERT_TRUE(pair.call(pair.send, i + 1u));
        }
        auto const taken = pair.enter_client();
        auto const requests = take_answers(server);
        ASSERT_EQ(taken, requests.count);
        for (usize i = 0; i < requests.count; ++i) {
            ASSERT_TRUE(
                server.push_sq(SubmissionEntry::make_reply(requests.at[i].reply, 1, 0, EchoResp{}))
                    .has_value());
        }
        ASSERT_EQ(taken, pair.enter_server());
        EXPECT_EQ(MESSAGES + taken, take_answers(client).count);
    }

    KTEST(EventRing, ATimerArmedOverAFullQueueStillFires) {
        CallPair pair;
        ASSERT_OK(pair.open());
        auto client = pair.client();

        KernelHandle<object::TimerDispatcher> timer;
        Rights rights = Rights::None;
        ASSERT_OK(object::TimerDispatcher::create(&timer, &rights));
        auto handle = Handle::make(std::move(timer), rights, Handle::Charge::Nobody);
        ASSERT_TRUE(static_cast<bool>(handle));
        auto const timer_cap = pair.tables.client->add(std::move(handle));

        for (u32 i = 0; i < EVENT_RING_CAPACITY; ++i) {
            ASSERT_OK(post_irq(*pair.tables.client, pair.client_cap, i, i));
        }
        auto const from_now = [](Milliseconds const wait) {
            return static_cast<Instant>(
                (time::SteadyClock::now() + wait).time_since_epoch().count());
        };
        ASSERT_TRUE(client
                        .push_sq(SubmissionEntry::make_timer_arm(timer_cap, client.handle(),
                                                                 /*timer_badge=*/0x71ull,
                                                                 from_now(Milliseconds(1))))
                        .has_value());
        EXPECT_EQ(0u, pair.enter_client());
        // Past the deadline with the queue still full.
        auto _ = Thread::Current::sleep_for(Milliseconds(5), task::Interruptible::No);
        EXPECT_EQ(EVENT_RING_CAPACITY, take_answers(client).count);

        u32 submitted = 0;
        u32 cq_ready = 0;
        EXPECT_OK(enter_ring(pair.tables.client, pair.client_cap, 1, EventRingEnterOptions::Wait,
                             from_now(Milliseconds(500)), &submitted, &cq_ready));
        auto const fired = take_answers(client);
        ASSERT_EQ(1u, fired.count);
        EXPECT_EQ(CompletionKind::TimerExpired, fired.at[0].kind);
        EXPECT_EQ(0x71ull, fired.at[0].sender_badge);
    }

    KTEST(EventRing, AnInterruptKeepsToOneSlotUntilItIsRead) {
        CallPair pair;
        ASSERT_OK(pair.open());
        auto server = pair.server();
        auto client = pair.client();

        ours::Uandle irq_cap = ours::Uandle::Invalid;
        ASSERT_OK(pair.tables.make_virtual_irq(CLIENT_DOMAIN, Rights::SameRights, &irq_cap));
        ustl::Arc<InterruptDispatcher> irq;
        ASSERT_OK(pair.tables.client->get_dispatcher(irq_cap, Rights::Signal, &irq));
        ASSERT_TRUE(client
                        .push_sq(SubmissionEntry::make_interrupt_bind(irq_cap, client.handle(),
                                                                      /*vector_badge=*/0x19ull))
                        .has_value());
        ASSERT_EQ(1u, pair.enter_client());

        // With the interrupt's, every slot that can be set aside is.
        constexpr u32 CALLS = EVENT_RING_CAPACITY - 2u;
        for (u32 i = 0; i < CALLS; ++i) {
            ASSERT_TRUE(pair.call(pair.send, i + 1u));
        }
        ASSERT_EQ(CALLS, pair.enter_client());

        // Acks sent without reading the completion must not let the interrupt take another slot.
        ASSERT_OK(irq->trigger(100));
        ASSERT_OK(irq->trigger(200));
        EXPECT_EQ(Status::ShouldWait, irq->ack());
        for (u32 i = 0; i < 2; ++i) {
            ASSERT_TRUE(client.push_sq(SubmissionEntry::make_interrupt_ack(irq_cap)).has_value());
            EXPECT_EQ(0u, pair.enter_client());
            ASSERT_OK(irq->trigger(300));
        }

        auto const requests = take_answers(server);
        ASSERT_EQ(CALLS, requests.count);
        for (usize i = 0; i < requests.count; ++i) {
            ASSERT_TRUE(
                server.push_sq(SubmissionEntry::make_reply(requests.at[i].reply, 1, 0, EchoResp{}))
                    .has_value());
        }
        ASSERT_EQ(CALLS, pair.enter_server());
        auto const first = take_answers(client);
        ASSERT_EQ(CALLS + 1u, first.count);
        EXPECT_EQ(CompletionKind::IrqFired, first.at[0].kind);
        EXPECT_EQ(100u, first.at[0].read_inline<u64>().value_or(0u));

        // Once it is read the first ack is taken, and sends what arrived meanwhile; the second
        // waits for that one to be read in turn.
        EXPECT_EQ(1u, pair.enter_client());
        auto const second = take_answers(client);
        ASSERT_EQ(1u, second.count);
        EXPECT_EQ(200u, second.at[0].read_inline<u64>().value_or(0u));
        EXPECT_EQ(1u, pair.enter_client());
        EXPECT_EQ(0u, take_answers(client).count);

        // Nothing is owed any more, so the next one goes out at once.
        ASSERT_OK(irq->trigger(400));
        auto const third = take_answers(client);
        ASSERT_EQ(1u, third.count);
        EXPECT_EQ(400u, third.at[0].read_inline<u64>().value_or(0u));
    }

    KTEST(EventRing, FailedChainRollsBackItsReplyHandlesWithoutDeadlock) {
        DomainTables tables;
        ASSERT_OK(tables.open());

        ours::Uandle server_cap = ours::Uandle::Invalid;
        KernelHandle<VmoDispatcher> server_vmo;
        Rights server_vmo_rights = Rights::None;
        SharedPage *server_page = nullptr;
        ASSERT_OK(tables.create_ring(SERVER_DOMAIN, EventRingCreateOptions::None, &server_cap,
                                     &server_vmo, &server_vmo_rights, &server_page));
        ours::Uandle client_cap = ours::Uandle::Invalid;
        KernelHandle<VmoDispatcher> client_vmo;
        Rights client_vmo_rights = Rights::None;
        SharedPage *client_page = nullptr;
        // Large enough to keep an answer's slot for every call the server can hold.
        ASSERT_OK(tables.create_ring(CLIENT_DOMAIN, EventRingCreateOptions::Cap128, &client_cap,
                                     &client_vmo, &client_vmo_rights, &client_page));
        auto const client_send =
            tables.give(*tables.server, server_cap, Rights::Write, 0xC4A1ull, *tables.client);
        ASSERT_NE(ours::Uandle::Invalid, client_send);
        auto const server_self_send =
            tables.give(*tables.server, server_cap, Rights::Write, 0, *tables.server);
        ASSERT_NE(ours::Uandle::Invalid, server_self_send);
        ours::EventRingView server_ep{*server_page, server_cap};
        ours::EventRingView client_ep{client_page, 128, client_cap};

        u32 submitted = 0;
        u32 cq_ready = 0;
        auto const request = [](ours::Uandle const target, ours::Uandle const reply_ring,
                                u32 const corr) {
            return SubmissionEntry::make_send(target, reply_ring, /*ordinal=*/1, corr,
                                              EchoReq{.lhs = 1, .rhs = 2});
        };
        auto const response = [](ours::Uandle const reply) {
            return SubmissionEntry::make_reply(reply, /*ordinal=*/1,
                                               /*correlation_id=*/0,
                                               EchoResp{.sum = 3, .echoed_badge = 0});
        };

        // The reply check: a ring sends to itself and then replies with a handle already used up.
        ASSERT_TRUE(server_ep.push_sq(request(server_self_send, server_cap, 1)).has_value());
        ASSERT_OK(enter_ring(tables.server, server_cap, 8, EventRingEnterOptions::None, &submitted,
                             &cq_ready));
        ASSERT_EQ(1u, submitted);
        ours::Uandle spent = ours::Uandle::Invalid;
        ASSERT_TRUE(server_ep.drain_cq(8, [&](CompletionEntry const &cqe) { spent = cqe.reply; })
                        .has_value());
        ASSERT_TRUE(server_ep.push_sq(response(spent)).has_value());
        ASSERT_OK(enter_ring(tables.server, server_cap, 8, EventRingEnterOptions::None, &submitted,
                             &cq_ready));
        ASSERT_EQ(1u, submitted);
        ASSERT_TRUE(server_ep.drain_cq(8, [](CompletionEntry const &) {}).has_value());

        ASSERT_TRUE(
            server_ep.push_sq(request(server_self_send, server_cap, 2).with_chain()).has_value());
        ASSERT_TRUE(server_ep.push_sq(response(spent)).has_value());
        ASSERT_OK(enter_ring(tables.server, server_cap, 8, EventRingEnterOptions::None, &submitted,
                             &cq_ready));
        EXPECT_EQ(0u, submitted);
        // Only the refused chain's call comes back.
        auto const refused = take_answers(server_ep);
        ASSERT_EQ(1u, refused.count);
        EXPECT_TRUE(is_failure(refused.at[0], 2, Status::Cancelled));

        // The minting check: the server holds every reply slot but one, and a chain asks for two.
        constexpr u32 SLOTS = EventRingDispatcher::MAX_CALLS;
        ours::Uandle held = ours::Uandle::Invalid;
        for (u32 sent = 0; sent < SLOTS - 1; ++sent) {
            ASSERT_TRUE(client_ep.push_sq(request(client_send, client_cap, sent)).has_value());
            ASSERT_OK(enter_ring(tables.client, client_cap, 1, EventRingEnterOptions::None,
                                 &submitted, &cq_ready));
            ASSERT_EQ(1u, submitted);
            ASSERT_TRUE(server_ep.drain_cq(8, [&](CompletionEntry const &cqe) { held = cqe.reply; })
                            .has_value());
        }
        ASSERT_TRUE(
            client_ep.push_sq(request(client_send, client_cap, 100).with_chain()).has_value());
        ASSERT_TRUE(client_ep.push_sq(request(client_send, client_cap, 101)).has_value());
        ASSERT_OK(enter_ring(tables.client, client_cap, 8, EventRingEnterOptions::None, &submitted,
                             &cq_ready));
        EXPECT_EQ(0u, submitted);

        // One reply frees a second slot: the chain, still queued, now goes through whole.
        ASSERT_TRUE(server_ep.push_sq(response(held)).has_value());
        ASSERT_OK(enter_ring(tables.server, server_cap, 8, EventRingEnterOptions::None, &submitted,
                             &cq_ready));
        ASSERT_EQ(1u, submitted);
        ASSERT_OK(enter_ring(tables.client, client_cap, 8, EventRingEnterOptions::None, &submitted,
                             &cq_ready));
        EXPECT_EQ(2u, submitted);
    }

    KTEST(EventRing, InterruptDispatcherRingBindingExcludesPortAndReleasesCredit) {
        DomainTables tables;
        ASSERT_OK(tables.open());

        ours::Uandle ring_cap = ours::Uandle::Invalid;
        KernelHandle<VmoDispatcher> ring_vmo;
        Rights ring_rights = Rights::None;
        SharedPage *ring_page = nullptr;
        ASSERT_OK(tables.create_ring(SERVER_DOMAIN, EventRingCreateOptions::None, &ring_cap,
                                     &ring_vmo, &ring_rights, &ring_page));
        ours::EventRingView ep{*ring_page, ring_cap};

        ours::Uandle irq_h = ours::Uandle::Invalid;
        ASSERT_OK(tables.make_virtual_irq(SERVER_DOMAIN, Rights::SameRights, &irq_h));

        ASSERT_TRUE(ep.push_sq(SubmissionEntry::make_interrupt_bind(irq_h, ep.handle(), 0x42ull))
                        .has_value());
        u32 submitted = 0;
        u32 cq_ready = 0;
        ASSERT_OK(enter_ring(tables.server, ring_cap, 4, EventRingEnterOptions::None, &submitted,
                             &cq_ready));
        EXPECT_EQ(1u, submitted);

        // A ring-bound interrupt rejects wait() and port bind() while bound.
        ustl::Arc<InterruptDispatcher> irq_disp;
        ASSERT_OK(tables.server->get_dispatcher(irq_h, Rights::Read, &irq_disp));
        Instant ignored_ts = 0;
        EXPECT_EQ(Status::BadState, irq_disp->wait(&ignored_ts));
        KernelHandle<PortDispatcher> port_kh;
        Rights port_rights = Rights::None;
        ASSERT_OK(
            PortDispatcher::create(PortCreateOptions::BindToInterrupt, &port_kh, &port_rights));
        EXPECT_EQ(Status::AlreadyBound, irq_disp->bind(port_kh.dispatcher(), 1));

        // Closing the interrupt handle destroys it and releases its reserved async slot on the
        // ring so all 16 CQ slots are available again.
        ASSERT_TRUE(static_cast<bool>(tables.server->close(irq_h)));
        for (u32 i = 0; i < EVENT_RING_CAPACITY; ++i) {
            ASSERT_OK(post_irq(*tables.server, ring_cap, i, i));
        }
        EXPECT_EQ(Status::ShouldWait, post_irq(*tables.server, ring_cap, 99, 99));

        // Firing or destroying an interrupt whose bound ring has already closed is harmless.
        ours::Uandle irq2_h = ours::Uandle::Invalid;
        ASSERT_OK(tables.make_virtual_irq(SERVER_DOMAIN, Rights::SameRights, &irq2_h));
        ASSERT_TRUE(ep.drain_cq(EVENT_RING_CAPACITY, [](CompletionEntry const &) {}).has_value());
        ASSERT_TRUE(ep.push_sq(SubmissionEntry::make_interrupt_bind(irq2_h, ep.handle(), 0x43ull))
                        .has_value());
        ASSERT_OK(enter_ring(tables.server, ring_cap, 4, EventRingEnterOptions::None, &submitted,
                             &cq_ready));
        EXPECT_EQ(1u, submitted);
        ASSERT_TRUE(static_cast<bool>(tables.server->close(ring_cap)));

        ustl::Arc<InterruptDispatcher> irq2_disp;
        ASSERT_OK(tables.server->get_dispatcher(irq2_h, Rights::Signal, &irq2_disp));
        EXPECT_OK(irq2_disp->trigger(12345));
        ASSERT_TRUE(static_cast<bool>(tables.server->close(irq2_h)));
    }

    KTEST(EventRing, PhysicalHwTokenClaimsItsLineAtCreation) {
        DomainTables tables;
        ASSERT_OK(tables.open());

        // Physical InterruptEventDispatcher claims exclusive line ownership at creation time
        // (AlreadyBound on concurrent claim, released on close).
        auto const free_line = platform::pc::isa_irq_line(platform::pc::ISA_IRQ_SERIAL2);
        if (free_line != VIrqNum::Invalid && !irq::is_kernel_owned(free_line)) {
            ours::Uandle hw1 = ours::Uandle::Invalid;
            ours::Uandle hw2 = ours::Uandle::Invalid;
            ASSERT_OK(tables.make_physical_irq(SERVER_DOMAIN, free_line,
                                               InterruptOptions::ModeDefault, &hw1));
            EXPECT_EQ(Status::AlreadyBound,
                      tables.make_physical_irq(CLIENT_DOMAIN, free_line,
                                               InterruptOptions::ModeDefault, &hw2));
            ASSERT_TRUE(static_cast<bool>(tables.server->close(hw1)));
            ASSERT_OK(tables.make_physical_irq(CLIENT_DOMAIN, free_line,
                                               InterruptOptions::ModeDefault, &hw2));
            ASSERT_TRUE(static_cast<bool>(tables.client->close(hw2)));
        }
    }

    KTEST(EventRing, MoreThanSixtyFourTablesCanUseEventRings) {
        auto server = ustl::Arc<HandleTable>::adopt(new (mm::ALLOC_KERNEL) HandleTable());
        ASSERT_TRUE(static_cast<bool>(server));

        KernelHandle<EventRingDispatcher> server_kh;
        Rights server_rights = Rights::None;
        KernelHandle<VmoDispatcher> server_vmo;
        Rights vmo_rights = Rights::None;
        SharedPage *server_page = nullptr;
        ASSERT_OK(make_ring(server, EventRingCreateOptions::None, &server_kh, &server_rights,
                            &server_vmo, &vmo_rights, &server_page));
        auto server_h = Handle::make(std::move(server_kh), server_rights, Handle::Charge::Nobody);
        ASSERT_TRUE(static_cast<bool>(server_h));
        auto const server_cap = server->add(std::move(server_h));
        ours::EventRingView server_ep{*server_page, server_cap};

        // Keep 70 independent client tables alive simultaneously (> old MAX_DOMAINS = 64), each
        // holding a duplicated ring handle and its own badged send handle, and verify every one can
        // enter and send an RPC to the server ring.
        KernelHandle<EventRingDispatcher> shared_client_kh;
        Rights client_rights = Rights::None;
        KernelHandle<VmoDispatcher> client_vmo;
        SharedPage *client_page = nullptr;
        ASSERT_OK(make_ring(server, EventRingCreateOptions::None, &shared_client_kh, &client_rights,
                            &client_vmo, &vmo_rights, &client_page));
        auto seed_client_h =
            Handle::make(std::move(shared_client_kh), client_rights, Handle::Charge::Nobody);
        ASSERT_TRUE(static_cast<bool>(seed_client_h));
        auto const seed_client_cap = server->add(std::move(seed_client_h));

        static constexpr usize NUM_CLIENTS = 70;
        std::array<ustl::Arc<HandleTable>, NUM_CLIENTS> clients{};
        for (usize i = 0; i < NUM_CLIENTS; ++i) {
            clients[i] = ustl::Arc<HandleTable>::adopt(new (mm::ALLOC_KERNEL) HandleTable());
            ASSERT_TRUE(static_cast<bool>(clients[i]));

            ustl::Box<Handle> dup_ring;
            ASSERT_OK(server->duplicate(seed_client_cap, Rights::SameRights, &dup_ring));
            auto const client_cap = clients[i]->add(std::move(dup_ring));

            ustl::Box<Handle> minted;
            ASSERT_OK(server->mint(server_cap, Rights::Write, static_cast<u64>(i + 1u), &minted));
            auto const send_h = clients[i]->add(std::move(minted));

            ours::EventRingView client_ep{*client_page, client_cap};
            ASSERT_TRUE(client_ep
                            .push_sq(SubmissionEntry::make_one_way(
                                send_h, /*ordinal=*/1u, static_cast<u32>(i), static_cast<u64>(i)))
                            .has_value());
            u32 submitted = 0;
            u32 cq_ready = 0;
            ASSERT_OK(enter_ring(clients[i], client_cap, 4, EventRingEnterOptions::None, &submitted,
                                 &cq_ready));
            EXPECT_EQ(1u, submitted);

            u64 seen_badge = 0;
            ASSERT_TRUE(
                server_ep
                    .drain_cq(4, [&](CompletionEntry const &cqe) { seen_badge = cqe.sender_badge; })
                    .has_value());
            EXPECT_EQ(static_cast<u64>(i + 1u), seen_badge);
        }
        for (auto &c: clients) {
            auto _ = c->clean();
        }
        auto _ = server->clean();
    }

    constexpr auto RIGHTS_OF_A_PAYLOAD =
        Rights::Read | Rights::Duplicate | Rights::Transfer | Rights::Wait;

    /// Counts what its object tells it.
    class CountingObserver final: public object::SignalObserver {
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

    [[nodiscard]]
    auto names_a_vmo(HandleTable &table, ours::Uandle const value) -> bool {
        ustl::Arc<VmoDispatcher> found;
        return table.get_dispatcher(value, Rights::None, &found) == Status::Ok;
    }

    KTEST(EventRing, ARefusedChainLeavesTheRingItWouldHaveMovedWithItsSender) {
        CallPair pair;
        ASSERT_OK(pair.open());
        auto &tables = pair.tables;

        // The ring to move, and the server's way to send to it.
        auto moved = ours::Uandle::Invalid;
        KernelHandle<VmoDispatcher> moved_vmo;
        Rights rights = Rights::None;
        SharedPage *moved_page = nullptr;
        ASSERT_OK(tables.create_ring(CLIENT_DOMAIN, EventRingCreateOptions::None, &moved,
                                     &moved_vmo, &rights, &moved_page));
        auto const to_moved = tables.give(*tables.client, moved, Rights::Write, 9, *tables.server);
        ASSERT_NE(ours::Uandle::Invalid, to_moved);

        CountingObserver waiting;
        ustl::Arc<Dispatcher> watched;
        ASSERT_OK(tables.client->attach_observer(moved, &waiting, Signals::User0, &watched));

        // Move the ring to the server, then send to a service without a worker: refused whole.
        auto nobody = ours::Uandle::Invalid;
        ASSERT_OK(tables.make_endpoint(CLIENT_DOMAIN, &nobody));
        HandleTransferDesc const transfer{.op = HandleTransferOp::Move,
                                          .count = 1,
                                          .rights_mask = Rights::SameRights,
                                          .handles = {moved}};
        ASSERT_TRUE(
            pair.client()
                .push_sq(SubmissionEntry::make_handle_transfer_one_way(pair.send, transfer, 1, 1)
                             .with_chain())
                .has_value());
        ASSERT_TRUE(
            pair.client().push_sq(SubmissionEntry::make_one_way(nobody, 1, 2, u64{0})).has_value());
        EXPECT_EQ(0u, pair.enter_client());

        auto server = pair.server();
        auto const server_got = take_answers(server);
        EXPECT_EQ(0u, server_got.count, "the server is told nothing");
        ustl::Arc<EventRingDispatcher> ring;
        EXPECT_OK(tables.client->get_dispatcher(moved, Rights::Read, &ring),
                  "the sender has its ring, under the value it had");
        EXPECT_EQ(0u, waiting.cancelled, "and the wait it made through it");

        // A handle sent to the ring goes to the process that holds it.
        auto const payload =
            Handle::make(std::move(pair.server_vmo), RIGHTS_OF_A_PAYLOAD, Handle::Charge::Nobody);
        ASSERT_TRUE(static_cast<bool>(payload));
        ustl::Box<Handle> copy =
            Handle::make_from_existing(payload->dispatcher(), RIGHTS_OF_A_PAYLOAD);
        ASSERT_TRUE(static_cast<bool>(copy));
        auto const payload_value = tables.server->add(std::move(copy));
        HandleTransferDesc const gift{.op = HandleTransferOp::Duplicate,
                                      .count = 1,
                                      .rights_mask = Rights::SameRights,
                                      .handles = {payload_value}};
        ASSERT_TRUE(
            pair.server()
                .push_sq(SubmissionEntry::make_handle_transfer_one_way(to_moved, gift, 1, 3))
                .has_value());
        EXPECT_EQ(1u, pair.enter_server());
        ours::EventRingView moved_ep{*moved_page, moved};
        auto const got = take_answers(moved_ep);
        ASSERT_EQ(1u, got.count);
        auto const received = got.at[0].read_handle_transfer();
        ASSERT_TRUE(received.has_value());
        EXPECT_TRUE(names_a_vmo(*tables.client, received->handles[0]),
                    "the handle is in the table of the ring's holder");
        EXPECT_FALSE(names_a_vmo(*tables.server, received->handles[0]), "and in no other");

        auto ignored = Signals::None;
        auto _ = watched->detach_observer(&waiting, &ignored);
    }

    KTEST(EventRing, AMoveHeldBackForRoomChangesNothingUntilItGoesThrough) {
        CallPair pair;
        ASSERT_OK(pair.open());
        auto &tables = pair.tables;
        auto payload =
            Handle::make(std::move(pair.client_vmo), RIGHTS_OF_A_PAYLOAD, Handle::Charge::Nobody);
        ASSERT_TRUE(static_cast<bool>(payload));
        auto const moved = tables.client->add(std::move(payload));
        CountingObserver waiting;
        ustl::Arc<Dispatcher> watched;
        ASSERT_OK(tables.client->attach_observer(moved, &waiting, Signals::User0, &watched));

        // The server's queue is full of messages it has not read.
        for (usize i = 0; i < EVENT_RING_CAPACITY; ++i) {
            ASSERT_TRUE(pair.client()
                            .push_sq(SubmissionEntry::make_one_way(pair.send, 1,
                                                                   static_cast<u32>(i), u64{0}))
                            .has_value());
        }
        ASSERT_EQ(EVENT_RING_CAPACITY, usize{pair.enter_client()});

        HandleTransferDesc const transfer{.op = HandleTransferOp::Move,
                                          .count = 1,
                                          .rights_mask = Rights::Read | Rights::Transfer,
                                          .handles = {moved}};
        ASSERT_TRUE(
            pair.client()
                .push_sq(SubmissionEntry::make_handle_transfer_one_way(pair.send, transfer, 1, 99))
                .has_value());
        for (auto tries = 0; tries < 3; ++tries) {
            EXPECT_EQ(0u, pair.enter_client(), "no room: the move stays queued");
        }
        EXPECT_TRUE(names_a_vmo(*tables.client, moved), "the sender has the handle");
        EXPECT_EQ(0u, waiting.cancelled, "and the wait it made through it");

        auto server = pair.server();
        EXPECT_EQ(EVENT_RING_CAPACITY, take_answers(server).count);
        EXPECT_EQ(1u, pair.enter_client(), "with room it goes through");
        EXPECT_FALSE(names_a_vmo(*tables.client, moved), "the sender has it no more");
        EXPECT_EQ(1u, waiting.cancelled, "its wait has ended, once");
        auto const got = take_answers(server);
        ASSERT_EQ(1u, got.count);
        auto const received = got.at[0].read_handle_transfer();
        ASSERT_TRUE(received.has_value());
        ustl::Arc<VmoDispatcher> found;
        Rights held = Rights::None;
        EXPECT_OK(tables.server->get_dispatcher_with_rights(received->handles[0], Rights::None,
                                                            &found, &held));
        EXPECT_TRUE(held == (Rights::Read | Rights::Transfer), "with the rights asked for");
    }

    /// Looks a value up in a table, over and over, as a thread of the process would.
    struct Spy {
        HandleTable &table;
        ours::Uandle value = ours::Uandle::Invalid;
        std::atomic<bool> stop{false};
        u32 looks = 0;
        u32 found = 0;
    };

    auto spy_routine(void *const arg) -> i32 {
        auto &spy = *static_cast<Spy *>(arg);
        while (!spy.stop.load(std::memory_order_acquire)) {
            ustl::Arc<VmoDispatcher> object;
            spy.found += spy.table.get_dispatcher(spy.value, Rights::None, &object) == Status::Ok;
            spy.looks += 1;
        }
        return 0;
    }

    KTEST(EventRing, AReceiverNeverSeesAHandleOfAChainThatIsRefused) {
        if (Cpu::num_online_cpus() < 2) {
            KTEST_SKIP("needs two CPUs");
        }
        CallPair pair;
        ASSERT_OK(pair.open());
        auto &tables = pair.tables;
        auto payload =
            Handle::make(std::move(pair.client_vmo), RIGHTS_OF_A_PAYLOAD, Handle::Charge::Nobody);
        ASSERT_TRUE(static_cast<bool>(payload));
        // A moved handle stays the same one, so its value there is known before it arrives.
        Spy spy{.table = *tables.server, .value = tables.server->value_of(*payload)};
        auto const moved = tables.client->add(std::move(payload));
        auto nobody = ours::Uandle::Invalid;
        ASSERT_OK(tables.make_endpoint(CLIENT_DOMAIN, &nobody));

        auto *const thread =
            Thread::spawn("event-ring-spy", spy_routine, &spy, task::DEFAULT_PRIORITY);
        ASSERT_NONNULL(thread);
        auto _ = thread->resume();
        HandleTransferDesc const transfer{.op = HandleTransferOp::Move,
                                          .count = 1,
                                          .rights_mask = Rights::SameRights,
                                          .handles = {moved}};
        u32 chains = 0;
        auto const until = time::SteadyClock::now() + Milliseconds(300);
        while (time::SteadyClock::now() < until) {
            if (!pair.client().push_sq(
                    SubmissionEntry::make_handle_transfer_one_way(pair.send, transfer, 1, 1)
                        .with_chain()) ||
                !pair.client().push_sq(SubmissionEntry::make_one_way(nobody, 1, 2, u64{0})) ||
                pair.enter_client() != 0u) {
                break;
            }
            chains += 1;
        }
        spy.stop.store(true, std::memory_order_release);
        i32 answer = -1;
        ASSERT_OK(thread->join(&answer, time::Deadline::infinite()));
        log::info("eventring: {} refused chains, looked at {} times", chains, spy.looks);
        EXPECT_TRUE(time::SteadyClock::now() >= until, "every chain was taken and refused");
        EXPECT_EQ(0u, spy.found);
        ustl::Arc<VmoDispatcher> kept;
        EXPECT_OK(tables.client->get_dispatcher(moved, Rights::None, &kept));
    }

    KTEST(EventRing, TheNameOfAReplyAnswersNothingElse) {
        CallPair pair;
        ASSERT_OK(pair.open());
        ASSERT_TRUE(pair.call(pair.send, 7));
        ASSERT_EQ(1u, pair.enter_client());
        auto server = pair.server();
        auto const request = take_answers(server);
        ASSERT_EQ(1u, request.count);
        auto const reply = request.at[0].reply;

        auto &table = *pair.tables.server;
        ustl::Box<Handle> made;
        EXPECT_EQ(Status::AccessDenied, table.mint(reply, Rights::Write, 5, &made));
        EXPECT_EQ(Status::AccessDenied, table.duplicate(reply, Rights::SameRights, &made));
        object::RevocationTarget target;
        EXPECT_EQ(Status::AccessDenied, table.get_revocable(reply, &target));

        // None of it used the call up.
        ASSERT_TRUE(server.push_sq(SubmissionEntry::make_reply(reply, 1, 7, EchoResp{.sum = 3}))
                        .has_value());
        EXPECT_EQ(1u, pair.enter_server());
        auto client = pair.client();
        EXPECT_EQ(1u, take_answers(client).count);
    }

    KTEST(EventRing, ASenderThatWaitsForRoomIsLetGoWhenTheRingCloses) {
        CallPair pair;
        ASSERT_OK(pair.open());
        for (usize i = 0; i < EVENT_RING_CAPACITY; ++i) {
            ASSERT_TRUE(pair.client()
                            .push_sq(SubmissionEntry::make_one_way(pair.send, 1, 1, u64{i}))
                            .has_value());
        }
        ASSERT_EQ(EVENT_RING_CAPACITY, usize{pair.enter_client()});
        ASSERT_TRUE(pair.client()
                        .push_sq(SubmissionEntry::make_one_way(pair.send, 1, 2, u64{0}))
                        .has_value());

        WaitSendArgs waiting{.table = pair.tables.client, .ring_cap = pair.client_cap};
        ktest::ThreadGroup threads{[&] { auto _ = pair.tables.server->close(pair.server_cap); }};
        auto *const sender = threads.spawn("er-closed-send", &ring_wait_send_thread, &waiting,
                                           task::DEFAULT_PRIORITY);
        ASSERT_NONNULL(sender);
        auto _ = sender->resume();
        ASSERT_OK(waiting.started.wait());
        auto _ = Thread::Current::sleep_for(Milliseconds(5), task::Interruptible::No);
        EXPECT_EQ(Status::InternalError, waiting.status.load(std::memory_order_acquire),
                  "it waits");

        ASSERT_TRUE(static_cast<bool>(pair.tables.server->close(pair.server_cap)));
        EXPECT_OK(threads.join(sender, nullptr, Seconds(3)));
        EXPECT_OK(waiting.status.load(std::memory_order_acquire));
        EXPECT_EQ(0u, waiting.submitted.load(std::memory_order_relaxed), "nobody got the message");
    }

    KTEST(EventRing, MoreThanSixtyFourRingsLiveAtOnce) {
        constexpr usize RINGS = 100;
        struct Rings {
            DomainTables tables;
            std::array<ours::Uandle, RINGS> caps{};
            std::array<KernelHandle<VmoDispatcher>, RINGS> vmos{};
            std::array<SharedPage *, RINGS> pages{};
        };
        auto rings = ustl::Box<Rings>::from_raw(new (mm::ALLOC_KERNEL) Rings{});
        ASSERT_TRUE(static_cast<bool>(rings));
        ASSERT_OK(rings->tables.open());
        for (usize i = 0; i < RINGS; ++i) {
            Rights rights = Rights::None;
            ASSERT_OK(rings->tables.create_ring(SERVER_DOMAIN, EventRingCreateOptions::None,
                                                &rings->caps[i], &rings->vmos[i], &rights,
                                                &rings->pages[i]));
        }
        // Each is a ring of its own: a message to one is on that one.
        for (usize i = 0; i < RINGS; ++i) {
            auto const to_next =
                rings->tables.give(*rings->tables.server, rings->caps[(i + 1) % RINGS],
                                   Rights::Write, i + 1, *rings->tables.server);
            ASSERT_NE(ours::Uandle::Invalid, to_next);
            ours::EventRingView own{*rings->pages[i], rings->caps[i]};
            ASSERT_TRUE(
                own.push_sq(SubmissionEntry::make_one_way(to_next, 1, 1, u64{i})).has_value());
            ASSERT_EQ(1u, CallPair::enter(rings->tables.server, rings->caps[i]));
        }
        for (usize i = 0; i < RINGS; ++i) {
            ours::EventRingView own{*rings->pages[(i + 1) % RINGS], rings->caps[(i + 1) % RINGS]};
            auto const got = take_answers(own);
            ASSERT_EQ(1u, got.count);
            EXPECT_EQ(u64{i + 1}, got.at[0].sender_badge);
        }
    }

    /// Replaces the worker of a service, over and over: the next one is attached before the last is
    /// detached and closed, so there is always one.
    struct Succession {
        DomainTables &tables;
        ours::Uandle service = ours::Uandle::Invalid;
        /// The ring the attaching and detaching is submitted on.
        ours::Uandle control = ours::Uandle::Invalid;
        SharedPage *control_page = nullptr;
        ours::Uandle current = ours::Uandle::Invalid;
        std::atomic<bool> stop{false};
        u32 rounds = 0;

        [[nodiscard]]
        auto submit(SubmissionEntry const &entry) -> bool {
            ours::EventRingView ring{*control_page, control};
            return ring.push_sq(entry).has_value() && CallPair::enter(tables.server, control) == 1u;
        }

        /// Makes a ring and attaches it, then detaches the one before it and closes that.
        [[nodiscard]]
        auto step() -> bool {
            auto next = ours::Uandle::Invalid;
            KernelHandle<VmoDispatcher> vmo;
            Rights rights = Rights::None;
            SharedPage *page = nullptr;
            if (tables.create_ring(SERVER_DOMAIN, EventRingCreateOptions::None, &next, &vmo,
                                   &rights, &page) != Status::Ok ||
                !submit(SubmissionEntry::make_endpoint_attach(service, next))) {
                return false;
            }
            auto const last = std::exchange(current, next);
            if (last == ours::Uandle::Invalid) {
                return true;
            }
            if (!submit(SubmissionEntry::make_endpoint_detach(service, last))) {
                return false;
            }
            return static_cast<bool>(tables.server->close(last));
        }
    };

    auto succession_routine(void *const arg) -> i32 {
        auto &workers = *static_cast<Succession *>(arg);
        while (!workers.stop.load(std::memory_order_acquire)) {
            if (!workers.step()) {
                return -1;
            }
            workers.rounds += 1;
        }
        return 0;
    }

    KTEST(EventRing, AServiceThatReplacesItsWorkersRefusesNobody) {
        if (Cpu::num_online_cpus() < 2) {
            KTEST_SKIP("needs two CPUs");
        }
        CallPair pair;
        ASSERT_OK(pair.open());
        Succession workers{
            .tables = pair.tables, .control = pair.server_cap, .control_page = pair.server_page};
        ASSERT_OK(pair.tables.make_endpoint(SERVER_DOMAIN, &workers.service));
        ASSERT_TRUE(workers.step(), "attach the first worker");
        auto const send = pair.tables.give(*pair.tables.server, workers.service, Rights::Write, 0,
                                           *pair.tables.client);
        ASSERT_NE(ours::Uandle::Invalid, send);

        auto *const thread = task::Thread::spawn("event-ring-workers", succession_routine, &workers,
                                                 task::DEFAULT_PRIORITY);
        ASSERT_NONNULL(thread);
        auto _ = thread->resume();
        u32 sent = 0;
        u32 refused = 0;
        auto const until = time::SteadyClock::now() + Milliseconds(500);
        while (time::SteadyClock::now() < until) {
            if (!pair.client().push_sq(SubmissionEntry::make_one_way(send, 1, 1, u64{0}))) {
                break;
            }
            u32 submitted = 0;
            u32 cq_ready = 0;
            auto const entered = enter_ring(pair.tables.client, pair.client_cap, 1,
                                            EventRingEnterOptions::WaitSend, &submitted, &cq_ready);
            sent += 1;
            if (entered != Status::Ok || submitted != 1u) {
                refused += 1;
            }
        }
        workers.stop.store(true, std::memory_order_release);
        i32 answer = -1;
        ASSERT_OK(thread->join(&answer, time::Deadline::infinite()));
        log::info("eventring: {} messages to a service that had {} workers", sent, workers.rounds);
        EXPECT_EQ(0, answer);
        EXPECT_EQ(0u, refused, "a worker is attached at every moment");
    }

    KTEST(EventRing, SameChainRingTransferAndHandleSendDoesNotLeakToOldReceiver) {
        CallPair pair;
        ASSERT_OK(pair.open());
        auto &tables = pair.tables;

        // Ring |moved| starts in client (receiver == client).
        auto moved = ours::Uandle::Invalid;
        KernelHandle<VmoDispatcher> moved_vmo;
        Rights moved_vmo_rights = Rights::None;
        SharedPage *moved_page = nullptr;
        ASSERT_OK(tables.create_ring(CLIENT_DOMAIN, EventRingCreateOptions::None, &moved,
                                     &moved_vmo, &moved_vmo_rights, &moved_page));
        auto const to_moved = tables.give(*tables.client, moved, Rights::Write, 0, *tables.client);
        ASSERT_NE(ours::Uandle::Invalid, to_moved);

        KernelHandle<VmoDispatcher> payload_vmo;
        Rights payload_vmo_rights = Rights::None;
        ASSERT_OK(VmoDispatcher::create_resident(PAGE_SIZE, payload_vmo, payload_vmo_rights));
        auto payload_handle =
            Handle::make(std::move(payload_vmo), RIGHTS_OF_A_PAYLOAD, Handle::Charge::Nobody);
        ASSERT_TRUE(static_cast<bool>(payload_handle));
        auto const payload = tables.client->add(std::move(payload_handle));

        // Step 0 moves |moved| (with Read, changing its receiver to server);
        // Step 1 moves |payload| to |moved| (whose receiver at prepare() was client).
        HandleTransferDesc const move_ring{.op = HandleTransferOp::Move,
                                           .count = 1,
                                           .rights_mask = Rights::SameRights,
                                           .handles = {moved}};
        HandleTransferDesc const move_payload{.op = HandleTransferOp::Move,
                                              .count = 1,
                                              .rights_mask = Rights::SameRights,
                                              .handles = {payload}};
        ASSERT_TRUE(
            pair.client()
                .push_sq(SubmissionEntry::make_handle_transfer_one_way(pair.send, move_ring, 1, 1)
                             .with_chain())
                .has_value());
        ASSERT_TRUE(pair.client()
                        .push_sq(SubmissionEntry::make_handle_transfer_one_way(to_moved,
                                                                               move_payload, 1, 2))
                        .has_value());
        EXPECT_EQ(0u, pair.enter_client(),
                  "self-conflicting ring transfer + handle send chain must be rejected whole");

        auto server = pair.server();
        EXPECT_EQ(0u, take_answers(server).count, "step 0 did not deliver the ring");
        ours::EventRingView moved_ep{*moved_page, moved};
        EXPECT_EQ(0u, take_answers(moved_ep).count, "step 1 did not deliver a stale-receiver CQE");
        ustl::Arc<EventRingDispatcher> ring_disp;
        EXPECT_OK(tables.client->get_dispatcher(moved, Rights::Read, &ring_disp),
                  "ring stayed with client");
        EXPECT_TRUE(names_a_vmo(*tables.client, payload), "payload stayed with client");
    }

    KTEST(EventRing, OverLengthChainConsumesItsTailWithoutExecutingIt) {
        DomainTables tables;
        ASSERT_OK(tables.open());

        ours::Uandle server_cap = ours::Uandle::Invalid;
        KernelHandle<VmoDispatcher> server_vmo;
        Rights server_vmo_rights = Rights::None;
        SharedPage *server_page = nullptr;
        ASSERT_OK(tables.create_ring(SERVER_DOMAIN, EventRingCreateOptions::Cap32, &server_cap,
                                     &server_vmo, &server_vmo_rights, &server_page));

        ours::Uandle client_cap = ours::Uandle::Invalid;
        KernelHandle<VmoDispatcher> client_vmo;
        Rights client_vmo_rights = Rights::None;
        SharedPage *client_page = nullptr;
        ASSERT_OK(tables.create_ring(CLIENT_DOMAIN, EventRingCreateOptions::Cap32, &client_cap,
                                     &client_vmo, &client_vmo_rights, &client_page));

        auto const send =
            tables.give(*tables.server, server_cap, Rights::Write, 0xCAFEull, *tables.client);
        ASSERT_NE(ours::Uandle::Invalid, send);

        ours::EventRingView server_ep{server_page, 32, server_cap};
        ours::EventRingView client_ep{client_page, 32, client_cap};

        auto const drain_ordinals = [](ours::EventRingView &ep, u64 *const out, usize const cap) {
            usize count = 0;
            auto _ = ep.drain_cq(32, [&](CompletionEntry const &cqe) {
                if (count < cap) {
                    out[count] = cqe.ordinal;
                }
                count += 1;
            });
            return count;
        };

        // 1. 12-entry malformed chain with max_submit == 1 (num_read == 9 < 12), followed by one
        //    standalone valid entry. The tail (entries 10..12) must never execute standalone.
        for (u32 i = 0; i < 11; ++i) {
            ASSERT_TRUE(
                client_ep
                    .push_sq(
                        SubmissionEntry::make_one_way(send, i + 1u, i + 1u, u64{i}).with_chain())
                    .has_value());
        }
        ASSERT_TRUE(
            client_ep.push_sq(SubmissionEntry::make_one_way(send, 12, 12, u64{12})).has_value());
        ASSERT_TRUE(
            client_ep.push_sq(SubmissionEntry::make_one_way(send, 99, 99, u64{99})).has_value());

        u32 submitted = 0;
        u32 cq_ready = 0;
        ASSERT_OK(enter_ring(tables.client, client_cap, 1, EventRingEnterOptions::None, &submitted,
                             &cq_ready));
        EXPECT_EQ(0u, submitted, "the 12-entry chain is rejected whole");

        ASSERT_OK(enter_ring(tables.client, client_cap, 32, EventRingEnterOptions::None, &submitted,
                             &cq_ready));
        EXPECT_EQ(1u, submitted, "only the standalone entry after the chain runs");
        u64 ordinals[32]{};
        ASSERT_EQ(1_usize, drain_ordinals(server_ep, ordinals, 32));
        EXPECT_EQ(99ull, ordinals[0]);

        // 2. 28-entry malformed chain (> WINDOW + MAX_CHAIN_LENGTH == 24) submitted at once,
        //    followed by one standalone valid entry.
        for (u32 i = 0; i < 27; ++i) {
            ASSERT_TRUE(
                client_ep
                    .push_sq(
                        SubmissionEntry::make_one_way(send, i + 1u, i + 1u, u64{i}).with_chain())
                    .has_value());
        }
        ASSERT_TRUE(
            client_ep.push_sq(SubmissionEntry::make_one_way(send, 28, 28, u64{28})).has_value());
        ASSERT_TRUE(
            client_ep.push_sq(SubmissionEntry::make_one_way(send, 100, 100, u64{100})).has_value());

        ASSERT_OK(enter_ring(tables.client, client_cap, 32, EventRingEnterOptions::None, &submitted,
                             &cq_ready));
        EXPECT_EQ(1u, submitted, "28-entry chain rejected; only ordinal 100 runs");
        ASSERT_EQ(1_usize, drain_ordinals(server_ep, ordinals, 32));
        EXPECT_EQ(100ull, ordinals[0]);

        // 3. Split submission: 10 chained entries entered before their 2-entry tail arrives.
        for (u32 i = 0; i < 10; ++i) {
            ASSERT_TRUE(
                client_ep
                    .push_sq(
                        SubmissionEntry::make_one_way(send, i + 1u, i + 1u, u64{i}).with_chain())
                    .has_value());
        }
        ASSERT_OK(enter_ring(tables.client, client_cap, 32, EventRingEnterOptions::None, &submitted,
                             &cq_ready));
        EXPECT_EQ(0u, submitted, "unterminated over-length prefix is rejected");
        ASSERT_TRUE(
            client_ep.push_sq(SubmissionEntry::make_one_way(send, 11, 11, u64{11}).with_chain())
                .has_value());
        ASSERT_TRUE(
            client_ep.push_sq(SubmissionEntry::make_one_way(send, 12, 12, u64{12})).has_value());
        ASSERT_TRUE(
            client_ep.push_sq(SubmissionEntry::make_one_way(send, 101, 101, u64{101})).has_value());
        ASSERT_OK(enter_ring(tables.client, client_cap, 32, EventRingEnterOptions::None, &submitted,
                             &cq_ready));
        EXPECT_EQ(1u, submitted, "late tail is discarded and only ordinal 101 runs");
        ASSERT_EQ(1_usize, drain_ordinals(server_ep, ordinals, 32));
        EXPECT_EQ(101ull, ordinals[0]);
    }

    KTEST(EventRing, InterruptClosedRingDeliveryAndUnbindReconcilesState) {
        DomainTables tables;
        ASSERT_OK(tables.open());

        ours::Uandle ring1_cap = ours::Uandle::Invalid;
        KernelHandle<VmoDispatcher> ring1_vmo;
        Rights ring1_rights = Rights::None;
        SharedPage *ring1_page = nullptr;
        ASSERT_OK(tables.create_ring(SERVER_DOMAIN, EventRingCreateOptions::None, &ring1_cap,
                                     &ring1_vmo, &ring1_rights, &ring1_page));
        ours::EventRingView ring1{*ring1_page, ring1_cap};

        ours::Uandle ring2_cap = ours::Uandle::Invalid;
        KernelHandle<VmoDispatcher> ring2_vmo;
        Rights ring2_rights = Rights::None;
        SharedPage *ring2_page = nullptr;
        ASSERT_OK(tables.create_ring(SERVER_DOMAIN, EventRingCreateOptions::None, &ring2_cap,
                                     &ring2_vmo, &ring2_rights, &ring2_page));
        ours::EventRingView ring2{*ring2_page, ring2_cap};

        ours::Uandle ring3_cap = ours::Uandle::Invalid;
        KernelHandle<VmoDispatcher> ring3_vmo;
        Rights ring3_rights = Rights::None;
        SharedPage *ring3_page = nullptr;
        ASSERT_OK(tables.create_ring(SERVER_DOMAIN, EventRingCreateOptions::None, &ring3_cap,
                                     &ring3_vmo, &ring3_rights, &ring3_page));
        ours::EventRingView ring3{*ring3_page, ring3_cap};

        ours::Uandle irq_cap = ours::Uandle::Invalid;
        ASSERT_OK(tables.make_virtual_irq(SERVER_DOMAIN, Rights::SameRights, &irq_cap));
        ustl::Arc<InterruptDispatcher> irq;
        ASSERT_OK(tables.server->get_dispatcher(irq_cap, Rights::Signal, &irq));

        // 1. Bind to ring1, close ring1, then trigger: must stay pending (not stuck in NeedAck).
        ASSERT_TRUE(ring1.push_sq(SubmissionEntry::make_interrupt_bind(irq_cap, ring1_cap, 0x11))
                        .has_value());
        ASSERT_EQ(1u, CallPair::enter(tables.server, ring1_cap));
        ASSERT_TRUE(static_cast<bool>(tables.server->close(ring1_cap)));

        ASSERT_OK(irq->trigger(1111));
        ASSERT_OK(irq->unbind_ring());

        ASSERT_TRUE(ring2.push_sq(SubmissionEntry::make_interrupt_bind(irq_cap, ring2_cap, 0x22))
                        .has_value());
        ASSERT_EQ(1u, CallPair::enter(tables.server, ring2_cap));
        auto const delivered = take_answers(ring2);
        ASSERT_EQ(1u, delivered.count, "pending interrupt delivers immediately on re-bind");
        EXPECT_EQ(CompletionKind::IrqFired, delivered.at[0].kind);
        EXPECT_EQ(0x22ull, delivered.at[0].sender_badge);
        EXPECT_EQ(1111u, delivered.at[0].read_inline<u64>().value_or(0u));

        ASSERT_OK(irq->ack());
        ASSERT_OK(irq->trigger(2222));
        auto const second = take_answers(ring2);
        ASSERT_EQ(1u, second.count);
        EXPECT_EQ(2222u, second.at[0].read_inline<u64>().value_or(0u));
        ASSERT_OK(irq->ack());

        // 2. Trigger onto ring2, leave CQE unread, unbind_ring(): restores pending interrupt for
        //    ring3 (matching unbind(port) for an unread queued packet).
        ASSERT_OK(irq->trigger(3333));
        ASSERT_OK(irq->unbind_ring());
        ASSERT_TRUE(ring3.push_sq(SubmissionEntry::make_interrupt_bind(irq_cap, ring3_cap, 0x33))
                        .has_value());
        ASSERT_EQ(1u, CallPair::enter(tables.server, ring3_cap));
        auto const redelivered = take_answers(ring3);
        ASSERT_EQ(1u, redelivered.count, "unread ring completion is restored on unbind_ring()");
        EXPECT_EQ(3333u, redelivered.at[0].read_inline<u64>().value_or(0u));

        // 3. After reading CQE on ring3 without ack(), unbind_ring() keeps NeedAck (matching
        //    unbind(port) when the packet was already dequeued).
        ASSERT_OK(irq->unbind_ring());
        auto _ = take_answers(ring2);
        ASSERT_TRUE(ring2.push_sq(SubmissionEntry::make_interrupt_bind(irq_cap, ring2_cap, 0x44))
                        .has_value());
        ASSERT_EQ(1u, CallPair::enter(tables.server, ring2_cap));
        EXPECT_EQ(0u, take_answers(ring2).count, "already-read interrupt still awaits ack()");
        ASSERT_OK(irq->ack());
        ASSERT_OK(irq->trigger(4444));
        auto const after_ack = take_answers(ring2);
        ASSERT_EQ(1u, after_ack.count);
        EXPECT_EQ(4444u, after_ack.at[0].read_inline<u64>().value_or(0u));
    }

    KTEST(EventRing, ConcurrentRightsNarrowingMoveCannotEscalateOrBypassTransfer) {
        CallPair pair;
        ASSERT_OK(pair.open());
        auto &tables = pair.tables;

        ours::Uandle client2_cap = ours::Uandle::Invalid;
        KernelHandle<VmoDispatcher> client2_vmo;
        Rights client2_rights = Rights::None;
        SharedPage *client2_page = nullptr;
        ASSERT_OK(tables.create_ring(CLIENT_DOMAIN, EventRingCreateOptions::None, &client2_cap,
                                     &client2_vmo, &client2_rights, &client2_page));
        auto const to_client2 =
            tables.give(*tables.client, client2_cap, Rights::Write, 0, *tables.client);
        ASSERT_NE(ours::Uandle::Invalid, to_client2);
        ours::EventRingView client2_ep{*client2_page, client2_cap};

        struct NarrowWorker {
            ustl::Arc<HandleTable> table;
            ours::Uandle ring_cap = ours::Uandle::Invalid;
            SharedPage *page = nullptr;
            ours::Uandle self_send = ours::Uandle::Invalid;
            std::atomic<u32> round{0};
            std::atomic<u32> done{0};
            std::atomic<ours::Uandle> target{ours::Uandle::Invalid};
            std::atomic<bool> stop{false};
        };
        NarrowWorker worker{
            .table = tables.client,
            .ring_cap = client2_cap,
            .page = client2_page,
            .self_send = to_client2,
        };
        ktest::ThreadGroup threads{[&] { worker.stop.store(true, std::memory_order_release); }};
        auto *const narrow_thread = threads.spawn(
            "er-narrow-toctou",
            [](void *const arg) -> i32 {
                auto &self = *static_cast<NarrowWorker *>(arg);
                ours::EventRingView ep{*self.page, self.ring_cap};
                u32 seen = 0;
                while (!self.stop.load(std::memory_order_acquire)) {
                    auto const cur = self.round.load(std::memory_order_acquire);
                    if (cur == seen) {
                        arch::spin_hint();
                        continue;
                    }
                    auto const h = self.target.load(std::memory_order_relaxed);
                    HandleTransferDesc const narrow{.op = HandleTransferOp::Move,
                                                    .count = 1,
                                                    .rights_mask = Rights::Read,
                                                    .handles = {h}};
                    if (ep.push_sq(SubmissionEntry::make_handle_transfer_one_way(self.self_send,
                                                                                 narrow, 1, cur))
                            .has_value()) {
                        auto _ = CallPair::enter(self.table, self.ring_cap);
                    }
                    seen = cur;
                    self.done.store(cur, std::memory_order_release);
                }
                return 0;
            },
            &worker, task::DEFAULT_PRIORITY);
        ASSERT_NONNULL(narrow_thread);
        auto _ = narrow_thread->resume();

        constexpr u32 ROUNDS = 120;
        for (u32 r = 1; r <= ROUNDS; ++r) {
            KernelHandle<VmoDispatcher> vmo;
            Rights vmo_rights = Rights::None;
            ASSERT_OK(VmoDispatcher::create_resident(PAGE_SIZE, vmo, vmo_rights));
            auto const initial_rights = Rights::Read | Rights::Write | Rights::Transfer;
            auto handle = Handle::make(std::move(vmo), initial_rights, Handle::Charge::Nobody);
            ASSERT_TRUE(static_cast<bool>(handle));
            auto const h = tables.client->add(std::move(handle));

            // Even rounds ask for SameRights (catches rights amplification / Debug panic);
            // odd rounds ask for Rights::Read only (catches Rights::Transfer bypass).
            auto const asked_rights = (r % 2 == 0) ? Rights::SameRights : Rights::Read;
            HandleTransferDesc const move_out{.op = HandleTransferOp::Move,
                                              .count = 1,
                                              .rights_mask = asked_rights,
                                              .handles = {h}};
            ASSERT_TRUE(pair.client()
                            .push_sq(SubmissionEntry::make_handle_transfer_one_way(pair.send,
                                                                                   move_out, 1, r))
                            .has_value());

            worker.target.store(h, std::memory_order_relaxed);
            worker.round.store(r, std::memory_order_release);
            auto _ = pair.enter_client();
            while (worker.done.load(std::memory_order_acquire) != r) {
                arch::spin_hint();
            }

            auto server_ep = pair.server();
            auto const server_got = take_answers(server_ep);
            auto const narrow_got = take_answers(client2_ep);
            ASSERT_EQ(1u, server_got.count + narrow_got.count,
                      "round {}: exactly one Move wins (never both, never neither)", r);

            if (server_got.count == 1u) {
                auto const received = server_got.at[0].read_handle_transfer();
                ASSERT_TRUE(received.has_value());
                ustl::Arc<Dispatcher> disp;
                Rights got_rights = Rights::None;
                ASSERT_OK(tables.server->get_untyped(received->handles[0], &disp, &got_rights));
                auto const expected = (r % 2 == 0) ? initial_rights : Rights::Read;
                EXPECT_EQ(expected, got_rights);
                EXPECT_FALSE(names_a_vmo(*tables.client, h));
                ASSERT_TRUE(static_cast<bool>(tables.server->close(received->handles[0])));
            } else {
                auto const received = narrow_got.at[0].read_handle_transfer();
                ASSERT_TRUE(received.has_value());
                ustl::Arc<Dispatcher> disp;
                Rights got_rights = Rights::None;
                ASSERT_OK(tables.client->get_untyped(received->handles[0], &disp, &got_rights));
                EXPECT_EQ(Rights::Read, got_rights, "round {}: narrowed rights must not widen", r);
                ASSERT_TRUE(static_cast<bool>(tables.client->close(received->handles[0])));
            }
        }
        worker.stop.store(true, std::memory_order_release);
        EXPECT_OK(threads.join(narrow_thread, nullptr, Seconds(5)));
    }

    KTEST(EventRing, ConcurrentRingTransferAndHandleSendDeliverToCurrentReceiver) {
        CallPair pair;
        ASSERT_OK(pair.open());
        auto &tables = pair.tables;

        ours::Uandle mover_cap = ours::Uandle::Invalid;
        KernelHandle<VmoDispatcher> mover_vmo;
        Rights mover_rights = Rights::None;
        SharedPage *mover_page = nullptr;
        ASSERT_OK(tables.create_ring(CLIENT_DOMAIN, EventRingCreateOptions::None, &mover_cap,
                                     &mover_vmo, &mover_rights, &mover_page));

        ours::Uandle target_cap = ours::Uandle::Invalid;
        KernelHandle<VmoDispatcher> target_vmo;
        Rights target_rights = Rights::None;
        SharedPage *target_page = nullptr;
        ASSERT_OK(tables.create_ring(CLIENT_DOMAIN, EventRingCreateOptions::None, &target_cap,
                                     &target_vmo, &target_rights, &target_page));

        auto const to_target =
            tables.give(*tables.client, target_cap, Rights::Write, 0, *tables.client);
        auto const to_client =
            tables.give(*tables.client, pair.client_cap, Rights::Write, 0, *tables.server);
        ASSERT_NE(ours::Uandle::Invalid, to_target);
        ASSERT_NE(ours::Uandle::Invalid, to_client);

        KernelHandle<VmoDispatcher> vmo_kh;
        Rights vmo_rights = Rights::None;
        ASSERT_OK(VmoDispatcher::create_resident(PAGE_SIZE, vmo_kh, vmo_rights));
        auto vmo_handle =
            Handle::make(std::move(vmo_kh), RIGHTS_OF_A_PAYLOAD, Handle::Charge::Nobody);
        ASSERT_TRUE(static_cast<bool>(vmo_handle));
        auto const vmo_cap = tables.client->add(std::move(vmo_handle));

        constexpr u64 MARKER_ORDINAL = 0xBEEFull;
        struct MoveWorker {
            ustl::Arc<HandleTable> table;
            ours::Uandle mover_cap = ours::Uandle::Invalid;
            SharedPage *mover_page = nullptr;
            ours::Uandle to_server = ours::Uandle::Invalid;
            ours::Uandle to_target = ours::Uandle::Invalid;
            std::atomic<ours::Uandle> ring_handle{ours::Uandle::Invalid};
            std::atomic<u32> round{0};
            std::atomic<u32> done{0};
            std::atomic<bool> stop{false};
        };
        MoveWorker worker{
            .table = tables.client,
            .mover_cap = mover_cap,
            .mover_page = mover_page,
            .to_server = pair.send,
            .to_target = to_target,
        };
        ktest::ThreadGroup threads{[&] { worker.stop.store(true, std::memory_order_release); }};
        auto *const mover_thread = threads.spawn(
            "er-move-ring",
            [](void *const arg) -> i32 {
                auto &self = *static_cast<MoveWorker *>(arg);
                ours::EventRingView ep{*self.mover_page, self.mover_cap};
                u32 seen = 0;
                while (!self.stop.load(std::memory_order_acquire)) {
                    auto const cur = self.round.load(std::memory_order_acquire);
                    if (cur == seen) {
                        arch::spin_hint();
                        continue;
                    }
                    auto const ring_h = self.ring_handle.load(std::memory_order_relaxed);
                    HandleTransferDesc const xfer{.op = HandleTransferOp::Move,
                                                  .count = 1,
                                                  .rights_mask = Rights::SameRights,
                                                  .handles = {ring_h}};
                    if (ep.push_sq(SubmissionEntry::make_handle_transfer_one_way(self.to_server,
                                                                                 xfer, 1, cur))
                            .has_value()) {
                        auto _ = CallPair::enter(self.table, self.mover_cap);
                    }
                    if (ep.push_sq(SubmissionEntry::make_one_way(self.to_target, MARKER_ORDINAL,
                                                                 cur, u64{cur}))
                            .has_value()) {
                        auto _ = CallPair::enter(self.table, self.mover_cap);
                    }
                    seen = cur;
                    self.done.store(cur, std::memory_order_release);
                }
                return 0;
            },
            &worker, task::DEFAULT_PRIORITY);
        ASSERT_NONNULL(mover_thread);
        auto _ = mover_thread->resume();

        constexpr u32 ROUNDS = 60;
        constexpr u32 BURST = 4;
        for (u32 r = 1; r <= ROUNDS; ++r) {
            HandleTransferDesc const dup{.op = HandleTransferOp::Duplicate,
                                         .count = 1,
                                         .rights_mask = Rights::SameRights,
                                         .handles = {vmo_cap}};
            for (u32 b = 0; b < BURST; ++b) {
                ASSERT_TRUE(pair.client()
                                .push_sq(SubmissionEntry::make_handle_transfer_one_way(
                                    to_target, dup, 1, r * 10u + b))
                                .has_value());
            }

            worker.ring_handle.store(target_cap, std::memory_order_relaxed);
            worker.round.store(r, std::memory_order_release);
            ASSERT_EQ(BURST, pair.enter_client());
            while (worker.done.load(std::memory_order_acquire) != r) {
                arch::spin_hint();
            }

            auto server_ep = pair.server();
            auto const moved_got = take_answers(server_ep);
            ASSERT_EQ(1u, moved_got.count, "round {}: server received the moved ring", r);
            auto const moved_xfer = moved_got.at[0].read_handle_transfer();
            ASSERT_TRUE(moved_xfer.has_value());
            auto const target_in_server = moved_xfer->handles[0];

            ours::EventRingView target_ep{*target_page, target_in_server};
            auto const target_got = take_answers(target_ep);
            ASSERT_EQ(BURST + 1u, target_got.count);
            bool saw_marker = false;
            for (usize i = 0; i < target_got.count; ++i) {
                auto const &cqe = target_got.at[i];
                if (cqe.mode == PayloadMode::Inline && cqe.ordinal == MARKER_ORDINAL) {
                    saw_marker = true;
                    continue;
                }
                auto const received = cqe.read_handle_transfer();
                ASSERT_TRUE(received.has_value());
                auto const h = received->handles[0];
                auto const in_server = names_a_vmo(*tables.server, h);
                auto const in_client = names_a_vmo(*tables.client, h);
                EXPECT_NE(in_server, in_client, "round {}: handle lives in exactly one table", r);
                if (saw_marker) {
                    EXPECT_TRUE(in_server,
                                "round {}: CQE after ring transfer must target new receiver", r);
                    EXPECT_FALSE(in_client);
                }
                if (in_server) {
                    ASSERT_TRUE(static_cast<bool>(tables.server->close(h)));
                } else if (in_client) {
                    ASSERT_TRUE(static_cast<bool>(tables.client->close(h)));
                }
            }
            EXPECT_TRUE(saw_marker);

            // Move the ring back to client for the next round.
            HandleTransferDesc const back{.op = HandleTransferOp::Move,
                                          .count = 1,
                                          .rights_mask = Rights::SameRights,
                                          .handles = {target_in_server}};
            ASSERT_TRUE(
                server_ep
                    .push_sq(SubmissionEntry::make_handle_transfer_one_way(to_client, back, 1, r))
                    .has_value());
            ASSERT_EQ(1u, pair.enter_server());
            auto client_ep = pair.client();
            auto const back_got = take_answers(client_ep);
            ASSERT_EQ(1u, back_got.count);
            auto const back_xfer = back_got.at[0].read_handle_transfer();
            ASSERT_TRUE(back_xfer.has_value());
            target_cap = back_xfer->handles[0];
        }
        worker.stop.store(true, std::memory_order_release);
        EXPECT_OK(threads.join(mover_thread, nullptr, Seconds(5)));
    }
} // namespace
} // namespace ours
