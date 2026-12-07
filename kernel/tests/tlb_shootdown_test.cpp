/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
//
// SMP correctness tests for user-aspace TLB shootdown ceilings and in-place
// single-page PTE remap (same-frame permission widening vs new-frame COW).
#include <ours/arch/aspace_layout.hpp>
#include <ours/cpu.hpp>
#include <ours/mm/alloc_flags.hpp>
#include <ours/mm/vm_area.hpp>
#include <ours/mm/vm_aspace.hpp>
#include <ours/mm/vm_mapping.hpp>
#include <ours/mm/vm_object_paged.hpp>
#include <ours/task/auto_preempt_disabler.hpp>
#include <ours/task/thread.hpp>
#include <ours/time/clock.hpp>

#include <array>
#include <atomic>

#include <arch/spin_hint.hpp>
#include <ktest/ktest.hpp>
#include <user_copy/user_copy.hpp>
#include <ustl/rc.hpp>
#include <ustl/util/enum_bits.hpp>

namespace {
constexpr usize MAX_PEERS = 15;

auto attach_aspace(ours::mm::VmAspace *const next) -> ours::mm::VmAspace * {
    ours::task::AutoPreemptDisabler no_preemption;
    auto *const thread = ours::task::Thread::Current::get();
    auto *const previous = thread->aspace();
    thread->set_aspace(next);
    ours::mm::VmAspace::switch_aspace(previous, next);
    return previous;
}

[[nodiscard]]
auto user_read_u32(ours::VirtAddr const va, u32 *const out) -> ours::Status {
    while (true) {
        auto const copied = user_copy::copy_from_user_capture_faults(out, va, sizeof(u32));
        if (copied.fault.is_none()) {
            return copied.status;
        }
        auto const status =
            ours::task::Thread::Current::soft_fault(copied.fault->va, copied.fault->cause);
        if (status != ours::Status::Ok) {
            return status;
        }
    }
}

[[nodiscard]]
auto user_write_u32(ours::VirtAddr const va, u32 const value) -> ours::Status {
    while (true) {
        auto const copied = user_copy::copy_to_user_capture_faults(va, &value, sizeof(u32));
        if (copied.fault.is_none()) {
            return copied.status;
        }
        auto const status =
            ours::task::Thread::Current::soft_fault(copied.fault->va, copied.fault->cause);
        if (status != ours::Status::Ok) {
            return status;
        }
    }
}

enum class PeerCommand : u8 {
    /// Spin waiting for the next phase.
    Idle = 0,

    /// Read u32 at every page in [base, base + pages) with fault resolution.
    PopulateRead,

    /// Read u32 at every page without resolving faults; require every page to fault.
    ExpectUnmapped,

    /// Read u32 at every page and verify it equals expected_base + page_index.
    VerifyValues,

    /// Write expected_base + page_index to every page with fault resolution.
    WriteValues,

    /// Exit the peer worker loop.
    Stop,
};

enum class HarnessState : u8 {
    /// Default state before leader setup.
    None = 0,

    /// Leader thread hard affinity was narrowed to CPU 0 of the online set.
    LeaderPinned = 0_bit,

    /// Leader thread switched into the test address space.
    LeaderAttached = 1_bit,
};
USTL_ENABLE_ENUM_BITMASK(HarnessState);

class SmpAspacePeers final {
  public:
    SmpAspacePeers() = default;
    ~SmpAspacePeers() {
        stop();
    }
    SmpAspacePeers(SmpAspacePeers const &) = delete;
    auto operator=(SmpAspacePeers const &) -> SmpAspacePeers & = delete;

