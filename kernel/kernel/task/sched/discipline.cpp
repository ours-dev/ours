/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#include <kernel/kernel/task/sched/discipline.hpp>

namespace ours::task::sched {
namespace {
    /// Default no-op policy used by disciplines without dynamic PI state (`DisciplineKind::Normal`).
    class DefaultDiscipline final: public Discipline {
      public:
        constexpr DefaultDiscipline() : Discipline(false) {}
    };

    constexpr DefaultDiscipline NORMAL_DISCIPLINE{};
} // namespace

auto Discipline::of(DisciplineKind const kind) -> Discipline const & {
    switch (kind) {
        case DisciplineKind::Normal:
            return NORMAL_DISCIPLINE;
        case DisciplineKind::Deadline:
            return deadline_discipline();
        case DisciplineKind::Count:
            break;
    }
    DEBUG_ASSERT(false, "invalid DisciplineKind");
    return NORMAL_DISCIPLINE;
}

} // namespace ours::task::sched
