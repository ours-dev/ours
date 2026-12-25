# kernel/task/sched 待修项（2026-09-17）

## 5. `Timeslice::evaluate()` 定义在错误的翻译单元

`Timeslice` 声明在 `context.hpp:250`，`evaluate()` 却定义在
`kernel/kernel/task/sched/scheduler.cpp:1042`，函数体是 `return false;`。

纯位置问题，无行为影响。顺带：`Timeslice::m_extension` 全树零写入，所以
`has_timelice_extension()` 和 `is_custom_timeslice()` 永远返回 false，整套 extension
机制目前是惰性的（按存根规矩保留）。同处还有一个拼写失配：`has_timelice_extension`
少了一个 `s`。
