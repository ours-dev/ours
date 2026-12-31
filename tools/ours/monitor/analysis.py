"""Findings from a monitor snapshot: USE, and a comparison across CPUs.

An error or a saturation is worth a look; a utilization only describes the load.
The page draws these; it does not decide them. A missing counter, a None rate,
or an empty history yields no finding of that kind.
"""
from __future__ import annotations

WINDOW = 5
IDLE_BUSY = 5.0
IMBALANCE = 30.0
SKEW = 2.0
STEAL_OVERHEAD_HIGH = 5.0
NUMA_LOCAL_HIT_LOW = 80.0
NUMA_MIN_ALLOCS = 10.0
# With the thread that runs, so one waits.
BACKLOG_RUNNABLE = 2
# Nanoseconds a second on the CPU that pays most, below which a cost is no matter
# however uneven it is: a hundredth of its time.
COST_THAT_MATTERS = 1e7
# Of all threads together, in each second.
LOCK_WAIT_HIGH_NS = 50e6
CACHE_HIT_LOW = 50.0
CACHE_MIN_ALLOCS = 100.0
SHOOTDOWN_OVERHEAD_HIGH = 1.0

# The part of the kernel each finding is about.
AREA_OF = {
    "error.arena_exhausted": "messages",
    "error.timer_program_refused": "timer",
    "error.tick_program_refused": "timer",
    "error.thread_alarm": "schedule",
    "error.zone_below_min": "memory",
    "utilization.busy_imbalance": "cpu",
    "saturation.idle_steal": "schedule",
    "saturation.steal_cost_skew": "schedule",
    "saturation.steal_overhead_high": "schedule",
    "saturation.runqueue_backlog": "schedule",
    "saturation.timer_hold_skew": "timer",
    "saturation.numa_remote_heavy": "memory",
    "saturation.zone_below_low": "memory",
    "saturation.tlb_shootdown": "memory",
    "saturation.object_cache_slow": "cache",
    "saturation.lock_wait": "locks",
}

ERRORS = (
    ("error.arena_exhausted", "object.handle.arena_exhausted",
     "句柄用完了", "object.handle.arena_exhausted 在窗口里增加了"),
    ("error.timer_program_refused", "timer.queue.program_refused",
     "设置时钟失败", "timer.queue.program_refused 在窗口里增加了"),
    ("error.tick_program_refused", "tick.broadcast.program_refused",
     "设置共用时钟失败", "tick.broadcast.program_refused 在窗口里增加了"),
)


def findings(snapshot: dict) -> list[dict]:
    """The findings of |snapshot|, errors first, then utilization, then saturation."""
    points = snapshot.get("points") or []
    rt = snapshot.get("runtime")
    has_runtime = isinstance(rt, dict) and rt.get("available") is True
    if not points and not has_runtime:
        return []
    errors: list[dict] = []
    utilization: list[dict] = []
    saturation: list[dict] = []
    if points:
        recent = window(snapshot)
        errors.extend(_errors(recent))
        utilization.extend(_imbalance(recent))
        saturation.extend(_idle_steal(recent, rt if has_runtime else {}))
        saturation.extend(_skew(recent, "saturation.steal_cost_skew",
                                "schedule.steal_ns", "schedule.steal_looks",
                                "各 CPU 找活干的耗时差很多",
                                "每次找活耗时"))
        saturation.extend(_skew(recent, "saturation.timer_hold_skew",
                                "timer.queue.held_off_ns", "timer.queue.held_passes",
                                "各 CPU 处理定时器的耗时差很多",
                                "每次处理定时器耗时"))
        saturation.extend(_steal_overhead_high(recent))
        saturation.extend(_numa_remote_heavy(recent))
        saturation.extend(_lock_wait(recent))
        saturation.extend(_object_cache_slow(recent))
        saturation.extend(_tlb_shootdown(recent))
    if has_runtime:
        errors.extend(_runtime_thread_alarms(rt))
        errors.extend(_runtime_zone_errors(rt))
        saturation.extend(_runtime_zone_low(rt))
        saturation.extend(_runtime_runqueue_backlog(rt))
    return errors + utilization + saturation


