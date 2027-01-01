# kernel/task 待修项（2026-09-26）

按严重程度排。本文件只收 2026-09-26 per-CPU 访问审计新发现的条目；
`WaitQueue::unpark_thread` 对 PI 锁重复加锁、`Thread::Current::tid()` 读错地址两条早已记在
`docs/repairs/260924/kernel-task.md`（2、4 条），不在这里重复。

## 3. 中断收尾不看被打断现场的 IF，只开 IrqSave 的自旋锁临界区里发生同步异常时可能被抢占

**现象**：潜伏。需要在 `Guard<SpinLock, IrqSave>` 的临界区里触发一个会返回的同步异常
（内核 `#PF` 被解决、`#BP`、`#DB`），并且该临界区里刚好设了本地调度请求。

**原因**：`irq::leave_trap()`（`kernel/kernel/irq/entry.cpp`）只看
`PreemptionState::should_preempt()`，不看被打断的 `frame` 里的 IF。
只用 `IrqSave`（不带 `PreemptDisable`）的临界区里抢占计数是 0、中断关着，可屏蔽中断进不来，
但同步异常能进来；如果临界区里的唤醒（`reschedule_mask()`，`scheduler.cpp:293-322`）设了本地
挂起位，异常收尾就会在持着自旋锁的情况下 `Thread::Current::preempt()`。

**照谁改**：Linux `irqentry_exit()` 只在 `!regs_irqs_disabled(regs)` 时才考虑
`preempt_schedule_irq()`（`kernel/entry/common.c`）。这里在 `arch_handle_exception()`
（`faults.cpp:433`）或 postamble 里加上「被打断时中断是开着的」这个条件。

## 5. `CpuStopper` 的 `stop_cpus` 只等到第一个 CPU 完成就返回，且不加锁重写别的 CPU 仍在队列里的节点

**现象**：潜伏，当前不可达：`CpuStopper` 没有任何外部调用者，per-CPU 的 `CpuStopper` 没人初始化，
`worker_thread` 也没被 spawn。

**原因**（`kernel/kernel/task/cpu_stopper.cpp`）：
- `num_todo = cpus.count()`（:38）从不递减，worker 每完成一个就 signal（:140-143），于是
  `stop_cpus` 在第一个 CPU 完成后就返回、放掉 `STOP_CPUS_MUTEX`；后面的 worker 往已经死掉的
  栈帧上写 `done->retval` 和 completion。
- :106 的 `std::construct_at(&stopper.m_stop_work, ...)` 不拿 `stopper.m_lock` 就重写一个可能还挂在
  那个 CPU `m_works` 链上的节点（连链表钩子一起）。
- `stop_cpus_nowait` 分配了 `works` 然后不用（:64-69，泄漏），也不拿互斥锁。

与抢占无关：`Current::get(cpu)` 显式指定 CPU，调用者被迁走也不影响；:101 的
`AutoPreemptDisabler` 其实可以去掉。

**照谁改**：Linux `stop_cpus()`/`__stop_cpus()`（`kernel/stop_machine.c`）用
`cpu_stop_done` 的 `nr_todo` 原子计数，每个 worker `cpu_stop_signal_done()` 递减到 0 才
`complete()`；入队在 `cpu_stopper.lock` 下做（`cpu_stop_queue_work()`）。

**来源**：以上各条均出自 2026-09-26 per-CPU 访问审计，已对照代码复核。
