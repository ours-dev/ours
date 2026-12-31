"""The state of each part of the kernel in a sentence. What is wrong is decided by
analysis.findings(); this only puts it, and what is well, into words."""
from __future__ import annotations

from dataclasses import dataclass
from typing import Callable

from ours.monitor import analysis

WORST = ("bad", "watch", "ok", "unknown")
VERY_BUSY = 70.0
FREE = 15.0
FEW_ALLOCATIONS = 10.0


class Now:
    """The rates of a snapshot's last seconds."""

    def __init__(self, snapshot: dict):
        self._window = analysis.window(snapshot)
        self.busy = [share for share in analysis.busy_means(self._window)]
        self.runtime = snapshot.get("runtime") or {}
        self.analytics = snapshot.get("analytics") or {}

    @property
    def empty(self) -> bool:
        return not self._window["points"]

    def rate(self, name: str) -> float | None:
        """Over all CPUs, a second. None when the kernel lacks the counter."""
        means = analysis.rate_means(self._window, name)
        if means is None or None in means:
            return None
        return sum(means)

    def waiting(self) -> int | None:
        """Threads that could run and do not, at the last look."""
        if self.runtime.get("available") is not True:
            return None
        return sum(max(0, cpu.get("runnable", 0) - (not (cpu.get("thread") or {}).get("idle", True)))
                   for cpu in self.runtime.get("cpus") or [] if cpu.get("online"))

    def memory(self) -> tuple[float, float] | None:
        """MiB in use and present."""
        frames = [(zone.get("used_frames", 0), zone.get("present_frames", 0))
                  for node in self.runtime.get("nodes") or [] for zone in node.get("zones") or []]
        used, present = (sum(column) for column in zip(*frames)) if frames else (0, 0)
        return (used / 256, present / 256) if present else None


def _count(value: float) -> str:
    return f"{value:,.0f}"


def _cpu(now: Now) -> str | None:
    known = [(share, cpu) for cpu, share in enumerate(now.busy) if share is not None]
    if not known:
        return None
    share, cpu = max(known)
    mean = sum(share for share, _ in known) / len(known)
    if share < 1:
        return "几乎都闲着"
    if len(known) == 1:
        return f"用了 {share:.0f}%"
    return f"平均用了 {mean:.0f}%，最忙的是 CPU {cpu}（{share:.0f}%）"


def _schedule(now: Now) -> str | None:
    waiting, switches = now.waiting(), now.rate("schedule.context_switches")
    said = []
    if waiting is not None:
        said.append(f"{waiting} 个线程在等 CPU" if waiting else "没有线程在排队")
    if switches is not None:
        said.append(f"每秒换 {_count(switches)} 次线程")
    return "，".join(said) or None


def _memory(now: Now) -> str | None:
    memory, faults = now.memory(), now.rate("mem.page_faults")
    said = []
    if memory:
        used, present = memory
        said.append(f"{present:,.0f} MiB 里用了 {used:,.0f} MiB（{100 * used / present:.0f}%）")
    if faults is not None:
        said.append(f"每秒缺页 {_count(faults)} 次")
    return "，".join(said) or None


def _cache(now: Now) -> str | None:
    fast = now.rate("mem.object_cache.allocate.fast_path")
    slow = now.rate("mem.object_cache.allocate.slow_path")
    if fast is None or slow is None:
        return None
    if fast + slow < FEW_ALLOCATIONS:
        return "现在几乎没有分配"
    return f"每秒分配 {_count(fast + slow)} 个小对象，{100 * fast / (fast + slow):.0f}% 不用加锁"


def _locks(now: Now) -> str | None:
    waited = [now.rate("sync.mutex.wait_ns"), now.rate("sync.rwlock.wait_ns")]
    if None in waited:
        return None
    ms = sum(waited) / 1e6
    return f"所有线程每秒一共等锁 {ms:.1f} 毫秒" if ms >= 0.05 else "没有线程在等锁"


def _messages(now: Now) -> str | None:
    messages, sent = now.rate("channel.messages"), now.rate("channel.bytes")
    if messages is None or sent is None:
        return None
    if messages < 0.5:
        return "进程之间现在没有消息"
    return f"每秒 {_count(messages)} 条消息，平均每条 {_count(sent / messages)} 字节"


