"""Programs of the guest that the page can run and sample."""
from __future__ import annotations

import json
import re
import threading
import time
from dataclasses import dataclass
from pathlib import Path
from typing import Callable, Iterable

from ours.monitor.console import Console, fitting

# Seconds after which a program is left to run on without the page.
PATIENCE = 60.0
LINES_KEPT = 8

# The file that the default arguments read, the line that finds out whether the
# guest has it, and the one that makes it.
INPUT = "/vfs/tmp/data"
PROBE = f"dd in={INPUT} out=null bs=1 count=1"
MAKE = f"dd in=lines out={INPUT} bs=1M count=8"

KERNEL_LINE = re.compile(r"\[\d+ cpu\d+ \w+\] ")
ESCAPE = re.compile(r"\x1b\[[0-9;?]*[A-Za-z]")
FAILURE = re.compile(r"shell: (.*(?:exited with|launch failed).*)")

TOOLS = "命令行工具"
LOADS = "检查和负载"


@dataclass(frozen=True)
class Program:
    """|name| is that of its binary in /boot/bin. |period_us| between two samples
    fits the default arguments: a program of 30 ms is found running at all, and
    the guest's buffers, of 512 samples a CPU, last to the end of one of seconds."""
    name: str
    arguments: str
    group: str
    about: str
    period_us: int = 1000


# Every program of the image that a person can type at the shell. The others are
# drivers and services, which do nothing without what the root component gives them.
PROGRAMS = (
    Program("dd", f"in=lines out={INPUT} bs=1M count=8", TOOLS,
            "按块拷贝，也能现造数据。下面几个工具读的文件就是它造的。"),
    Program("cp", f"{INPUT} /vfs/tmp/copy", TOOLS, "拷贝文件，加 -r 拷整个目录。", 2000),
    Program("grep", f"-c journalist {INPUT}", TOOLS, "在文件和目录里找一段文字，-c 只数有几行。"),
    Program("sort", f"-j 4 {INPUT} /vfs/tmp/sorted", TOOLS, "给文件的各行排序，-j 是用几个线程。", 2000),
    Program("lz4", f"-9 -j 4 {INPUT} /vfs/tmp/data.lz4", TOOLS,
            "压缩文件，-1 最快，-12 压得最小，-d 是解压。", 3500),
    Program("sha256sum", f"-j 4 -n 20 {INPUT}", TOOLS, "算文件的校验和，-n 是反复算几遍。几乎只用 CPU。", 4000),
    Program("syscall_contract", "", LOADS, "把常用的系统调用挨个试一遍，核对结果。", 100),
    Program("counters_checks", "", LOADS, "读出内核的全部计数器，核对它们会动。", 100),
    Program("profile", "--worker", LOADS, "一个线程只做加法，几乎不进内核。", 100),
    Program("pci-rescan", "virtio", LOADS, "让磁盘驱动重新找一遍插在机器上的盘，也可以填 nvme。", 100),
)


def carried_by(debug_json: Path) -> set[str]:
    """The user programs of an image, by the list of ELFs the build leaves beside it."""
    try:
        listed = json.loads(debug_json.read_text("utf-8"))
    except (OSError, ValueError):
        return set()
    return {Path(item["debug"]).name for item in listed
            if item.get("environment") == "user" and item.get("debug")}


def failure(said: str) -> str | None:
    """What the shell said of a program that did not end well."""
    found = FAILURE.search(said)
    return found[1].strip() if found else None


def printed(said: str) -> list[str]:
    """The lines of the program itself, out of all that followed its line at the
    shell: that line's echo, the kernel's log and the shell's own words are not."""
    lines = [ESCAPE.sub("", line).rstrip() for line in said.splitlines()[1:]]
    return [line for line in lines
            if line and not KERNEL_LINE.match(line) and not FAILURE.match(line)]


def prepare(console: Console, line: str) -> None:
    """Makes INPUT if |line| reads it and the guest has none. The caller holds
    the console."""
    if not {INPUT, f"in={INPUT}"} & set(line.split()):
        return
    if "failed: NotFound" not in console.run(PROBE, PATIENCE):
        return
    if why := failure(console.run(MAKE, PATIENCE)):
        raise RuntimeError(f"没能先造出 {INPUT}：{why}")


class Runner:
    """Runs one program at a time and keeps the last run of each."""

    def __init__(self, console: Console, carried: Iterable[str],
                 clock: Callable[[], float] = time.time):
        self._console = console
        carried = set(carried)
        self._programs = {p.name: p for p in PROGRAMS if p.name in carried}
        self._clock = clock
        self._lock = threading.Lock()
        self._runs: dict[str, dict] = {}
        self._worker: threading.Thread | None = None

    def start(self, payload: dict) -> tuple[int, dict]:
        name, arguments = payload.get("program"), payload.get("arguments", "")
        if not isinstance(name, str) or name not in self._programs:
            return 400, {"error": "这个镜像里没有这个程序"}
        if not isinstance(arguments, str):
            return 400, {"error": "参数要是一行文字"}
        try:
            line = fitting(f"{name} {arguments}")
        except ValueError as error:
            return 400, {"error": str(error)}
        if not self._console.usable:
            return 400, {"error": "这个模拟器没有可以输入命令的串口"}
        with self._lock:
            if any(run["state"] == "running" for run in self._runs.values()):
                return 409, {"error": "上一个程序还没跑完"}
            run = self._runs[name] = {"line": line, "state": "running", "began": self._clock(),
                                      "ended": None, "error": None, "output": []}
        self._worker = threading.Thread(target=self._run, args=(line, run), daemon=True)
        self._worker.start()
        return 202, self.status()

    def wait(self, timeout: float) -> None:
        if self._worker is not None:
            self._worker.join(timeout)

    def _run(self, line: str, run: dict) -> None:
        error, output = None, []
        try:
            with self._console.held():
                prepare(self._console, line)
                with self._lock:
                    run["began"] = self._clock()
                said = self._console.run(line, PATIENCE)
                error, output = failure(said), printed(said)[-LINES_KEPT:]
        except (OSError, RuntimeError) as trouble:
            error = str(trouble)
        with self._lock:
            run.update(state="failed" if error else "passed", ended=self._clock(),
                       error=error, output=output)

    def status(self) -> dict:
        with self._lock:
            return {
                "now": self._clock(),
                "can_run": bool(self._programs) and self._console.usable,
                "programs": [{"name": p.name, "arguments": p.arguments, "group": p.group,
                              "about": p.about, "period_us": p.period_us}
                             for p in self._programs.values()],
                "runs": {name: dict(run) for name, run in self._runs.items()},
            }
