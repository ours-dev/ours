# task-sched —— 待修项（2026-09-10）

## 1. `Context` 的三个 CPU 字段初值是 0，而所有读者都拿它和 `INVALID_CPU_NUM` 比

**严重程度**：中。它让"还没分配 CPU"和"在 CPU 0 上"变成同一个答案。

`kernel/include/ours/task/sched/context.hpp` 的构造函数：

```cpp
, m_last_cpu()      // = 0
, m_placement()     // cpu = 0
, m_wake_cpu()      // = 0
```

而两个读者是这么写的：

- `Scheduler::Pi::common()`：`if (auto const which_cpu = context.curr_cpu(); which_cpu != INVALID_CPU_NUM)`
- `Scheduler::select_target_cpu()`：`last_cpu == INVALID_CPU_NUM ? Cpu::id() : last_cpu`

意图很清楚，初值写错了。

**为什么没有顺手改**：实测过，改成 `INVALID_CPU_NUM` 会**同时打开三条在这棵树里
从未执行过的分支**，而其中 `Pi::common()` 的 else 臂当场解空指针
（`wq->get_lock().assert_held()` 一线，四核引导上 `rdi=0x88`）。也就是说这三条分支
从来没有被验证过，改初值等于一次性把它们全部启用。这是一次独立的改动，
要连着那三条分支一起做、一起验证。

同一条里还有：`Placement` 的 CPU 在线程**出队**（park/sleep/dead）时没有被清掉，
所以一个阻塞在等待队列上的线程仍然记着最后拥有它的那颗 CPU。按
"哪颗 CPU 的调度器拥有我"的语义那是错的，但清掉它会走进同样那几条分支。
