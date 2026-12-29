"""Findings from a monitor snapshot: USE, and a comparison across CPUs.

The page draws these; it does not decide them. A missing counter, a None rate,
or an empty history yields no finding of that kind.
"""
from __future__ import annotations

WINDOW = 5
IDLE_BUSY = 5.0
IMBALANCE = 30.0
SKEW = 2.0

ERRORS = (
    ("error.arena_exhausted", "object.handle.arena_exhausted",
     "句柄 arena 耗尽", "object.handle.arena_exhausted 在窗口里增加了"),
    ("error.timer_program_refused", "timer.queue.program_refused",
     "定时器编程被拒绝", "timer.queue.program_refused 在窗口里增加了"),
    ("error.tick_program_refused", "tick.broadcast.program_refused",
     "tick 广播编程被拒绝", "tick.broadcast.program_refused 在窗口里增加了"),
)


def findings(snapshot: dict) -> list[dict]:
    """The findings of |snapshot|, errors first, then utilization, then saturation."""
    points = snapshot.get("points") or []
    if not points:
        return []
    window = _window(snapshot)
    found = []
    found.extend(_errors(window))
    found.extend(_imbalance(window))
    found.extend(_idle_steal(window))
    found.extend(_skew(window, "saturation.steal_cost_skew",
                       "schedule.steal_ns", "schedule.steal_looks",
                       "偷任务查找耗时在 CPU 之间差一倍以上",
                       "每次偷任务查找耗时"))
    found.extend(_skew(window, "saturation.timer_hold_skew",
                       "timer.queue.held_off_ns", "timer.queue.held_passes",
                       "定时器推迟在 CPU 之间差一倍以上",
                       "每次定时器推迟"))
    return found


def _window(snapshot: dict) -> dict:
    points = snapshot["points"][-WINDOW:]
    busy = (snapshot.get("busy") or [])[-WINDOW:]
    return {"points": points, "busy": busy, "counters": snapshot.get("counters") or []}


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


def _busy_means(window: dict) -> list[float | None]:
    if not window["busy"]:
        return []
    cpus = len(window["busy"][0])
    return [_mean([row[cpu] for row in window["busy"] if cpu < len(row)])
            for cpu in range(cpus)]


def _imbalance(window: dict) -> list[dict]:
    means = [share for share in _busy_means(window) if share is not None]
    if len(means) < 2:
        return []
    gap = max(means) - min(means)
    if gap < IMBALANCE:
        return []
    return [_finding("utilization.busy_imbalance", "utilization",
                     "CPU 忙碌率相差很大",
                     f"最忙与最闲相差 {gap:.0f} 个百分点")]


def _rate_means(window: dict, name: str) -> list[float | None] | None:
    index = _index(window["counters"], name)
    if index is None:
        return None
    rows = [point[index] for point in window["points"] if index < len(point)]
    if not rows:
        return None
    cpus = len(rows[0])
    return [_mean([row[cpu] for row in rows if cpu < len(row)]) for cpu in range(cpus)]


def _idle_steal(window: dict) -> list[dict]:
    looks = _rate_means(window, "schedule.steal_looks")
    busy = _busy_means(window)
    if looks is None or not busy:
        return []
    idle = [cpu for cpu, (share, look) in enumerate(zip(busy, looks))
            if share is not None and look is not None
            and share < IDLE_BUSY and look > 0]
    if not idle:
        return []
    names = "、".join(f"CPU {cpu}" for cpu in idle)
    return [_finding("saturation.idle_steal", "saturation",
                     "空闲 CPU 仍在查找可偷的任务",
                     f"{names} 忙碌率低于 {IDLE_BUSY:.0f}%，却仍有 steal_looks")]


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
    if costs is None:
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
