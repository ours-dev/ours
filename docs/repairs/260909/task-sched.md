# task-sched —— 待修项（2026-09-09）

四核引导已经通了（见 `docs/changes/260909/task-sched.md`），下面是这一轮里看见但没有修的。

## 2. `Runtime::total_expected_runtime` 现在一个读者都没有了

**严重程度**：低。

`kernel/include/ours/task/sched/runtime.hpp:77`。它本来只有
`Scheduler::select_target_cpu()` 里的两处读、零处写；今天负载指标换成
`num_queued_threads` 之后，它读也没有了。

按本仓库的惯例（没有调用者的东西可能是还没长出来的脚手架），没有删。
要么让某个纪律真的去维护它、然后把负载指标换回来（那比队列深度更准），
要么确认它是废弃的再删。

## 6. `Runtime` 的可变字段没有锁注解

**严重程度**：中。

`kernel/include/ours/task/sched/runtime.hpp` 里的 `curr_thread`、`prev_thread`、
`next_thread`、`num_queued_threads`、`total_weight`、`curr_started_time`、`driver`
都由 `rqlock` 保护，但没有 `TA_GUARDED(rqlock)`；`Scheduler::unpark_preempt()` 也没有
`TA_REQUIRES(get_lock())`——它读的是**远程** CPU 的 `m_runtime.curr_thread`，
安全性完全依赖唯一的调用者恰好持着那把锁。

删掉的那两条 `which_cpu == Cpu::id()` 断言，本来想表达的就是"这里有个不变量"，
只是表达错了对象。正确的不变量是"调用者持有**目标**的运行队列锁"，
而这个不变量是可以被静态检查的。

**怎么修**：给 `Runtime` 的可变字段加 `TA_GUARDED(rqlock)`，给 `unpark_preempt()` 加
`TA_REQUIRES(get_lock())`。规则写在数据上一次，胜过在每个函数上写一遍。
副作用是 `select_target_cpu()` 里那次**故意不加锁**的 `num_runnable()` 读会被标出来，
需要显式写成一次带注解的豁免——那正是它应该有的样子，而不是靠一段注释。

**没有顺手改的原因**：会连锁到 `Scheduler` 的一大片方法和两个纪律，超出这次清理的范围。
