"""The debugger commands, run against a booted dbg kernel.

tools/ours/emu/lldb_ours.py reads kernel structures by name, so a renamed field
breaks nothing that would be noticed: a command prints `?`, a made-up zero or a
false alarm. This boots the dbg image with the gdbstub open, waits for the boot
to end, runs the commands in lldb and judges what they printed.
"""
from __future__ import annotations

import json
import re
import time
from pathlib import Path

from ours.emu import gdb_session
from ours.test.serial_log import IMAGES

# The second stop's commands. The first stop is a breakpoint in the boot and the
# third a line typed into the kernel shell, so the paths `./ours debug --break`
# and `--type` take are run too.
EARLY = "ours::task::Thread::Current::become_idle"
EARLY_COMMANDS = ["bt", "p $cpu", "p $current->m_tid", "p $sched->m_which_cpu"]
TYPED = "help"
COMMANDS = ["cpus", "nodes", "kthread {cpu}", "cl CpuLocal::CURRENT_CPUNUM {cpu}",
            # The names of lldb_prefix.h: the stopped CPU's, then, `cpu` having
            # visited every CPU, the last one's.
            "p $cpu", "p $current->m_tid", "cpu {cpu}", "p $current->m_tid",
            "p $sched->m_which_cpu"]
# What the check reads besides the kernel: a pass is of these bytes too.
SOURCES = tuple(Path(gdb_session.__file__).with_name(name)
                for name in ("lldb_ours.py", "lldb_prefix.h", "lldb_probe.py", "gdb_session.py", "debug.py")) + (
    Path(__file__),)
CPU_ROW = re.compile(r"\s*\d+  '.*?\s\d+\s+[\d.]+\s*")  # queued, rqweight, no note


def last_number(text: str) -> str | None:
    found = re.search(r"-?\d+$", text.strip())
    return found.group(0) if found else None


def judge_breakpoint(runs: list) -> list[str]:
    """What is wrong at the breakpoint: a backtrace through it, and $cpu and
    $sched being those of the CPU that hit it."""
    wrong = [f"{asked}: {text.strip()[-200:]}" for asked, succeeded, text in runs if not succeeded]
    texts = {asked: text for asked, succeeded, text in runs if succeeded}
    if EARLY.rsplit("::", 1)[-1] not in texts.get("bt", ""):
        wrong.append(f"no backtrace through {EARLY} at its breakpoint")
    cpu = last_number(texts.get("p $cpu", ""))
    if cpu is None or cpu.startswith("-"):
        wrong.append("the variables point at no CPU at the breakpoint")
    elif last_number(texts.get("p $sched->m_which_cpu", "")) != cpu:
        wrong.append(f"$sched is not CPU {cpu}'s scheduler at the breakpoint")
    return wrong


def judge(report: dict) -> list[str]:
    """What is wrong in the probe's |report|; nothing when every command read
    what it asked for."""
    vcpus, wrong = report["vcpus"], []
    tids: dict[str, str] = {}  # CPU: the thread `kthread` found on it
    looked_at = None           # the CPU the variables should point at
    if vcpus < 1:
        wrong.append("lldb saw no CPU")
    for asked, succeeded, text in report["runs"]:
        lines = text.splitlines()

        def complain(why: str) -> None:
            wrong.append(f"{asked}: {why}")

        if not succeeded:
            complain(next((line for line in lines if line.strip()), "failed without a word"))
            continue
        for line in lines:
            if "?" in line or "!!" in line:
                complain(line.strip())
        name, *arguments = asked.split()
        value = last_number(text)
        if asked == "p $cpu":
            looked_at = value
            if value is None or value.startswith("-"):
                complain("the variables point at no CPU")
        elif name == "cpu":
            looked_at = arguments[0]
            found = re.search(r"\btid=(\d+)", text)
            if not found or found.group(1) != tids.get(looked_at):
                complain(f"not the thread of CPU {looked_at}: {text.strip()}")
        elif asked.startswith("p $current") and value != tids.get(looked_at):
            complain(f"not the thread of CPU {looked_at}: {text.strip()}")
        elif asked.startswith("p $sched") and value != looked_at:
            complain(f"not the scheduler of CPU {looked_at}: {text.strip()}")
        if name == "kthread" and (tid := re.search(r"\btid=(\d+)", text)):
            tids[arguments[0]] = tid.group(1)
        if name == "cpus":
            rows = [line for line in lines if re.match(r"\s*\d+  ", line)]
            for row in rows:
                if not CPU_ROW.fullmatch(row):
                    complain(f"not a whole row: {row.strip()}")
            if len(rows) != vcpus:
                complain(f"{len(rows)} CPUs running a thread, the machine has {vcpus}")
        elif name == "nodes" and not re.search(r"^\s+zone \w+ .*present=[1-9]", text, re.M):
            complain("no zone with memory in it")
        elif name == "kthread" and not re.search(rf"\bon={arguments[0]} \(Running\)", text):
            complain(f"the thread is not said to run on CPU {arguments[0]}")
        elif name == "cl" and not re.search(rf"CURRENT_CPUNUM = {arguments[-1]}\b", text):
            complain(f"CPU {arguments[-1]}'s own number is not {arguments[-1]}")
    return wrong


def kernel_elf(out: Path) -> Path:
    """The dbg image's kernel with its symbols, from the image's manifest."""
    records = json.loads((out / IMAGES["dbg"]).with_suffix(".debug.json").read_text())
    return out / next(r["debug"] for r in records if r.get("environment") == "kernel")


def check(root: Path, out: Path, logdir: Path, timeout: float) -> tuple[list[str], str]:
    """One session on the dbg image: what is wrong, and a summary of what ran."""
    report = gdb_session.session(
        root, out, out / IMAGES["dbg"], kernel_elf(out), logdir, timeout=timeout,
        stops=[{"breaks": [EARLY], "commands": EARLY_COMMANDS},
               {"breaks": [], "commands": COMMANDS},
               {"breaks": [], "commands": [], "type": TYPED}])
    if isinstance(report, str) or "error" in report:
        return [report if isinstance(report, str) else report["error"]], ""
    for stop in report["stops"]:
        if not stop["reached"]:
            return [f"never got to the stop: {stop['why']}"], ""
    early, booted, _ = report["stops"]
    wrong = judge({"vcpus": report["vcpus"], "runs": booted["runs"]})
    wrong += judge_breakpoint(early["runs"])
    return wrong, f"{len(booted['runs'])} commands read {report['vcpus']} CPUs"


def run_debugger_check(root: Path, out: Path, logdir: Path, timeout: float) -> bool:
    if not Path(gdb_session.LLDB).is_file():
        print(f"{'debugger':<10} SKIP  no {gdb_session.LLDB}")
        return True
    started = time.monotonic()
    wrong, summary = check(root, out, logdir, timeout)
    took = f"{time.monotonic() - started:.1f}s"
    if wrong:
        print(f"{'debugger':<10} FAIL  {len(wrong)} problem(s) · {took} · {logdir}/debug.result.json")
        for line in wrong[:20]:
            print(f"    {line}")
        return False
    print(f"{'debugger':<10} PASS  {summary} · {took}")
    return True
