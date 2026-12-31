"""What the page groups its charts by, and the metrics worked out from counters.

A counter is a module's by the longest prefix of its name listed here. A metric
is offered only when the running kernel has every counter it is worked out from.
"""
from __future__ import annotations

from dataclasses import dataclass
from typing import Union

from ours.monitor.model import Counter

OTHER = "其他"
MODULES = {
    "schedule.": "调度", "idle.": "调度", "ipi.": "调度", "thread.": "调度",
    "mem.": "内存", "pm.": "内存",
    "dispatcher.": "对象与端口", "port.": "对象与端口", "object.": "对象与端口",
    "channel.": "对象与端口",
    "timer.": "定时器与中断", "tick.": "定时器与中断", "irq.": "定时器与中断",
    "syscall.": "系统调用",
    "sync.": "同步", "kernel.pi.": "同步",
}


def module_of(name: str) -> str:
    prefix = max((p for p in MODULES if name.startswith(p)), key=len, default=None)
    return MODULES[prefix] if prefix else OTHER


@dataclass(frozen=True)
class Ratio:
    """On each CPU, how much one count changed for each change of others."""
    title: str
    module: str
    unit: str
    numerator: str
    denominator: tuple[str, ...]
    scale: float = 1.0

    per_cpu = True

    @property
    def needs(self) -> tuple[str, ...]:
        return (self.numerator, *self.denominator)

    def values(self, at: dict[str, int], before: list, after: list,
               seconds: float = 1.0) -> list[float | None]:
        result = []
        for was, now in zip(before, after):
            changed = {name: now[at[name]] - was[at[name]] for name in self.needs}
            total = sum(changed[name] for name in self.denominator)
            usable = total > 0 and min(changed.values()) >= 0
            result.append(changed[self.numerator] * self.scale / total if usable else None)
        return result


@dataclass(frozen=True)
class Live:
    """How many are alive: all that were created less all that were destroyed,
    over all CPUs, since one is often destroyed on another CPU than made it."""
    title: str
    module: str
    created: str
    destroyed: str

    unit = "个"
    per_cpu = False

    @property
    def needs(self) -> tuple[str, ...]:
        return (self.created, self.destroyed)

    def values(self, at: dict[str, int], before: list, after: list,
               seconds: float = 1.0) -> list[int]:
        return [sum(row[at[self.created]] - row[at[self.destroyed]] for row in after)]


@dataclass(frozen=True)
class RateSum:
    """Rate per second of one or more monotonic counters, either per CPU or
    summed over the whole machine, scaled to the target unit."""
    title: str
    module: str
    unit: str
    terms: tuple[str, ...]
    scale: float = 1.0
    per_cpu: bool = False
    extra_needs: tuple[str, ...] = ()

    @property
    def needs(self) -> tuple[str, ...]:
        return self.terms + self.extra_needs

    def values(self, at: dict[str, int], before: list, after: list,
               seconds: float = 1.0) -> list[float | None]:
        if seconds <= 0:
            return [None] * len(after) if self.per_cpu else [None]
        if self.per_cpu:
            result: list[float | None] = []
            for was, now in zip(before, after):
                deltas = [now[at[name]] - was[at[name]] for name in self.terms]
                if min(deltas) < 0:
                    result.append(None)
                else:
                    result.append(sum(deltas) * self.scale / seconds)
            return result
        total = 0
        for was, now in zip(before, after):
            for name in self.terms:
                delta = now[at[name]] - was[at[name]]
                if delta < 0:
                    return [None]
                total += delta
        return [total * self.scale / seconds]


Metric = Union[Ratio, Live, RateSum]

# Each pass of the scheduler either switches threads or keeps the one it had.
RESCHED_COUNTERS = ("schedule.context_switches", "schedule.kept")

