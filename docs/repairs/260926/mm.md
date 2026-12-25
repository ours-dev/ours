# kernel/mm 待修项（2026-09-26）

## 1. 没有「取当前 CPU 时抢占必须已关」的调试检查

**现象**：所有在开着抢占时取 `current_cpu()`/`access()`/`PerCpu::ref_mut()` 并继续使用结果的地方，
今天都不会被任何断言发现。

**原因**：`CpuLocal::current_cpu()`、`access()`、`with_current()`、`PerCpu::ptr_mut()/ref_mut()`、
`Current<T>::get()` 都只检查 handle/unit 有效，不检查抢占或中断状态（`cpu_local.hpp`）。

**照谁改**：Linux `debug_smp_processor_id()` → `check_preemption_disabled()`
（`lib/smp_processor_id.c`）：抢占开着、中断开着、又没有绑死在单个 CPU 上时报警；
`raw_smp_processor_id()` 是明确不要检查时的出口。这里应在调用点逐个换成 `CpuLocal::Pinned`
（或确认属于「在哪个 CPU 读都一样」的一类、改用 `read()`）之后，再给这些接口加检查，
并留一个 raw 版本；先加检查会在大量现有路径上直接触发。
