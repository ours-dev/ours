"""Programs of the guest that the page can run, to give the kernel work while its
numbers are on the screen."""
from __future__ import annotations

import json
import threading
import time
from collections import deque
from dataclasses import dataclass
from pathlib import Path
from typing import Callable, Iterable

from ours.monitor.console import Console

PROMPT = "ours> "
FAILED = ("exited with", "launch failed")
MAX_SECONDS = 60
# A program that has not ended by then leaves the console to a person.
PATIENCE = 60.0


@dataclass(frozen=True)
class Program:
    """|line| is typed at the guest's shell, where |binary| is in /boot/bin."""
    name: str
    binary: str
    line: str
    title: str
    about: str


# Each ends by itself and works when the shell starts it. What the page sends is
# a name of this list, never a line to type.
PROGRAMS = (
    Program("syscall_contract", "syscall_contract", "syscall_contract", "系统调用测试",
            "把常用的系统调用挨个试一遍，还会反复创建进程。看系统调用、消息和内存。"),
    Program("cpu_loop", "profile", "profile --worker", "纯计算",
            "一个线程只做加法，几乎不进内核。看一个 CPU 被占满是什么样子。"),
    Program("counters_checks", "counters_checks", "counters_checks", "计数器自检",
            "读出内核的全部计数器，核对它们会动。看频繁启动小程序的开销。"),
)


def carried_by(debug_json: Path) -> set[str]:
    """The user programs of an image, by the list of ELFs the build leaves beside it."""
    try:
        listed = json.loads(debug_json.read_text("utf-8"))
    except (OSError, ValueError):
        return set()
    return {Path(item["debug"]).name for item in listed
            if item.get("environment") == "user" and item.get("debug")}


class Runner:
    """Runs one program at a time, over and over for the seconds asked for."""

    def __init__(self, console: Console, carried: Iterable[str], history: int = 20,
                 clock: Callable[[], float] = time.monotonic, poll: float = 0.02):
        self._console = console
        carried = set(carried)
        self._programs = {p.name: p for p in PROGRAMS if p.binary in carried}
        self._clock = clock
        self._poll = poll
        self._lock = threading.Lock()
        self._runs: deque = deque(maxlen=history)
        self._worker: threading.Thread | None = None

    def start(self, payload: dict) -> tuple[int, dict]:
        program = self._programs.get(payload.get("program"))
        seconds = payload.get("seconds")
        if program is None:
            return 400, {"error": "这个镜像里没有这个程序"}
        if isinstance(seconds, bool) or not isinstance(seconds, int) \
                or not 1 <= seconds <= MAX_SECONDS:
            return 400, {"error": f"时长要在 1 到 {MAX_SECONDS} 秒之间"}
        if not self._console.usable:
            return 400, {"error": "这个模拟器没有可以输入命令的串口"}
        with self._lock:
            if self._runs and self._runs[-1]["ended"] is None:
                return 409, {"error": "上一个程序还没跑完"}
            run = {"program": program.name, "title": program.title, "seconds": seconds,
                   "began": self._clock(), "ended": None, "times": 0, "error": None}
            self._runs.append(run)
        self._worker = threading.Thread(target=self._run, args=(program, run), daemon=True)
        self._worker.start()
        return 202, self.status()

    def wait(self, timeout: float) -> None:
        if self._worker is not None:
            self._worker.join(timeout)

    def _run(self, program: Program, run: dict) -> None:
        error = None
        try:
            with self._console.held():
                while error is None and self._clock() - run["began"] < run["seconds"]:
                    error = self._once(program)
                    with self._lock:
                        run["times"] += 1
        except (OSError, RuntimeError) as failure:
            error = str(failure)
        with self._lock:
            run["error"] = error
            run["ended"] = self._clock()

    def _once(self, program: Program) -> str | None:
        """Runs |program| until the shell asks for the next line. Returns what the
        shell said of a failure."""
        start = self._console.end()
        self._console.type(program.line)
        deadline = time.monotonic() + PATIENCE
        while time.monotonic() < deadline:
            said = self._console.said_since(start)
            if PROMPT in said:
                return next((line.strip() for line in said.splitlines()
                             if any(mark in line for mark in FAILED)), None)
            time.sleep(self._poll)
        raise RuntimeError(f"等了 {PATIENCE:.0f} 秒，程序还没结束")

    def status(self) -> dict:
        with self._lock:
            return {
                "can_run": bool(self._programs) and self._console.usable,
                "max_seconds": MAX_SECONDS,
                "programs": [{"name": p.name, "line": p.line, "title": p.title, "about": p.about}
                             for p in self._programs.values()],
                "runs": [dict(run) for run in self._runs],
            }
