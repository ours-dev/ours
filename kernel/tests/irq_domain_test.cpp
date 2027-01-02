/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
//
// IrqDomain.*: irq::Domain on dense and sparse hardware source layouts,
// including high sparse hardware numbers (e.g. GICv3 LPIs >= 8192, MSI-X,
// RISC-V APLIC). dbg image only: it is the one with a kernel shell.
#include <ours/irq/controller.hpp>
#include <ours/irq/domain.hpp>
#include <ours/irq/mod.hpp>
#include <ours/irq/registration.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <type_traits>

#include <kernel/kernel/irq/domain.hpp>
#include <ktest/ktest.hpp>
#include <ustl/views/span.hpp>

namespace ours {
namespace {
    using irq::Domain;

    static_assert(!std::is_copy_constructible_v<Domain>);
    static_assert(!std::is_move_constructible_v<Domain>);
    static_assert(!std::is_convertible_v<HIrqNum, VIrqNum>);
    static_assert(!std::is_convertible_v<VIrqNum, HIrqNum>);
    static_assert(!std::is_convertible_v<u32, VIrqNum>);
    static_assert(!std::is_convertible_v<u32, HIrqNum>);
    static_assert(!std::is_convertible_v<VIrqNum, u32>);
    static_assert(!std::is_convertible_v<HIrqNum, u32>);
    static_assert(sizeof(VIrqNum) == sizeof(u32));
    static_assert(sizeof(HIrqNum) == sizeof(u32));

    constexpr irq::ControllerOps CONTROLLER = {
        .protocol = irq::DispatchProtocol::Eoi,
        .masking = irq::Masking::Synchronous,
        .mask = [](irq::ControllerSource const &) -> void {},
        .issue_eoi = [](irq::ControllerSource const &) -> void {},
    };

    auto build_domain(Domain &domain, ustl::views::Span<HIrqNum const> const sources,
                      u32 const minimum = 0) -> Status {
        return domain.init(sources, CONTROLLER, VIrqNum{minimum});
    }

    /// Builds a domain from |list| and checks consecutive virqs from |first_id|,
    /// in ascending order of hardware numbers, with compact |list.size()| line
    /// slots and INVALID for every number outside |list|.
    auto check_layout(char const *const name, ustl::views::Span<HIrqNum const> const list,
                      u32 const first_id, u32 const min_first = 0, bool const expect_dense = true)
        -> void {
        Domain domain;
        auto const built = build_domain(domain, list, min_first);
        if (built != Status::Ok) {
            FAIL("{}: init answered {}", name, to_string(built));
        }

        auto highest = HIrqNum{0};
        for (auto const hwirq: list) {
            highest = std::max(highest, hwirq);
        }
        auto const count = list.size();

        EXPECT_EQ(domain.line_slots(), count, "{}: line storage is compact (sources.size())", name);
        EXPECT_EQ(domain.num_lines(), count, "{}: num_lines matches sources.size()", name);
        EXPECT_EQ(domain.is_dense(), expect_dense, "{}: expected dense/sparse lookup mode", name);

        // A listed number's rank is how many listed numbers are below it.
        auto wrong = usize{0};
        for (auto const hwirq: list) {
            auto const rank = static_cast<u32>(std::ranges::count_if(
                list, [hwirq](HIrqNum const other) -> bool { return other < hwirq; }));
            auto const virq = VIrqNum{first_id + rank};
            if (domain.irq_for_source(hwirq) != virq || domain.source_for_irq(virq) != hwirq) {
                wrong += 1;
            }
        }
        EXPECT_EQ(wrong, usize{0}, "{}", name);

        if (static_cast<u32>(highest) <= 1024) {
            auto held_wrong = usize{0};
            for (u32 raw = 0; raw <= static_cast<u32>(highest) + 40; ++raw) {
                auto const hwirq = HIrqNum{raw};
                auto const in_list = std::ranges::find(list, hwirq) != list.end();
                if ((domain.irq_for_source(hwirq) != VIrqNum::Invalid) != in_list) {
                    held_wrong += 1;
                }
            }
            EXPECT_EQ(held_wrong, usize{0}, "a hardware number is held exactly when it is listed");
        } else {
            for (auto const hwirq: list) {
                auto const raw = static_cast<u32>(hwirq);
                if (raw > 0) {
                    auto const before = HIrqNum{raw - 1};
                    auto const in_list = std::ranges::find(list, before) != list.end();
                    EXPECT_EQ(domain.irq_for_source(before) != VIrqNum::Invalid, in_list,
                              "neighbour below sparse source");
                }
                if (raw < static_cast<u32>(HIrqNum::Invalid) - 1) {
                    auto const after = HIrqNum{raw + 1};
                    auto const in_list = std::ranges::find(list, after) != list.end();
                    EXPECT_EQ(domain.irq_for_source(after) != VIrqNum::Invalid, in_list,
                              "neighbour above sparse source");
                }
            }
        }

        auto virq_wrong = usize{0};
        auto const last_virq = first_id + count - 1;
        for (u32 raw = 0; raw <= last_virq + 40; ++raw) {
            auto const virq = VIrqNum{raw};
            auto const is_virq = raw >= first_id && raw <= last_virq;
            if ((domain.source_for_irq(virq) != HIrqNum::Invalid) != is_virq) {
                virq_wrong += 1;
            }
        }
        EXPECT_EQ(virq_wrong, usize{0}, "a virq is held exactly when it is one of the domain's");
        EXPECT_TRUE(domain.source_for_irq(VIrqNum::Invalid) == HIrqNum::Invalid &&
                        domain.irq_for_source(HIrqNum::Invalid) == VIrqNum::Invalid,
                    "invalid ids are held by no layout");
    }

