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

    def values(self, at: dict[str, int], before: list, after: list) -> list[float | None]:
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

    def values(self, at: dict[str, int], before: list, after: list) -> list[int]:
        return [sum(row[at[self.created]] - row[at[self.destroyed]] for row in after)]


Metric = Union[Ratio, Live]

METRICS: tuple[Metric, ...] = (
    Ratio("每次偷任务查找拉到的线程", "调度", "个", "schedule.steals", ("schedule.steal_looks",)),
    Ratio("每次偷任务查找耗时", "调度", "ns", "schedule.steal_ns", ("schedule.steal_looks",)),
    Ratio("本地节点命中率", "内存", "%", "pm.node.local.hit",
          ("pm.node.local.hit", "pm.node.local.miss"), 100.0),
    Live("存活进程", "对象与端口", "dispatcher.process.create", "dispatcher.process.destroy"),
    Live("存活线程对象", "对象与端口", "dispatcher.thread.spawn", "dispatcher.thread.destroy"),
    Live("存活 VMO", "对象与端口", "dispatcher.vmo.create", "dispatcher.vmo.destroy"),
    Live("存活 VMA", "对象与端口", "dispatcher.vma.create", "dispatcher.vma.destroy"),
    Ratio("定时器每次推迟时长", "定时器与中断", "ns", "timer.queue.held_off_ns",
          ("timer.queue.held_passes",)),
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
           after: list[list[int]]) -> list[list[float | None]]:
    """[metric][cpu], or one value for a metric of the whole machine, from two
    samples."""
    at = {counter.name: index for index, counter in enumerate(counters)}
    return [metric.values(at, before, after) for metric in metrics]
