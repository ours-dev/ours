# repairs changes

## Title: 88 repair items that were already fixed are removed from docs/repairs (2026-12-25)

**Files**
- `docs/repairs/` — 88 items removed; 29 files that held nothing else are deleted; five items that were partly fixed are cut down to what is still open.
- `docs/development/debugging.md`, `docs/development/pitfalls/README.md`, `docs/design/260923/userspace-interface.md`, `.agents/skills/kernel-design/references/mm.md` — pointers to removed items now name a change record, or go with the claim that was no longer true.

**Symptom**
`docs/repairs/` is meant to list only what is not fixed, and it listed many things that were. A reader choosing what to repair could not trust an item without first checking it against the code.

**Cause**
Deleting an item is a step separate from fixing it. A change that fixed something on the way to another goal did not look for the item that described it.

**Change**
All 329 items were checked against the tree at `a4f863ca`. An item was removed only on positive evidence; one that could not be settled stayed. Item numbers are kept: nothing is renumbered.

Cut down, not removed:
- `260903/mm` 2: the `map_pages()` ignores `MapControl` half is gone; the kernel-address guard stays.
- `260903/mm` 6: only `dirty_pages()` and `write_back_*()` are still `Unimplemented`.
- `260903/mm` 11: only `VmAspace::clone()` and `MemCache::alias()` stay.
- `260903/kernel-time` 3: only the list that is pushed to and never walked stays.
- `260903/kernel-time` 8: only the switch between two real clock sources stays.

Removed ("run" means a build, boot or test showed it; "read" means the code showed it):

