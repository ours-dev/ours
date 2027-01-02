/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#include <kernel/kernel/task/sched/discipline.hpp>

namespace ours::task::sched {

auto Discipline::of(DisciplineKind const kind) -> Discipline const & {
    switch (kind) {
        case DisciplineKind::Normal:
            return fair_discipline();
        case DisciplineKind::Deadline:
            return deadline_discipline();
        case DisciplineKind::Count:
            break;
    }
    DEBUG_ASSERT(false, "invalid DisciplineKind");
    return fair_discipline();
}

} // namespace ours::task::sched