    [[nodiscard]]
    auto start(ours::mm::VmAspace *const aspace) -> ours::Status {
        auto const online = ours::Cpu::online_mask();
        usize count = 0;
        std::array<ours::CpuNum, MAX_PEERS + 1> cpus{};
        online.for_each([&](ours::CpuNum const cpu) -> void {
            if (count < cpus.size()) {
                cpus[count] = cpu;
                ++count;
            }
        });
        if (count < 2) {
            return ours::Status::NotSupported;
        }

        m_aspace = aspace;
        m_state |= HarnessState::LeaderPinned;
        ours::task::Thread::Current::get()->set_cpu_affinity_hard(ours::CpuMask::of(cpus[0]));
        m_prev_aspace = attach_aspace(aspace);
        m_state |= HarnessState::LeaderAttached;

        m_epoch.store(0, std::memory_order_relaxed);
        m_done.store(0, std::memory_order_relaxed);
        m_ready.store(0, std::memory_order_relaxed);
        m_failures.store(0, std::memory_order_relaxed);
        m_cmd.store(PeerCommand::Idle, std::memory_order_relaxed);
        m_peer_count = 0;

        for (usize i = 1; i < count; ++i) {
            auto *const thread = ours::task::Thread::spawn(
                "tlb-test-peer",
                [](void *const arg) -> i32 {
                    return static_cast<SmpAspacePeers *>(arg)->peer_main();
                },
                this, ours::task::DEFAULT_PRIORITY);
            if (thread == nullptr) {
                stop();
                return ours::Status::OutOfMem;
            }
            thread->set_cpu_affinity_hard(ours::CpuMask::of(cpus[i]));
            m_peers[m_peer_count] = thread;
            ++m_peer_count;
            // Freshly spawned thread transitions to runnable cleanly.
            auto _ = thread->resume();
        }

        while (m_ready.load(std::memory_order_acquire) < m_peer_count) {
            arch::spin_hint();
        }
        return ours::Status::Ok;
    }

    auto run_phase(PeerCommand const cmd, ours::VirtAddr const base, usize const pages,
                   u32 const expected_base) -> usize {
        m_base = base;
        m_pages = pages;
        m_expected_base = expected_base;
        m_failures.store(0, std::memory_order_relaxed);
        m_done.store(0, std::memory_order_relaxed);
        m_cmd.store(cmd, std::memory_order_relaxed);
        m_epoch.fetch_add(1, std::memory_order_release);

        while (m_done.load(std::memory_order_acquire) < m_peer_count) {
            arch::spin_hint();
        }
        return m_failures.load(std::memory_order_acquire);
    }

    auto stop() -> void {
        if (m_peer_count > 0) {
            m_done.store(0, std::memory_order_relaxed);
            m_cmd.store(PeerCommand::Stop, std::memory_order_relaxed);
            m_epoch.fetch_add(1, std::memory_order_release);
            for (usize i = 0; i < m_peer_count; ++i) {
                i32 rc = 0;
                // Reaping helper thread with infinite deadline cannot time out.
                auto _ = m_peers[i]->join(&rc, ours::time::Deadline::infinite());
                m_peers[i] = nullptr;
            }
            m_peer_count = 0;
        }
        if (!!(m_state & HarnessState::LeaderAttached)) {
            attach_aspace(m_prev_aspace);
            m_prev_aspace = nullptr;
            m_state &= ~HarnessState::LeaderAttached;
        }
        if (!!(m_state & HarnessState::LeaderPinned)) {
            ours::task::Thread::Current::get()->set_cpu_affinity_hard(ours::cpu_possible_mask());
            m_state &= ~HarnessState::LeaderPinned;
        }
    }

  private:
    auto peer_main() -> i32 {
        auto *const previous = attach_aspace(m_aspace);
        u32 seen_epoch = 0;
        m_ready.fetch_add(1, std::memory_order_release);

        while (true) {
            u32 cur = m_epoch.load(std::memory_order_acquire);
            while (cur == seen_epoch) {
                arch::spin_hint();
                cur = m_epoch.load(std::memory_order_acquire);
            }
            seen_epoch = cur;

            auto const cmd = m_cmd.load(std::memory_order_relaxed);
            if (cmd == PeerCommand::Stop) {
                break;
            }
            execute_command(cmd);
            m_done.fetch_add(1, std::memory_order_release);
        }

        attach_aspace(previous);
        return 0;
    }

    auto execute_command(PeerCommand const cmd) -> void {
        for (usize i = 0; i < m_pages; ++i) {
            auto const va = m_base + i * PAGE_SIZE;
            if (cmd == PeerCommand::PopulateRead) {
                u32 val = 0;
                if (user_read_u32(va, &val) != ours::Status::Ok) {
                    m_failures.fetch_add(1, std::memory_order_relaxed);
                }
            } else if (cmd == PeerCommand::ExpectUnmapped) {
                u32 val = 0;
                auto const copied = user_copy::copy_from_user_capture_faults(&val, va, sizeof(u32));
                if (copied.fault.is_none()) {
                    m_failures.fetch_add(1, std::memory_order_relaxed);
                }
            } else if (cmd == PeerCommand::VerifyValues) {
                u32 val = 0;
                if (user_read_u32(va, &val) != ours::Status::Ok ||
                    val != m_expected_base + static_cast<u32>(i)) {
                    m_failures.fetch_add(1, std::memory_order_relaxed);
                }
            } else if (cmd == PeerCommand::WriteValues) {
                if (user_write_u32(va, m_expected_base + static_cast<u32>(i)) != ours::Status::Ok) {
                    m_failures.fetch_add(1, std::memory_order_relaxed);
                }
            }
        }
    }