| Record | Item | Why it is gone | How |
|---|---|---|---|
| 260903/mm | 1. 页面仓库做完之后新暴露的几件（原第 1 条已修，见 `docs/changes/260903/mm.md` 第 7 节） | ~VmCowPages runs die() and the page list asserts empty; VmPageList::Node holds PAGE_FAN_OUT=16 entries (vm_page_list.hpp) | read |
| 260903/mm | 5. VMA 没有遍历能力 | VmArea::Enumerator walks mappings and areas (vm_area.hpp) | read |
| 260903/mm | 7. vmalloc 不存在 | init_vmm.cpp init_heap() calls heap::init_vmalloc() and vmalloc_self_test() | read |
| 260903/mm | 8. 回收只是骨架 | MemoryReclaimer::start() runs a reclaimer thread from an init hook; VmCowPages files pages into PageQueues (set_anonymous) | read |
| 260903/mm | 8b. `PageQueues` 上不了 host 单元测试 | kernel_test("page_queues") in kernel/tests covers the class in a regression run | read |
| 260903/mm | 11. 启动当前卡死在 `prof_init()` 的 `build_fde_index()`（交叉引用，不属 mm） | no prof_init/build_fde_index left in the tree; both images boot to the shell | read |
| 260903/scheduler | 1. 次级 CPU 没有自己的 `DpcRunner::init()` | init_dpc_runners() initialises every possible CPU's DpcRunner | read |
| 260903/scheduler | 2. `Scheduler::init()` 把每个调度器都记成 BSP | Scheduler::init(cpunum) records the CPU it is for | read |
| 260903/scheduler | 3. 抢占延后的一般规则没有接上（现在可以接了） | a Guard on a SpinLock must name an option, so none leaves preemption on by omission | read |
| 260903/scheduler | 5. `Driver::update_clock()` 的基准写错了 | Driver is gone; SchedClock::update_clock() only moves forward from the steady clock | read |
| 260903/scheduler | Fair 自身的问题（作者自留，不由助手改） | recenter() returns on zero weight, set_current() writes current_, the two hooks use the RunQueue passed in | read |
| 260903/task | 1. `Thread::spawn` 两个重载家族的参数顺序不一致 | only one order of Thread::spawn() is left; the template family is gone | read |
| 260903/thread-safety | 1. 根因一：Guard 和锁类对分析器不可见 — 已修 | marked fixed; its three ScopedGuard call sites are gone | read |
| 260903/thread-safety | 2. 根因二：`TA_REQUIRES(get_lock())` 和 `Guard guard{m_lock}` 对不上 — 已修 | marked fixed | read |
| 260903/thread-safety | 3. 注解方向写反或语义错（这些不是「漏」，是「错」） | all sub-items marked fixed | read |
| 260903/thread-safety | 4. `TA_GUARDED` 标了，但访问器没有 `TA_REQUIRES`（数量最多，需先做决定再补） | all sub-items marked fixed or settled | read |
| 260903/thread-safety | 5. 已确认正确、不用动的 | not an unfixed item: a list of annotations confirmed correct | read |
| 260903/x86-clock | 3. TSC 没有被当作时钟源，也没有 invariant-TSC 检测 | the TSC is a ClockSource when InvariantTsc is set (arch/x86/kernel/time/tsc.cpp) | read |
| 260903/x86-clock | 6. LAPIC 作为 tick 设备没有被实测验证 | every CPU runs the LAPIC (LVT) timer as its tick device on an 8-CPU boot | run |
| 260905/userabi | 3. `USER_ASPACE_RESTRICTED_SIZE` 没有使用者 | USER_ASPACE_RESTRICTED_SIZE sizes a process address space (process_dispatcher.cpp) | read |
| 260906/mm | 1. `VmArea::create_mapping()` 收下 `VmMapOption` 却从不理会 `Commit` | create_mapping() is private; the public map_vmo() handles MapOptions::Commit | read |
| 260906/mm | 2. `VmArea::map_with_vmo()` 把 VMO 偏移写死为 0 | map_with_vmo() is gone; map_vmo() takes vmo_ofs | read |
| 260906/object | 1. `KernelHandle::reset()` 调用了不存在的 `Dispatcher::on_zero()` | KernelHandle::reset() calls on_zero_handles() | read |
| 260908/heap | 2. 多核下 `vfree()` 之后其它 CPU 可能仍持有陈旧 TLB 表项 | ArchVmAspace::unmap() calls invalidate(), which shoots down other CPUs | read |
| 260908/sync | 1. `sync::Mutex` 在竞争时不排他：`acquire()` 丢掉了「没拿到锁」这个返回值 | Mutex::acquire() loops until held and parks in the wait queue | read |
| 260909/products | fake.obi 起不来：physboot 报 `Invalid kernel package: 4` | fake.obi boots through physboot to the user shell | run |
| 260909/task-sched | 1. `fair.cpp` 里有二十多处和 rr 一样的"运行队列取当前 CPU" | Fair takes its queue from the RunQueue it is handed | read |
| 260909/task-sched | 3. 线程一旦落地就不会再迁移 | Balancer::steal_work()/balance_if_due()/idle_cpu_for() move threads after placement | read |
| 260909/task-sched | 4. `Scheduler::reschedule(CpuNum)` 是个空壳 | Scheduler::reschedule(CpuNum) is gone | read |
| 260909/task-sched | 5. 跨 CPU 唤醒总是发 IPI，丢掉了刚算出来的抢占结论 | reschedule_targets() sends an IPI only when evaluate_preempt() says so or an idle CPU can take the thread | read |
| 260909/task | 1. `ktl::Name` 没有 `format()`，三处调用方各自摆弄裸缓冲区 | ktl::format_name() formats and terminates a name, and the call sites use it | read |
| 260909/x86-apic | 1. AP 的 LINT0 / LINT1 没有屏蔽 | init_apic_lint0() masks LINT0 on every CPU and LINT1 stays masked on the APs | read |
| 260910/ipi | 1. `IpiEvent::Interrupt` 两头都是空的 | IpiEvent::Interrupt has senders now and a stated use (make a CPU pass its trap exit) | read |
| 260910/task-sched | 1. `Context` 的三个 CPU 字段初值是 0，而所有读者都拿它和 `INVALID_CPU_NUM` 比 | no reader compares a CPU field with INVALID_CPU_NUM; Placement::State tells a thread never placed | read |
| 260912/mm-cpu-local | 1. `Dyn::allocate()` 持自旋锁跨 `grow()` | Dyn::allocate() drops m_lock around prepare_chunk() | read |
| 260917/kernel-task-sched | 3. `SchedParams::deadline` 无人写入，却是三个决策的输入 | SchedParams::deadline is gone; the wait queue orders by a finish computed from the weight | read |
| 260917/kernel-task-sched | 4. `Profile::recompute_effective_profile()` 声明而无定义 | recompute_effective_profile() is defined (scheduler_profiles.hpp) | read |
| 260917/kernel-task-sched | 6. 内核开不了 lockdep：两个运行期钩子从未实现 | both images build, link and boot with lockdep_enable=true | run |
| 260919/kernel-mm | 1. `map_physical()` 给每个保护区段都从同一个物理页重新开始 | map_physical() offsets each protection region from the mapping (first_offset) | read |
| 260919/x86-mm | 1. 没有 TLB shootdown，`m_active_cpus` 是个没人用的空壳 | TLB shootdown uses m_active_cpus (arch_vm_aspace.cpp, ArchVmAspace::invalidate()) | read |
| 260924/kernel-task | 4. `Thread::Current::tid()` 读的是 `%gs:0x70`，不是当前线程的 tid（已交接给独立会话） | Current::tid() reads Thread::Current::get()->tid(); PmNode::Current is gone | read |
| 260924/sync | 1. `Mutex` 没有析构函数，释放者放队列锁时 mutex 可能已被销毁 | ~Mutex() waits for the queue lock to be free | read |
| 260924/sync | 2. 递归获取 `Mutex` 静默死锁 | a debug assertion catches a recursive acquire | read |
| 260924/x86-mm | 1. NUMA 构建在 userboot 之前停住 | a four-node NUMA boot of both images passes (numa profile) | run |
| 260924/x86-mm | 3. 指向无内存节点的 CPU | CpuNodeMap::seed_from_firmware() places a CPU of a memory-less domain on the fallback node | read |
| 260926/mm | 2. `gktl::Counter` 的 `max()`/`min()` 是非原子的读-比较-写 | Counter::max()/min() are compare-exchange loops (counter.hpp) | read |
| 261002/mm | 1. A dead thread's kernel stack is never given back | ~Stack() destroys its sub-area through root_vma()->destroy_child(); stacks have a guard | read |
| 261002/x86-kernel | 2. The trampoline's GDT copy is placed by pointer arithmetic on the wrong type | data + 1 now, and the GDT copy needs no identity map of its own | read |
| 261004/comment-rule | 1. fair.hpp compares the Fair run queue's placement with another kernel's run queue | fair.hpp no longer compares itself with another kernel | read |
| 261004/kernel-irq | 2. The line lock L1 and the IO-APIC register lock LI have no lockdep class of their own: lockdep files them with every other spin lock | the line lock is IrqLineLock and the IO-APIC lock is IoApicLock, each its own lockdep class | read |
| 261004/loop | 1. Loop::run() frees a slot whose re-arm failed without telling the slot's callback | Loop::fail_rearm() tells the waiter through on_rearm_failed() | read |
| 261004/mm | 2. VmArea::protect() asks whether the area is alive before taking the lock | VmArea::protect() tests is_active() after taking the lock | read |
| 261005/pc-ps2 | 4. Three programs carry their own client of an ours.resource Get | the shell, pc-ps2 and routing_checks all call prot::resource::get() | read |
| 261007/x86-apic | 1. APIC calibration fails a boot when the host runs QEMU slowly, because its factor-of-two check takes host scheduling for a misprogrammed tick | calibration believes the clock source when the two disagree instead of failing the boot | read |
| 261009/x86-kernel | 1. A CPU exception in kernel mode stops that one CPU, silently, instead of panicking | panic_exception() ends in panic() | read |
| 261012/mm | 1. Reading a page nobody has written commits a zeroed page in the object, where Zircon reads zero without committing | require_read_page() answers an unpopulated offset of an ordinary node with the shared zero page | read |
| 261014/build | 1. `vendor/cxxopt`, `vendor/googletest` and `vendor/nlohmann_json` are uninitialised submodules whose directories hold files, and nothing says the files are the pinned ones | git submodule status shows the three vendor submodules initialised at their pins | run |
| 261023/mm | 3. A read of a hole in a node with no relatives commits a page | require_read_page() answers a standalone node's hole with the shared zero page | read |
| 261026/kernel-time | 1. After `tickreplace.test`, preemption on the CPU it used is late and uneven | Preempt passes twice after TickReplace in one boot, both on the last CPU | run |
| 261026/mm | 3. `MemSection::memmap()` returns a span with the wrong length | MemSection::memmap() span is gone from sparse_memmap.hpp | read |
| 261026/mm | 4. `INDEX_BITS` and `ENTRIES_PER_SECTION` disagree, so the section table is indexed past its end | INDEX_BITS = bit_width(ENTRIES_PER_TABLE - 1) | read |
| 261026/mm | 7. `gaf_to_allocation_control()` ignores its argument, so every allocation option is dead | gaf_to_allocation_control()/AllocationOptions are gone | read |
| 261026/mm | 8. `PmZone::Flags::BelowHighWmark` has no writer, so the watermark path is dead | PmZone computes m_watermarks and allocation checks them | read |
| 261026/mm | 10. `dump-frame` is registered as a kernel shell command and does nothing | dump-frame is no longer registered | read |
| 261028/logz4 | 1. A log line whose body exceeds 256 bytes panics the kernel | the body is formatted with vformat_to_n into a char pointer, which allocates nothing | read |
| 261028/mm | 4. `PmZone::find_frame()` is declared and never defined | PmZone::find_frame() is no longer declared | read |
| 261028/mm | 5. Three functions on the allocation path take parameters they never read | finish_allocation() and alloc_frames_postamble() are gone; the third was listed as scaffolding, not a defect | read |
| 261028/mm | 7. `mm::cpu_to_node()` is declared, never defined, and never called | cpu_to_node() is no longer declared | read |
| 261029/build | 1. A second ninja run after a full build redoes the image packaging, because the `*_dist` actions' depfiles are missing | a dry run after a full build no longer redoes the image packaging | run |
| 261029/ours-resource | 1. The README, the build file and the header comment describe three protocols, and the header declares five | system/lib/ours.resource is gone; prot/resource.hpp makes no count of protocols | read |
| 261029/ours-verify | 1. boot_check.py keeps its logs and boot directories under a name that two worktrees share | the log directory is named with a digest of the build directory | run |
| 261029/prebuilt | 1. Nothing in the tree says how to fill `prebuilt/`, so a new developer cannot run the build or the boot check | ./ours setup prebuilt fills prebuilt/ from build/prebuilt.json | read |
| 261030/kernel-time | 1. A one-CPU boot logs an error-level line, so `SMP=1 boot_check.py` fails | a one-CPU boot of both images passes | run |
| 261030/mm-pin | 1. `CommitOptions::Pin` and `commit_range_pinned()` say they pin and do not | CommitOptions::Pin and commit_range_pinned() are gone | read |
| 261030/mm | 1. Every page a `VmCowPages::Cursor` hands out takes its node's queue spinlock, whatever kind of page it is | mark_accessed() is a lock-free compare-exchange on the frame's generation | read |
| 261103/block-server | 1. A completion that ends a connection does not end it: `close_client`'s Close is discarded, and the freed entry can be reused while its slot is still armed | complete() marks the connection dead and its slot retires it | read |
| 261103/kernel-task-sched | 34. `preempt.test` fails when `tickreplace.test` ran before it | Preempt passes twice after TickReplace in one boot, both on the last CPU | run |
| 261103/kernel-task-sched | 41. A test reschedules while it holds its own PI lock | the test no longer reschedules under its PI lock | read |
| 261104/mm | 1. NUMA33 fails the first vmalloc mapping during its boot self-test | a NUMA=33 boot of both images passes (numa-truncated profile) | run |
| 261105/kernel-test-framework | 2. `kshell_run.py` reports a migrated test's old command name as a hang | the shell logs an error for an unknown command, so the runner reports it instead of waiting | read |
| 261112/mm | 1. A frame descriptor is only valid if its storage was zeroed first | allocate_array<T>() value-constructs every descriptor (f57d9afd); heap path also passes Gaf::Zero; the vflat model is a stub | read |
| 261114/kshell-word-cap | 1. A line past the console's 16-word cap truncates silently | CommandWords::split() refuses a line with too many words and dispatch() logs it | read |
| 261116/mm | 1. Every allocation that names no node takes the thread's resource spin lock to read its placement policy | thread_policy() skips the lock when the thread has no policy (has_policy()) | read |
| 261116/mm | 2. A contiguous run gives its surplus back one frame and one pressure observation at a time | alloc_frames_contiguous() frees its tail as maximal sub-blocks with one pressure observation | read |
| 261214/mm | 3. `PageQueues.FilesPagesByKindAndAgesThem` fails on a two-CPU machine now and then | page_queues_test.cpp asks about its own pages since 2026-12-24 (docs/changes/261224/mm.md) | read |
| 261216/kernel-task-sched | 1. Under round-robin, every wakeup sends the target CPU's running thread to the back of its queue | round-robin was removed; wakeups ask evaluate_preempt() | read |
| 261222/event-ring | 2. `uandle_mint` copies a handle that lacks `Rights::Duplicate` | HandleTable::mint() requires Rights::Duplicate for an unbadged mint | read |
| 261222/event-ring | 3. `uandle_revoke` asks for no right | uandle_revoke() goes through get_revocable(), which requires Rights::Destroy | read |