def window(snapshot: dict) -> dict:
    """What the rules read: the snapshot's last WINDOW points."""
    points = snapshot["points"][-WINDOW:]
    busy = (snapshot.get("busy") or [])[-WINDOW:]
    times = (snapshot.get("times") or [])[-WINDOW:]
    return {
        "points": points,
        "busy": busy,
        "times": times,
        "interval": snapshot.get("interval") or 1.0,
        "counters": snapshot.get("counters") or [],
    }


def _index(counters: list, name: str) -> int | None:
    for i, counter in enumerate(counters):
        if counter["name"] == name:
            return i
    return None


def _finding(id: str, kind: str, title: str, detail: str) -> dict:
    return {"id": id, "kind": kind, "title": title, "detail": detail}


def _grew(window: dict, name: str) -> bool:
    index = _index(window["counters"], name)
    if index is None:
        return False
    for point in window["points"]:
        if index >= len(point):
            continue
        if any(value is not None and value > 0 for value in point[index]):
            return True
    return False


def _errors(window: dict) -> list[dict]:
    found = []
    for id, name, title, detail in ERRORS:
        if _grew(window, name):
            found.append(_finding(id, "error", title, detail))
    return found


def _mean(values: list) -> float | None:
    known = [value for value in values if value is not None]
    if not known:
        return None
    return sum(known) / len(known)


def busy_means(window: dict) -> list[float | None]:
    """[cpu] of the mean busy share."""
    if not window["busy"]:
        return []
    cpus = len(window["busy"][0])
    return [_mean([row[cpu] for row in window["busy"] if cpu < len(row)])
            for cpu in range(cpus)]


def _imbalance(window: dict) -> list[dict]:
    means = [share for share in busy_means(window) if share is not None]
    if len(means) < 2:
        return []
    gap = max(means) - min(means)
    if gap < IMBALANCE:
        return []
    return [_finding("utilization.busy_imbalance", "utilization",
                     "各 CPU 忙闲不均",
                     f"最忙与最闲相差 {gap:.0f} 个百分点")]


def rate_means(window: dict, name: str) -> list[float | None] | None:
    """[cpu] of the counter's mean rate, None when the kernel lacks it."""
    index = _index(window["counters"], name)
    if index is None:
        return None
    rows = [point[index] for point in window["points"] if index < len(point)]
    if not rows:
        return None
    cpus = len(rows[0])
    return [_mean([row[cpu] for row in rows if cpu < len(row)]) for cpu in range(cpus)]


def _backlogged(rt: dict) -> list[dict]:
    """The CPUs with a thread waiting behind the one that runs."""
    return [row for row in rt.get("cpus") or []
            if row.get("online") and row.get("runnable", 0) >= BACKLOG_RUNNABLE]


def _idle_steal(window: dict, rt: dict) -> list[dict]:
    """An idle CPU looks for work on every tick, so that it looks says something
    only while there is work it does not get."""
    looks = rate_means(window, "schedule.steal_looks")
    busy = busy_means(window)
    if looks is None or not busy or not _backlogged(rt):
        return []
    idle = [cpu for cpu, (share, look) in enumerate(zip(busy, looks))
            if share is not None and look is not None
            and share < IDLE_BUSY and look > 0]
    if not idle:
        return []
    names = "、".join(f"CPU {cpu}" for cpu in idle)
    return [_finding("saturation.idle_steal", "saturation",
                     "空闲的 CPU 在找活，却没拉到排队的线程",
                     f"{names} 忙碌率低于 {IDLE_BUSY:.0f}%，一直在找可以拉来的线程，"
                     "而别的 CPU 上有线程在排队")]


def _ratio_by_cpu(window: dict, numerator: str, denominator: str) -> list[float | None] | None:
    num = _index(window["counters"], numerator)
    den = _index(window["counters"], denominator)
    if num is None or den is None:
        return None
    cpus = window["points"][0][num]
    costs: list[float | None] = []
    for cpu in range(len(cpus)):
        top = 0.0
        bottom = 0.0
        saw = False
        for point in window["points"]:
            n, d = point[num][cpu], point[den][cpu]
            if n is None or d is None:
                continue
            saw = True
            top += n
            bottom += d
        costs.append(top / bottom if saw and bottom > 0 else None)
    return costs


