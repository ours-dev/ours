# condense-comments: running status

**Date**: 2026-12-18

## Method

`cm.py` (kept in the session scratchpad, not in the tree) lists each comment group of a file with the line that follows it, and applies a rewrite only after proving the code is unchanged: comments stripped and whitespace collapsed, the file before against after. It refuses files with uncommitted edits.

## Done

Every non-test C++ file under `kernel/`, `system/`, `benches/` and `examples/` except the ones listed below. `tools/` holds no C++ with comments to condense.

## Skipped: uncommitted edits from other sessions

Retry these once their owners have committed: run the same listing over each file, rewrite only the groups that carry history, narration, other-system comparisons, discouraging wording or bug stories, and check the code is unchanged before committing.

- `benches/kernel/include/bench/run.hpp`
- `benches/kernel/lib/arch/mirror_walks.hpp`
- `benches/kernel/lib/arch/page_walk_bench.cpp`
- `benches/kernel/mm/large_page_bench.cpp`
- `benches/kernel/mm/tlb_shootdown_bench.cpp`
- `benches/kernel/mm/vma_walk_bench.cpp`
- `benches/kernel/sched/inversion_bench.cpp`
- `benches/kernel/sched/steal_bench.cpp`
- `benches/kernel/sched/switch_bench.cpp`
- `benches/kernel/time/preemption_deadline_bench.cpp`
- `benches/system/lib/loop/loop_dispatch_bench.cpp`
- `examples/echo/echo_server.cpp`
- `examples/echo/protocol/include/ours_examples_echo/ours_examples_echo.hpp`
- `examples/files/files_server.cpp`
- `examples/hello/protocol/include/ours_examples_hello/ours_examples_hello.hpp`
- `examples/profile/profile.cpp`
- `kernel/arch/x86/apic/io_apic.cpp`
- `kernel/arch/x86/apic/local_apic.cpp`
- `kernel/arch/x86/kernel/bootstrap.cpp`
- `kernel/arch/x86/kernel/include/ours/arch/hpet_regs.hpp`
- `kernel/arch/x86/kernel/include/ours/arch/x86/bootstrap.hpp`
- `kernel/arch/x86/kernel/include/ours/arch/x86/page_table.hpp`
- `kernel/arch/x86/kernel/init.cpp`
- `kernel/arch/x86/kernel/mp.cpp`
- `kernel/arch/x86/kernel/task/thread.cpp`
- `kernel/arch/x86/kernel/time/hpet.cpp`
- `kernel/arch/x86/mm/arch_vm_aspace.cpp`
- `kernel/arch/x86/mm/fault.cpp`
- `kernel/arch/x86/mm/mmu.cpp`
- `kernel/arch/x86/mm/srat.cpp`
- `kernel/arch/x86/phys/aspace.cpp`
- `kernel/commands/cpu.cpp`
- `kernel/commands/idle.cpp`
- `kernel/commands/steal_policy.cpp`
- `kernel/include/ours/panic.hpp`
- `kernel/include/ours/task/fair.hpp`
- `kernel/include/ours/task/run_queue.hpp`
- `kernel/include/ours/task/schedule.hpp`
- `kernel/include/ours/task/scheduler.hpp`
- `kernel/include/ours/task/scheduler_state.hpp`
- `kernel/include/ours/task/wait_queue_base.hpp`
- `kernel/include/ours/time/timer.hpp`
- `kernel/kernel/sync/mutex.cpp`
- `kernel/kernel/sync/rwlock.cpp`
- `kernel/kernel/task/fair.cpp`
- `kernel/kernel/task/owned_wait_queue.cpp`
- `kernel/kernel/task/scheduler.cpp`
- `kernel/kernel/task/scheduler_pi.cpp`
- `kernel/kernel/task/thread.cpp`
- `kernel/kernel/task/wait_queue_base.cpp`
- `kernel/kernel/time/clock_event_device.cpp`
- `kernel/kernel/time/tick_broadcast.cpp`
- `kernel/kernel/time/tick_device.cpp`
- `kernel/lib/arch/include/arch/asm.hpp`
- `kernel/lib/code_patching/include/lib/code_patching/asm.hpp`
- `kernel/lib/heap/src/kmalloc.cpp`
- `kernel/lib/kconcurrent/include/kconcurrent/chain_lock_transaction.hpp`
- `kernel/lib/ktest/include/ktest/fixture.hpp`
- `kernel/lib/ktest/include/ktest/instantiate.hpp`
- `kernel/lib/obi/cli/modify.cpp`
- `kernel/lib/obi/cli/pack.cpp`
- `kernel/lib/obi/include/obi/package_builder.hpp`
- `kernel/lib/sampler/cli/main.cpp`
- `kernel/lib/syscall/src/object.cpp`
- `kernel/lib/syscall/src/process.cpp`
- `kernel/lib/syscall/src/task.cpp`
- `kernel/mm/include/ours/mm/object_cache.hpp`
- `kernel/mm/include/ours/mm/pm_frame.hpp`
- `kernel/mm/object_cache.cpp`
- `kernel/mm/vm_area.cpp`
- `kernel/mm/vm_aspace.cpp`
- `kernel/mm/vm_cow_pages.cpp`
- `kernel/mm/vm_mapping.cpp`
- `kernel/object/include/ours/object/process_dispatcher.hpp`
- `kernel/object/include/ours/object/suspend_token_dispatcher.hpp`
- `kernel/object/process_dispatcher.cpp`
- `kernel/object/thread_dispatcher.cpp`
- `kernel/object/vma_dispatcher.cpp`
- `kernel/platform/pc/interrupt.cpp`
- `kernel/platform/pc/pic.cpp`
- `kernel/top/crash_record.cpp`
- `kernel/top/main.cpp`
- `system/lib/component/include/component/format.hpp`
- `system/lib/eftl/include/eftl/elf/relocations.hpp`
- `system/lib/ioservice/include/ioservice/loop_server.hpp`
- `system/lib/launch/src/bootfs.cpp`
- `system/lib/ort/include/ort/startup_handles.hpp`
- `system/lib/profdata/include/profdata/profdata.hpp`
- `system/lib/profdata/src/profdata.cpp`
- `system/lib/profdata/src/runtime.cpp`
- `system/lib/protocols/include/prot/fshost.hpp`
- `system/lib/ustl/include/ustl/box.hpp`
- `system/lib/ustl/include/ustl/option.hpp`
- `system/lib/ustl/include/ustl/rc.hpp`
- `system/lib/virtio/include/virtio/virtio.hpp`
- `system/public/ours/object.hpp`
- `system/public/ours/vmo.hpp`
- `system/service/btreefs/btreefs.cpp`