The removed `260903/thread-safety` item 5 was not a defect but a list worth keeping: after its item 1 the warnings on `TimerQueue` (`m_lock` and its `*_locked()` functions), `ClockSource::REGISTERED_SOURCES*`, `Dpc::Queue::m_list`, `Event`'s calls to `lock_for_notify_*` and `MemCache::GLOBAL_CACHES` all went away, so those annotations were right. The `TA_NO_THREAD_SAFETY_ANALYSIS` on the lambdas in `TimerQueue::with_queue_locked` and `Timer::cancel` is sound: the analysis cannot follow a callback boundary.

The notes under `260903/mm` item 8 about the page-queue runner threads describe `start_runners()` and its runners, which are no longer in the tree; aging is one thread started by `PageQueues::start_aging()`.

**Reference**
None, this repository's own rule (`docs/repairs/README.md`).

**Verification**
11 removals rest on something run: `./ours test` with `--smp 1`, the `numa` and `numa-truncated` profiles and a `lockdep_enable=true` build, both images passing each time; `Preempt.*` after `TickReplace.*` in one boot; a boot of `fake.obi`; and the items' own commands. The other 77 rest on reading the code, and no test was written for them.

**Deliberately not done**
No code is changed, so one code comment still names a removed item: `kernel/mm/include/ours/mm/alloc_state.hpp` (`261116/mm` item 1). `kernel/mm/vm_area.cpp` names `261002/mm` item 2, which was gone before this change; its file is now gone too. Dated records under `docs/perf`, `docs/design` and `.agents/tasks` keep their old paths. Items that are still true but use an old name (for example `261103/kernel-task-sched` 35, whose `set_cpu_node()` is now `CpuNodeMap::move()`) are not rewritten. `docs/repairs-20260830.md` is history and is left alone.

**How it was found**
None.

**The user's prediction**
None.

**Three questions you should be able to answer**
1. Why does an item stay when nobody can tell whether it is fixed?
2. Why are the remaining items not renumbered?
3. Which of these removals would a later regression bring back without any test failing?