    ours::mm::VmAspace *m_aspace = nullptr;
    ours::mm::VmAspace *m_prev_aspace = nullptr;
    std::array<ours::task::Thread *, MAX_PEERS> m_peers{};
    usize m_peer_count = 0;
    ours::VirtAddr m_base{};
    usize m_pages = 0;
    u32 m_expected_base = 0;
    std::atomic<u32> m_epoch{0};
    std::atomic<usize> m_ready{0};
    std::atomic<usize> m_done{0};
    std::atomic<usize> m_failures{0};
    std::atomic<PeerCommand> m_cmd{PeerCommand::Idle};
    HarnessState m_state = HarnessState::None;
};

KTEST(TlbShootdown, LargeUnmapAboveCeilingFlushesRemoteTlbs) {
    if (ours::Cpu::num_online_cpus() < 2) {
        KTEST_SKIP("needs >= 2 online CPUs");
    }

    constexpr usize TEST_PAGES = 64;
    constexpr usize TEST_BYTES = TEST_PAGES * PAGE_SIZE;

    ustl::Arc<ours::mm::VmAspace> aspace;
    ASSERT_EQ(ours::mm::VmAspace::create(ours::USER_ASPACE_BASE, ours::USER_ASPACE_RESTRICTED_SIZE,
                                         ours::mm::VmasKind::User, ours::mm::VmasFlags::None,
                                         "tlb.ceil", &aspace),
              ours::Status::Ok);

    ustl::Arc<ours::mm::VmObjectPaged> vmo;
    ASSERT_EQ(ours::mm::VmObjectPaged::create(ours::mm::ALLOC_USER, TEST_BYTES,
                                              ours::mm::VmoFlags::Lazy, &vmo),
              ours::Status::Ok);
    ASSERT_EQ(vmo->commit_range(0, TEST_BYTES), ours::Status::Ok);

    SmpAspacePeers peers;
    ASSERT_EQ(peers.start(aspace.as_ptr_mut()), ours::Status::Ok);

    auto const rw =
        ours::mm::MmuFlags::Readable | ours::mm::MmuFlags::Writable | ours::mm::MmuFlags::User;
    auto mapped = aspace->root_vma()->map_vmo(ours::VirtAddr::Anywhere, TEST_BYTES, 0, rw,
                                              ours::mm::VmaFlags::PermMask, vmo,
                                              ours::mm::MapOptions::Commit, "ceil-map");
    ASSERT_TRUE(mapped.is_ok());
    auto const base = mapped.unwrap()->base();
    mapped = ustl::err(ours::Status::Ok);

    // Warm every peer CPU's TLB over all 64 pages, then unmap across the 32-page
    // whole-aspace CR3-reload ceiling and confirm no peer retains a translation.
    EXPECT_EQ(peers.run_phase(PeerCommand::PopulateRead, base, TEST_PAGES, 0), 0U);
    ASSERT_EQ(aspace->root_vma()->unmap(base, TEST_BYTES), ours::Status::Ok);
    EXPECT_EQ(peers.run_phase(PeerCommand::ExpectUnmapped, base, TEST_PAGES, 0), 0U);

    peers.stop();
    vmo = {};
    ASSERT_EQ(aspace->destroy(), ours::Status::Ok);
}

KTEST(TlbShootdown, SameFrameWideningAndCowReplacementStayCoherentOnSmp) {
    if (ours::Cpu::num_online_cpus() < 2) {
        KTEST_SKIP("needs >= 2 online CPUs");
    }

    constexpr usize TEST_PAGES = 16;
    constexpr usize TEST_BYTES = TEST_PAGES * PAGE_SIZE;

    ustl::Arc<ours::mm::VmAspace> aspace;
    ASSERT_EQ(ours::mm::VmAspace::create(ours::USER_ASPACE_BASE, ours::USER_ASPACE_RESTRICTED_SIZE,
                                         ours::mm::VmasKind::User, ours::mm::VmasFlags::None,
                                         "tlb.remap", &aspace),
              ours::Status::Ok);

    ustl::Arc<ours::mm::VmObjectPaged> origin;
    ASSERT_EQ(ours::mm::VmObjectPaged::create(ours::mm::ALLOC_USER, TEST_BYTES,
                                              ours::mm::VmoFlags::Lazy, &origin),
              ours::Status::Ok);
    for (usize i = 0; i < TEST_PAGES; ++i) {
        u32 const seed = 0x1000'0000U + static_cast<u32>(i);
        ASSERT_EQ(origin->write(&seed, i * PAGE_SIZE, sizeof(seed)), ours::Status::Ok);
    }

    SmpAspacePeers peers;
    ASSERT_EQ(peers.start(aspace.as_ptr_mut()), ours::Status::Ok);

    auto const rw =
        ours::mm::MmuFlags::Readable | ours::mm::MmuFlags::Writable | ours::mm::MmuFlags::User;
    auto origin_map = aspace->root_vma()->map_vmo(ours::VirtAddr::Anywhere, TEST_BYTES, 0, rw,
                                                  ours::mm::VmaFlags::PermMask, origin,
                                                  ours::mm::MapOptions::Commit, "origin-map");
    ASSERT_TRUE(origin_map.is_ok());
    auto const origin_base = origin_map.unwrap()->base();
    origin_map = ustl::err(ours::Status::Ok);

    // 1. Create a clone so origin's PTEs lose Write, let every peer cache the
    //    read-only entries, then drop the clone so origin becomes sole owner
    //    again. Writing on the leader hits the same-frame LocalOnly widening
    //    path; peers must observe the new values and succeed when writing
    //    through their previously read-only TLB entries.
    ustl::Arc<ours::mm::VmObjectPaged> transient_clone;
    ASSERT_EQ(origin->create_clone(0, TEST_BYTES, &transient_clone), ours::Status::Ok);
    EXPECT_EQ(peers.run_phase(PeerCommand::VerifyValues, origin_base, TEST_PAGES, 0x1000'0000U),
              0U);
    transient_clone = {};

    for (usize i = 0; i < TEST_PAGES; ++i) {
        ASSERT_EQ(user_write_u32(origin_base + i * PAGE_SIZE, 0x2000'0000U + static_cast<u32>(i)),
                  ours::Status::Ok);
    }
    EXPECT_EQ(peers.run_phase(PeerCommand::VerifyValues, origin_base, TEST_PAGES, 0x2000'0000U),
              0U);
    EXPECT_EQ(peers.run_phase(PeerCommand::WriteValues, origin_base, TEST_PAGES, 0x3000'0000U), 0U);
    EXPECT_EQ(peers.run_phase(PeerCommand::VerifyValues, origin_base, TEST_PAGES, 0x3000'0000U),
              0U);

    // 2. Keep a live clone mapped RW, let every peer cache read-only entries to
    //    origin's frames, then write on the leader (allocating new COW frames,
    //    RemapFlush::Shootdown). Peers must read the new frames, never stale
    //    origin frames.
    ustl::Arc<ours::mm::VmObjectPaged> live_clone;
    ASSERT_EQ(origin->create_clone(0, TEST_BYTES, &live_clone), ours::Status::Ok);
    auto clone_map = aspace->root_vma()->map_vmo(ours::VirtAddr::Anywhere, TEST_BYTES, 0, rw,
                                                 ours::mm::VmaFlags::PermMask, live_clone,
                                                 ours::mm::MapOptions::Lazy, "clone-map");
    ASSERT_TRUE(clone_map.is_ok());
    auto const clone_base = clone_map.unwrap()->base();
    clone_map = ustl::err(ours::Status::Ok);

    EXPECT_EQ(peers.run_phase(PeerCommand::VerifyValues, clone_base, TEST_PAGES, 0x3000'0000U), 0U);
    for (usize i = 0; i < TEST_PAGES; ++i) {
        ASSERT_EQ(user_write_u32(clone_base + i * PAGE_SIZE, 0x4000'0000U + static_cast<u32>(i)),
                  ours::Status::Ok);
    }
    EXPECT_EQ(peers.run_phase(PeerCommand::VerifyValues, clone_base, TEST_PAGES, 0x4000'0000U), 0U);
    EXPECT_EQ(peers.run_phase(PeerCommand::VerifyValues, origin_base, TEST_PAGES, 0x3000'0000U),
              0U);

    ASSERT_EQ(aspace->root_vma()->unmap(clone_base, TEST_BYTES), ours::Status::Ok);
    ASSERT_EQ(aspace->root_vma()->unmap(origin_base, TEST_BYTES), ours::Status::Ok);
    live_clone = {};
    peers.stop();
    origin = {};
    ASSERT_EQ(aspace->destroy(), ours::Status::Ok);
}

KTEST(TlbShootdown, MultiMappingAndSliceCloneBatchesWriteStrippingOnSmp) {
    if (ours::Cpu::num_online_cpus() < 2) {
        KTEST_SKIP("needs >= 2 online CPUs");
    }

    // Exercise both a sub-ceiling batch (2 mappings x 4 pages = 8 pages <= 32)
    // and an overflow/ceiling batch (6 origin mappings + 2 slice mappings = 8
    // mappings x 8 pages = 64 pages > 32).
    for (usize const map_count: {usize{2}, usize{8}}) {
        usize pages = 4;
        if (map_count > 2) {
            pages = 8;
        }
        usize const bytes = pages * PAGE_SIZE;

        ustl::Arc<ours::mm::VmAspace> aspace;
        ASSERT_EQ(ours::mm::VmAspace::create(
                      ours::USER_ASPACE_BASE, ours::USER_ASPACE_RESTRICTED_SIZE,
                      ours::mm::VmasKind::User, ours::mm::VmasFlags::None, "tlb.batch", &aspace),
                  ours::Status::Ok);

        ustl::Arc<ours::mm::VmObjectPaged> origin;
        ASSERT_EQ(ours::mm::VmObjectPaged::create(ours::mm::ALLOC_USER, bytes,
                                                  ours::mm::VmoFlags::Lazy, &origin),
                  ours::Status::Ok);
        ASSERT_EQ(origin->commit_range(0, bytes), ours::Status::Ok);

        ustl::Arc<ours::mm::VmObjectPaged> slice;
        ASSERT_EQ(origin->create_slice(0, bytes, &slice), ours::Status::Ok);

        SmpAspacePeers peers;
        ASSERT_EQ(peers.start(aspace.as_ptr_mut()), ours::Status::Ok);

        auto const rw =
            ours::mm::MmuFlags::Readable | ours::mm::MmuFlags::Writable | ours::mm::MmuFlags::User;
        std::array<ours::VirtAddr, 8> bases{};
        for (usize m = 0; m < map_count; ++m) {
            auto target_vmo = origin;
            if (m + 2 >= map_count && map_count > 2) {
                target_vmo = slice;
            }
            auto mapped = aspace->root_vma()->map_vmo(ours::VirtAddr::Anywhere, bytes, 0, rw,
                                                      ours::mm::VmaFlags::PermMask, target_vmo,
                                                      ours::mm::MapOptions::Commit, "batch-map");
            ASSERT_TRUE(mapped.is_ok());
            bases[m] = mapped.unwrap()->base();
            // Warm Writable TLB entries on every peer CPU for every mapping.
            EXPECT_EQ(peers.run_phase(PeerCommand::WriteValues, bases[m], pages, 0x5500'0000U), 0U);
        }

        // One batched range_change_locked() strips Write across all origin and
        // slice mappings before publishing |clone|.
        ustl::Arc<ours::mm::VmObjectPaged> clone;
        ASSERT_EQ(origin->create_clone(0, bytes, &clone), ours::Status::Ok);

        // If any peer CPU retained a stale Writable TLB entry for any of the
        // mappings, writing through it would bypass COW and overwrite |clone|.
        for (usize m = 0; m < map_count; ++m) {
            EXPECT_EQ(peers.run_phase(PeerCommand::WriteValues, bases[m], pages,
                                      0x6600'0000U + static_cast<u32>(m * 0x100U)),
                      0U);
        }

        for (usize p = 0; p < pages; ++p) {
            u32 snap = 0;
            ASSERT_EQ(clone->read(&snap, p * PAGE_SIZE, sizeof(snap)), ours::Status::Ok);
            EXPECT_EQ(snap, 0x5500'0000U + static_cast<u32>(p));
        }

        for (usize m = 0; m < map_count; ++m) {
            ASSERT_EQ(aspace->root_vma()->unmap(bases[m], bytes), ours::Status::Ok);
        }
        clone = {};
        slice = {};
        peers.stop();
        origin = {};
        ASSERT_EQ(aspace->destroy(), ours::Status::Ok);
    }
}
} // namespace
