# x86-mm 待修项（2026-09-24）

## 2. SRAT 的 CPU 绑定把条目顺序当 CPU 号

`srat.cpp` 的 `bind_node_to_cpu()` 用遍历 SRAT 时的计数 `count` 作为 `CpuNum`。
CPU 号是 MADT 解析时 `assign_cpunum_for_apic()` 按 APIC ID 分配的，两者只在
"SRAT 与 MADT 以同样顺序列出 CPU"时一致——QEMU 恰好如此，真机不保证。

改法照 Linux：SRAT 阶段只记 `apicid → node`（`__apicid_to_node[]`），MADT 分好号之后
在 `claim_possible_cpus()` 那个位置（Linux `init_cpu_to_node()`）按 `cpu → apicid → node`
写 `set_nid_early()`。顺带把同文件里无人读的 `apicids[]`/`cpus[]` 静态数组的用途落实。
