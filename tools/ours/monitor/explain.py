"""What each number of the page is called and means, for a reader who does not
know the kernel's own words for it."""
from __future__ import annotations

# name: (what it is called, what it says)
COUNTERS = {
    "irq.interrupts": ("中断次数", "设备或时钟打断 CPU 的次数。"),
    "syscall.calls": ("系统调用次数", "用户程序请内核做事的次数。"),

    "schedule.context_switches": ("上下文切换次数", "CPU 从一个线程换到另一个线程的次数。"),
    "schedule.kept": ("调度后没换人", "调度器看了一遍，决定继续跑原来那个线程。"),
    "schedule.idle_past": ("切到空闲", "没有线程可跑，CPU 换到空闲线程的次数。"),
    "schedule.preempt_past": ("被抢占", "线程还想接着跑，CPU 却被收走的次数。"),
    "schedule.yield_past": ("指名让出", "线程把 CPU 让给它指定的那个线程的次数。普通的让出不算。"),
    "schedule.steal_looks": ("找活干的次数", "空闲的 CPU 去看别的 CPU 有没有多余线程的次数。"),
    "schedule.steals": ("拉来的线程数", "从别的 CPU 拉过来运行的线程数。"),
    "schedule.steal_ns": ("找活干花的时间", "空闲 CPU 找可拉线程一共花的时间，单位纳秒。"),
    "schedule.steal_max_ns": ("最久的一次找活", "单次找可拉线程花的最长时间，单位纳秒，只会变大。"),
    "schedule.profile_reschedules": ("改优先级引起的调度", "线程的优先级或权重变了，因此重新调度的次数。"),
    "ipi.resched_sends": ("催别的 CPU 调度", "一个 CPU 通知另一个 CPU 重新调度的次数。"),
    "idle.halts": ("进入休眠次数", "CPU 没事可做、停下来等中断的次数。"),
    "idle.monitor_wakes": ("免中断唤醒", "休眠的 CPU 靠监视一块内存醒来、省掉一次中断的次数。"),

    "thread.spawn": ("内核线程创建", "内核创建线程的次数，包括用户程序的线程。"),
    "thread.join": ("内核线程回收", "等一个线程结束并收走它的次数。"),
    "thread.resume": ("线程开始运行", "让一个线程开始或继续运行的次数。"),
    "thread.suspend": ("线程被挂起", "线程按要求真的停下来的次数，只提要求不算。"),
    "thread.destroy": ("内核线程销毁", "线程占的内存被收回的次数。"),

    "mem.page_faults": ("缺页次数", "访问的内存还没准备好，由内核当场补上的次数。"),
    "mem.tlb.shootdowns": ("地址缓存作废次数", "内存映射变了，通知各 CPU 丢掉旧地址翻译的次数。"),
    "mem.tlb.shootdown_ns": ("地址缓存作废耗时", "等各 CPU 都丢掉旧翻译一共花的时间，单位纳秒。"),
    "mem.object_cache.allocate.fast_path": ("小对象快速分配", "在本 CPU 的缓存里直接拿到小对象的次数。"),
    "mem.object_cache.allocate.slow_path": ("小对象慢速分配", "本 CPU 缓存空了，要加锁去补货的次数。"),
    "mem.object_cache.allocate.harvested": ("收回别的 CPU 归还的小对象",
                                            "慢速分配里，从本 CPU 那块内存里收回别的 CPU 还来的对象的次数。"),
    "mem.object_cache.allocate.partial_slab": ("从半满的内存块补货",
                                               "慢速分配里，取一块还有空位的内存来补货的次数。"),
    "mem.object_cache.allocate.new_slab": ("为小对象新开内存块",
                                           "慢速分配里，向页分配器要一块新内存的次数，最慢。"),
    "mem.object_cache.free.fast_path": ("小对象快速归还", "直接还到本 CPU 缓存的次数。"),
    "mem.object_cache.free.slow_path": ("小对象慢速归还", "归还时要走较慢路径的次数。"),
    "pm.node.local.hit": ("本地内存分配", "物理页来自离本 CPU 近的内存。"),
    "pm.node.local.miss": ("远处内存分配", "近处没有，物理页来自别的 CPU 那边的内存。"),
    "pm.zone.relief": ("内存缓过来", "内存紧张之后又回到够用的次数。"),

    "dispatcher.process.create": ("创建进程", "创建的进程数。"),
    "dispatcher.process.destroy": ("销毁进程", "销毁的进程数。"),
    "dispatcher.thread.spawn": ("创建线程对象", "用户程序创建的线程数。"),
    "dispatcher.thread.destroy": ("销毁线程对象", "用户程序的线程被销毁的次数。"),
    "dispatcher.vma.create": ("创建地址区域", "在进程地址空间里划出一段区域的次数。"),
    "dispatcher.vma.destroy": ("销毁地址区域", "地址区域被收回的次数。"),
    "dispatcher.vmo.create": ("创建内存对象", "创建 VMO（一块可映射、可共享的内存）的次数。"),
    "dispatcher.vmo.destroy": ("销毁内存对象", "VMO 被收回的次数。"),
    "dispatcher.channel.create": ("创建通道", "创建进程间消息通道的次数。"),
    "dispatcher.port.create": ("创建端口", "创建端口（用来等多件事）的次数。"),
    "channel.messages": ("通道消息数", "进程之间经通道发出的消息数。"),
    "channel.bytes": ("通道字节数", "进程之间经通道发出的字节数。"),
    "port.packets": ("端口通知数", "投递到端口的通知数。"),
    "port.observer.torn_down": ("取消等待", "对象被关闭，端口上对它的等待随之取消的次数。"),
    "port.observer.yielded_to_tear_down": ("让路给取消", "投递通知时撞上取消，把清理让给对方的次数。"),
    "object.handle.arena_exhausted": ("句柄用完", "句柄表满了、分配失败的次数。应该一直是 0。"),

    "timer.queue.runs": ("处理到期定时器", "检查并处理到期定时器的次数。"),
    "timer.queue.programs": ("设置时钟硬件", "告诉时钟硬件下次什么时候响的次数。"),
    "timer.queue.program_refused": ("设置时钟失败", "时钟硬件没有接受设置的次数。应该一直是 0。"),
    "timer.queue.preemption_deadline_sets": ("设置时间片", "给正在运行的线程定下时间片终点的次数。"),
    "timer.queue.preemption_deadlines_passed": ("时间片用完", "线程用完时间片的次数。"),
    "timer.queue.held_passes": ("处理定时器的趟数", "有统计耗时的定时器处理次数。"),
    "timer.queue.held_off_ns": ("定时器占用时间", "处理定时器时挡住别的事一共多久，单位纳秒。"),
    "tick.broadcast.program_refused": ("设置共用时钟失败", "所有 CPU 共用的时钟没有接受设置的次数。应该一直是 0。"),
    "tick.broadcast.ipi_sent": ("替别人叫醒", "代替休眠的 CPU 收到时钟、再去叫醒它的次数。"),

    "sync.mutex.contended": ("等互斥锁的次数", "想拿互斥锁时锁正被别人拿着的次数。"),
    "sync.mutex.wait_ns": ("等互斥锁的时间", "所有线程等互斥锁一共花的时间，单位纳秒。"),
    "sync.rwlock.contended": ("等读写锁的次数", "没有马上拿到读写锁的次数。"),
    "sync.rwlock.wait_ns": ("等读写锁的时间", "所有线程等读写锁一共花的时间，单位纳秒。"),
    "sync.spinlock.num_held": ("拿着的自旋锁", "这一刻各 CPU 拿着的自旋锁数。"),
    "kernel.pi.adjustment.promotions": ("临时提高优先级", "低优先级线程拿着别人要的锁，因此被临时提高优先级的次数。"),
    "kernel.pi.adjustment.demotions": ("恢复优先级", "放开锁以后，优先级被还原的次数。"),
    "kernel.pi.adjustment.base_profile_overrided": ("临时优先级盖过自己的", "借来的优先级高过线程自己优先级的次数。"),
}