METRICS: tuple[Metric, ...] = (
    Ratio("每次偷任务查找拉到的线程", "调度", "个", "schedule.steals", ("schedule.steal_looks",)),
    Ratio("每次偷任务查找耗时", "调度", "ns", "schedule.steal_ns", ("schedule.steal_looks",)),
    RateSum("偷任务耗时占比", "调度", "%", ("schedule.steal_ns",), scale=1e-7, per_cpu=True),
    RateSum("总调度速率", "调度", "次/秒", RESCHED_COUNTERS),
    RateSum("IPI 发送速率", "调度", "次/秒", ("ipi.resched_sends", "tick.broadcast.ipi_sent")),
    Ratio("本地节点命中率", "内存", "%", "pm.node.local.hit",
          ("pm.node.local.hit", "pm.node.local.miss"), 100.0),
    RateSum("页分配带宽", "内存", "KiB/s", ("pm.node.local.hit", "pm.node.local.miss"),
            scale=4.0, per_cpu=False, extra_needs=("pm.zone.relief",)),
    Ratio("对象缓存分配快路径命中率", "内存", "%", "mem.object_cache.allocate.fast_path",
          ("mem.object_cache.allocate.fast_path", "mem.object_cache.allocate.slow_path"), 100.0),
    Ratio("对象缓存释放快路径命中率", "内存", "%", "mem.object_cache.free.fast_path",
          ("mem.object_cache.free.fast_path", "mem.object_cache.free.slow_path"), 100.0),
    Ratio("每次 TLB 失效多久", "内存", "µs", "mem.tlb.shootdown_ns", ("mem.tlb.shootdowns",), 1e-3),
    RateSum("TLB 失效耗时占比", "内存", "%", ("mem.tlb.shootdown_ns",), scale=1e-7, per_cpu=True),
    Live("存活进程", "对象与端口", "dispatcher.process.create", "dispatcher.process.destroy"),
    Live("存活线程对象", "对象与端口", "dispatcher.thread.spawn", "dispatcher.thread.destroy"),
    Live("存活 VMO", "对象与端口", "dispatcher.vmo.create", "dispatcher.vmo.destroy"),
    Live("存活 VMA", "对象与端口", "dispatcher.vma.create", "dispatcher.vma.destroy"),
    Ratio("平均消息大小", "对象与端口", "B", "channel.bytes", ("channel.messages",)),
    Ratio("定时器每次推迟时长", "定时器与中断", "ns", "timer.queue.held_off_ns",
          ("timer.queue.held_passes",)),
    RateSum("定时器推迟耗时占比", "定时器与中断", "%", ("timer.queue.held_off_ns",),
            scale=1e-7, per_cpu=True),
    Ratio("定时器重编程比", "定时器与中断", "倍", "timer.queue.programs", ("timer.queue.runs",)),
    # Of all threads together, so it can be more than a second in each second.
    RateSum("线程等锁的总时间", "同步", "ms/秒", ("sync.mutex.wait_ns", "sync.rwlock.wait_ns"),
            scale=1e-6),
    Ratio("每次等互斥锁多久", "同步", "µs", "sync.mutex.wait_ns", ("sync.mutex.contended",), 1e-3),
    Ratio("每次等读写锁多久", "同步", "µs", "sync.rwlock.wait_ns", ("sync.rwlock.contended",), 1e-3),
)


ANALYTICS_WINDOW = 5
IPI_COUNTERS = ("ipi.resched_sends", "tick.broadcast.ipi_sent")
LIVE_OBJECT_KEYS = (
    ("processes", "存活进程"),
    ("threads", "存活线程对象"),
    ("vmos", "存活 VMO"),
    ("vmas", "存活 VMA"),
)


# The counts the page shows first, each a rate over all CPUs.
TOTALS = (("系统调用", "syscall.calls"), ("上下文切换", "schedule.context_switches"),
          ("中断", "irq.interrupts"), ("缺页", "mem.page_faults"))


def totals(counters: list[Counter], points: list[list]) -> list[dict]:
    """The rows of TOTALS this kernel counts, from points[t][counter][cpu]. A
    second in which a CPU has no rate has no total."""
    at = {counter.name: index for index, counter in enumerate(counters)}
    return [{"title": title,
             "values": [None if None in point[at[name]] else sum(point[at[name]])
                        for point in points]}
            for title, name in TOTALS if name in at]


def offered(counters: list[Counter]) -> list[Metric]:
    names = {counter.name for counter in counters}
    return [metric for metric in METRICS if names.issuperset(metric.needs)]


def values(metrics: list[Metric], counters: list[Counter], before: list[list[int]],
           after: list[list[int]], seconds: float = 1.0) -> list[list[float | None]]:
    """[metric][cpu], or one value for a metric of the whole machine, from two
    samples."""
    at = {counter.name: index for index, counter in enumerate(counters)}
    return [metric.values(at, before, after, seconds) for metric in metrics]