    auto check_layouts() -> void {
        constexpr auto ONE = std::array<HIrqNum, 1>{HIrqNum{5}};
        check_layout("one number, 5", ustl::views::Span<HIrqNum const>(ONE), 32);

        constexpr auto HOLES = std::array<HIrqNum, 3>{HIrqNum{7}, HIrqNum{0}, HIrqNum{2}};
        check_layout("numbers 7, 0, 2 with holes, out of order",
                     ustl::views::Span<HIrqNum const>(HOLES), 32);

        constexpr auto AT_32 = std::array<HIrqNum, 2>{HIrqNum{0}, HIrqNum{32}};
        check_layout("two sources {0, 32} advance virq floor by sources.size() -> 32",
                     ustl::views::Span<HIrqNum const>(AT_32), 32);

        std::array<HIrqNum, 48> two_runs{};
        for (auto i = usize{0}; i < 24; ++i) {
            two_runs[i] = static_cast<HIrqNum>(24 + i);
            two_runs[24 + i] = static_cast<HIrqNum>(i);
        }
        check_layout("pins 24 to 47 listed before pins 0 to 23",
                     ustl::views::Span<HIrqNum const>(two_runs), 64);

        std::array<HIrqNum, 24> machine{};
        for (auto i = usize{0}; i < machine.size(); ++i) {
            machine[i] = static_cast<HIrqNum>(i);
        }
        check_layout("pins 0 to 23, this machine's layout",
                     ustl::views::Span<HIrqNum const>(machine), 32);

        // Sparse high hardware numbers: compact line storage (3 slots), compact
        // virq block (32..34), and binary-search lookup mode.
        constexpr auto SPARSE_HIGH =
            std::array<HIrqNum, 3>{HIrqNum{65536}, HIrqNum{16}, HIrqNum{8192}};
        check_layout("sparse high hardware numbers {65536, 16, 8192}",
                     ustl::views::Span<HIrqNum const>(SPARSE_HIGH), 32, 0, false);

        constexpr auto NEAR_MAX = std::array<HIrqNum, 1>{HIrqNum{0xFFFF'FFFE}};
        check_layout("single hardware number near u32 max",
                     ustl::views::Span<HIrqNum const>(NEAR_MAX), 32, 0, false);

        // The floor: the first virq is the higher of sources.size() and the
        // floor, rounded up to a multiple of 32.
        auto const pins = ustl::views::Span<HIrqNum const>(machine);
        check_layout("a floor above the domain's own start moves the first virq to it", pins, 128,
                     128);
        check_layout("a floor between two multiples of 32 is rounded up", pins, 96, 65);
        check_layout("a floor one past a multiple of 32 is rounded up", pins, 64, 33);
        check_layout("a floor at the domain's own start changes nothing", pins, 32, 32);
        check_layout("a floor below the domain's own start changes nothing", pins, 32, 10);
        check_layout("a floor of 0 is no floor", pins, 32, 0);
        check_layout("a floor above a sparse domain's start moves it cleanly",
                     ustl::views::Span<HIrqNum const>(SPARSE_HIGH), 96, 70, false);
    }

    auto check_refusals() -> void {
        constexpr auto NONE = std::array<HIrqNum, 0>{};
        constexpr auto WITH_INVALID = std::array<HIrqNum, 2>{HIrqNum{1}, HIrqNum::Invalid};
        constexpr auto TWICE = std::array<HIrqNum, 2>{HIrqNum{3}, HIrqNum{3}};
        constexpr auto SPARSE_TWICE =
            std::array<HIrqNum, 3>{HIrqNum{8192}, HIrqNum{65536}, HIrqNum{8192}};
        constexpr auto GOOD = std::array<HIrqNum, 1>{HIrqNum{3}};
        constexpr auto OTHER = std::array<HIrqNum, 1>{HIrqNum{9}};
        auto const many = []() -> std::array<HIrqNum, 32> {
            auto list = std::array<HIrqNum, 32>{};
            for (auto i = usize{0}; i < list.size(); ++i) {
                list[i] = static_cast<HIrqNum>(i);
            }
            return list;
        }();

        {
            Domain domain;
            EXPECT_EQ(build_domain(domain, ustl::views::Span<HIrqNum const>(NONE)), Status::InvArgs,
                      "an empty list is refused");
            EXPECT_EQ(build_domain(domain, ustl::views::Span<HIrqNum const>(WITH_INVALID)),
                      Status::InvArgs, "HIrqNum::Invalid in the list is refused");
            // VIrqNum::Invalid is the last number of the space and no virq.
            // The last multiple of 32 below it is u32{0xffff'ffe0}, and
            // the one line fits there; a floor past it rounds up out of the
            // space, and so does a list of 32 lines from it.
            EXPECT_EQ(build_domain(domain, ustl::views::Span<HIrqNum const>(GOOD),
                                   static_cast<u32>(VIrqNum::Invalid)),
                      Status::InvArgs, "a floor at VIrqNum::Invalid leaves no room and is refused");
            EXPECT_EQ(
                build_domain(domain, ustl::views::Span<HIrqNum const>(GOOD), u32{0xffff'ffe1}),
                Status::InvArgs, "a floor that rounds up out of the space is refused");
            EXPECT_EQ(
                build_domain(domain, ustl::views::Span<HIrqNum const>(many), u32{0xffff'ffe0}),
                Status::InvArgs, "a floor that leaves room for fewer virqs than lines is refused");
            EXPECT_TRUE(domain.irq_for_source(HIrqNum{3}) == VIrqNum::Invalid &&
                            domain.line_slots() == 0,
                        "and none of the refusals keeps anything");
            EXPECT_OK(
                build_domain(domain, ustl::views::Span<HIrqNum const>(GOOD), u32{0xffff'ffe0}),
                "the last multiple of 32 with room for the line is taken");
            EXPECT_TRUE(domain.irq_for_source(HIrqNum{3}) == VIrqNum{0xffff'ffe0},
                        "and is the line's virq");
        }
        {
            Domain domain;
            EXPECT_EQ(build_domain(domain, ustl::views::Span<HIrqNum const>(TWICE)),
                      Status::AlreadyExists, "a number given twice is refused");
            EXPECT_EQ(build_domain(domain, ustl::views::Span<HIrqNum const>(SPARSE_TWICE)),
                      Status::AlreadyExists, "a duplicate sparse high number is refused");
            EXPECT_TRUE(domain.irq_for_source(HIrqNum{3}) == VIrqNum::Invalid &&
                            domain.line_slots() == 0,
                        "and the refusal keeps nothing");
            EXPECT_OK(build_domain(domain, ustl::views::Span<HIrqNum const>(GOOD)),
                      "so the same domain takes a good list after it");
            EXPECT_TRUE(domain.irq_for_source(HIrqNum{3}) == VIrqNum{32} &&
                            domain.source_for_irq(VIrqNum{32}) == HIrqNum{3},
                        "and maps it");
            EXPECT_EQ(build_domain(domain, ustl::views::Span<HIrqNum const>(OTHER)),
                      Status::BadState, "a built domain refuses a second build");
            EXPECT_TRUE(domain.irq_for_source(HIrqNum{3}) == VIrqNum{32} &&
                            domain.source_for_irq(VIrqNum{32}) == HIrqNum{3} &&
                            domain.irq_for_source(HIrqNum{9}) == VIrqNum::Invalid,
                        "and keeps its map");
        }
    }

    struct SparseControllerState {
        std::atomic<u32> masks{0};
        std::atomic<u32> unmasks{0};
        std::atomic<u32> eois{0};
        std::atomic<u32> handled{0};
        std::atomic<u32> revoked{0};
        HIrqNum last_masked = HIrqNum::Invalid;
        HIrqNum last_unmasked = HIrqNum::Invalid;
        HIrqNum last_eoi = HIrqNum::Invalid;
        VIrqNum last_virq = VIrqNum::Invalid;
    };

    constexpr irq::ControllerOps SPARSE_OPS = {
        .protocol = irq::DispatchProtocol::Eoi,
        .masking = irq::Masking::Synchronous,
        .mask =
            [](irq::ControllerSource const &src) {
                auto &s = *static_cast<SparseControllerState *>(src.context);
                s.last_masked = src.source;
                s.masks.fetch_add(1, std::memory_order_relaxed);
            },
        .unmask =
            [](irq::ControllerSource const &src) {
                auto &s = *static_cast<SparseControllerState *>(src.context);
                s.last_unmasked = src.source;
                s.unmasks.fetch_add(1, std::memory_order_relaxed);
            },
        .issue_eoi =
            [](irq::ControllerSource const &src) {
                auto &s = *static_cast<SparseControllerState *>(src.context);
                s.last_eoi = src.source;
                s.eois.fetch_add(1, std::memory_order_relaxed);
            },
    };

    KTEST(IrqDomain, BuildsDomainsFromLayouts) {
        check_layouts();
        check_refusals();
    }

    KTEST(IrqDomain, SparseHighSourcesDispatchMaskAndRevoke) {
        constexpr auto DOMAIN_ID = irq::DomainId{0x7F42};
        constexpr auto SOURCES = std::array<HIrqNum, 3>{HIrqNum{65536}, HIrqNum{16}, HIrqNum{8192}};

        // Verify directly on a private Domain that only 3 slots are allocated.
        {
            Domain local;
            EXPECT_OK(local.init(ustl::views::Span<HIrqNum const>(SOURCES), CONTROLLER),
                      "sparse Domain::init succeeds");
            EXPECT_EQ(local.line_slots(), usize{3}, "allocates only 3 line slots");
            EXPECT_FALSE(local.is_dense(), "uses sparse binary-search map");
            EXPECT_EQ(local.first_id(), VIrqNum{32}, "compact virq block starts at 32");
        }

        // End-to-end through the public registry: register, attach, dispatch,
        // mask/unmask, and revoke on {16, 8192, 65536}.
        SparseControllerState state;
        irq::DomainEndpoint endpoint;
        EXPECT_OK(irq::register_domain(DOMAIN_ID, ustl::views::Span<HIrqNum const>(SOURCES),
                                       SPARSE_OPS, endpoint, &state),
                  "register sparse domain");

        auto const v16 = irq::irq_for_source(DOMAIN_ID, HIrqNum{16});
        auto const v8192 = irq::irq_for_source(DOMAIN_ID, HIrqNum{8192});
        auto const v65536 = irq::irq_for_source(DOMAIN_ID, HIrqNum{65536});
        EXPECT_TRUE(v16 != VIrqNum::Invalid &&
                        v8192 == static_cast<VIrqNum>(static_cast<u32>(v16) + 1) &&
                        v65536 == static_cast<VIrqNum>(static_cast<u32>(v16) + 2),
                    "sparse sources receive a compact consecutive 3-virq block");
        EXPECT_EQ(irq::source_for_irq(v16), HIrqNum{16}, "source_for_irq(v16)");
        EXPECT_EQ(irq::source_for_irq(v8192), HIrqNum{8192}, "source_for_irq(v8192)");
        EXPECT_EQ(irq::source_for_irq(v65536), HIrqNum{65536}, "source_for_irq(v65536)");
        EXPECT_EQ(irq::irq_for_source(DOMAIN_ID, HIrqNum{8191}), VIrqNum::Invalid,
                  "absent neighbour below 8192 is invalid");
        EXPECT_EQ(irq::irq_for_source(DOMAIN_ID, HIrqNum{8193}), VIrqNum::Invalid,
                  "absent neighbour above 8192 is invalid");

        constexpr auto ON_IRQ = [](VIrqNum const line, void *const ctx) -> irq::IrqReturn {
            auto &s = *static_cast<SparseControllerState *>(ctx);
            s.last_virq = line;
            s.handled.fetch_add(1, std::memory_order_relaxed);
            return irq::IrqReturn::Handled;
        };
        constexpr auto ON_REVOKE = [](VIrqNum, void *const ctx) -> void {
            static_cast<SparseControllerState *>(ctx)->revoked.fetch_add(1,
                                                                         std::memory_order_relaxed);
        };

        irq::Registration reg16({.handle = ON_IRQ, .revoke = ON_REVOKE}, &state,
                                irq::RegistrationOptions::None);
        irq::Registration reg8192({.handle = ON_IRQ, .revoke = ON_REVOKE}, &state,
                                  irq::RegistrationOptions::None);
        irq::Registration reg65536({.handle = ON_IRQ, .revoke = ON_REVOKE}, &state,
                                   irq::RegistrationOptions::None);
        EXPECT_OK(irq::attach(v16, reg16), "attach to sparse source 16");
        EXPECT_OK(irq::attach(v8192, reg8192), "attach to sparse source 8192");
        EXPECT_OK(irq::attach(v65536, reg65536), "attach to sparse source 65536");

        // Mask & unmask reach the exact hardware source.
        EXPECT_OK(irq::unmask(v8192), "unmask 8192");
        EXPECT_EQ(state.last_unmasked, HIrqNum{8192}, "controller unmasked HIrqNum 8192");
        EXPECT_OK(irq::mask(v65536), "mask 65536");
        EXPECT_EQ(state.last_masked, HIrqNum{65536}, "controller masked HIrqNum 65536");

        // Dispatch hits the right handler and EOIs the exact hardware source.
        auto const r16 = endpoint.dispatch(HIrqNum{16});
        EXPECT_TRUE(r16.is_some() && *r16 == irq::IrqReturn::Handled && state.last_virq == v16 &&
                        state.last_eoi == HIrqNum{16},
                    "dispatch 16");
        auto const r8192 = endpoint.dispatch(HIrqNum{8192});
        EXPECT_TRUE(r8192.is_some() && *r8192 == irq::IrqReturn::Handled &&
                        state.last_virq == v8192 && state.last_eoi == HIrqNum{8192},
                    "dispatch 8192");
        auto const r65536 = endpoint.dispatch(HIrqNum{65536});
        EXPECT_TRUE(r65536.is_some() && *r65536 == irq::IrqReturn::Handled &&
                        state.last_virq == v65536 && state.last_eoi == HIrqNum{65536},
                    "dispatch 65536");
        EXPECT_TRUE(endpoint.dispatch(HIrqNum{1000}).is_none(),
                    "unknown sparse source returns none");
        EXPECT_EQ(state.handled.load(), u32{3}, "all three sparse sources handled");
        EXPECT_EQ(state.eois.load(), u32{3}, "all three sparse sources EOI'd");

        // Unregistering revokes all three registrations and retracts endpoint.
        EXPECT_OK(irq::unregister_domain(DOMAIN_ID), "unregister sparse domain");
        EXPECT_EQ(state.revoked.load(), u32{3}, "all three registrations revoked");
        EXPECT_TRUE(!reg16.is_attached() && !reg8192.is_attached() && !reg65536.is_attached(),
                    "registrations detached on revocation");
        EXPECT_TRUE(endpoint.dispatch(HIrqNum{8192}).is_none(),
                    "retracted endpoint dispatches nothing");
        EXPECT_EQ(irq::mask(v8192), Status::NoResource, "revoked virq returns NoResource");
    }

} // namespace
} // namespace ours