def _timer(now: Now) -> str | None:
    runs, held = now.rate("timer.queue.runs"), now.rate("timer.queue.held_off_ns")
    if runs is None or held is None:
        return None
    share = held / 1e7 / max(1, len(now.busy))
    return f"每秒处理 {_count(runs)} 次，占全机 {f'{share:.2f}' if share >= 0.01 else '不到 0.01'}% 的时间"


@dataclass(frozen=True)
class Area:
    key: str
    title: str
    line: Callable[[Now], "str | None"]
    meaning: str


AREAS = (
    Area("cpu", "CPU", _cpu,
         "CPU 有多少时间在干活。用得多不算毛病；一个满、别的闲，而且有线程在排队，才说明活没分匀。"),
    Area("schedule", "调度", _schedule,
         "内核决定每个 CPU 接下来跑哪个线程。有 CPU 闲着、却有线程在别处排队，就是慢在这里。"),
    Area("memory", "内存", _memory,
         "物理内存还剩多少，以及改动映射的代价。空闲内存低于警戒线，或者改映射占到 1% 的 CPU 时间，就要留意。"),
    Area("cache", "对象缓存", _cache,
         "内核自己用的小块内存从这里拿。每个 CPU 有一份现成的，直接拿很快；拿不到就要加锁去补货。不到一半能直接拿到时要留意。"),
    Area("locks", "锁", _locks,
         "两个线程要用同一份数据时，后来的要等。每秒一共等 50 毫秒以上时要留意。"),
    Area("messages", "消息", _messages,
         "进程之间靠消息互相请求。它本身不分好坏，用来对照别的数字：消息多了，切换和系统调用也会多。"),
    Area("timer", "定时器", _timer,
         "到点叫醒线程、切时间片都靠它。设置时钟失败，或者处理它占太多时间，就要留意。"),
)
STATE_OF_KIND = {"error": "bad", "saturation": "watch", "utilization": "ok"}


def health(snapshot: dict) -> dict:
    """The state of each area of |snapshot|, which already has its findings, and
    one sentence on the whole machine."""
    now = Now(snapshot)
    open_findings = snapshot.get("findings") or []
    areas = []
    for area in AREAS:
        mine = [item for item in open_findings if analysis.AREA_OF[item["id"]] == area.key]
        line = None if now.empty else area.line(now)
        states = [STATE_OF_KIND[item["kind"]] for item in mine]
        states.append("unknown" if line is None else "ok")
        areas.append({"key": area.key, "title": area.title, "meaning": area.meaning,
                      "state": min(states, key=WORST.index),
                      "line": line or "还没有数据",
                      "findings": [item["id"] for item in mine]})
    return {"state": min((area["state"] for area in areas), key=WORST.index),
            "headline": "正在等第一组数据" if now.empty else _headline(now, areas),
            "areas": areas}


def _names(cpus: list[int]) -> str:
    return "CPU " + "、".join(str(cpu) for cpu in cpus)


def _load(busy: list) -> str:
    known = [(cpu, share) for cpu, share in enumerate(busy) if share is not None]
    if not known:
        return "还不知道 CPU 忙不忙"
    hot = [cpu for cpu, share in known if share >= VERY_BUSY]
    calm = [cpu for cpu, share in known if share < FREE]
    if len(hot) == len(known):
        return "所有 CPU 都很忙" if len(known) > 1 else "CPU 很忙"
    if len(calm) == len(known):
        return "系统很空闲"
    if hot:
        rest = "其余空闲" if len(hot) + len(calm) == len(known) else "其余有余力"
        return f"{_names(hot)} 很忙，{rest}" if len(hot) <= 4 else f"{len(hot)} 个 CPU 很忙，{rest}"
    return f"CPU 平均用了 {sum(share for _, share in known) / len(known):.0f}%，还有余力"


def _headline(now: Now, areas: list[dict]) -> str:
    said = [_load(now.busy)]
    memory = now.memory()
    rest = []
    if memory:
        short = any(id in ("error.zone_below_min", "saturation.zone_below_low")
                    for area in areas for id in area["findings"])
        used = 100 * memory[0] / memory[1]
        rest.append("内存不足" if short else "内存充足" if used < 80 else f"内存用了 {used:.0f}%")
    waiting = now.waiting()
    if waiting is not None:
        rest.append(f"有 {waiting} 个线程在等 CPU" if waiting else "没有线程在排队")
    if rest:
        said.append("，".join(rest))
    return "；".join(said)