def zone_memory_totals(runtime_state: dict | None) -> tuple[int, int, int] | None:
    """Aggregates (used_frames, free_frames, present_frames) across all live runtime PmZones."""
    if not isinstance(runtime_state, dict) or runtime_state.get("available") is not True:
        return None
    used = 0
    free = 0
    present = 0
    saw_zone = False
    for node in runtime_state.get("nodes") or []:
        for zone in node.get("zones") or []:
            saw_zone = True
            used += int(zone.get("used_frames") or 0)
            free += int(zone.get("free_frames") or 0)
            present += int(zone.get("present_frames") or 0)
    if not saw_zone or present <= 0:
        return None
    return (used, free, present)


def _is_object_churn_counter(counter: Counter) -> bool:
    if not counter.is_rate:
        return False
    name = counter.name
    if name in ("thread.spawn", "thread.destroy"):
        return True
    return name.startswith("dispatcher.") and (
        name.endswith(".create") or name.endswith(".destroy") or name.endswith(".spawn")
    )


def analytics(counters: list[Counter], points: list[list], metrics: list[Metric],
              derived_points: list[list], busy: list[list], cpus: int,
              runtime_state: dict | None, pm_net_bw: list[float | None]) -> dict:
    """Computes derived bandwidth, throughput, overhead %, residency, and efficiency analytics."""
    at = {counter.name: index for index, counter in enumerate(counters)}
    n = len(points)
    recent_points = points[-ANALYTICS_WINDOW:]

    def sum_series(names: tuple[str, ...], scale: float = 1.0, digits: int = 3) -> list[float | None]:
        indices = [at[name] for name in names if name in at]
        if not indices:
            return [None] * n
        out: list[float | None] = []
        for point in points:
            acc = 0.0
            ok = True
            for idx in indices:
                row = point[idx]
                if not row or None in row:
                    ok = False
                    break
                acc += sum(row)
            out.append(round(acc * scale, digits) if ok else None)
        return out

    def window_ratio(num_indices: list[int], den_indices: list[int],
                     scale: float = 1.0, digits: int = 2) -> float | None:
        if not num_indices or not den_indices or not recent_points:
            return None
        needed = set(num_indices) | set(den_indices)
        num_total = 0.0
        den_total = 0.0
        for point in recent_points:
            if any(not point[i] or None in point[i] for i in needed):
                continue
            num_total += sum(sum(point[i]) for i in num_indices)
            den_total += sum(sum(point[i]) for i in den_indices)
        if den_total <= 0:
            return None
        return round(num_total * scale / den_total, digits)

    def latest_sum_rate(name: str, scale: float = 1.0, digits: int = 3) -> float | None:
        idx = at.get(name)
        if idx is None or not points:
            return None
        row = points[-1][idx]
        if not row or None in row:
            return None
        return round(sum(row) * scale, digits)

    # --- Memory ---
    pmm_alloc_bw = sum_series(("pm.node.local.hit", "pm.node.local.miss"), scale=4.0, digits=3)
    pmm_remote_bw = sum_series(("pm.node.local.miss",), scale=4.0, digits=3)
    pm_net_series = [None if v is None else round(v, 3) for v in pm_net_bw]
    hit_idx = at.get("pm.node.local.hit")
    miss_idx = at.get("pm.node.local.miss")
    local_hit_pct = (
        window_ratio([hit_idx], [hit_idx, miss_idx], scale=100.0, digits=2)
        if hit_idx is not None and miss_idx is not None else None
    )
    zone_relief_rate = latest_sum_rate("pm.zone.relief", scale=1.0, digits=3)

    mem_totals = zone_memory_totals(runtime_state)
    if mem_totals is not None:
        used_f, free_f, present_f = mem_totals
        used_mib = round(used_f * 4.0 / 1024.0, 2)
        free_mib = round(free_f * 4.0 / 1024.0, 2)
        present_mib = round(present_f * 4.0 / 1024.0, 2)
        used_pct = round(100.0 * used_f / present_f, 2)
    else:
        used_mib = free_mib = present_mib = used_pct = None

    # --- Scheduler ---
    resched_rate = sum_series(RESCHED_COUNTERS, scale=1.0, digits=3)
    ipi_rate = sum_series(IPI_COUNTERS, scale=1.0, digits=3)
    steal_overhead_pct = (
        sum_series(("schedule.steal_ns",), scale=100.0 / (cpus * 1e9), digits=4)
        if cpus > 0 else [None] * n
    )
    steals_idx = at.get("schedule.steals")
    looks_idx = at.get("schedule.steal_looks")
    steal_ns_idx = at.get("schedule.steal_ns")
    steal_hit_pct = (
        window_ratio([steals_idx], [looks_idx], scale=100.0, digits=2)
        if steals_idx is not None and looks_idx is not None else None
    )
    steal_avg_ns = (
        window_ratio([steal_ns_idx], [looks_idx], scale=1.0, digits=1)
        if steal_ns_idx is not None and looks_idx is not None else None
    )

    avg_busy_pct: list[float | None] = []
    for row in busy:
        known = [v for v in row if v is not None]
        avg_busy_pct.append(round(sum(known) / len(known), 2) if known else None)

    avg_halt_residency_ms: float | None = None
    halts_idx = at.get("idle.halts")
    if halts_idx is not None and points:
        start = max(0, n - ANALYTICS_WINDOW)
        busy_vals: list[float] = []
        halt_means: list[float] = []
        for t in range(start, n):
            b = avg_busy_pct[t] if t < len(avg_busy_pct) else None
            h_row = points[t][halts_idx]
            if b is None or not h_row or None in h_row:
                continue
            busy_vals.append(b)
            halt_means.append(sum(h_row) / len(h_row))
        if busy_vals:
            mean_busy = sum(busy_vals) / len(busy_vals)
            mean_halts_per_cpu = sum(halt_means) / len(halt_means)
            if mean_halts_per_cpu > 0:
                idle_frac = max(0.0, 1.0 - mean_busy / 100.0)
                avg_halt_residency_ms = round((idle_frac * 1000.0) / mean_halts_per_cpu, 3)

    # --- Timers ---
    run_rate = sum_series(("timer.queue.runs",), scale=1.0, digits=3)
    program_rate = sum_series(("timer.queue.programs",), scale=1.0, digits=3)
    hold_overhead_pct = (
        latest_sum_rate("timer.queue.held_off_ns", scale=100.0 / (cpus * 1e9), digits=4)
        if cpus > 0 else None
    )
    prog_idx = at.get("timer.queue.programs")
    runs_idx = at.get("timer.queue.runs")
    reprogram_ratio = (
        window_ratio([prog_idx], [runs_idx], scale=1.0, digits=3)
        if prog_idx is not None and runs_idx is not None else None
    )

    # --- Objects ---
    churn_names = tuple(c.name for c in counters if _is_object_churn_counter(c))
    churn_rate = sum_series(churn_names, scale=1.0, digits=3)
    live: dict[str, int | None] = {key: None for key, _ in LIVE_OBJECT_KEYS}
    if derived_points:
        latest_derived = derived_points[-1]
        metric_idx = {metric.title: idx for idx, metric in enumerate(metrics)}
        for key, title in LIVE_OBJECT_KEYS:
            idx = metric_idx.get(title)
            if idx is not None and idx < len(latest_derived) and latest_derived[idx]:
                val = latest_derived[idx][0]
                if val is not None:
                    live[key] = int(val)

    return {
        "memory": {
            "pmm_alloc_bw_kib_s": pmm_alloc_bw,
            "pmm_remote_bw_kib_s": pmm_remote_bw,
            "pm_net_bw_kib_s": pm_net_series,
            "local_hit_pct": local_hit_pct,
            "zone_relief_rate": zone_relief_rate,
            "used_mib": used_mib,
            "free_mib": free_mib,
            "present_mib": present_mib,
            "used_pct": used_pct,
        },
        "scheduler": {
            "resched_rate": resched_rate,
            "ipi_rate": ipi_rate,
            "steal_overhead_pct": steal_overhead_pct,
            "steal_hit_pct": steal_hit_pct,
            "steal_avg_ns": steal_avg_ns,
            "avg_busy_pct": avg_busy_pct,
            "avg_halt_residency_ms": avg_halt_residency_ms,
        },
        "timers": {
            "run_rate": run_rate,
            "program_rate": program_rate,
            "hold_overhead_pct": hold_overhead_pct,
            "reprogram_ratio": reprogram_ratio,
        },
        "objects": {
            "churn_rate": churn_rate,
            "live": live,
        },
    }