def _skew(window: dict, id: str, numerator: str, denominator: str,
          title: str, what: str) -> list[dict]:
    costs = _ratio_by_cpu(window, numerator, denominator)
    spent = [rate for rate in rate_means(window, numerator) or [] if rate is not None]
    if costs is None or max(spent, default=0.0) < COST_THAT_MATTERS:
        return []
    known = [(cpu, cost) for cpu, cost in enumerate(costs) if cost is not None]
    if len(known) < 2:
        return []
    low_cpu, low = min(known, key=lambda item: item[1])
    high_cpu, high = max(known, key=lambda item: item[1])
    skewed = (low == 0 and high > 0) or (low > 0 and high >= SKEW * low)
    if not skewed:
        return []
    return [_finding(id, "saturation", title,
                     f"CPU {high_cpu} 的{what}是 CPU {low_cpu} 的"
                     f"{'许多' if low == 0 else f'{high / low:.1f}'} 倍")]


def _steal_overhead_high(window: dict) -> list[dict]:
    index = _index(window["counters"], "schedule.steal_ns")
    if index is None:
        return []
    shares: list[float] = []
    for point in window["points"]:
        if index >= len(point):
            continue
        row = point[index]
        if not row or None in row:
            continue
        shares.append(sum(row) / (len(row) * 1e9) * 100.0)
    mean = _mean(shares)
    if mean is None or mean < STEAL_OVERHEAD_HIGH:
        return []
    return [_finding("saturation.steal_overhead_high", "saturation",
                     "空闲 CPU 找活花的时间偏多",
                     f"最近窗口平均占全机 CPU 时间的 {mean:.1f}%（阈值 {STEAL_OVERHEAD_HIGH:.0f}%）")]


def _numa_remote_heavy(window: dict) -> list[dict]:
    hit_idx = _index(window["counters"], "pm.node.local.hit")
    miss_idx = _index(window["counters"], "pm.node.local.miss")
    if hit_idx is None or miss_idx is None:
        return []
    times = window["times"]
    interval = window["interval"]
    hits = 0.0
    misses = 0.0
    for i, point in enumerate(window["points"]):
        if hit_idx >= len(point) or miss_idx >= len(point):
            continue
        hit_row = point[hit_idx]
        miss_row = point[miss_idx]
        if not hit_row or not miss_row or None in hit_row or None in miss_row:
            continue
        if i > 0 and i < len(times) and times[i] > times[i - 1]:
            dt = times[i] - times[i - 1]
        else:
            dt = interval
        hits += sum(hit_row) * dt
        misses += sum(miss_row) * dt
    total = hits + misses
    if total < NUMA_MIN_ALLOCS:
        return []
    hit_pct = 100.0 * hits / total
    if hit_pct >= NUMA_LOCAL_HIT_LOW:
        return []
    return [_finding("saturation.numa_remote_heavy", "saturation",
                     "很多内存来自较远的节点",
                     f"本地节点命中率仅 {hit_pct:.1f}%（窗口内共 {total:.0f} 次分配，阈值 {NUMA_LOCAL_HIT_LOW:.0f}%）")]


def _whole(window: dict, name: str) -> float | None:
    """The counter's mean rate over all CPUs."""
    means = rate_means(window, name)
    return None if means is None or None in means else sum(means)


def _lock_wait(window: dict) -> list[dict]:
    waited = [_whole(window, name) for name in ("sync.mutex.wait_ns", "sync.rwlock.wait_ns")]
    total = sum(rate for rate in waited if rate is not None)
    if total < LOCK_WAIT_HIGH_NS:
        return []
    return [_finding("saturation.lock_wait", "saturation", "线程在等锁上花了不少时间",
                     f"所有线程每秒一共等锁 {total / 1e6:.0f} 毫秒"
                     f"（到 {LOCK_WAIT_HIGH_NS / 1e6:.0f} 毫秒就算多）")]


