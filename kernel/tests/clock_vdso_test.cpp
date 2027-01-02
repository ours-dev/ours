/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
//
// Tests the hardware-agnostic VdsoTimePage seam, single SteadyClock/SystemClock hardware anchor,
// synchronized ClockSource enrollment & vtable validation, and InvariantTsc CPUID detection.
#include <ours/lockdep.hpp>
#include <ours/object/clock.hpp>
#include <ours/time/clock.hpp>
#include <ours/time/clock_source.hpp>
#include <ours/time/vdso_time.hpp>
#include <ours/vdso_time_page.hpp>

#include <atomic>

#include <arch/x86/processor/feature.hpp>
#include <ktest/ktest.hpp>

namespace ours::time {
/// Narrow test-only access to unenroll synthetic ClockSources after a test completes so the real
/// platform clock source is always restored.
struct ClockSourceTestAccess {
    static auto unenroll(ClockSource &source) -> void {
        Guard guard{ClockSource::REGISTERED_SOURCES_MUTEX};
        if (source.m_managed_hook.is_linked()) {
            auto _ = ClockSource::REGISTERED_SOURCES.erase(
                ClockSource::REGISTERED_SOURCES.iterator_to(source));
        }
        source.m_flags &= ~ClockSource::Flags::Enrolled;

        auto *const best = ClockSource::select_best_source(ClockSource::SelectPolicy::Any);
        if (best != nullptr &&
            best != ClockSource::CURRENT_CLKSRC.load(std::memory_order_relaxed)) {
            auto const status = SteadyClock::notify(best);
            DEBUG_ASSERT(status == Status::Ok);
            ClockSource::CURRENT_CLKSRC.store(best, std::memory_order_release);
        }
    }
};
} // namespace ours::time

namespace ours {
namespace {
    using time::ClockSource;
    using time::ClockSourceTestAccess;
    using time::SteadyClock;
    using time::SystemClock;
    using time::VdsoTime;

    /// Deterministic synthetic clock source whose counter is stepped explicitly by the test so
    /// SteadyClock vs SystemClock skew and VdsoTimePage scaling can be checked to the exact ns.
    class FakeClockSource {
        using Self = FakeClockSource;

      public:
        FakeClockSource(char const *name, ClockSource::UserCounter user_counter)
            : m_counter(1000), m_clksrc(name, &VTABLE, ClockSource::Flags::HpClock, user_counter) {}

        auto read() -> Ticks {
            return m_counter.load(std::memory_order_acquire);
        }

        auto set_counter(Ticks value) -> void {
            m_counter.store(value, std::memory_order_release);
        }

        auto source() -> ClockSource & {
            return m_clksrc;
        }

      private:
        std::atomic<Ticks> m_counter;
        ClockSource m_clksrc;

        using Packer = ClockSource::Vtable::Packer<&Self::m_clksrc>;
        constexpr static ClockSource::Vtable VTABLE{
            .read = Packer::pack<&Self::read>(),
            .enable = nullptr,
            .disable = nullptr,
            .suspend = nullptr,
            .resume = nullptr,
        };
    };

    KTEST(ClockVdso, EnrollRejectsInvalidVtable) {
        ClockSource null_vtable("null-vtable", nullptr, ClockSource::Flags::HpClock);
        EXPECT_EQ(ClockSource::enroll(&null_vtable, 1'000'000, 10), Status::InvArgs,
                  "enroll() rejects a null vtable pointer");

        constexpr ClockSource::Vtable EMPTY_VTABLE{};
        ClockSource null_read("null-read", &EMPTY_VTABLE, ClockSource::Flags::HpClock);
        EXPECT_EQ(ClockSource::enroll(&null_read, 1'000'000, 10), Status::InvArgs,
                  "enroll() rejects a vtable with a null read function");
    }

