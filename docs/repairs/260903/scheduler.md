# 调度器 — 待修

按严重程度排。已修的从这里删掉，改动记录在 `docs/changes/260903/scheduler.md`（第 1–27 条）。

---

## 4. 中断里睡眠没有断言

`IrqNestedCounter` / `NmiNestedCounter` 已删（`docs/changes/260924/kernel-task.md` 末两条），
进中断的禁用计数由 `handle_irq_preamble()` 抬起。剩下的是：

Zircon `int_handler_start()` 还会 `arch_set_blocking_disallowed(true)`，可能睡眠的锁
（`Mutex::Acquire()`、`BrwLock`、user-copy）断言它为假。ours 没有等价断言；可以用
`irq::current_frame() != nullptr` 当信号，但 ours 的 #PF 在前导/尾声之间、关中断关抢占地处理，
得先像 `Zircon x86_pfe_handler()` 那样在缺页路径里放开，否则断言会打在缺页上。