def _object_cache_slow(window: dict) -> list[dict]:
    fast = _whole(window, "mem.object_cache.allocate.fast_path")
    slow = _whole(window, "mem.object_cache.allocate.slow_path")
    if fast is None or slow is None or fast + slow < CACHE_MIN_ALLOCS:
        return []
    hit = 100.0 * fast / (fast + slow)
    if hit >= CACHE_HIT_LOW:
        return []
    return [_finding("saturation.object_cache_slow", "saturation", "小对象大多要加锁才能拿到",
                     f"每秒分配 {fast + slow:.0f} 个小对象，只有 {hit:.0f}% 在本 CPU 直接拿到"
                     f"（低于 {CACHE_HIT_LOW:.0f}% 就算少）")]


def _tlb_shootdown(window: dict) -> list[dict]:
    spent = rate_means(window, "mem.tlb.shootdown_ns")
    if not spent or None in spent:
        return []
    share = 100.0 * sum(spent) / (len(spent) * 1e9)
    if share < SHOOTDOWN_OVERHEAD_HIGH:
        return []
    return [_finding("saturation.tlb_shootdown", "saturation", "改动内存映射花的时间偏多",
                     f"等各 CPU 丢掉旧的地址翻译，占全机 CPU 时间的 {share:.1f}%"
                     f"（到 {SHOOTDOWN_OVERHEAD_HIGH:.0f}% 就算多）")]


def _runtime_thread_alarms(rt: dict) -> list[dict]:
    details = []
    for cpu_row in rt.get("cpus") or []:
        if not cpu_row.get("online"):
            continue
        cpu = cpu_row["cpu"]
        which = cpu_row.get("which_cpu")
        if cpu_row.get("sched_ok") and which is not None and which != cpu:
            details.append(f"CPU {cpu} 调度器 which_cpu={which}")
        thread = cpu_row.get("thread") or {}
        for alarm in thread.get("alarms") or []:
            details.append(f"CPU {cpu} ({thread.get('name', '?')}): {alarm}")
    if not details:
        return []
    return [_finding("error.thread_alarm", "error",
                     "线程或调度器的数据对不上", "；".join(details))]


def _runtime_zone_errors(rt: dict) -> list[dict]:
    hit = []
    for node in rt.get("nodes") or []:
        for zone in node.get("zones") or []:
            if zone.get("present_frames", 0) > 0 and zone.get("free_frames", 0) < zone.get("watermark_min", 0):
                hit.append(f"Node {node['nid']} {zone['type']} (free {zone['free_frames']} < min {zone['watermark_min']})")
    if not hit:
        return []
    return [_finding("error.zone_below_min", "error",
                     "空闲内存低于最低警戒线", "；".join(hit))]


def _runtime_zone_low(rt: dict) -> list[dict]:
    hit = []
    for node in rt.get("nodes") or []:
        for zone in node.get("zones") or []:
            present = zone.get("present_frames", 0)
            free = zone.get("free_frames", 0)
            w_min = zone.get("watermark_min", 0)
            w_low = zone.get("watermark_low", 0)
            if present > 0 and w_min <= free < w_low:
                hit.append(f"Node {node['nid']} {zone['type']} (free {free} < low {w_low})")
    if not hit:
        return []
    return [_finding("saturation.zone_below_low", "saturation",
                     "空闲内存偏低", "；".join(hit))]


def _runtime_runqueue_backlog(rt: dict) -> list[dict]:
    online = [row for row in rt.get("cpus") or [] if row.get("online")]
    if len(online) < 2:
        return []
    idle_cpus = [row["cpu"] for row in online if (row.get("thread") or {}).get("idle")]
    if not idle_cpus:
        return []
    busy_queues = _backlogged(rt)
    if not busy_queues:
        return []
    parts = [f"CPU {row['cpu']} 可运行 {row['runnable']}" for row in busy_queues]
    idle_names = "、".join(f"CPU {cpu}" for cpu in idle_cpus)
    return [_finding("saturation.runqueue_backlog", "saturation",
                     "有 CPU 闲着，却有线程在别处排队",
                     f"{'、'.join(parts)}，同时 {idle_names} 处于空闲")]
