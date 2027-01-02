/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#include <ours/irq/mod.hpp>
#include <ours/irq/registration.hpp>
#include <ours/sync/irq_rcu.hpp>

#include <kernel/kernel/irq/domain_registry.hpp>
#include <kernel/kernel/irq/line_access.hpp>
#include <kernel/kernel/irq/mod_test_access.hpp>

namespace ours::irq {
namespace {
    /// The machine's directory of interrupt domains, constant-initialized at
    /// namespace scope so IRQ-off lookups never enter `__cxa_guard_acquire`.
    [[clang::no_destroy]]
    constinit DomainRegistry REGISTRY;
} // namespace

auto register_domain(DomainId const id, ustl::views::Span<HIrqNum const> const sources,
                     ControllerOps const &controller, DomainEndpoint &endpoint, void *const context)
    -> Status {
    return REGISTRY.register_domain(id, sources, controller, endpoint, context);
}

auto unregister_domain(DomainId const id) -> Status {
    return REGISTRY.unregister_domain(id);
}

auto attach(VIrqNum const id, Registration &registration) -> Status {
    return with_line(REGISTRY, id, [&](Line &line) { return line.attach(registration); });
}

auto attach(VIrqNum const id, Registration &registration, ustl::Option<LineMode> const mode)
    -> ktl::Result<TriggerMode> {
    return with_line(REGISTRY, id, [&](Line &line) { return line.attach(registration, mode); });
}

/// The registration knows its line, so the caller names only the registration: on a shared line a
/// number alone cannot say which registration to remove. VIrqNum::Invalid, which a registration on
/// no line holds, is in no domain's block and answers NotFound.
auto detach(Registration &registration) -> Status {
    return with_line(REGISTRY, registration.line_id(), Status::NotFound,
                     [&](Line &line) { return line.detach(registration); });
}

auto finalize_oneshot(VIrqNum const id, Registration const &registration) -> void {
    with_line(REGISTRY, id, [&](Line &line) { line.finalize_oneshot(registration); });
}

auto mask(VIrqNum const id) -> Status {
    return with_line(REGISTRY, id, [&](Line &line) { return line.mask(); });
}

auto unmask(VIrqNum const id) -> Status {
    return with_line(REGISTRY, id, [&](Line &line) { return line.unmask(); });
}

auto configure(VIrqNum const id, TriggerMode const trigger, Polarity const polarity) -> Status {
    return with_line(REGISTRY, id, [&](Line &line) { return line.configure(trigger, polarity); });
}

auto trigger_mode(VIrqNum const id) -> ktl::Result<TriggerMode> {
    return with_line(REGISTRY, id, [&](Line &line) { return line.trigger_mode(); });
}

auto is_masked_for_test(VIrqNum const id) -> ktl::Result<bool> {
    return with_line(REGISTRY, id, [&](Line &line) { return line.is_masked(); });
}

auto irq_for_source(DomainId const id, HIrqNum const source) -> VIrqNum {
    // One read of the directory; the answer is a plain number, good after the guard closes because
    // a virq is never reused.
    sync::IrqRcuReadGuard const guard;
    return REGISTRY.irq_for_source(id, source, guard);
}

auto source_for_irq(VIrqNum const id) -> HIrqNum {
    return with_line(REGISTRY, id, HIrqNum::Invalid,
                     [](Line const &line) { return line.source(); });
}

/// A played interrupt names its line by virq, as every caller outside the interrupt entry does, and
/// a thread-context entrant into the interrupt path is a read of the directory like any control
/// call: the guard covers the lookup and the flow both.
auto handle_irq_for_test(VIrqNum const id) -> IrqReturn {
    return with_line(REGISTRY, id, IrqReturn::None,
                     [](Line &line) { return line.handle_irq(Eoi::Skip); });
}

auto revoke_line_for_test(VIrqNum const id) -> Status {
    return with_line(REGISTRY, id, [](Line &line) {
        if (auto const status = line.mark_dying(); status != Status::Ok) {
            return status;
        }
        line.revoke();
        return Status::Ok;
    });
}

auto unmark_dying_for_test(VIrqNum const id) -> void {
    with_line(REGISTRY, id, [](Line &line) { line.unmark_dying(); });
}

auto spurious_count(VIrqNum const id) -> ustl::Option<u64> {
    return with_line(REGISTRY, id, ustl::Option<u64>{ustl::none()},
                     [](Line const &line) { return ustl::some(line.spurious_count()); });
}

auto is_kernel_owned(VIrqNum const id) -> bool {
    return with_line(REGISTRY, id, false, [](Line &line) { return line.is_kernel_owned(); });
}

auto root_source_exists_for_test(HIrqNum const source) -> bool {
    sync::IrqRcuReadGuard const guard;
    return REGISTRY.irq_for_source(DomainId::Root, source, guard) != VIrqNum::Invalid;
}

} // namespace ours::irq
