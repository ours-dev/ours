#include <ours/assert.hpp>
#include <ours/mm/alloc_flags.hpp>

#include <algorithm>
#include <utility>

#include <heap/new.hpp>
#include <kernel/kernel/irq/domain.hpp>
#include <kernel/kernel/irq/line.hpp>
#include <ustl/mem/align.hpp>

namespace ours::irq {
Domain::Domain() = default;

Domain::~Domain() {
    m_destroyed.store(true, std::memory_order_release);
    for (auto &line: m_storage.lines) {
        if (line) {
            ASSERT(!line->has_registrations(), "a domain is destroyed with a live registration");
        }
    }
}

/// Build all storage off to the side. Each Box releases its line on every
/// refused build, and publication cannot observe a partial source set.
auto Domain::init(ustl::views::Span<HIrqNum const> const sources, ControllerOps const &controller,
                  VIrqNum const minimum, void *const context) -> Status {
    if (!m_storage.lines.empty()) {
        return Status::BadState;
    }
    if (sources.empty() || !controller.is_valid()) {
        return Status::InvArgs;
    }
    for (auto const source: sources) {
        if (source == HIrqNum::Invalid) {
            return Status::InvArgs;
        }
    }

    auto const count = sources.size();
    auto const first =
        ustl::round_up(std::max(count, static_cast<usize>(minimum)), usize{VIRQ_ALIGNMENT});
    if (first + count >= static_cast<usize>(VIrqNum::Invalid)) {
        return Status::InvArgs;
    }

    Storage storage;
    if (storage.sources.try_resize(count).is_err() || storage.lines.try_resize(count).is_err()) {
        return Status::OutOfMem;
    }
    for (usize i = 0; i < count; ++i) {
        storage.sources[i] = sources[i];
    }
    std::ranges::sort(storage.sources);
    for (usize i = 1; i < count; ++i) {
        if (storage.sources[i] == storage.sources[i - 1]) {
            return Status::AlreadyExists;
        }
    }

    auto const highest = static_cast<usize>(storage.sources[count - 1]);
    auto const use_dense =
        highest < MAX_DENSE_TABLE &&
        (highest < ALWAYS_DENSE_LIMIT || highest + 1 <= count * DENSE_SPARSITY_FACTOR);
    if (use_dense) {
        if (storage.dense_slots.try_resize(highest + 1).is_err()) {
            return Status::OutOfMem;
        }
        std::ranges::fill(storage.dense_slots, NO_SLOT);
    }

    for (usize slot = 0; slot < count; ++slot) {
        auto const source = storage.sources[slot];
        auto const id = static_cast<VIrqNum>(first + slot);
        auto line = ustl::Box<Line>::adopt(new (mm::ALLOC_KERNEL) Line(source, id));
        if (!line) {
            return Status::OutOfMem;
        }
        if (auto const status = line->init(controller, context); status != Status::Ok) {
            return status;
        }
        storage.lines[slot] = std::move(line);
        if (use_dense) {
            storage.dense_slots[static_cast<usize>(source)] = static_cast<u32>(slot);
        }
    }
    m_first = static_cast<VIrqNum>(first);
    m_storage = std::move(storage);
    return Status::Ok;
}

/// The second pass rechecks under each line's lock, so a registration that
/// races the initial check either refuses removal or sees the dying mark.
auto Domain::begin_removal() -> Status {
    for (auto &line: m_storage.lines) {
        if (line) {
            if (auto const status = line->check_revocable(); status != Status::Ok) {
                return status;
            }
        }
    }
    for (usize index = 0; index < m_storage.lines.size(); ++index) {
        auto &line = m_storage.lines[index];
        if (!line) {
            continue;
        }
        if (auto const status = line->mark_dying(); status != Status::Ok) {
            for (usize earlier = 0; earlier < index; ++earlier) {
                if (m_storage.lines[earlier]) {
                    m_storage.lines[earlier]->unmark_dying();
                }
            }
            return status;
        }
    }
    return Status::Ok;
}

auto Domain::finish_removal() -> void {
    for (auto &line: m_storage.lines) {
        if (line) {
            line->revoke();
        }
    }
}

auto Domain::slot_for_source(HIrqNum const source) const -> ustl::Option<usize> {
    if (source == HIrqNum::Invalid || m_storage.sources.empty()) {
        return ustl::none();
    }
    if (!m_storage.dense_slots.empty()) {
        auto const index = static_cast<usize>(source);
        if (index >= m_storage.dense_slots.size()) {
            return ustl::none();
        }
        auto const slot = m_storage.dense_slots[index];
        if (slot == NO_SLOT) {
            return ustl::none();
        }
        return ustl::some(static_cast<usize>(slot));
    }
    auto const span = ustl::views::Span<HIrqNum const>(m_storage.sources);
    auto const it = std::ranges::lower_bound(span, source);
    if (it == span.end() || *it != source) {
        return ustl::none();
    }
    return ustl::some(static_cast<usize>(it - span.begin()));
}

auto Domain::irq_for_source(HIrqNum const source) const -> VIrqNum {
    auto const slot = slot_for_source(source);
    if (slot.is_none()) {
        return VIrqNum::Invalid;
    }
    return static_cast<VIrqNum>(static_cast<u32>(m_first) + static_cast<u32>(*slot));
}

auto Domain::source_for_irq(VIrqNum const id) const -> HIrqNum {
    if (!contains(id)) {
        return HIrqNum::Invalid;
    }
    return m_storage.sources[static_cast<u32>(id) - static_cast<u32>(m_first)];
}

/// The control path: direct O(1) lookup into the compact line table.
auto Domain::line_by_id(VIrqNum const id) -> Line * {
    if (!contains(id)) {
        return nullptr;
    }
    return m_storage.lines[static_cast<u32>(id) - static_cast<u32>(m_first)].as_ptr_mut();
}

/// The interrupt path: direct index when dense, binary search when sparse.
auto Domain::line_by_source(HIrqNum const source) -> Line * {
    auto const slot = slot_for_source(source);
    if (slot.is_none()) {
        return nullptr;
    }
    return m_storage.lines[*slot].as_ptr_mut();
}

auto Domain::find_line(VIrqNum const id, task::IrqRcuReadGuard const &) -> ktl::Result<Line *> {
    if (id == VIrqNum::Invalid) {
        return ustl::err(Status::InvArgs);
    }

    auto *const line = line_by_id(id);
    if (!line) {
        return ustl::err(Status::NoResource);
    }
    return ustl::ok(line);
}

/// The registration knows its line, so the caller names only the registration: on a
/// shared line a number alone cannot say which of its registrations to remove.
auto Domain::detach(Registration &registration) -> Status {
    auto line = line_by_id(registration.line_id());
    if (!line) {
        return Status::NotFound;
    }

    return line->detach(registration);
}

auto Domain::revoke_line(VIrqNum const id) -> Status {
    task::IrqRcuReadGuard const guard;
    auto const line = find_line(id, guard);
    if (line.is_err()) {
        return line.unwrap_err();
    }
    if (auto const status = (*line)->mark_dying(); status != Status::Ok) {
        return status;
    }
    (*line)->revoke();
    return Status::Ok;
}

auto Domain::unmark_dying(VIrqNum const id) -> void {
    if (auto *const line = line_by_id(id)) {
        line->unmark_dying();
    }
}

/// Answers nothing: a line that is not there holds nothing to finalize, and
/// the line checks under its own lock whether the registration is still on it.
auto Domain::finalize_oneshot(VIrqNum const id, Registration const &registration) -> void {
    auto *const line = line_by_id(id);
    if (!line) {
        return;
    }
    line->finalize_oneshot(registration);
}

/// Answers what the line's registrations answered. No line is an answer of its own, not None: a
/// line ends its interrupt whatever its registrations answer, while a number with no line has
/// nobody to end it, so the caller has to know which of the two it was.
auto Domain::handle_irq(HIrqNum const source, Eoi const eoi) -> ustl::Option<IrqReturn> {
    auto *const line = line_by_source(source);
    if (!line) {
        return ustl::none();
    }

    return ustl::some(line->handle_irq(eoi));
}

auto Domain::is_kernel_owned(VIrqNum const id) -> bool {
    auto *const line = line_by_id(id);
    return line != nullptr && line->is_kernel_owned();
}

auto Domain::spurious_count(VIrqNum id) -> ustl::Option<u64> {
    auto const *const line = line_by_id(id);
    if (!line) {
        return ustl::none();
    }

    return ustl::some(line->spurious_count());
}

} // namespace ours::irq
