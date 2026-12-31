"""What this machine builds and tests: the slots of common/host_gate.py, who
waits for one, and the jobs of common/jobs.py, in the page's words.

It reads the records of every worktree and changes nothing. It asks nothing of
the emulator the monitor watches.

Design: .agents/tasks/monitor-tasks/DESIGN.md.
"""
from __future__ import annotations

import time
from collections import Counter
from pathlib import Path

from ours.common import host_gate, jobs
from ours.emu import instances

RECENT = 20

STAGES = {
    "lint": "格式与文档",
    "build": "构建",
    "tidy": "clang-tidy",
    "tool-tests": "工具测试",
    "host-tests": "宿主测试",
    "boot-dbg": "dbg 启动",
    "boot-rel": "rel 启动",
    "ktest": "内核测试",
    "debugger": "调试器检查",
    "ninja": "ninja 组合",
    "commit": "提交",
}
REASONS = {
    "passed-before": "内容没变，之前通过过",
    "nothing-to-check": "没有改动的行",
    "no-dbg-boot": "dbg 没有启动成功",
}
POOLS = {"build": "构建名额", "qemu": "QEMU 名额"}


def place(directory: str) -> str:
    """The name of the checkout |directory| is in."""
    path = Path(directory)
    return next((p for p in (path, *path.parents) if (p / ".git").exists()), path).name


def _stage(stage: dict) -> dict:
    return {**stage, "title": STAGES.get(stage["name"], stage["name"]),
            "why": REASONS.get(stage["why"], stage["why"])}


def _count(running: list[dict], state: str) -> list[dict]:
    """How many of the |running| jobs' stages are in |state|, by kind."""
    counts = Counter(stage["title"] for job in running for stage in job["stages"]
                     if stage["state"] == state)
    return [{"title": title, "count": counts[title]} for title in STAGES.values() if counts[title]]


def view() -> dict:
    found = jobs.every()
    machines = instances.instances()
    of_pid = {pid: job for job in found if job["state"] == "running" for pid in job["pids"]}
    waits = {"build": host_gate.waiting_builds(),
             "qemu": [machine for machine in machines if machine["state"] == "waiting"]}

    def what(pid: int) -> str | None:
        """The command process |pid| belongs to, if it left a record."""
        if pid in of_pid:
            return of_pid[pid]["command"]
        return next((machine["what"].removeprefix("ours ") for machine in machines
                     if machine.get("holder") == pid), None)

    def slot(holder: host_gate.Holder | None) -> dict | None:
        return holder and {"place": place(holder.directory), "what": what(holder.pid)}

    pools = [{"key": key, "title": title, "slots": [slot(h) for h in host_gate.holders(key)],
              "waiting": [{"place": place(one["tree"]), "since": one["started"],
                           "what": what(one["pid"])}
                          for one in sorted(waits[key], key=lambda one: one["started"])]}
             for key, title in POOLS.items()]

    waiting_of = {id(of_pid[one["pid"]]): (POOLS[key], one["started"])
                  for key, waiting in waits.items() for one in waiting if one["pid"] in of_pid}

    def shown(job: dict) -> dict:
        waiting, since = waiting_of.get(id(job), (None, None))
        return {"key": job["key"], "command": job["command"], "place": place(job["tree"]),
                "state": job["state"], "started": job["started"], "ended": job["ended"],
                "last": job["last"], "round": job["round"], "waiting": waiting, "since": since,
                "stages": [_stage(stage) for stage in job["stages"]]}

    running = [shown(job) for job in found if job["state"] == "running"]
    over = sorted((job for job in found if job["state"] != "running"),
                  key=lambda job: job["last"], reverse=True)
    return {"now": time.time(), "queued": sum(map(len, waits.values())), "pools": pools,
            "running": running, "recent": [shown(job) for job in over[:RECENT]],
            "active": _count(running, "running"), "ahead": _count(running, "pending")}
