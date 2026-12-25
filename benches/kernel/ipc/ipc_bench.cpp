/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
//
// `ipc.bench`: in-kernel multi-scenario benchmark comparing the real traditional
// 3-component IPC/driver stack (HandleTable + ChannelDispatcher/MessagePacket +
// PortDispatcher/PortObserver + VirtualInterruptDispatcher, including real user_copy
// across an attached user VmAspace) against the unified EventBroker + badged
// ECS capabilities + zero-copy FrameSlice + HwToken + CoroServiceHost stack.
//
// Scenarios:
//   1-msg-rtt             1-client unbatched synchronous 2-way inline RPC round-trip
//   16-batch-rtt          1-client pipelined 16-message 2-way inline RPC batch
//   32-client-fan-in      32 concurrent client sessions invoked in pseudo-random order
//   4k-payload-rpc        4096-byte bulk data digest RPC (Channel 2x user_copy vs FrameSlice)
//   irq-wakeup-ack-rpc    async driver RPC parked on VirtualInterrupt vs HwToken + Coro co_await
//   32-session-lifecycle  connecting/minting and tearing down/revoking 32 client sessions
#include <ours/arch/aspace_layout.hpp>
#include <ours/channel.hpp>
#include <ours/cpu.hpp>
#include <ours/event_ring.hpp>
#include <ours/interrupt.hpp>
#include <ours/mm/alloc_flags.hpp>
#include <ours/mm/vm_area.hpp>
#include <ours/mm/vm_aspace.hpp>
#include <ours/mm/vm_fault.hpp>
#include <ours/mm/vm_mapping.hpp>
#include <ours/mm/vm_object_paged.hpp>
#include <ours/object/channel_dispatcher.hpp>
#include <ours/object/dispatcher.hpp>
#include <ours/object/endpoint_dispatcher.hpp>
#include <ours/object/handle.hpp>
#include <ours/object/handle_table.hpp>
#include <ours/object/interrupt_dispatcher.hpp>
#include <ours/object/message_packet.hpp>
#include <ours/object/port_dispatcher.hpp>
#include <ours/object/virtual_interrupt_dispatcher.hpp>
#include <ours/object/vmo_dispatcher.hpp>
#include <ours/port.hpp>
#include <ours/rights.hpp>
#include <ours/signals.hpp>
#include <ours/status.hpp>
#include <ours/task/auto_preempt_disabler.hpp>
#include <ours/task/thread.hpp>
#include <ours/time/clock.hpp>
#include <ours/types.hpp>

#include <array>
#include <span>
#include <string_view>

#include <cstring>

#include <bench/run.hpp>
#include <ecs_cap/capability.hpp>
#include <event_ring/descriptor.hpp>
#include <event_ring/mapped_ring.hpp>
#include <event_ring_k/event_broker.hpp>
#include <gktl/command.hpp>
#include <gktl/options.hpp>
#include <gktl/report.hpp>
#include <heap/new.hpp>
#include <logz4/log.hpp>
#include <svc_coro/contract.hpp>
#include <svc_coro/coro_host.hpp>
#include <user_copy/user_copy.hpp>
#include <ustl/box.hpp>
#include <ustl/rc.hpp>

namespace ours {
namespace {
    using event_ring_k::EventBroker;
    using object::ChannelDispatcher;
    using object::Dispatcher;
    using object::Handle;
    using object::HandleTable;
    using object::InterruptDispatcher;
    using object::KernelHandle;
    using object::MessagePacket;
    using object::PortDispatcher;
    using object::PortObserver;
    using object::VirtualInterruptDispatcher;
    using object::VmoDispatcher;

    constexpr usize DEFAULT_SAMPLES = 20;
    constexpr usize WARMUP_ROUNDS = 2;

    constexpr usize INLINE_RPCS_PER_ROUND = 256;
    constexpr usize BULK_RPCS_PER_ROUND = 64;
    constexpr usize IRQ_RPCS_PER_ROUND = 128;
    constexpr usize LIFECYCLE_CYCLES_PER_ROUND = 4; // 4 * 32 = 128 session lifecycles/round

    constexpr usize BATCH_SIZE = 16;
    constexpr usize FAN_IN_CLIENTS = 32;
    constexpr usize ORDER_LENGTH = 512;
    // Channel caps total message bytes at CHANNEL_MAX_MSG_BYTES (4096); with 16-byte header,
    // 4080 payload bytes (510 words) hits ChannelDispatcher's exact 4096-byte message ceiling.
    constexpr usize PAYLOAD_FRAME_VMO_BYTES = PAGE_SIZE;
    constexpr usize PAYLOAD_4K_BYTES = CHANNEL_MAX_MSG_BYTES - 16u;
    constexpr usize PAYLOAD_4K_WORDS = PAYLOAD_4K_BYTES / sizeof(u64);

    constexpr KoId BENCH_SERVER_DOMAIN = 0xEB00'0001ull;
    constexpr KoId BENCH_CLIENT_DOMAIN = 0xEB00'0002ull;
    constexpr u64 BENCH_IRQ_KEY = 0x77ull;

    constexpr u64 ORD_ACCUMULATE = 0x1001ull;
    constexpr u64 ORD_BULK_DIGEST = 0x1002ull;
    constexpr u64 ORD_ASYNC_IO = 0x1003ull;

    struct WireInlineReq {
        u64 ordinal = 0;
        u32 txid = 0;
        u32 reserved = 0;
        u64 value = 0;
    };
    static_assert(sizeof(WireInlineReq) == 24);

    struct WireInlineResp {
        u64 ordinal = 0;
        u32 txid = 0;
        u32 status = 0;
        u64 result = 0;
        u64 echoed_badge = 0;
    };
    static_assert(sizeof(WireInlineResp) == 32);

    struct BenchReq {
        u64 value = 0;
    };

    struct BenchResp {
        u64 result = 0;
        u64 echoed_badge = 0;
    };

    using BenchAccumulate = svc_coro::RpcMethod<"ours.kbench.Accumulate", BenchReq, BenchResp>;
    using BenchBulkDigest =
        svc_coro::RpcMethod<"ours.kbench.BulkDigest", ::event_ring::FrameSliceDesc, BenchResp>;
    using BenchAsyncIo = svc_coro::RpcMethod<"ours.kbench.AsyncIo", BenchReq, BenchResp>;
    using BenchProtocol = svc_coro::Protocol<BenchAccumulate, BenchBulkDigest, BenchAsyncIo>;