# By the title a metric has in catalogue.py, which speaks as the kernel does.
METRICS = {
    "每次偷任务查找拉到的线程":
        ("每次找活拉来几个线程", "空闲 CPU 每找一次活，平均拉来几个线程。接近 0 说明多半白找。"),
    "每次偷任务查找耗时":
        ("找一次活多久", "空闲 CPU 找一次活要多久。"),
    "偷任务耗时占比":
        ("找活占的时间", "找活这件事占了 CPU 多少时间。"),
    "总调度速率":
        ("调度决定", "调度器每秒做多少次决定，不管最后换没换线程。"),
    "IPI 发送速率":
        ("CPU 互相通知", "CPU 之间每秒互相通知多少次。"),
    "本地节点命中率":
        ("就近拿到的内存", "物理页有多少来自离本 CPU 近的内存，越高越好。"),
    "页分配带宽":
        ("物理内存分配", "每秒分出去多少物理内存。"),
    "对象缓存分配快路径命中率":
        ("小对象分配，不用加锁的", "拿小对象时有多少次不用加锁，越高越好。"),
    "对象缓存释放快路径命中率":
        ("小对象归还，不走慢路的", "还小对象时有多少次不用走慢路，越高越好。"),
    "每次 TLB 失效多久":
        ("改一次映射等多久", "改一次内存映射，要等多久各 CPU 才都丢掉旧地址翻译。"),
    "TLB 失效耗时占比":
        ("改映射占的时间", "等地址翻译作废占了 CPU 多少时间。"),
    "存活进程":
        ("进程", "现在有多少个进程。"),
    "存活线程对象":
        ("用户线程", "现在有多少个用户线程。一直涨说明有人没回收。"),
    "存活 VMO":
        ("内存对象（VMO）", "现在有多少块内存对象。一直涨说明有人没释放。"),
    "存活 VMA":
        ("地址区域（VMA）", "现在有多少段地址区域。"),
    "平均消息大小":
        ("消息平均多大", "每条通道消息平均多少字节。"),
    "定时器每次推迟时长":
        ("处理一趟定时器多久", "处理一趟定时器会挡住别的事多久。"),
    "定时器推迟耗时占比":
        ("处理定时器占的时间", "处理定时器占了 CPU 多少时间。"),
    "定时器重编程比":
        ("每趟定时器设几次时钟", "每处理一趟定时器，要设置几次时钟硬件。"),
    "线程等锁的总时间":
        ("等锁的总时间", "每秒里所有线程加起来等了多久的锁。很多线程一起等，可以超过 1000。"),
    "每次等互斥锁多久":
        ("等一次互斥锁多久", "拿不到互斥锁时平均要等多久。"),
    "每次等读写锁多久":
        ("等一次读写锁多久", "拿不到读写锁时平均要等多久。"),
}

TOTALS = {
    "系统调用": "程序请内核帮忙的次数",
    "上下文切换": "CPU 换一个线程来跑的次数",
    "中断": "设备和时钟打断 CPU 的次数",
    "缺页": "头一次碰到一页内存、由内核补上的次数",
}


def counter(name: str) -> dict:
    """The words for a counter; a counter not listed goes by its own name."""
    title, meaning = COUNTERS.get(name, (name, ""))
    return {"title": title, "meaning": meaning}


def metric(title: str) -> dict:
    label, meaning = METRICS[title]
    return {"label": label, "meaning": meaning}
