# x86-apic —— 待修项（2026-09-09）

## 2. `XApic` 是一个全局单例，字段里存着 MMIO 基址

`kernel/arch/x86/lib/arch/include/arch/x86/apic/xapic.hpp` 的 `XApic` 只有一个实例
（`XAPIC_STORAGE`），所有 CPU 共用。这在 xAPIC 下**是对的**——每颗 CPU 的 local APIC
都映射在同一个物理地址 0xFEE00000 上，读写自然落到自己那一份（`init_local_apic()` 的
注释已经说明了）。

记在这里只是因为它容易被误读成 per-CPU 状态：`XApic` 里除了 `mmio_base_` 不该再长出
任何 per-CPU 字段，否则四颗 CPU 会共享它。x2APIC 打开之后（`X2APIC_ENABLED`）
访问方式变成 MSR，这个类还没有对应的分支。

（第 3、4 条已于 2026-09-10 修掉：多播改成一次批量发送，
以及带上界的 ICR 等待 —— 见 `docs/changes/260910/ipi.md`。）
