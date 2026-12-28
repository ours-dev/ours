// Read in front of every expression lldb evaluates (target.expr-prefix, set by
// lldb_ours.py), so that `$current`, `$sched` and `$cpu` mean the selected
// thread's CPU at the moment they are used. Macros over registers rather than
// lldb variables, which a QEMU gdbstub leaves unwritable once declared.
//
// The CPU's per-CPU offset is in %gs, except in ring 3, where the entry paths'
// `swapgs` has parked it in IA32_KERNEL_GS_BASE. It is 0 before the CPU has its
// unit: $cpu is then -1, and $current and $sched point at a non-canonical
// address, so that a field read through them is an error. Null would not be:
// early in the boot address 0 is mapped, and reads as plausible numbers.
#define $none_ 0xdead000000000000UL
#define $gs_ (($cs & 3) ? $k_gs_base : $gs_base)
#define $per_cpu_(variable) ((unsigned long)&(variable) + $gs_)
#define $current                                                                                   \
    ($gs_ ? *(ours::task::Thread **)$per_cpu_(                                                     \
                ours::mm::CpuLocal::Current<ours::task::Thread *>::CURRENT_INSTANCE)               \
          : (ours::task::Thread *)$none_)
#define $sched                                                                                     \
    ($gs_ ? (ours::task::Scheduler *)$per_cpu_(                                                    \
                ours::mm::CpuLocal::Current<ours::task::Scheduler>::CURRENT_INSTANCE)              \
          : (ours::task::Scheduler *)$none_)
#define $cpu ($gs_ ? (int)*(ours::CpuNum *)$per_cpu_(ours::mm::CpuLocal::CURRENT_CPUNUM) : -1)
