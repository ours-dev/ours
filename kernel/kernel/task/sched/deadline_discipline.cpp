/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#include <ours/task/thread.hpp>

#include <kernel/kernel/task/sched/deadline_cbs.hpp>
#include <kernel/kernel/task/sched/discipline.hpp>

namespace ours::task::sched {
namespace {
    class DeadlineDiscipline final: public Discipline {
      public:
        constexpr DeadlineDiscipline() : Discipline(true) {}

        auto update_thread_pi(Thread &target, PiUpdate const &update) const -> void override {
            auto &ctx = state_of(target);
            auto &dl = deadline_of(ctx);
            auto const &new_ep = effective_of(ctx);
            bool const is_sink = !target.waiter_state().is_queued_owned();

            switch (update.kind) {
                case PiUpdate::Kind::BaseChanged:
                    cbs_base_changed(dl, update.old_ep, new_ep, update.at, update.was_active,
                                     is_sink);
                    return;

                case PiUpdate::Kind::UpstreamChanged: {
                    DEBUG_ASSERT(update.upstream != nullptr);
                    auto const &up_ctx = state_of(*update.upstream);
                    auto const &up_dl = deadline_of(up_ctx);
                    auto const up_finish =
                        effective_of(up_ctx).discipline == DisciplineKind::Deadline &&
                                up_dl.finish_time > SchedTime{0}
                            ? up_dl.finish_time
                            : SchedTime::max();
                    cbs_upstream_changed(dl, update.old_ep, new_ep, update.at, update.was_active,
                                         is_sink, up_finish);
                    return;
                }

                case PiUpdate::Kind::Joined: {
                    auto up_snap =
                        SinkSnapshot{.lag = SchedDuration{0}, .finish = update.hint_finish};
                    if (update.upstream != nullptr) {
                        auto const &up_ctx = state_of(*update.upstream);
                        up_snap = read_thread_cbs(deadline_of(up_ctx), effective_of(up_ctx),
                                                  update.at, is_active(up_ctx));
                    }
                    cbs_edge_joined(dl, update.old_ep, new_ep, update.at, update.was_active,
                                    is_sink, up_snap);
                    return;
                }

                case PiUpdate::Kind::Split: {
                    DeadlineDynamicState *up_dl = nullptr;
                    EffectiveProfile const *up_ep = nullptr;
                    if (update.split_upstream != nullptr) {
                        auto &up_ctx = state_of(*update.split_upstream);
                        up_dl = &deadline_of(up_ctx);
                        up_ep = &effective_of(up_ctx);
                    }
                    cbs_edge_split(dl, update.old_ep, new_ep, update.at, update.was_active, is_sink,
                                   up_dl, up_ep);
                    return;
                }
            }
        }
    };

    constexpr DeadlineDiscipline DEADLINE_DISCIPLINE{};
} // namespace

auto deadline_discipline() -> Discipline const & {
    return DEADLINE_DISCIPLINE;
}

} // namespace ours::task::sched