    KTEST(ClockVdso, SourceSwitchModeTransitionsAndZeroSkew) {
        auto *const original_source = ClockSource::current();
        ASSERT_NONNULL(original_source, "a real platform ClockSource is active");

        auto const initial_page = VdsoTime::read_page_snapshot();
        EXPECT_EQ(initial_page.magic, VDSO_TIME_PAGE_MAGIC, "VdsoTimePage magic matches");
        EXPECT_EQ(initial_page.version, VDSO_TIME_PAGE_VERSION, "VdsoTimePage version matches");
        EXPECT_EQ(initial_page.seq & 1U, u64{0}, "VdsoTimePage sequence is even");

        // Ensure object layer exports the VdsoTimePage VMO cleanly.
        auto exported = object::create_vdso_time_vmos();
        ASSERT_TRUE(exported.is_ok(), "object::create_vdso_time_vmos() succeeds");
        EXPECT_TRUE(static_cast<bool>(exported.unwrap().time_page.dispatcher()),
                    "VdsoTimePage VMO dispatcher is always present");

        auto const initial_offset = SystemClock::boot_offset();
        constexpr auto TEST_OFFSET = Duration(Nanoseconds(123'456'789));
        SystemClock::set_realtime_offset(TEST_OFFSET);

        auto const page_after_offset = VdsoTime::read_page_snapshot();
        EXPECT_EQ(page_after_offset.mono_to_utc_offset_ns, TEST_OFFSET.count(),
                  "realtime offset update is published into VdsoTimePage");
        EXPECT_GT(page_after_offset.seq, initial_page.seq, "SeqLock advanced on offset update");

        // 1. Switch to a synthetic X86Tsc-mode source (higher rating than HPET/TSC).
        FakeClockSource fake_tsc("FAKE-TSC", {.mode = ClockReadMode::X86Tsc});
        fake_tsc.set_counter(5000);
        auto const before_tsc = SteadyClock::now();

        ASSERT_OK(ClockSource::enroll(&fake_tsc.source(), 1'000'000'000, 900),
                  "enroll synthetic X86Tsc ClockSource");
        EXPECT_EQ(ClockSource::current(), &fake_tsc.source(),
                  "CURRENT_CLKSRC updated atomically to highest-rated source");

        auto const page_tsc = VdsoTime::read_page_snapshot();
        EXPECT_EQ(page_tsc.seq & 1U, u64{0}, "VdsoTimePage seq is even after switch");
        EXPECT_GT(page_tsc.seq, page_after_offset.seq, "VdsoTimePage seq advanced on switch");
        EXPECT_EQ(page_tsc.read_mode(), ClockReadMode::X86Tsc,
                  "VdsoTimePage flipped atomically to ClockReadMode::X86Tsc");
        EXPECT_EQ(page_tsc.ticks_per_second, u64{1'000'000'000},
                  "VdsoTimePage publishes the active source frequency");
        EXPECT_EQ(page_tsc.mono_to_utc_offset_ns, TEST_OFFSET.count(),
                  "VdsoTimePage preserves mono_to_utc_offset_ns across source switch");

        // With frozen synthetic counter, SteadyClock::now() and SystemClock::now() must differ by
        // literally exact TEST_OFFSET (0 ns skew), and monotonic_from() must match SteadyClock.
        auto const mono_at_5000 = SteadyClock::now();
        auto const sys_at_5000 = SystemClock::now();
        EXPECT_GE(mono_at_5000, before_tsc, "SteadyClock stays monotonic across switch");
        EXPECT_EQ((sys_at_5000.time_since_epoch() - mono_at_5000.time_since_epoch()).count(),
                  TEST_OFFSET.count(),
                  "zero inter-clock skew between SteadyClock and SystemClock after switch");
        EXPECT_EQ(monotonic_from(page_tsc, 5000), mono_at_5000.time_since_epoch().count(),
                  "VdsoTimePage monotonic_from agrees exactly with SteadyClock at anchor");

        fake_tsc.set_counter(5000 + 250'000);
        auto const mono_stepped = SteadyClock::now();
        auto const sys_stepped = SystemClock::now();
        EXPECT_EQ((mono_stepped - mono_at_5000).count(), i64{250'000},
                  "1 GHz synthetic source advances 1 ns per tick");
        EXPECT_EQ((sys_stepped.time_since_epoch() - mono_stepped.time_since_epoch()).count(),
                  TEST_OFFSET.count(), "zero skew persists as counter advances");
        EXPECT_EQ(monotonic_from(page_tsc, 5000 + 250'000), mono_stepped.time_since_epoch().count(),
                  "VdsoTimePage monotonic_from matches kernel SteadyClock after ticks advance");

        // 2. Switch to an even higher-rated SyscallFallback source.
        FakeClockSource fake_fallback("FAKE-FALLBACK", {.mode = ClockReadMode::SyscallFallback});
        fake_fallback.set_counter(10);
        ASSERT_OK(ClockSource::enroll(&fake_fallback.source(), 500'000'000, 950),
                  "enroll synthetic SyscallFallback ClockSource");

        auto const page_fallback = VdsoTime::read_page_snapshot();
        EXPECT_EQ(page_fallback.read_mode(), ClockReadMode::SyscallFallback,
                  "VdsoTimePage flipped to ClockReadMode::SyscallFallback");
        EXPECT_EQ(page_fallback.ticks_per_second, u64{500'000'000},
                  "VdsoTimePage updated ticks_per_second for fallback source");

        auto const mono_fb = SteadyClock::now();
        auto const sys_fb = SystemClock::now();
        EXPECT_GE(mono_fb, mono_stepped, "SteadyClock stays monotonic on second switch");
        EXPECT_EQ((sys_fb.time_since_epoch() - mono_fb.time_since_epoch()).count(),
                  TEST_OFFSET.count(), "zero skew across second source switch");

        // 3. Unmapped Mmio64 source must safely publish SyscallFallback rather than faulting Ring 3.
        FakeClockSource fake_unmapped_mmio("FAKE-UNMAPPED-MMIO",
                                           {.mode = ClockReadMode::Mmio64,
                                            .mmio_phys = PhysAddr{0xfeed'0000},
                                            .mmio_offset = 0xf0});
        fake_unmapped_mmio.set_counter(77);
        ASSERT_OK(ClockSource::enroll(&fake_unmapped_mmio.source(), 100'000'000, 980),
                  "enroll unmapped Mmio64 ClockSource");
        auto const page_unmapped = VdsoTime::read_page_snapshot();
        EXPECT_EQ(page_unmapped.read_mode(), ClockReadMode::SyscallFallback,
                  "unmapped Mmio64 source safely downgrades to SyscallFallback");

        // 4. Cleanly unenroll synthetic sources and restore the real platform clock source + offset.
        ClockSourceTestAccess::unenroll(fake_unmapped_mmio.source());
        ClockSourceTestAccess::unenroll(fake_fallback.source());
        ClockSourceTestAccess::unenroll(fake_tsc.source());
        SystemClock::set_realtime_offset(Duration(Nanoseconds(initial_offset)));

        EXPECT_EQ(ClockSource::current(), original_source,
                  "original platform ClockSource restored cleanly");
        auto const restored_page = VdsoTime::read_page_snapshot();
        EXPECT_EQ(restored_page.read_mode(), initial_page.read_mode(),
                  "VdsoTimePage mode restored to original platform mode");
        EXPECT_EQ(restored_page.mono_to_utc_offset_ns, initial_offset,
                  "VdsoTimePage mono_to_utc_offset_ns restored");
        EXPECT_GE(SteadyClock::now(), mono_fb, "SteadyClock remains monotonic after restore");
    }

    KTEST(ClockVdso, InvariantTscDetectedFromExtendedCpuidLeaf) {
        arch::X86CpuFeature with_invtsc;
        with_invtsc.init_from([](u32 leaf, u32, u32 &eax, u32 &ebx, u32 &ecx, u32 &edx) {
            eax = ebx = ecx = edx = 0;
            if (leaf == 0) {
                eax = 0x20; // Typical basic max leaf (much smaller than 0x80000007).
            } else if (leaf == 0x80000000U) {
                eax = 0x80000008U;
            } else if (leaf == 0x80000007U) {
                edx = u32{1} << 8; // Invariant TSC bit.
            }
        });
        EXPECT_TRUE(with_invtsc.has_feature(arch::CpuFeatureType::InvariantTsc),
                    "InvariantTsc detected from extended leaf 0x80000007:EDX[8]");

        arch::X86CpuFeature without_ext_leaf;
        without_ext_leaf.init_from([](u32 leaf, u32, u32 &eax, u32 &ebx, u32 &ecx, u32 &edx) {
            eax = ebx = ecx = edx = 0;
            if (leaf == 0) {
                eax = 0x20;
            } else if (leaf == 0x80000000U) {
                eax = 0x80000004U; // Extended range stops before 0x80000007.
            } else if (leaf == 0x80000007U) {
                edx = u32{1} << 8; // Must not be queried.
            }
        });
        EXPECT_FALSE(without_ext_leaf.has_feature(arch::CpuFeatureType::InvariantTsc),
                     "InvariantTsc stays false when extended max leaf < 0x80000007");
    }
} // namespace
} // namespace ours