    [[nodiscard]]
    auto fold_words_4k(u64 const *const words) noexcept -> u64 {
        u64 acc = 0x9E37'79B9'7F4A'7C15ull;
        for (usize i = 0; i < PAYLOAD_4K_WORDS; ++i) {
            acc = (acc ^ (words[i] + (i * 0x1000'0001'0000'0001ull))) * 0xBF58'476D'1CE4'E5B9ull;
        }
        return acc ^ (acc >> 31u);
    }

    auto switch_thread_aspace(mm::VmAspace *const next) -> mm::VmAspace * {
        task::AutoPreemptDisabler const no_preemption;
        auto *const thread = task::Thread::Current::get();
        auto *const previous = thread->aspace();
        thread->set_aspace(next);
        mm::VmAspace::switch_aspace(previous, next);
        return previous;
    }

    /// Temporary pre-faulted user VmAspace attached to the benchmark kernel thread so
    /// MessagePacket::create(UserInPtr) / copy_data_to(UserOutPtr) and user-mapped EventRing
    /// SharedRingPages execute genuine user-address paths.
    class ScopedBenchAspace final {
      public:
        ScopedBenchAspace() = default;
        ScopedBenchAspace(ScopedBenchAspace const &) = delete;
        auto operator=(ScopedBenchAspace const &) -> ScopedBenchAspace & = delete;

        ~ScopedBenchAspace() {
            teardown();
        }

        [[nodiscard]]
        auto init() -> Status {
            if (auto const st = mm::VmAspace::create(USER_ASPACE_BASE, USER_ASPACE_RESTRICTED_SIZE,
                                                     mm::VmasKind::User, mm::VmasFlags::None,
                                                     "ipc.bench", &m_aspace);
                st != Status::Ok) {
                return st;
            }
            m_prev = switch_thread_aspace(m_aspace.as_ptr_mut());
            m_attached = true;

            constexpr usize SCRATCH_PAGES = 4; // 2 pages req (8 KiB), 2 pages resp (8 KiB)
            constexpr usize SCRATCH_BYTES = SCRATCH_PAGES * PAGE_SIZE;
            if (auto const st = mm::VmObjectPaged::create(mm::ALLOC_USER, SCRATCH_BYTES,
                                                          mm::VmoFlags::Lazy, &m_scratch_vmo);
                st != Status::Ok) {
                return st;
            }
            if (auto const st = m_scratch_vmo->commit_range(0, SCRATCH_BYTES); st != Status::Ok) {
                return st;
            }
            auto const rw = mm::MmuFlags::Readable | mm::MmuFlags::Writable | mm::MmuFlags::User;
            auto mapped = m_aspace->root_vma()->map_vmo(VirtAddr::Anywhere, SCRATCH_BYTES, 0, rw,
                                                        mm::VmaFlags::PermMask, m_scratch_vmo,
                                                        mm::MapOptions::Lazy, "ipc.bench.scratch");
            if (mapped.is_err()) {
                return mapped.unwrap_err();
            }
            m_scratch_base = mapped.unwrap()->base();
            auto const write_fault =
                mm::VmFault::Cause::Write | mm::VmFault::Cause::Absent | mm::VmFault::Cause::User;
            for (usize p = 0; p < SCRATCH_PAGES; ++p) {
                if (auto const st =
                        m_aspace->soft_fault(m_scratch_base + p * PAGE_SIZE, write_fault);
                    st != Status::Ok) {
                    return st;
                }
            }
            return Status::Ok;
        }

        [[nodiscard]]
        auto map_prefaulted(ustl::Arc<mm::VmObject> vmo, usize const bytes, bool const writable,
                            VirtAddr *const out_va) -> Status {
            auto flags = mm::MmuFlags::Readable | mm::MmuFlags::User;
            if (writable) {
                flags |= mm::MmuFlags::Writable;
            }
            auto mapped = m_aspace->root_vma()->map_vmo(VirtAddr::Anywhere, bytes, 0, flags,
                                                        mm::VmaFlags::PermMask, ustl::move(vmo),
                                                        mm::MapOptions::Lazy, "ipc.bench.ring");
            if (mapped.is_err()) {
                return mapped.unwrap_err();
            }
            auto const base = mapped.unwrap()->base();
            auto const cause = (writable ? mm::VmFault::Cause::Write : mm::VmFault::Cause{}) |
                               mm::VmFault::Cause::Absent | mm::VmFault::Cause::User;
            for (usize off = 0; off < bytes; off += PAGE_SIZE) {
                if (auto const st = m_aspace->soft_fault(base + off, cause); st != Status::Ok) {
                    return st;
                }
            }
            *out_va = base;
            return Status::Ok;
        }

        auto unmap_range(VirtAddr const base, usize const bytes) -> void {
            if (m_aspace && base != VirtAddr{0}) {
                auto _ = m_aspace->root_vma()->unmap(base, bytes);
            }
        }

        [[nodiscard]]
        auto req_va() const noexcept -> VirtAddr {
            return m_scratch_base;
        }

        [[nodiscard]]
        auto resp_va() const noexcept -> VirtAddr {
            return m_scratch_base + 2 * PAGE_SIZE;
        }

        auto teardown() -> void {
            if (m_attached) {
                if (m_scratch_base != VirtAddr{0}) {
                    auto _ = m_aspace->root_vma()->unmap(m_scratch_base, 4 * PAGE_SIZE);
                    m_scratch_base = VirtAddr{0};
                }
                switch_thread_aspace(m_prev);
                m_attached = false;
            }
            if (m_aspace) {
                auto _ = m_aspace->destroy();
                m_aspace.reset();
            }
            m_scratch_vmo.reset();
        }

      private:
        ustl::Arc<mm::VmAspace> m_aspace{};
        ustl::Arc<mm::VmObjectPaged> m_scratch_vmo{};
        mm::VmAspace *m_prev = nullptr;
        VirtAddr m_scratch_base = VirtAddr{0};
        bool m_attached = false;
    };

    class ScopedDomainCleanup final {
      public:
        ScopedDomainCleanup() = default;
        ScopedDomainCleanup(ScopedDomainCleanup const &) = delete;
        auto operator=(ScopedDomainCleanup const &) -> ScopedDomainCleanup & = delete;

        ~ScopedDomainCleanup() {
            reset();
        }

        auto reset() -> void {
            auto &broker = EventBroker::global();
            broker.reclaim_domain(BENCH_CLIENT_DOMAIN);
            broker.reclaim_domain(BENCH_SERVER_DOMAIN);
        }
    };

    struct SampleMetrics {
        u64 ns_x100 = 0;           // ns/op * 100
        u64 transitions_x1000 = 0; // boundary calls/op * 1000
        u64 allocs_x1000 = 0;      // kernel heap allocs/op * 1000
        u64 kernel_bytes = 0;      // steady-state kernel object footprint (bytes)
        u64 checksum = 0;
    };

    // =========================================================================
    // Baseline Kernel Stack: HandleTable + ChannelDispatcher + PortDispatcher +
    // PortObserver + VirtualInterruptDispatcher + UserInPtr/UserOutPtr
    // =========================================================================

    struct KernelLegacyFixture {
        ustl::Arc<HandleTable> client_table{};
        ustl::Arc<HandleTable> server_table{};
        Uandle server_port = Uandle::Invalid;
        Uandle server_irq = Uandle::Invalid;
        std::array<Uandle, FAN_IN_CLIENTS> client_chs{};
        std::array<Uandle, FAN_IN_CLIENTS> server_chs{};
        std::array<u64, FAN_IN_CLIENTS> totals{};
        std::array<u8, 4128> k_req_stage{};
        std::array<u8, 4128> k_resp_stage{};
        std::array<u64, PAYLOAD_4K_WORDS> bulk_words{};

        u64 transitions = 0;
        u64 heap_allocs = 0;

        auto reset_tables() -> Status {
            if (client_table) {
                auto _ = client_table->clean();
            } else {
                client_table = ustl::Arc<HandleTable>::adopt(new (mm::ALLOC_KERNEL) HandleTable());
            }
            if (server_table) {
                auto _ = server_table->clean();
            } else {
                server_table = ustl::Arc<HandleTable>::adopt(new (mm::ALLOC_KERNEL) HandleTable());
            }
            if (!client_table || !server_table) {
                return Status::NoMemory;
            }
            server_port = Uandle::Invalid;
            server_irq = Uandle::Invalid;
            client_chs.fill(Uandle::Invalid);
            server_chs.fill(Uandle::Invalid);
            totals.fill(0);
            transitions = 0;
            heap_allocs = 0;
            return Status::Ok;
        }

        auto setup(usize const clients, bool const with_irq) -> Status {
            if (auto const st = reset_tables(); st != Status::Ok) {
                return st;
            }
            KernelHandle<PortDispatcher> port_kh;
            Rights port_rights = Rights::None;
            auto const port_opts =
                with_irq ? PortCreateOptions::BindToInterrupt : PortCreateOptions::None;
            if (auto const st = PortDispatcher::create(port_opts, &port_kh, &port_rights);
                st != Status::Ok) {
                return st;
            }
            auto port_h = Handle::make(KernelHandle<Dispatcher>(ustl::move(port_kh)), port_rights);
            if (!port_h) {
                return Status::NoResource;
            }
            server_port = server_table->add(ustl::move(port_h));

            for (usize i = 0; i < clients; ++i) {
                KernelHandle<ChannelDispatcher> c_kh;
                KernelHandle<ChannelDispatcher> s_kh;
                Rights ch_rights = Rights::None;
                if (auto const st = ChannelDispatcher::create(&c_kh, &s_kh, &ch_rights);
                    st != Status::Ok) {
                    return st;
                }
                auto c_h = Handle::make(KernelHandle<Dispatcher>(ustl::move(c_kh)), ch_rights);
                auto s_h = Handle::make(KernelHandle<Dispatcher>(ustl::move(s_kh)), ch_rights);
                if (!c_h || !s_h) {
                    return Status::NoResource;
                }
                client_chs[i] = client_table->add(ustl::move(c_h));
                server_chs[i] = server_table->add(ustl::move(s_h));
                if (auto const st = server_table->attach_port_observer(
                        server_chs[i], server_port, static_cast<u64>(i),
                        Signals::Readable | Signals::PeerClosed, WaitAsyncOptions::None);
                    st != Status::Ok) {
                    return st;
                }
            }

            if (with_irq) {
                KernelHandle<InterruptDispatcher> irq_kh;
                Rights irq_rights = Rights::None;
                if (auto const st = VirtualInterruptDispatcher::create(&irq_kh, &irq_rights,
                                                                       InterruptOptions::Virtual);
                    st != Status::Ok) {
                    return st;
                }
                auto irq_disp = irq_kh.dispatcher();
                auto irq_h = Handle::make(KernelHandle<Dispatcher>(ustl::move(irq_kh)), irq_rights);
                if (!irq_h) {
                    return Status::NoResource;
                }
                server_irq = server_table->add(ustl::move(irq_h));

                ustl::Arc<PortDispatcher> port_disp;
                if (auto const st =
                        server_table->get_dispatcher(server_port, Rights::Write, &port_disp);
                    st != Status::Ok) {
                    return st;
                }
                if (auto const st = irq_disp->bind(ustl::move(port_disp), BENCH_IRQ_KEY);
                    st != Status::Ok) {
                    return st;
                }
            }

            transitions = 0;
            heap_allocs = 0;
            return Status::Ok;
        }

        // Executes sys_channel_write equivalent (HandleTable lookup + UserInPtr copy + kmalloc).
        auto syscall_channel_write(HandleTable &table, Uandle const ch_val, VirtAddr const user_src,
                                   void const *const src_bytes, u32 const num_bytes) -> Status {
            ++transitions;
            std::memcpy(reinterpret_cast<void *>(user_src), src_bytes, num_bytes);
            ustl::Arc<ChannelDispatcher> ch;
            if (auto const st = table.get_dispatcher(ch_val, Rights::Write, &ch);
                st != Status::Ok) {
                return st;
            }
            ustl::Box<MessagePacket> packet;
            if (auto const st = MessagePacket::create(user_copy::UserInPtr<u8 const>(user_src),
                                                      num_bytes, nullptr, 0, &packet);
                st != Status::Ok) {
                return st;
            }
            // MessagePacket::create allocates ktl::Vec<u8> buffer + MessagePacket object (2 allocs).
            heap_allocs += (num_bytes > 0 ? 2u : 1u);
            return ch->write(ustl::move(packet));
        }

        // Executes sys_channel_read equivalent (HandleTable lookup + dequeue + UserOutPtr copy).
        auto syscall_channel_read(HandleTable &table, Uandle const ch_val, VirtAddr const user_dst,
                                  void *const dst_bytes, u32 const max_bytes,
                                  u32 *const actual_bytes) -> Status {
            ++transitions;
            ustl::Arc<ChannelDispatcher> ch;
            if (auto const st = table.get_dispatcher(ch_val, Rights::Read, &ch); st != Status::Ok) {
                return st;
            }
            u32 actual_handles = 0;
            ustl::Box<MessagePacket> packet;
            if (auto const st = ch->read(max_bytes, 0, actual_bytes, &actual_handles, &packet);
                st != Status::Ok) {
                return st;
            }
            if (auto const st = packet->copy_data_to(user_copy::UserOutPtr<u8>(user_dst));
                st != Status::Ok) {
                return st;
            }
            std::memcpy(dst_bytes, reinterpret_cast<void const *>(user_dst), *actual_bytes);
            return Status::Ok;
        }

        auto syscall_port_wait(PortPacket *const out) -> Status {
            ++transitions;
            ustl::Arc<PortDispatcher> port;
            if (auto const st = server_table->get_dispatcher(server_port, Rights::Read, &port);
                st != Status::Ok) {
                return st;
            }
            return port->dequeue(0, out);
        }

        auto syscall_wait_async(u32 const session_idx) -> Status {
            ++transitions;
            ++heap_allocs; // new PortObserver inside HandleTable::attach_port_observer
            return server_table->attach_port_observer(
                server_chs[session_idx], server_port, static_cast<u64>(session_idx),
                Signals::Readable | Signals::PeerClosed, WaitAsyncOptions::None);
        }

        [[nodiscard]]
        static constexpr auto kernel_bytes(usize const clients) noexcept -> u64 {
            // Per client: 2 ChannelDispatcher ends + 1 PeerHolder + 2 Handles + 1 PortObserver,
            // plus 1 shared PortDispatcher.
            return static_cast<u64>(sizeof(PortDispatcher) +
                                    clients * (2 * sizeof(ChannelDispatcher) +
                                               sizeof(object::PeerHolder) + 2 * sizeof(Handle) +
                                               sizeof(PortObserver)));
        }
    };

    // =========================================================================
    // EventRing Kernel Stack: EventBroker + MappedRingEndpoint +
    // FrameSlice + HwToken + CoroServiceHost
    // =========================================================================

    struct KernelEventRingFixture {
        ScopedDomainCleanup domain_guard{};
        ustl::Arc<HandleTable> server_table{};
        ustl::Arc<HandleTable> client_table{};
        ours::Uandle server_cap = ours::Uandle::Invalid;
        ours::Uandle client_cap = ours::Uandle::Invalid;
        ours::Uandle client_frame_cap = ours::Uandle::Invalid;
        ours::Uandle server_hw_cap = ours::Uandle::Invalid;
        KernelHandle<VmoDispatcher> server_vmo{};
        KernelHandle<VmoDispatcher> client_vmo{};
        KernelHandle<VmoDispatcher> frame_vmo{};
        VirtAddr server_ring_va = VirtAddr{0};
        VirtAddr client_ring_va = VirtAddr{0};
        VirtAddr client_frame_va = VirtAddr{0};

        u64 server_sandbox_tok = 0;
        u64 client_sandbox_tok = 0;

        std::array<ours::Uandle, FAN_IN_CLIENTS> server_session_caps{};
        std::array<ours::Uandle, FAN_IN_CLIENTS> client_send_caps{};
        std::array<u64, FAN_IN_CLIENTS> totals{};
        std::array<u64, PAYLOAD_4K_WORDS> server_read_words{};

        svc_coro::CoroServiceHost<32, 512> coro_host{};
        u64 transitions = 0;
        u64 heap_allocs = 0;

        auto unmap_all(ScopedBenchAspace &aspace) -> void {
            if (server_ring_va != VirtAddr{0}) {
                aspace.unmap_range(server_ring_va, EVENT_RING_VMO_BYTES);
                server_ring_va = VirtAddr{0};
            }
            if (client_ring_va != VirtAddr{0}) {
                aspace.unmap_range(client_ring_va, EVENT_RING_VMO_BYTES);
                client_ring_va = VirtAddr{0};
            }
            if (client_frame_va != VirtAddr{0}) {
                aspace.unmap_range(client_frame_va, PAYLOAD_FRAME_VMO_BYTES);
                client_frame_va = VirtAddr{0};
            }
            server_table.reset();
            client_table.reset();
            server_vmo.reset(ustl::Arc<VmoDispatcher>());
            client_vmo.reset(ustl::Arc<VmoDispatcher>());
            frame_vmo.reset(ustl::Arc<VmoDispatcher>());
            domain_guard.reset();
        }

        auto setup(ScopedBenchAspace &aspace, usize const clients, bool const with_frame,
                   bool const with_irq) -> Status {
            unmap_all(aspace);
            server_sandbox_tok = 0;
            client_sandbox_tok = 0;
            server_session_caps.fill(ours::Uandle::Invalid);
            client_send_caps.fill(ours::Uandle::Invalid);
            totals.fill(0);

            server_table = ustl::Arc<HandleTable>::adopt(new (mm::ALLOC_KERNEL) HandleTable());
            client_table = ustl::Arc<HandleTable>::adopt(new (mm::ALLOC_KERNEL) HandleTable());
            if (!server_table || !client_table) {
                return Status::NoMemory;
            }
            auto &broker = EventBroker::global();
            if (auto const st = broker.bind_handle_table(BENCH_SERVER_DOMAIN, server_table);
                st != Status::Ok) {
                return st;
            }
            if (auto const st = broker.bind_handle_table(BENCH_CLIENT_DOMAIN, client_table);
                st != Status::Ok) {
                return st;
            }

            KernelHandle<object::EventRingDispatcher> server_ring;
            Rights server_ring_rights = Rights::None;
            Rights s_rights = Rights::None;
            if (auto const st = broker.create_ring(BENCH_SERVER_DOMAIN, RingCreateOptions::None,
                                                   &server_ring, &server_ring_rights, &server_vmo,
                                                   &s_rights, nullptr, &server_sandbox_tok);
                st != Status::Ok) {
                return st;
            }
            auto server_h = Handle::make_uncharged(server_ring.release(), server_ring_rights);
            if (!server_h) {
                return Status::NoResource;
            }
            server_cap = server_table->add(ustl::move(server_h));

            KernelHandle<object::EventRingDispatcher> client_ring;
            Rights client_ring_rights = Rights::None;
            Rights c_rights = Rights::None;
            if (auto const st = broker.create_ring(BENCH_CLIENT_DOMAIN, RingCreateOptions::None,
                                                   &client_ring, &client_ring_rights, &client_vmo,
                                                   &c_rights, nullptr, &client_sandbox_tok);
                st != Status::Ok) {
                return st;
            }
            auto client_h = Handle::make_uncharged(client_ring.release(), client_ring_rights);
            if (!client_h) {
                return Status::NoResource;
            }
            client_cap = client_table->add(ustl::move(client_h));
            if (auto const st =
                    aspace.map_prefaulted(server_vmo.dispatcher()->vmo(), EVENT_RING_VMO_BYTES,
                                          /*writable=*/true, &server_ring_va);
                st != Status::Ok) {
                return st;
            }
            if (auto const st =
                    aspace.map_prefaulted(client_vmo.dispatcher()->vmo(), EVENT_RING_VMO_BYTES,
                                          /*writable=*/true, &client_ring_va);
                st != Status::Ok) {
                return st;
            }

            for (usize i = 0; i < clients; ++i) {
                auto const badge = static_cast<u64>(i + 1u);
                ustl::Box<Handle> minted;
                if (auto const st = server_table->mint(server_cap,
                                                       Rights::Write | Rights::Transfer |
                                                           Rights::Duplicate | Rights::Destroy,
                                                       badge, &minted);
                    st != Status::Ok) {
                    return st;
                }
                server_session_caps[i] = server_table->add(ustl::move(minted));
                ustl::Box<Handle> dup;
                if (auto const st =
                        server_table->duplicate(server_session_caps[i], Rights::Write, &dup);
                    st != Status::Ok) {
                    return st;
                }
                client_send_caps[i] = client_table->add(ustl::move(dup));
            }

            if (with_frame) {
                Rights f_rights = Rights::None;
                if (auto const st = VmoDispatcher::create_resident(PAYLOAD_FRAME_VMO_BYTES,
                                                                   frame_vmo, f_rights);
                    st != Status::Ok) {
                    return st;
                }
                auto backing_frame_vmo = frame_vmo.dispatcher()->vmo();
                if (auto const st = backing_frame_vmo->commit_range(0, PAYLOAD_FRAME_VMO_BYTES);
                    st != Status::Ok) {
                    return st;
                }
                if (auto const st = aspace.map_prefaulted(frame_vmo.dispatcher()->vmo(),
                                                          PAYLOAD_FRAME_VMO_BYTES,
                                                          /*writable=*/true, &client_frame_va);
                    st != Status::Ok) {
                    return st;
                }
                if (auto const st = broker.register_frame_vmo(
                        BENCH_CLIENT_DOMAIN, frame_vmo.dispatcher()->vmo(),
                        ours::Rights::Read | ours::Rights::Write |
                            (ours::Rights::Transfer | ours::Rights::Duplicate) |
                            ours::Rights::Destroy,
                        &client_frame_cap, &client_sandbox_tok);
                    st != Status::Ok) {
                    return st;
                }
            }

            if (with_irq) {
                if (auto const st = broker.create_virtual_hw_token(
                        BENCH_SERVER_DOMAIN,
                        ours::Rights::Read | ours::Rights::Write | ours::Rights::Destroy,
                        &server_hw_cap, &server_sandbox_tok);
                    st != Status::Ok) {
                    return st;
                }
                auto &server_page = *reinterpret_cast<EventBroker::SharedPage *>(server_ring_va);
                ::event_ring::MappedRingEndpoint server_ep{server_page, server_cap};
                auto _ = server_ep.push_sq(::event_ring::SubmissionEntry::make_hw_bind(
                    server_hw_cap, server_ep.handle(), BENCH_IRQ_KEY));
                u32 sub = 0;
                u32 rdy = 0;
                if (auto const st =
                        broker.enter_ring(BENCH_SERVER_DOMAIN, server_cap, 4,
                                          RingEnterOptions::None, &sub, &rdy, &server_sandbox_tok);
                    st != Status::Ok) {
                    return st;
                }
            }

            transitions = 0;
            heap_allocs = 0;
            return Status::Ok;
        }

        auto enter_client(u32 const max_submit) -> Status {
            ++transitions;
            u32 sub = 0;
            u32 rdy = 0;
            return EventBroker::global().enter_ring(BENCH_CLIENT_DOMAIN, client_cap, max_submit,
                                                    RingEnterOptions::None, &sub, &rdy,
                                                    &client_sandbox_tok);
        }

        auto enter_server(u32 const max_submit) -> Status {
            ++transitions;
            u32 sub = 0;
            u32 rdy = 0;
            return EventBroker::global().enter_ring(BENCH_SERVER_DOMAIN, server_cap, max_submit,
                                                    RingEnterOptions::None, &sub, &rdy,
                                                    &server_sandbox_tok);
        }

        auto pump_coroutines() -> void {
            auto &server_page = *reinterpret_cast<EventBroker::SharedPage *>(server_ring_va);
            ::event_ring::MappedRingEndpoint server_ep{server_page, server_cap};
            auto const hw_slot = server_hw_cap;

            auto handlers = svc_coro::Overloaded{
                [this](svc_coro::MethodTag<BenchAccumulate>, svc_coro::HandlerContext & /*ctx*/,
                       u64 const badge, BenchReq const req) -> svc_coro::SlabTask<BenchResp> {
                    auto const idx = static_cast<usize>(badge - 1u);
                    totals[idx] += req.value;
                    co_return BenchResp{.result = totals[idx], .echoed_badge = badge};
                },
                [this](svc_coro::MethodTag<BenchBulkDigest>, svc_coro::HandlerContext & /*ctx*/,
                       u64 const badge,
                       ::event_ring::FrameSliceDesc const slice) -> svc_coro::SlabTask<BenchResp> {
                    auto &broker = EventBroker::global();
                    auto const ro_cap = slice.frame;
                    ustl::Arc<mm::VmObject> borrowed_vmo;
                    u64 digest = 0;
                    if (broker.resolve_frame_vmo(BENCH_SERVER_DOMAIN, ro_cap, ours::Rights::Read,
                                                 &borrowed_vmo, nullptr,
                                                 &server_sandbox_tok) == Status::Ok) {
                        PhysAddr phys{};
                        if (borrowed_vmo->lookup_contiguous(slice.offset, PAYLOAD_FRAME_VMO_BYTES,
                                                            &phys) == Status::Ok) {
                            auto const *const words = mm::PhysMap::phys_to_virt<u64 const>(phys);
                            digest = fold_words_4k(words);
                        } else if (borrowed_vmo->read(server_read_words.data(), slice.offset,
                                                      PAYLOAD_4K_BYTES) == Status::Ok) {
                            digest = fold_words_4k(server_read_words.data());
                        }
                    }
                    ++transitions; // uandle_close releasing temporary read-only FrameObject slot
                    auto _ = broker.revoke_handle(BENCH_SERVER_DOMAIN, ro_cap, nullptr,
                                                  &server_sandbox_tok);
                    auto const idx = static_cast<usize>(badge - 1u);
                    totals[idx] ^= digest;
                    co_return BenchResp{.result = digest, .echoed_badge = badge};
                },
                [this, hw_slot](svc_coro::MethodTag<BenchAsyncIo>, svc_coro::HandlerContext &ctx,
                                u64 const badge,
                                BenchReq const req) -> svc_coro::SlabTask<BenchResp> {
                    auto _ = ctx.submit_one_way(
                        ::event_ring::SubmissionEntry::make_hw_trigger(hw_slot, req.value + 1000u));
                    auto const irq_ts = co_await ctx.wait_and_ack_irq(hw_slot, BENCH_IRQ_KEY);
                    auto const idx = static_cast<usize>(badge - 1u);
                    totals[idx] += (irq_ts ^ req.value);
                    co_return BenchResp{.result = totals[idx], .echoed_badge = badge};
                },
            };
            coro_host.pump_protocol<BenchProtocol>(server_ep, handlers, [](u64) {});
        }

        [[nodiscard]]
        static constexpr auto kernel_bytes(usize const clients) noexcept -> u64 {
            // 1 pinned 4 KiB SharedRingPage + 2x 32-byte Capability slots (server + client) per
            // badged session + 20-byte QuotaNode per session. Zero dynamic heap allocations.
            return static_cast<u64>(EVENT_RING_VMO_BYTES +
                                    clients * (2 * sizeof(ecs_cap::Capability) + 20u));
        }
    };

    // =========================================================================
    // 6 Scenarios (Baseline vs EventRing)
    // =========================================================================

    auto build_order(std::array<u8, ORDER_LENGTH> &order) -> void {
        u64 state = 0x9E37'79B9'7F4A'7C15ull;
        for (usize i = 0; i < ORDER_LENGTH; ++i) {
            state ^= state << 13u;
            state ^= state >> 7u;
            state ^= state << 17u;
            order[i] = static_cast<u8>(state & (FAN_IN_CLIENTS - 1u));
        }
    }

    auto run_legacy_inline(KernelLegacyFixture &fx, ScopedBenchAspace &aspace, usize const batch,
                           usize const clients, std::array<u8, ORDER_LENGTH> const &order,
                           SampleMetrics *const out) -> Status {
        if (auto const st = fx.setup(clients, /*with_irq=*/false); st != Status::Ok) {
            return st;
        }
        auto const batches = INLINE_RPCS_PER_ROUND / batch;
        u64 checksum = 0;
        u32 txid = 1;

        auto const start = time::SteadyClock::now();
        for (usize b = 0; b < batches; ++b) {
            auto const base = b * batch;
            for (usize j = 0; j < batch; ++j) {
                auto const c_idx =
                    clients == 1 ? usize{0}
                                 : static_cast<usize>(order[(base + j) & (ORDER_LENGTH - 1u)]);
                WireInlineReq const req{
                    .ordinal = ORD_ACCUMULATE,
                    .txid = txid++,
                    .reserved = 0,
                    .value = static_cast<u64>((j & 7u) + 1u),
                };
                if (auto const st = fx.syscall_channel_write(*fx.client_table, fx.client_chs[c_idx],
                                                             aspace.req_va(), &req, sizeof(req));
                    st != Status::Ok) {
                    return st;
                }
            }

            PortPacket pkt{};
            while (fx.syscall_port_wait(&pkt) == Status::Ok) {
                auto const s_idx = static_cast<u32>(pkt.key);
                u32 actual = 0;
                WireInlineReq req{};
                if (auto const st =
                        fx.syscall_channel_read(*fx.server_table, fx.server_chs[s_idx],
                                                aspace.resp_va(), &req, sizeof(req), &actual);
                    st != Status::Ok) {
                    return st;
                }
                fx.totals[s_idx] += req.value;
                WireInlineResp const resp{
                    .ordinal = req.ordinal,
                    .txid = req.txid,
                    .status = 0,
                    .result = fx.totals[s_idx],
                    .echoed_badge = static_cast<u64>(s_idx + 1u),
                };
                if (auto const st = fx.syscall_channel_write(*fx.server_table, fx.server_chs[s_idx],
                                                             aspace.req_va(), &resp, sizeof(resp));
                    st != Status::Ok) {
                    return st;
                }
                if (auto const st = fx.syscall_wait_async(s_idx); st != Status::Ok) {
                    return st;
                }
            }

            for (usize c = 0; c < clients; ++c) {
                u32 actual = 0;
                WireInlineResp resp{};
                while (fx.syscall_channel_read(*fx.client_table, fx.client_chs[c], aspace.resp_va(),
                                               &resp, sizeof(resp), &actual) == Status::Ok) {
                    checksum ^= (resp.result + resp.echoed_badge);
                }
            }
        }
        auto const elapsed_ns =
            static_cast<u64>(duration_cast<Nanoseconds>(time::SteadyClock::now() - start).count());

        *out = SampleMetrics{
            .ns_x100 = (elapsed_ns * 100u) / INLINE_RPCS_PER_ROUND,
            .transitions_x1000 = (fx.transitions * 1000u) / INLINE_RPCS_PER_ROUND,
            .allocs_x1000 = (fx.heap_allocs * 1000u) / INLINE_RPCS_PER_ROUND,
            .kernel_bytes = KernelLegacyFixture::kernel_bytes(clients),
            .checksum = checksum,
        };
        return Status::Ok;
    }

    auto run_ring_inline(KernelEventRingFixture &fx, ScopedBenchAspace &aspace, usize const batch,
                         usize const clients, std::array<u8, ORDER_LENGTH> const &order,
                         SampleMetrics *const out) -> Status {
        if (auto const st = fx.setup(aspace, clients, /*with_frame=*/false, /*with_irq=*/false);
            st != Status::Ok) {
            return st;
        }
        auto &client_page = *reinterpret_cast<EventBroker::SharedPage *>(fx.client_ring_va);
        ::event_ring::MappedRingEndpoint client_ep{client_page, fx.client_cap};

        auto const batches = INLINE_RPCS_PER_ROUND / batch;
        u64 checksum = 0;
        u32 corr = 1;

        auto const start = time::SteadyClock::now();
        for (usize b = 0; b < batches; ++b) {
            auto const base = b * batch;
            for (usize j = 0; j < batch; ++j) {
                auto const c_idx =
                    clients == 1 ? usize{0}
                                 : static_cast<usize>(order[(base + j) & (ORDER_LENGTH - 1u)]);
                auto _ = client_ep.push_sq(::event_ring::SubmissionEntry::make_send(
                    fx.client_send_caps[c_idx], client_ep.handle(), BenchAccumulate::ORDINAL,
                    corr++, BenchReq{.value = static_cast<u64>((j & 7u) + 1u)}));
            }
            if (auto const st = fx.enter_client(static_cast<u32>(batch)); st != Status::Ok) {
                return st;
            }
            fx.pump_coroutines();
            if (auto const st = fx.enter_server(static_cast<u32>(batch)); st != Status::Ok) {
                return st;
            }
            auto _ = client_ep.drain_cq(batch, [&](::event_ring::CompletionEntry const &cqe) {
                if (auto const resp = cqe.read_inline<BenchResp>(); resp.has_value()) {
                    checksum ^= (resp->result + resp->echoed_badge);
                }
            });
        }
        auto const elapsed_ns =
            static_cast<u64>(duration_cast<Nanoseconds>(time::SteadyClock::now() - start).count());
        fx.unmap_all(aspace);

        *out = SampleMetrics{
            .ns_x100 = (elapsed_ns * 100u) / INLINE_RPCS_PER_ROUND,
            .transitions_x1000 = (fx.transitions * 1000u) / INLINE_RPCS_PER_ROUND,
            .allocs_x1000 = (fx.heap_allocs * 1000u) / INLINE_RPCS_PER_ROUND,
            .kernel_bytes = KernelEventRingFixture::kernel_bytes(clients),
            .checksum = checksum,
        };
        return Status::Ok;
    }

    auto run_legacy_4k(KernelLegacyFixture &fx, ScopedBenchAspace &aspace, SampleMetrics *const out)
        -> Status {
        if (auto const st = fx.setup(/*clients=*/1, /*with_irq=*/false); st != Status::Ok) {
            return st;
        }
        for (usize w = 0; w < PAYLOAD_4K_WORDS; ++w) {
            fx.bulk_words[w] = 0xA5A5'0000'0000'0000ull ^ (w * 1315423911ull);
        }
        constexpr u32 BULK_MSG_BYTES = 16u + static_cast<u32>(PAYLOAD_4K_BYTES);
        u64 checksum = 0;

        auto const start = time::SteadyClock::now();
        for (usize i = 0; i < BULK_RPCS_PER_ROUND; ++i) {
            fx.bulk_words[i % PAYLOAD_4K_WORDS] ^= static_cast<u64>(i + 1u);
            auto const ordinal = ORD_BULK_DIGEST;
            auto const txid = static_cast<u32>(i + 1u);
            std::memcpy(fx.k_req_stage.data(), &ordinal, sizeof(ordinal));
            std::memcpy(fx.k_req_stage.data() + 8, &txid, sizeof(txid));
            std::memcpy(fx.k_req_stage.data() + 16, fx.bulk_words.data(), PAYLOAD_4K_BYTES);

            if (auto const st =
                    fx.syscall_channel_write(*fx.client_table, fx.client_chs[0], aspace.req_va(),
                                             fx.k_req_stage.data(), BULK_MSG_BYTES);
                st != Status::Ok) {
                return st;
            }
            PortPacket pkt{};
            if (auto const st = fx.syscall_port_wait(&pkt); st != Status::Ok) {
                return st;
            }
            u32 actual = 0;
            if (auto const st =
                    fx.syscall_channel_read(*fx.server_table, fx.server_chs[0], aspace.resp_va(),
                                            fx.k_resp_stage.data(), BULK_MSG_BYTES, &actual);
                st != Status::Ok) {
                return st;
            }
            std::array<u64, PAYLOAD_4K_WORDS> server_words{};
            std::memcpy(server_words.data(), fx.k_resp_stage.data() + 16, PAYLOAD_4K_BYTES);
            auto const digest = fold_words_4k(server_words.data());
            fx.totals[0] ^= digest;

            WireInlineResp const resp{
                .ordinal = ORD_BULK_DIGEST,
                .txid = txid,
                .status = 0,
                .result = digest,
                .echoed_badge = 1u,
            };
            if (auto const st = fx.syscall_channel_write(*fx.server_table, fx.server_chs[0],
                                                         aspace.req_va(), &resp, sizeof(resp));
                st != Status::Ok) {
                return st;
            }
            if (auto const st = fx.syscall_wait_async(0); st != Status::Ok) {
                return st;
            }

            WireInlineResp client_resp{};
            if (auto const st =
                    fx.syscall_channel_read(*fx.client_table, fx.client_chs[0], aspace.resp_va(),
                                            &client_resp, sizeof(client_resp), &actual);
                st != Status::Ok) {
                return st;
            }
            checksum ^= (client_resp.result + client_resp.echoed_badge);
        }
        auto const elapsed_ns =
            static_cast<u64>(duration_cast<Nanoseconds>(time::SteadyClock::now() - start).count());

        *out = SampleMetrics{
            .ns_x100 = (elapsed_ns * 100u) / BULK_RPCS_PER_ROUND,
            .transitions_x1000 = (fx.transitions * 1000u) / BULK_RPCS_PER_ROUND,
            .allocs_x1000 = (fx.heap_allocs * 1000u) / BULK_RPCS_PER_ROUND,
            .kernel_bytes = KernelLegacyFixture::kernel_bytes(1),
            .checksum = checksum,
        };
        return Status::Ok;
    }

    auto run_ring_4k(KernelEventRingFixture &fx, ScopedBenchAspace &aspace,
                     SampleMetrics *const out) -> Status {
        if (auto const st = fx.setup(aspace, /*clients=*/1, /*with_frame=*/true,
                                     /*with_irq=*/false);
            st != Status::Ok) {
            return st;
        }
        auto *const frame_words = reinterpret_cast<u64 *>(fx.client_frame_va);
        for (usize w = 0; w < PAYLOAD_4K_WORDS; ++w) {
            frame_words[w] = 0xA5A5'0000'0000'0000ull ^ (w * 1315423911ull);
        }
        auto &client_page = *reinterpret_cast<EventBroker::SharedPage *>(fx.client_ring_va);
        ::event_ring::MappedRingEndpoint client_ep{client_page, fx.client_cap};
        u64 checksum = 0;

        auto const start = time::SteadyClock::now();
        for (usize i = 0; i < BULK_RPCS_PER_ROUND; ++i) {
            frame_words[i % PAYLOAD_4K_WORDS] ^= static_cast<u64>(i + 1u);
            auto _ = client_ep.push_sq(::event_ring::SubmissionEntry::make_frame_slice_send(
                fx.client_send_caps[0], client_ep.handle(), fx.client_frame_cap, /*offset=*/0,
                PAYLOAD_4K_BYTES, BenchBulkDigest::ORDINAL, static_cast<u32>(i + 1u)));
            if (auto const st = fx.enter_client(4); st != Status::Ok) {
                return st;
            }
            fx.pump_coroutines();
            if (auto const st = fx.enter_server(4); st != Status::Ok) {
                return st;
            }
            auto _ = client_ep.drain_cq(4, [&](::event_ring::CompletionEntry const &cqe) {
                if (auto const resp = cqe.read_inline<BenchResp>(); resp.has_value()) {
                    checksum ^= (resp->result + resp->echoed_badge);
                }
            });
        }
        auto const elapsed_ns =
            static_cast<u64>(duration_cast<Nanoseconds>(time::SteadyClock::now() - start).count());
        fx.unmap_all(aspace);

        *out = SampleMetrics{
            .ns_x100 = (elapsed_ns * 100u) / BULK_RPCS_PER_ROUND,
            .transitions_x1000 = (fx.transitions * 1000u) / BULK_RPCS_PER_ROUND,
            .allocs_x1000 = (fx.heap_allocs * 1000u) / BULK_RPCS_PER_ROUND,
            .kernel_bytes = KernelEventRingFixture::kernel_bytes(1),
            .checksum = checksum,
        };
        return Status::Ok;
    }

    auto run_legacy_irq(KernelLegacyFixture &fx, ScopedBenchAspace &aspace,
                        SampleMetrics *const out) -> Status {
        if (auto const st = fx.setup(/*clients=*/1, /*with_irq=*/true); st != Status::Ok) {
            return st;
        }
        u64 checksum = 0;

        auto const start = time::SteadyClock::now();
        for (usize i = 0; i < IRQ_RPCS_PER_ROUND; ++i) {
            WireInlineReq const req{
                .ordinal = ORD_ASYNC_IO,
                .txid = static_cast<u32>(i + 1u),
                .reserved = 0,
                .value = static_cast<u64>(i + 1u),
            };
            if (auto const st = fx.syscall_channel_write(*fx.client_table, fx.client_chs[0],
                                                         aspace.req_va(), &req, sizeof(req));
                st != Status::Ok) {
                return st;
            }
            // 1. Dequeue channel SignalOne packet, read request, park it, re-arm channel, kick IRQ.
            PortPacket sig_pkt{};
            if (auto const st = fx.syscall_port_wait(&sig_pkt); st != Status::Ok) {
                return st;
            }
            u32 actual = 0;
            WireInlineReq parked_req{};
            if (auto const st =
                    fx.syscall_channel_read(*fx.server_table, fx.server_chs[0], aspace.resp_va(),
                                            &parked_req, sizeof(parked_req), &actual);
                st != Status::Ok) {
                return st;
            }
            if (auto const st = fx.syscall_wait_async(0); st != Status::Ok) {
                return st;
            }

            ++fx.transitions; // sys_interrupt_trigger
            {
                ustl::Arc<InterruptDispatcher> irq;
                if (auto const st =
                        fx.server_table->get_dispatcher(fx.server_irq, Rights::Signal, &irq);
                    st != Status::Ok) {
                    return st;
                }
                if (auto const st = irq->trigger(static_cast<Instant>(parked_req.value + 1000u));
                    st != Status::Ok) {
                    return st;
                }
            }

            // 2. Dequeue Interrupt packet from PortDispatcher, call interrupt_ack, send reply.
            PortPacket irq_pkt{};
            if (auto const st = fx.syscall_port_wait(&irq_pkt); st != Status::Ok) {
                return st;
            }
            ++fx.transitions; // sys_interrupt_ack
            {
                ustl::Arc<InterruptDispatcher> irq;
                if (auto const st =
                        fx.server_table->get_dispatcher(fx.server_irq, Rights::Write, &irq);
                    st != Status::Ok) {
                    return st;
                }
                if (auto const st = irq->ack(); st != Status::Ok) {
                    return st;
                }
            }

            fx.totals[0] += (static_cast<u64>(irq_pkt.interrupt.timestamp) ^ parked_req.value);
            WireInlineResp const resp{
                .ordinal = parked_req.ordinal,
                .txid = parked_req.txid,
                .status = 0,
                .result = fx.totals[0],
                .echoed_badge = 1u,
            };
            if (auto const st = fx.syscall_channel_write(*fx.server_table, fx.server_chs[0],
                                                         aspace.req_va(), &resp, sizeof(resp));
                st != Status::Ok) {
                return st;
            }

            WireInlineResp client_resp{};
            if (auto const st =
                    fx.syscall_channel_read(*fx.client_table, fx.client_chs[0], aspace.resp_va(),
                                            &client_resp, sizeof(client_resp), &actual);
                st != Status::Ok) {
                return st;
            }
            checksum ^= (client_resp.result + client_resp.echoed_badge);
        }
        auto const elapsed_ns =
            static_cast<u64>(duration_cast<Nanoseconds>(time::SteadyClock::now() - start).count());

        *out = SampleMetrics{
            .ns_x100 = (elapsed_ns * 100u) / IRQ_RPCS_PER_ROUND,
            .transitions_x1000 = (fx.transitions * 1000u) / IRQ_RPCS_PER_ROUND,
            .allocs_x1000 = (fx.heap_allocs * 1000u) / IRQ_RPCS_PER_ROUND,
            .kernel_bytes =
                KernelLegacyFixture::kernel_bytes(1) + sizeof(VirtualInterruptDispatcher),
            .checksum = checksum,
        };
        return Status::Ok;
    }

    auto run_ring_irq(KernelEventRingFixture &fx, ScopedBenchAspace &aspace,
                      SampleMetrics *const out) -> Status {
        if (auto const st = fx.setup(aspace, /*clients=*/1, /*with_frame=*/false,
                                     /*with_irq=*/true);
            st != Status::Ok) {
            return st;
        }
        auto &client_page = *reinterpret_cast<EventBroker::SharedPage *>(fx.client_ring_va);
        ::event_ring::MappedRingEndpoint client_ep{client_page, fx.client_cap};
        u64 checksum = 0;

        auto const start = time::SteadyClock::now();
        for (usize i = 0; i < IRQ_RPCS_PER_ROUND; ++i) {
            auto _ = client_ep.push_sq(::event_ring::SubmissionEntry::make_send(
                fx.client_send_caps[0], client_ep.handle(), BenchAsyncIo::ORDINAL,
                static_cast<u32>(i + 1u), BenchReq{.value = static_cast<u64>(i + 1u)}));
            if (auto const st = fx.enter_client(4); st != Status::Ok) {
                return st;
            }
            // Spawn SlabTask -> enqueue HwTokenOp::Trigger -> suspend on CompletionTicket::irq.
            fx.pump_coroutines();
            if (auto const st = fx.enter_server(4); st != Status::Ok) {
                return st;
            }
            // Wake on IrqFired -> batch HwTokenOp::Ack + Reply in one enter_server!
            fx.pump_coroutines();
            if (auto const st = fx.enter_server(4); st != Status::Ok) {
                return st;
            }
            auto _ = client_ep.drain_cq(4, [&](::event_ring::CompletionEntry const &cqe) {
                if (auto const resp = cqe.read_inline<BenchResp>(); resp.has_value()) {
                    checksum ^= (resp->result + resp->echoed_badge);
                }
            });
        }
        auto const elapsed_ns =
            static_cast<u64>(duration_cast<Nanoseconds>(time::SteadyClock::now() - start).count());
        fx.unmap_all(aspace);

        *out = SampleMetrics{
            .ns_x100 = (elapsed_ns * 100u) / IRQ_RPCS_PER_ROUND,
            .transitions_x1000 = (fx.transitions * 1000u) / IRQ_RPCS_PER_ROUND,
            .allocs_x1000 = (fx.heap_allocs * 1000u) / IRQ_RPCS_PER_ROUND,
            .kernel_bytes = KernelEventRingFixture::kernel_bytes(1) + 128u,
            .checksum = checksum,
        };
        return Status::Ok;
    }

    auto run_legacy_lifecycle(KernelLegacyFixture &fx, SampleMetrics *const out) -> Status {
        if (auto const st = fx.setup(/*clients=*/0, /*with_irq=*/false); st != Status::Ok) {
            return st;
        }
        constexpr usize TOTAL_SESSIONS = LIFECYCLE_CYCLES_PER_ROUND * FAN_IN_CLIENTS;
        u64 closed_sessions = 0;

        auto const start = time::SteadyClock::now();
        for (usize cycle = 0; cycle < LIFECYCLE_CYCLES_PER_ROUND; ++cycle) {
            for (usize i = 0; i < FAN_IN_CLIENTS; ++i) {
                ++fx.transitions; // sys_channel_create
                fx.heap_allocs +=
                    3u; // PeerHolder + 2 ChannelDispatcher ends (plus 2 Handle arena slots)
                KernelHandle<ChannelDispatcher> c_kh;
                KernelHandle<ChannelDispatcher> s_kh;
                Rights ch_rights = Rights::None;
                if (auto const st = ChannelDispatcher::create(&c_kh, &s_kh, &ch_rights);
                    st != Status::Ok) {
                    return st;
                }
                auto c_h = Handle::make(KernelHandle<Dispatcher>(ustl::move(c_kh)), ch_rights);
                auto s_h = Handle::make(KernelHandle<Dispatcher>(ustl::move(s_kh)), ch_rights);
                if (!c_h || !s_h) {
                    return Status::NoResource;
                }
                fx.client_chs[i] = fx.client_table->add(ustl::move(c_h));
                fx.server_chs[i] = fx.server_table->add(ustl::move(s_h));
                if (auto const st = fx.syscall_wait_async(static_cast<u32>(i)); st != Status::Ok) {
                    return st;
                }
            }
            for (usize i = 0; i < FAN_IN_CLIENTS; ++i) {
                ++fx.transitions; // client sys_uandle_close
                {
                    auto removed = fx.client_table->remove(fx.client_chs[i]);
                }
                fx.client_chs[i] = Uandle::Invalid;
            }
            PortPacket pkt{};
            while (fx.syscall_port_wait(&pkt) == Status::Ok) {
                auto const idx = static_cast<usize>(pkt.key);
                ++fx.transitions; // server sys_uandle_close on PeerClosed
                {
                    auto removed = fx.server_table->remove(fx.server_chs[idx]);
                }
                fx.server_chs[idx] = Uandle::Invalid;
                ++closed_sessions;
            }
        }
        auto const elapsed_ns =
            static_cast<u64>(duration_cast<Nanoseconds>(time::SteadyClock::now() - start).count());
        fx.totals[0] = closed_sessions;

        *out = SampleMetrics{
            .ns_x100 = (elapsed_ns * 100u) / TOTAL_SESSIONS,
            .transitions_x1000 = (fx.transitions * 1000u) / TOTAL_SESSIONS,
            .allocs_x1000 = (fx.heap_allocs * 1000u) / TOTAL_SESSIONS,
            .kernel_bytes = KernelLegacyFixture::kernel_bytes(FAN_IN_CLIENTS),
            .checksum = closed_sessions,
        };
        return Status::Ok;
    }

    auto run_ring_lifecycle(KernelEventRingFixture &fx, ScopedBenchAspace &aspace,
                            SampleMetrics *const out) -> Status {
        if (auto const st = fx.setup(aspace, /*clients=*/0, /*with_frame=*/false,
                                     /*with_irq=*/false);
            st != Status::Ok) {
            return st;
        }
        auto &broker = EventBroker::global();
        auto &server_page = *reinterpret_cast<EventBroker::SharedPage *>(fx.server_ring_va);
        ::event_ring::MappedRingEndpoint server_ep{server_page, fx.server_cap};
        constexpr usize TOTAL_SESSIONS = LIFECYCLE_CYCLES_PER_ROUND * FAN_IN_CLIENTS;
        u64 revoked_sessions = 0;

        ustl::Arc<object::EventRingDispatcher> server_ring_disp;
        if (auto const st =
                fx.server_table->get_dispatcher(fx.server_cap, Rights::Read, &server_ring_disp);
            st != Status::Ok) {
            return st;
        }
        auto const start = time::SteadyClock::now();
        for (usize cycle = 0; cycle < LIFECYCLE_CYCLES_PER_ROUND; ++cycle) {
            for (usize i = 0; i < FAN_IN_CLIENTS; ++i) {
                ++fx.transitions; // uandle_mint + duplicate
                auto const badge = static_cast<u64>(i + 1u);
                ustl::Box<Handle> minted;
                if (auto const st = fx.server_table->mint(fx.server_cap,
                                                          Rights::Write | Rights::Transfer |
                                                              Rights::Duplicate | Rights::Destroy,
                                                          badge, &minted);
                    st != Status::Ok) {
                    return st;
                }
                fx.server_session_caps[i] = fx.server_table->add(ustl::move(minted));
                ustl::Box<Handle> dup;
                if (auto const st =
                        fx.server_table->duplicate(fx.server_session_caps[i], Rights::Write, &dup);
                    st != Status::Ok) {
                    return st;
                }
                fx.client_send_caps[i] = fx.client_table->add(ustl::move(dup));
            }
            for (usize i = 0; i < FAN_IN_CLIENTS; ++i) {
                ++fx.transitions; // sys_uandle_revoke + BadgeRevoked notice
                object::RevocationTarget target;
                if (auto const st =
                        fx.server_table->get_revocable(fx.server_session_caps[i], &target);
                    st != Status::Ok) {
                    return st;
                }
                auto const badge = target.badge->value();
                if (auto const st = broker.revoke_badge(target); st != Status::Ok) {
                    return st;
                }
                if (auto const st = broker.post_badge_revoked(*server_ring_disp, badge);
                    st != Status::Ok) {
                    return st;
                }
                auto _ = fx.server_table->close(fx.server_session_caps[i]);
                auto _ = fx.client_table->close(fx.client_send_caps[i]);
                if (((i + 1u) % EVENT_RING_CAPACITY) == 0u) {
                    auto _ = server_ep.drain_cq(
                        EVENT_RING_CAPACITY, [&](::event_ring::CompletionEntry const &cqe) {
                            if (cqe.kind == ::event_ring::CompletionKind::BadgeRevoked) {
                                ++revoked_sessions;
                            }
                        });
                }
            }
        }
        auto const elapsed_ns =
            static_cast<u64>(duration_cast<Nanoseconds>(time::SteadyClock::now() - start).count());
        fx.totals[0] = revoked_sessions;
        fx.unmap_all(aspace);

        *out = SampleMetrics{
            .ns_x100 = (elapsed_ns * 100u) / TOTAL_SESSIONS,
            .transitions_x1000 = (fx.transitions * 1000u) / TOTAL_SESSIONS,
            .allocs_x1000 = 0,
            .kernel_bytes = KernelEventRingFixture::kernel_bytes(FAN_IN_CLIENTS),
            .checksum = revoked_sessions,
        };
        return Status::Ok;
    }

    // =========================================================================
    // Extended V2 Scenarios:
    //   1-msg-channel-call   fused 1-call synchronous channel_call vs logical Endpoint RPC
    //   2-worker-mpmc-fan-in 32-client 2-worker shared Port vs 2-worker Endpoint MPMC
    // =========================================================================

    /// Another thread that takes a table's lock over and over, as a process passing handles to the
    /// table's owner does, but never stopping: the worst a lookup can meet. It only looks up, so
    /// what it costs the owner is the lock alone. Does nothing until start().
    class BusyTable {
      public:
        BusyTable() = default;
        USTL_NO_MOVEABLE_AND_COPYABLE(BusyTable);

        ~BusyTable() {
            if (!m_started) {
                return;
            }
            m_stop.store(true, std::memory_order_release);
            while (!m_done.load(std::memory_order_acquire)) {
                auto _ = task::Thread::Current::sleep_for(Milliseconds{1}, task::Interruptible::No);
            }
        }

        /// Starts looking |value| up in |table|, both of which outlive this.
        [[nodiscard]]
        auto start(HandleTable &table, ours::Uandle const value) -> Status {
            m_table = &table;
            m_value = value;
            auto *const thread =
                task::Thread::spawn("ipc-bench-busy-table", &run, this, task::DEFAULT_PRIORITY);
            if (thread == nullptr) {
                return Status::NoMemory;
            }
            auto const other = mm::CpuLocal::current_cpu() == 0 ? CpuNum{1} : CpuNum{0};
            thread->set_cpu_affinity_hard(CpuMask::of(other));
            auto _ = thread->detach();
            auto _ = thread->resume();
            m_started = true;
            return Status::Ok;
        }

      private:
        static auto run(void *const arg) -> i32 {
            auto &self = *static_cast<BusyTable *>(arg);
            while (!self.m_stop.load(std::memory_order_acquire)) {
                ustl::Arc<object::Dispatcher> found;
                Rights held = Rights::None;
                auto _ = self.m_table->get_untyped(self.m_value, &found, &held);
            }
            self.m_done.store(true, std::memory_order_release);
            return 0;
        }

        HandleTable *m_table = nullptr;
        ours::Uandle m_value = ours::Uandle::Invalid;
        std::atomic<bool> m_stop{false};
        std::atomic<bool> m_done{false};
        bool m_started = false;
    };

    auto run_legacy_channel_call(KernelLegacyFixture &fx, ScopedBenchAspace &aspace,
                                 bool const busy_table, SampleMetrics *const out) -> Status {
        if (auto const st = fx.setup(/*clients=*/1, /*with_irq=*/false); st != Status::Ok) {
            return st;
        }
        u64 checksum = 0;
        u32 txid = 1;

        BusyTable busy;
        if (busy_table) {
            if (auto const st = busy.start(*fx.client_table, fx.client_chs[0]); st != Status::Ok) {
                return st;
            }
        }

        auto const start = time::SteadyClock::now();
        for (usize i = 0; i < INLINE_RPCS_PER_ROUND; ++i) {
            WireInlineReq const req{
                .ordinal = ORD_ACCUMULATE,
                .txid = txid++,
                .reserved = 0,
                .value = 1u,
            };

            // Fused 1-call client channel_call: resolve handle once for Write|Read, enqueue request
            // packet, wake server, and copy reply out directly once answered (1 client transition
            // instead of separate write + poll/read syscalls).
            ++fx.transitions;
            std::memcpy(reinterpret_cast<void *>(aspace.req_va()), &req, sizeof(req));
            ustl::Arc<ChannelDispatcher> client_ch;
            if (auto const st = fx.client_table->get_dispatcher(
                    fx.client_chs[0], Rights::Write | Rights::Read, &client_ch);
                st != Status::Ok) {
                return st;
            }
            {
                ustl::Box<MessagePacket> req_pkt;
                if (auto const st =
                        MessagePacket::create(user_copy::UserInPtr<u8 const>(aspace.req_va()),
                                              sizeof(req), nullptr, 0, &req_pkt);
                    st != Status::Ok) {
                    return st;
                }
                fx.heap_allocs += 2u;
                if (auto const st = client_ch->write(ustl::move(req_pkt)); st != Status::Ok) {
                    return st;
                }
            }

            PortPacket pkt{};
            if (auto const st = fx.syscall_port_wait(&pkt); st != Status::Ok) {
                return st;
            }
            u32 actual = 0;
            WireInlineReq server_req{};
            if (auto const st =
                    fx.syscall_channel_read(*fx.server_table, fx.server_chs[0], aspace.resp_va(),
                                            &server_req, sizeof(server_req), &actual);
                st != Status::Ok) {
                return st;
            }
            fx.totals[0] += server_req.value;
            WireInlineResp const server_resp{
                .ordinal = server_req.ordinal,
                .txid = server_req.txid,
                .status = 0,
                .result = fx.totals[0],
                .echoed_badge = 1u,
            };
            if (auto const st =
                    fx.syscall_channel_write(*fx.server_table, fx.server_chs[0], aspace.req_va(),
                                             &server_resp, sizeof(server_resp));
                st != Status::Ok) {
                return st;
            }
            if (auto const st = fx.syscall_wait_async(0); st != Status::Ok) {
                return st;
            }

            {
                u32 actual_handles = 0;
                ustl::Box<MessagePacket> resp_pkt;
                if (auto const st = client_ch->read(sizeof(WireInlineResp), 0, &actual,
                                                    &actual_handles, &resp_pkt);
                    st != Status::Ok) {
                    return st;
                }
                if (auto const st =
                        resp_pkt->copy_data_to(user_copy::UserOutPtr<u8>(aspace.resp_va()));
                    st != Status::Ok) {
                    return st;
                }
                WireInlineResp client_resp{};
                std::memcpy(&client_resp, reinterpret_cast<void const *>(aspace.resp_va()),
                            sizeof(client_resp));
                checksum ^= (client_resp.result + client_resp.echoed_badge);
            }
        }
        auto const elapsed_ns =
            static_cast<u64>(duration_cast<Nanoseconds>(time::SteadyClock::now() - start).count());

        *out = SampleMetrics{
            .ns_x100 = (elapsed_ns * 100u) / INLINE_RPCS_PER_ROUND,
            .transitions_x1000 = (fx.transitions * 1000u) / INLINE_RPCS_PER_ROUND,
            .allocs_x1000 = (fx.heap_allocs * 1000u) / INLINE_RPCS_PER_ROUND,
            .kernel_bytes = KernelLegacyFixture::kernel_bytes(1),
            .checksum = checksum,
        };
        return Status::Ok;
    }

    /// The endpoint the ring benchmarks call through, and a handle table for each of the two
    /// made-up domains, which a submission naming a handle is decoded in.
    struct BenchEndpoint {
        ustl::Arc<object::HandleTable> server;
        ustl::Arc<object::HandleTable> client;
        ours::Uandle endpoint = ours::Uandle::Invalid;

        auto open(ustl::Arc<object::HandleTable> srv, ustl::Arc<object::HandleTable> cli)
            -> Status {
            server = ustl::move(srv);
            client = ustl::move(cli);
            if (!server || !client) {
                return Status::InvArgs;
            }
            KernelHandle<object::EndpointDispatcher> made;
            Rights rights = Rights::None;
            if (auto const st = object::EndpointDispatcher::create(&made, &rights);
                st != Status::Ok) {
                return st;
            }
            auto handle = object::Handle::make_uncharged(made.release(), rights);
            if (!handle) {
                return Status::NoResource;
            }
            endpoint = server->add(ustl::move(handle));
            return Status::Ok;
        }

        /// A handle to the endpoint under |badge| in the client's table.
        auto give(u64 const badge, ours::Uandle *const out) -> Status {
            ustl::Box<object::Handle> minted;
            if (auto const st =
                    server->mint(endpoint, Rights::Write | Rights::Transfer, badge, &minted);
                st != Status::Ok) {
                return st;
            }
            *out = client->add(ustl::move(minted));
            return Status::Ok;
        }
    };

    auto run_ring_endpoint_call(KernelEventRingFixture &fx, ScopedBenchAspace &aspace,
                                bool const busy_table, SampleMetrics *const out) -> Status {
        if (auto const st = fx.setup(aspace, /*clients=*/0, /*with_frame=*/false,
                                     /*with_irq=*/false);
            st != Status::Ok) {
            return st;
        }
        auto &broker = EventBroker::global();
        BenchEndpoint endpoint;
        if (auto const st = endpoint.open(fx.server_table, fx.client_table); st != Status::Ok) {
            return st;
        }
        auto &server_page = *reinterpret_cast<EventBroker::SharedPage *>(fx.server_ring_va);
        ::event_ring::MappedRingEndpoint server_ep{server_page, fx.server_cap};
        auto _ = server_ep.push_sq(::event_ring::SubmissionEntry::make_endpoint_attach(
            endpoint.endpoint, server_ep.handle()));
        u32 sub = 0;
        u32 rdy = 0;
        if (auto const st =
                broker.enter_ring(BENCH_SERVER_DOMAIN, fx.server_cap, 4, RingEnterOptions::None,
                                  &sub, &rdy, &fx.server_sandbox_tok);
            st != Status::Ok) {
            return st;
        }
        ours::Uandle client_ep_send = ours::Uandle::Invalid;
        if (auto const st = endpoint.give(/*badge=*/1u, &client_ep_send); st != Status::Ok) {
            return st;
        }

        auto &client_page = *reinterpret_cast<EventBroker::SharedPage *>(fx.client_ring_va);
        ::event_ring::MappedRingEndpoint client_ep{client_page, fx.client_cap};
        fx.transitions = 0;
        fx.heap_allocs = 0;
        u64 checksum = 0;
        u32 corr = 1;

        BusyTable busy;
        if (busy_table) {
            if (auto const st = busy.start(*endpoint.client, client_ep_send); st != Status::Ok) {
                return st;
            }
        }

        auto const start = time::SteadyClock::now();
        for (usize i = 0; i < INLINE_RPCS_PER_ROUND; ++i) {
            auto _ = client_ep.push_sq(::event_ring::SubmissionEntry::make_send(
                client_ep_send, client_ep.handle(), BenchAccumulate::ORDINAL, corr++,
                BenchReq{.value = 1u}));
            if (auto const st = fx.enter_client(1); st != Status::Ok) {
                return st;
            }
            fx.pump_coroutines();
            if (auto const st = fx.enter_server(1); st != Status::Ok) {
                return st;
            }
            auto _ = client_ep.drain_cq(1, [&](::event_ring::CompletionEntry const &cqe) {
                if (auto const resp = cqe.read_inline<BenchResp>(); resp.has_value()) {
                    checksum ^= (resp->result + resp->echoed_badge);
                }
            });
        }
        auto const elapsed_ns =
            static_cast<u64>(duration_cast<Nanoseconds>(time::SteadyClock::now() - start).count());
        fx.unmap_all(aspace);

        *out = SampleMetrics{
            .ns_x100 = (elapsed_ns * 100u) / INLINE_RPCS_PER_ROUND,
            .transitions_x1000 = (fx.transitions * 1000u) / INLINE_RPCS_PER_ROUND,
            .allocs_x1000 = 0,
            .kernel_bytes = KernelEventRingFixture::kernel_bytes(1) + 96u,
            .checksum = checksum,
        };
        return Status::Ok;
    }

    auto run_legacy_2worker_mpmc(KernelLegacyFixture &fx, ScopedBenchAspace &aspace,
                                 std::array<u8, ORDER_LENGTH> const &order,
                                 SampleMetrics *const out) -> Status {
        if (auto const st = fx.setup(FAN_IN_CLIENTS, /*with_irq=*/false); st != Status::Ok) {
            return st;
        }
        auto const batches = INLINE_RPCS_PER_ROUND / BATCH_SIZE;
        u64 checksum = 0;
        u32 txid = 1;

        auto const start = time::SteadyClock::now();
        for (usize b = 0; b < batches; ++b) {
            auto const base = b * BATCH_SIZE;
            for (usize j = 0; j < BATCH_SIZE; ++j) {
                auto const c_idx = static_cast<usize>(order[(base + j) & (ORDER_LENGTH - 1u)]);
                WireInlineReq const req{
                    .ordinal = ORD_ACCUMULATE,
                    .txid = txid++,
                    .reserved = 0,
                    .value = static_cast<u64>((j & 7u) + 1u),
                };
                if (auto const st = fx.syscall_channel_write(*fx.client_table, fx.client_chs[c_idx],
                                                             aspace.req_va(), &req, sizeof(req));
                    st != Status::Ok) {
                    return st;
                }
            }

            // Two independent worker loops sharing the single PortDispatcher queue.
            for (usize worker = 0; worker < 2; ++worker) {
                for (usize quota = 0;; ++quota) {
                    if (worker == 0 && quota == (BATCH_SIZE / 2u)) {
                        break;
                    }
                    PortPacket pkt{};
                    if (fx.syscall_port_wait(&pkt) != Status::Ok) {
                        break;
                    }
                    auto const s_idx = static_cast<u32>(pkt.key);
                    u32 actual = 0;
                    WireInlineReq req{};
                    if (auto const st =
                            fx.syscall_channel_read(*fx.server_table, fx.server_chs[s_idx],
                                                    aspace.resp_va(), &req, sizeof(req), &actual);
                        st != Status::Ok) {
                        return st;
                    }
                    fx.totals[s_idx] += req.value;
                    WireInlineResp const resp{
                        .ordinal = req.ordinal,
                        .txid = req.txid,
                        .status = 0,
                        .result = fx.totals[s_idx],
                        .echoed_badge = static_cast<u64>(s_idx + 1u),
                    };
                    if (auto const st =
                            fx.syscall_channel_write(*fx.server_table, fx.server_chs[s_idx],
                                                     aspace.req_va(), &resp, sizeof(resp));
                        st != Status::Ok) {
                        return st;
                    }
                    if (auto const st = fx.syscall_wait_async(s_idx); st != Status::Ok) {
                        return st;
                    }
                }
            }

            for (usize c = 0; c < FAN_IN_CLIENTS; ++c) {
                u32 actual = 0;
                WireInlineResp resp{};
                while (fx.syscall_channel_read(*fx.client_table, fx.client_chs[c], aspace.resp_va(),
                                               &resp, sizeof(resp), &actual) == Status::Ok) {
                    checksum ^= (resp.result + resp.echoed_badge);
                }
            }
        }
        auto const elapsed_ns =
            static_cast<u64>(duration_cast<Nanoseconds>(time::SteadyClock::now() - start).count());

        *out = SampleMetrics{
            .ns_x100 = (elapsed_ns * 100u) / INLINE_RPCS_PER_ROUND,
            .transitions_x1000 = (fx.transitions * 1000u) / INLINE_RPCS_PER_ROUND,
            .allocs_x1000 = (fx.heap_allocs * 1000u) / INLINE_RPCS_PER_ROUND,
            .kernel_bytes = KernelLegacyFixture::kernel_bytes(FAN_IN_CLIENTS),
            .checksum = checksum,
        };
        return Status::Ok;
    }

    auto run_ring_2worker_mpmc(KernelEventRingFixture &fx, ScopedBenchAspace &aspace,
                               std::array<u8, ORDER_LENGTH> const &order, SampleMetrics *const out)
        -> Status {
        if (auto const st = fx.setup(aspace, /*clients=*/0, /*with_frame=*/false,
                                     /*with_irq=*/false);
            st != Status::Ok) {
            return st;
        }
        auto &broker = EventBroker::global();
        BenchEndpoint endpoint;
        if (auto const st = endpoint.open(fx.server_table, fx.client_table); st != Status::Ok) {
            return st;
        }
        KernelHandle<object::EventRingDispatcher> worker2_ring;
        Rights w2_ring_rights = Rights::None;
        KernelHandle<VmoDispatcher> worker2_vmo{};
        Rights w2_rights = Rights::None;
        if (auto const st = broker.create_ring(BENCH_SERVER_DOMAIN, RingCreateOptions::None,
                                               &worker2_ring, &w2_ring_rights, &worker2_vmo,
                                               &w2_rights, nullptr, &fx.server_sandbox_tok);
            st != Status::Ok) {
            return st;
        }
        auto w2_h = Handle::make_uncharged(worker2_ring.release(), w2_ring_rights);
        if (!w2_h) {
            return Status::NoResource;
        }
        ours::Uandle const worker2_cap = fx.server_table->add(ustl::move(w2_h));
        VirtAddr worker2_va = VirtAddr{0};
        if (auto const st =
                aspace.map_prefaulted(worker2_vmo.dispatcher()->vmo(), EVENT_RING_VMO_BYTES,
                                      /*writable=*/true, &worker2_va);
            st != Status::Ok) {
            return st;
        }

        auto &w0_page = *reinterpret_cast<EventBroker::SharedPage *>(fx.server_ring_va);
        auto &w1_page = *reinterpret_cast<EventBroker::SharedPage *>(worker2_va);
        ::event_ring::MappedRingEndpoint w0_ep{w0_page, fx.server_cap};
        ::event_ring::MappedRingEndpoint w1_ep{w1_page, worker2_cap};
        auto const ep_slot = endpoint.endpoint;
        auto _ = w0_ep.push_sq(
            ::event_ring::SubmissionEntry::make_endpoint_attach(ep_slot, w0_ep.handle()));
        auto _ = w0_ep.push_sq(
            ::event_ring::SubmissionEntry::make_endpoint_attach(ep_slot, w1_ep.handle()));
        u32 sub = 0;
        u32 rdy = 0;
        if (auto const st =
                broker.enter_ring(BENCH_SERVER_DOMAIN, fx.server_cap, 4, RingEnterOptions::None,
                                  &sub, &rdy, &fx.server_sandbox_tok);
            st != Status::Ok) {
            aspace.unmap_range(worker2_va, EVENT_RING_VMO_BYTES);
            return st;
        }

        for (usize i = 0; i < FAN_IN_CLIENTS; ++i) {
            auto const badge = static_cast<u64>(i + 1u);
            if (auto const st = endpoint.give(badge, &fx.client_send_caps[i]); st != Status::Ok) {
                aspace.unmap_range(worker2_va, EVENT_RING_VMO_BYTES);
                return st;
            }
        }

        auto worker2_host = ustl::Box<svc_coro::CoroServiceHost<32, 512>>::from_raw(
            new (mm::ALLOC_KERNEL) svc_coro::CoroServiceHost<32, 512>());
        if (!worker2_host) {
            aspace.unmap_range(worker2_va, EVENT_RING_VMO_BYTES);
            return Status::NoMemory;
        }

        auto &client_page = *reinterpret_cast<EventBroker::SharedPage *>(fx.client_ring_va);
        ::event_ring::MappedRingEndpoint client_ep{client_page, fx.client_cap};
        fx.transitions = 0;
        fx.heap_allocs = 0;

        auto const batches = INLINE_RPCS_PER_ROUND / BATCH_SIZE;
        u64 checksum = 0;
        u32 corr = 1;

        auto accum_handler = svc_coro::Overloaded{
            [&fx](svc_coro::MethodTag<BenchAccumulate>, svc_coro::HandlerContext & /*ctx*/,
                  u64 const badge, BenchReq const req) -> svc_coro::SlabTask<BenchResp> {
                auto const idx = static_cast<usize>(badge - 1u);
                fx.totals[idx] += req.value;
                co_return BenchResp{.result = fx.totals[idx], .echoed_badge = badge};
            },
            [](svc_coro::MethodTag<BenchBulkDigest>, svc_coro::HandlerContext &, u64,
               ::event_ring::FrameSliceDesc) -> svc_coro::SlabTask<BenchResp> {
                co_return BenchResp{};
            },
            [](svc_coro::MethodTag<BenchAsyncIo>, svc_coro::HandlerContext &, u64,
               BenchReq) -> svc_coro::SlabTask<BenchResp> { co_return BenchResp{}; },
        };

        auto const start = time::SteadyClock::now();
        for (usize b = 0; b < batches; ++b) {
            auto const base = b * BATCH_SIZE;
            for (usize j = 0; j < BATCH_SIZE; ++j) {
                auto const c_idx = static_cast<usize>(order[(base + j) & (ORDER_LENGTH - 1u)]);
                auto _ = client_ep.push_sq(::event_ring::SubmissionEntry::make_send(
                    fx.client_send_caps[c_idx], client_ep.handle(), BenchAccumulate::ORDINAL,
                    corr++, BenchReq{.value = static_cast<u64>((j & 7u) + 1u)}));
            }
            if (auto const st = fx.enter_client(static_cast<u32>(BATCH_SIZE)); st != Status::Ok) {
                aspace.unmap_range(worker2_va, EVENT_RING_VMO_BYTES);
                return st;
            }

            // Service worker 0 and worker 1 independent lock-free SPSC rings.
            if (w0_page.cq_ctrl.tail.load(std::memory_order_acquire) !=
                w0_page.cq_ctrl.head.load(std::memory_order_relaxed)) {
                fx.coro_host.pump_protocol<BenchProtocol>(w0_ep, accum_handler, [](u64) {});
                if (auto const st = fx.enter_server(static_cast<u32>(BATCH_SIZE));
                    st != Status::Ok) {
                    aspace.unmap_range(worker2_va, EVENT_RING_VMO_BYTES);
                    return st;
                }
            }
            if (w1_page.cq_ctrl.tail.load(std::memory_order_acquire) !=
                w1_page.cq_ctrl.head.load(std::memory_order_relaxed)) {
                worker2_host->pump_protocol<BenchProtocol>(w1_ep, accum_handler, [](u64) {});
                ++fx.transitions;
                if (auto const st = broker.enter_ring(
                        BENCH_SERVER_DOMAIN, worker2_cap, static_cast<u32>(BATCH_SIZE),
                        RingEnterOptions::None, &sub, &rdy, &fx.server_sandbox_tok);
                    st != Status::Ok) {
                    aspace.unmap_range(worker2_va, EVENT_RING_VMO_BYTES);
                    return st;
                }
            }

            auto _ = client_ep.drain_cq(BATCH_SIZE, [&](::event_ring::CompletionEntry const &cqe) {
                if (auto const resp = cqe.read_inline<BenchResp>(); resp.has_value()) {
                    checksum ^= (resp->result + resp->echoed_badge);
                }
            });
        }
        auto const elapsed_ns =
            static_cast<u64>(duration_cast<Nanoseconds>(time::SteadyClock::now() - start).count());
        aspace.unmap_range(worker2_va, EVENT_RING_VMO_BYTES);
        worker2_vmo.reset(ustl::Arc<VmoDispatcher>());
        fx.unmap_all(aspace);

        *out = SampleMetrics{
            .ns_x100 = (elapsed_ns * 100u) / INLINE_RPCS_PER_ROUND,
            .transitions_x1000 = (fx.transitions * 1000u) / INLINE_RPCS_PER_ROUND,
            .allocs_x1000 = 0,
            .kernel_bytes =
                KernelEventRingFixture::kernel_bytes(FAN_IN_CLIENTS) + EVENT_RING_VMO_BYTES + 96u,
            .checksum = checksum,
        };
        return Status::Ok;
    }

    // =========================================================================
    // Command runner (`ipc.bench [mode=both|baseline|event-ring] [suite=standard|extended] [csv]`)
    // =========================================================================

    enum class BenchMode : u8 {
        Both,
        Baseline,
        EventRing,
    };

    enum class ScenarioId : u8 {
        Inline1,
        Inline16,
        FanIn32,
        Bulk4K,
        IrqAsync,
        Lifecycle32,
        ChannelCall1,
        ChannelCall1BusyTable,
        Worker2Mpmc,
    };

    struct ScenarioDef {
        char const *name;
        ScenarioId id;
        usize check_clients;
        /// CPUs that have to be online; a machine with fewer skips the scenario.
        usize cpus = 1;
    };

    constexpr std::array<ScenarioDef, 6> STANDARD_SCENARIOS{{
        {"1-msg-rtt", ScenarioId::Inline1, 1},
        {"16-batch-rtt", ScenarioId::Inline16, 1},
        {"32-client-fan-in", ScenarioId::FanIn32, FAN_IN_CLIENTS},
        {"4k-payload-rpc", ScenarioId::Bulk4K, 1},
        {"irq-wakeup-ack-rpc", ScenarioId::IrqAsync, 1},
        {"32-session-lifecycle", ScenarioId::Lifecycle32, 1},
    }};

    constexpr std::array<ScenarioDef, 3> EXTENDED_SCENARIOS{{
        {"1-msg-channel-call", ScenarioId::ChannelCall1, 1},
        {"1-msg-call-busy-table", ScenarioId::ChannelCall1BusyTable, 1, /*cpus=*/2},
        {"2-worker-mpmc-fan-in", ScenarioId::Worker2Mpmc, FAN_IN_CLIENTS},
    }};

    auto emit_metrics(bool const csv, bool const measure_timing, char const *const prefix,
                      char const *const case_name, SampleMetrics const &m) -> void {
        if (!csv) {
            return;
        }
        if (prefix[0] == '\0') {
            if (measure_timing) {
                log::info("ipc.bench: csv: {},ns/op,ns,{}.{:02}", case_name, m.ns_x100 / 100u,
                          m.ns_x100 % 100u);
            }
            log::info("ipc.bench: csv: {},transitions/op,calls,{}.{:03}", case_name,
                      m.transitions_x1000 / 1000u, m.transitions_x1000 % 1000u);
            log::info("ipc.bench: csv: {},heap-allocs/op,allocs,{}.{:03}", case_name,
                      m.allocs_x1000 / 1000u, m.allocs_x1000 % 1000u);
            log::info("ipc.bench: csv: {},kernel-footprint,bytes,{}", case_name, m.kernel_bytes);
        } else {
            if (measure_timing) {
                log::info("ipc.bench: csv: {}-{},ns/op,ns,{}.{:02}", prefix, case_name,
                          m.ns_x100 / 100u, m.ns_x100 % 100u);
            }
            log::info("ipc.bench: csv: {}-{},transitions/op,calls,{}.{:03}", prefix, case_name,
                      m.transitions_x1000 / 1000u, m.transitions_x1000 % 1000u);
            log::info("ipc.bench: csv: {}-{},heap-allocs/op,allocs,{}.{:03}", prefix, case_name,
                      m.allocs_x1000 / 1000u, m.allocs_x1000 % 1000u);
            log::info("ipc.bench: csv: {}-{},kernel-footprint,bytes,{}", prefix, case_name,
                      m.kernel_bytes);
        }
    }

    auto dispatch_legacy(ScenarioId const id, KernelLegacyFixture &fx, ScopedBenchAspace &aspace,
                         std::array<u8, ORDER_LENGTH> const &order, SampleMetrics *const out)
        -> Status {
        switch (id) {
            case ScenarioId::Inline1:
                return run_legacy_inline(fx, aspace, 1, 1, order, out);
            case ScenarioId::Inline16:
                return run_legacy_inline(fx, aspace, BATCH_SIZE, 1, order, out);
            case ScenarioId::FanIn32:
                return run_legacy_inline(fx, aspace, BATCH_SIZE, FAN_IN_CLIENTS, order, out);
            case ScenarioId::Bulk4K:
                return run_legacy_4k(fx, aspace, out);
            case ScenarioId::IrqAsync:
                return run_legacy_irq(fx, aspace, out);
            case ScenarioId::Lifecycle32:
                return run_legacy_lifecycle(fx, out);
            case ScenarioId::ChannelCall1:
                return run_legacy_channel_call(fx, aspace, /*busy_table=*/false, out);
            case ScenarioId::ChannelCall1BusyTable:
                return run_legacy_channel_call(fx, aspace, /*busy_table=*/true, out);
            case ScenarioId::Worker2Mpmc:
                return run_legacy_2worker_mpmc(fx, aspace, order, out);
        }
        return Status::InvArgs;
    }

    auto dispatch_ring(ScenarioId const id, KernelEventRingFixture &fx, ScopedBenchAspace &aspace,
                       std::array<u8, ORDER_LENGTH> const &order, SampleMetrics *const out)
        -> Status {
        switch (id) {
            case ScenarioId::Inline1:
                return run_ring_inline(fx, aspace, 1, 1, order, out);
            case ScenarioId::Inline16:
                return run_ring_inline(fx, aspace, BATCH_SIZE, 1, order, out);
            case ScenarioId::FanIn32:
                return run_ring_inline(fx, aspace, BATCH_SIZE, FAN_IN_CLIENTS, order, out);
            case ScenarioId::Bulk4K:
                return run_ring_4k(fx, aspace, out);
            case ScenarioId::IrqAsync:
                return run_ring_irq(fx, aspace, out);
            case ScenarioId::Lifecycle32:
                return run_ring_lifecycle(fx, aspace, out);
            case ScenarioId::ChannelCall1:
                return run_ring_endpoint_call(fx, aspace, /*busy_table=*/false, out);
            case ScenarioId::ChannelCall1BusyTable:
                return run_ring_endpoint_call(fx, aspace, /*busy_table=*/true, out);
            case ScenarioId::Worker2Mpmc:
                return run_ring_2worker_mpmc(fx, aspace, order, out);
        }
        return Status::InvArgs;
    }

    auto ipc_bench_command(gktl::Invocation const &invocation) -> int {
        auto options = gktl::Options{"ipc.bench"};
        options.add<bool>("all").help("run timing metrics on an emulator too (e.g. -icount)");
        options.add<bool>("csv").help("emit raw CSV samples for ./ours perf stats");
        options.add<u64>("samples")
            .defaults_to(u64{DEFAULT_SAMPLES})
            .help("number of measured rounds");
        options.add<std::string_view>("mode")
            .defaults_to(std::string_view{"both"})
            .help("stack to measure: both | baseline | event-ring");
        options.add<std::string_view>("suite")
            .defaults_to(std::string_view{"standard"})
            .help("scenario suite: standard | extended");

        auto const parsed = options.parse(invocation);
        if (parsed.is_err()) {
            gktl::reject(options, parsed.unwrap_err());
            return 1;
        }
        auto const &args = parsed.unwrap();
        auto const csv = args.get<bool>("csv");
        auto const samples = static_cast<usize>(args.get<u64>("samples"));
        auto const mode_str = args.get<std::string_view>("mode");
        auto const suite_str = args.get<std::string_view>("suite");

        BenchMode mode = BenchMode::Both;
        if (mode_str == "baseline") {
            mode = BenchMode::Baseline;
        } else if (mode_str == "event-ring") {
            mode = BenchMode::EventRing;
        } else if (mode_str != "both") {
            log::error("ipc.bench: unknown mode '{}' (expected both|baseline|event-ring)",
                       mode_str);
            return 1;
        }
        std::span<ScenarioDef const> scenarios{STANDARD_SCENARIOS};
        if (suite_str == "extended") {
            scenarios = std::span<ScenarioDef const>{EXTENDED_SCENARIOS};
        } else if (suite_str != "standard") {
            log::error("ipc.bench: unknown suite '{}' (expected standard|extended)", suite_str);
            return 1;
        }
        if (samples == 0) {
            log::error("ipc.bench: samples must be > 0");
            return 1;
        }

        // A thread pinned to a CPU that is not there cannot be started, so such a scenario is
        // dropped before anything runs.
        std::array<ScenarioDef, STANDARD_SCENARIOS.size()> runnable{};
        usize num_runnable = 0;
        for (auto const &sc: scenarios) {
            if (Cpu::num_online_cpus() < sc.cpus) {
                log::info("ipc.bench: skip  {}: needs >= {} online CPUs", sc.name, sc.cpus);
                continue;
            }
            runnable[num_runnable++] = sc;
        }
        scenarios = std::span<ScenarioDef const>{runnable.data(), num_runnable};

        auto legacy_box =
            ustl::Box<KernelLegacyFixture>::from_raw(new (mm::ALLOC_KERNEL) KernelLegacyFixture());
        auto ring_box = ustl::Box<KernelEventRingFixture>::from_raw(new (mm::ALLOC_KERNEL)
                                                                        KernelEventRingFixture());
        auto order_box = ustl::Box<std::array<u8, ORDER_LENGTH>>::from_raw(
            new (mm::ALLOC_KERNEL) std::array<u8, ORDER_LENGTH>{});
        if (!legacy_box || !ring_box || !order_box) {
            log::error("ipc.bench: failed to allocate benchmark fixtures");
            return 1;
        }
        build_order(*order_box);

        ScopedBenchAspace aspace;
        if (auto const st = aspace.init(); st != Status::Ok) {
            log::error("ipc.bench: failed to initialize user VmAspace: {}", to_string(st));
            return 1;
        }

        bench::Run const run("ipc.bench", args.get<bool>("all"));
        auto const measure_timing = run.measures("ns/op", bench::Needs::Hardware);
        auto const _ = run.measures("structural-counts", bench::Needs::AnyMachine);

        std::array<u64, 8> leg_ns_sum{};
        std::array<u64, 8> er_ns_sum{};
        std::array<SampleMetrics, 8> last_leg{};
        std::array<SampleMetrics, 8> last_er{};

        for (usize round = 0; round < WARMUP_ROUNDS + samples; ++round) {
            for (usize s = 0; s < scenarios.size(); ++s) {
                auto const &sc = scenarios[s];
                SampleMetrics leg_m{};
                SampleMetrics er_m{};

                bool const er_first = ((round & 1u) != 0u);
                if (mode == BenchMode::Baseline) {
                    if (auto const st =
                            dispatch_legacy(sc.id, *legacy_box, aspace, *order_box, &leg_m);
                        st != Status::Ok) {
                        log::error("ipc.bench: baseline {} failed: {}", sc.name, to_string(st));
                        return 1;
                    }
                } else if (mode == BenchMode::EventRing) {
                    if (auto const st = dispatch_ring(sc.id, *ring_box, aspace, *order_box, &er_m);
                        st != Status::Ok) {
                        log::error("ipc.bench: event-ring {} failed: {}", sc.name, to_string(st));
                        return 1;
                    }
                } else {
                    if (er_first) {
                        if (auto const st =
                                dispatch_ring(sc.id, *ring_box, aspace, *order_box, &er_m);
                            st != Status::Ok) {
                            log::error("ipc.bench: event-ring {} failed: {}", sc.name,
                                       to_string(st));
                            return 1;
                        }
                        if (auto const st =
                                dispatch_legacy(sc.id, *legacy_box, aspace, *order_box, &leg_m);
                            st != Status::Ok) {
                            log::error("ipc.bench: baseline {} failed: {}", sc.name, to_string(st));
                            return 1;
                        }
                    } else {
                        if (auto const st =
                                dispatch_legacy(sc.id, *legacy_box, aspace, *order_box, &leg_m);
                            st != Status::Ok) {
                            log::error("ipc.bench: baseline {} failed: {}", sc.name, to_string(st));
                            return 1;
                        }
                        if (auto const st =
                                dispatch_ring(sc.id, *ring_box, aspace, *order_box, &er_m);
                            st != Status::Ok) {
                            log::error("ipc.bench: event-ring {} failed: {}", sc.name,
                                       to_string(st));
                            return 1;
                        }
                    }
                    if (leg_m.checksum != er_m.checksum) {
                        log::error("ipc.bench: checksum mismatch on {}: {:#x} vs {:#x}", sc.name,
                                   leg_m.checksum, er_m.checksum);
                        return 1;
                    }
                    for (usize c = 0; c < sc.check_clients; ++c) {
                        if (legacy_box->totals[c] != ring_box->totals[c]) {
                            log::error("ipc.bench: session {} state mismatch on {}", c, sc.name);
                            return 1;
                        }
                    }
                }

                if (round >= WARMUP_ROUNDS) {
                    if (mode == BenchMode::Baseline) {
                        leg_ns_sum[s] += leg_m.ns_x100;
                        last_leg[s] = leg_m;
                        emit_metrics(csv, measure_timing, "", sc.name, leg_m);
                    } else if (mode == BenchMode::EventRing) {
                        er_ns_sum[s] += er_m.ns_x100;
                        last_er[s] = er_m;
                        emit_metrics(csv, measure_timing, "", sc.name, er_m);
                    } else {
                        leg_ns_sum[s] += leg_m.ns_x100;
                        er_ns_sum[s] += er_m.ns_x100;
                        last_leg[s] = leg_m;
                        last_er[s] = er_m;
                        emit_metrics(csv, measure_timing, "legacy", sc.name, leg_m);
                        emit_metrics(csv, measure_timing, "ring", sc.name, er_m);
                    }
                }
            }
        }

        if (!csv) {
            for (usize s = 0; s < scenarios.size(); ++s) {
                auto const &sc = scenarios[s];
                if (mode == BenchMode::Both) {
                    auto const leg_avg = (leg_ns_sum[s] / samples) / 100u;
                    auto const er_avg = (er_ns_sum[s] / samples) / 100u;
                    log::info(
                        "ipc.bench: {:20} | legacy {} ns ({}.{:02} calls, {}.{:02} allocs, {} B) "
                        "vs ring {} ns ({}.{:02} calls, {}.{:02} allocs, {} B)",
                        sc.name, leg_avg, last_leg[s].transitions_x1000 / 1000u,
                        (last_leg[s].transitions_x1000 % 1000u) / 10u,
                        last_leg[s].allocs_x1000 / 1000u, (last_leg[s].allocs_x1000 % 1000u) / 10u,
                        last_leg[s].kernel_bytes, er_avg, last_er[s].transitions_x1000 / 1000u,
                        (last_er[s].transitions_x1000 % 1000u) / 10u,
                        last_er[s].allocs_x1000 / 1000u, (last_er[s].allocs_x1000 % 1000u) / 10u,
                        last_er[s].kernel_bytes);
                }
            }
        }

        (void)legacy_box->reset_tables();
        ring_box->unmap_all(aspace);
        aspace.teardown();
        return run.finish();
    }
} // namespace
} // namespace ours

GKTL_COMMAND(IpcBench, "ipc.bench", ours::ipc_bench_command,
             "ipc.bench [mode=both|baseline|event-ring] [suite=standard|extended] [csv] [samples=N]"
             " [all]: Channel+Port+Interrupt vs EventRing+Endpoint+CoroServiceHost benchmark");
