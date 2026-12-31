"""On-demand sampling profiler and interactive flame graph pipeline.

Drives `/boot/bin/profile` over the emulator's console FIFO (honoring the same
`<console>.lock` as `./ours emu console`), scans the serial log for existing
`PROF1`/`SAMPB` dumps, or accepts imported `.folded`/raw dumps. Symbolizes raw
dumps via the build's `prof-fold` host binary and produces nested flame graph
trees plus Top-N Self/Total function tables.
"""
from __future__ import annotations

import json
import re
import subprocess
import tempfile
import threading
import time
import uuid
from collections import deque
from pathlib import Path
from typing import Callable, Iterable

from ours.monitor import programs
from ours.monitor.console import Console, fitting
from ours.perf import flamegraph as perf_flamegraph

VALID_MODES = ("watch", "demo", "exec")
VALID_TARGETS = ("both", "kernel", "user")
# Seconds the guest may take to print its samples.
PRINTING = 60.0
MAX_PERIOD_US = 100_000
PERIOD_RE = re.compile(r"--period-us (\d+)")
# The share of lost samples that changes no order among the hot functions.
FEW_LOST = 0.05
PROF_STATS_RE = re.compile(
    r"prof-fold:\s*(\d+)\s+samples\s*\((\d+)\s+dropped,\s*(\d+)\s+ticks unmatched\)"
    r"(?:,\s*load base\s*(0x[0-9a-fA-F]+))?"
)
PROF_PROCS_RE = re.compile(
    r"prof-fold:\s*(\d+)\s+processes described their code,\s*(\d+)\s+ELFs listed"
)
# A process of a dump, by its koid and the build ID of its first module.
PROCESS_RE = re.compile(r"^PROFP (\d+)\n(?:\{\{\{reset\}\}\}\n)?"
                        r"\{\{\{module:0:[^:\n]*:elf:([0-9a-f]+)\}\}\}", re.M)
OWNER_RE = re.compile(r"pid (\d+);tid \d+")
KERNEL_THREADS = "内核线程"
USER = " [user]"
RETURNS_RE = re.compile(r"^(?!.*\boperator\b)[\w:*& ]+ (?=[\w:~']+$)")
# Parameters, which only the functions that others are declared in still have here.
PARAMETERS_RE = re.compile(r"(?<!operator)\([^()]*\)")
ABI_TAG_RE = re.compile(r"\[abi:\w+\]")
# The entry of a packed vtable: the method it calls is the name to show.
PACKED_RE = re.compile(r"gktl::VtablePacker<.*?>::pack<&([\w:~]+)")


def complaint(captured: str) -> str:
    """Why a run of the guest's profiler left no dump: its own last line, or the
    shell's; the kernel's log runs through both."""
    lines = [line.strip() for line in captured.splitlines() if line.strip()]
    said = [line for line in lines if line.startswith(("profile: ", "shell: "))]
    return next((line for line in reversed(said) if line.startswith("profile: ")),
                (said or lines or ["（什么都没说）"])[-1])


def parse_folded(text: str) -> dict[str, int]:
    """Parses `frame1;frame2;... COUNT` folded stack lines."""
    folded: dict[str, int] = {}
    for raw in text.splitlines():
        line = raw.strip()
        if not line or line.startswith("#"):
            continue
        stack, sep, count = line.rpartition(" ")
        if not sep or not stack or not count.isdigit():
            raise ValueError(f"invalid folded line: {line[:80]!r}")
        value = int(count)
        if value <= 0:
            continue
        folded[stack] = folded.get(stack, 0) + value
    return folded


def process_names(dump: str, debug_json: Path | None) -> dict[int, str]:
    """The program each process of |dump| runs: the ELF of the image whose build
    ID its first module has. A process of a program not listed is left out."""
    try:
        listed = json.loads(debug_json.read_text("utf-8")) if debug_json else []
    except (OSError, ValueError):
        return {}
    by_id = {}
    for item in listed:
        if item.get("debug") and item.get("elf_build_id"):
            try:
                build_id = (debug_json.parent / item["elf_build_id"]).read_text("utf-8").strip()
            except OSError:
                continue
            by_id[build_id] = Path(item["debug"]).name
    return {int(koid): by_id[build_id] for koid, build_id in PROCESS_RE.findall(dump)
            if build_id in by_id}


def by_program(folded: dict[str, int], names: dict[int, str]) -> dict[str, int]:
    """|folded| with a program's name in place of `pid N;tid M`, so that each run
    of a program and each of its threads add up."""
    merged: dict[str, int] = {}
    for stack, count in folded.items():
        owner = OWNER_RE.match(stack)
        if owner:
            koid = int(owner[1])
            name = KERNEL_THREADS if koid == 0 else \
                f"程序 {names[koid]}" if koid in names else f"进程 {koid}"
            stack = name + stack[owner.end():]
        merged[stack] = merged.get(stack, 0) + count
    return merged


def is_owner(name: str) -> bool:
    """Whether the frame says whose stack it is and is not a function."""
    return name == KERNEL_THREADS or name.startswith(("程序 ", "进程 ", "pid ", "tid "))


def short_name(name: str) -> str:
    if is_owner(name):
        return name
    if packed := PACKED_RE.search(name):
        return packed[1]
    short = perf_flamegraph.short_name(name[:-len(USER)] if name.endswith(USER) else name)
    short, found = ABI_TAG_RE.sub("", short), 1
    while found:  # A parameter's type can have parameters.
        short, found = PARAMETERS_RE.subn("", short)
    # A template's name comes with the type it returns.
    return RETURNS_RE.sub("", short)


def classify_frame(name: str) -> str:
    if is_owner(name):
        return "task"
    if name.endswith(USER):
        return "user"
    lower = name.lower()
    if "idlepowerthread" in lower or "::halt" in lower or "idle" in lower:
        return "idle"
    if "syscall" in lower or "dispatcher" in lower:
        return "syscall"
    if "scheduler" in lower or "ours::task" in lower or "runqueue" in lower or "balancer" in lower:
        return "sched"
    if "ours::mm" in lower or "paging::" in lower or "pmzone" in lower or "pmm" in lower or "vmo" in lower:
        return "mm"
    if "irq" in lower or "timer" in lower or "tick" in lower or "apic" in lower or "clocksource" in lower \
            or "exception" in lower:
        return "irq"
    if "spinlock" in lower or "mutex" in lower or "waitqueue" in lower or "chainlock" in lower or "sync::" in lower:
        return "sync"
    return "kernel"


def build_flame_data(folded: dict[str, int], top_n: int = 30) -> dict:
    """Builds nested flame tree and Self/Total hot function tables from folded stacks."""
    root: dict = {"name": "all", "value": 0, "self": 0, "children": {}}
    self_counts: dict[str, int] = {}
    total_counts: dict[str, int] = {}
    group_counts: dict[str, int] = {}
    kernel_samples = 0
    user_samples = 0

    for stack, count in folded.items():
        frames = [frame for frame in stack.split(";") if frame]
        if not frames:
            continue
        if frames[-1].endswith(USER):
            # Only the leaf is marked, and user code is called by user code alone.
            frames = [frame if is_owner(frame) or frame.endswith(USER) else frame + USER
                      for frame in frames]
        root["value"] += count
        leaf_group = classify_frame(frames[-1])
        group_counts[leaf_group] = group_counts.get(leaf_group, 0) + count
        if frames[-1].endswith(USER):
            user_samples += count
        else:
            kernel_samples += count

        node = root
        seen_in_stack: set[str] = set()
        for idx, frame in enumerate(frames):
            child = node["children"].get(frame)
            if child is None:
                child = node["children"][frame] = {
                    "name": frame, "value": 0, "self": 0, "children": {},
                }
            child["value"] += count
            if idx == len(frames) - 1:
                child["self"] += count
                self_counts[frame] = self_counts.get(frame, 0) + count
            if frame not in seen_in_stack:
                seen_in_stack.add(frame)
                total_counts[frame] = total_counts.get(frame, 0) + count
            node = child

    total = root["value"]

    def pack(node: dict) -> dict:
        children = sorted(node["children"].values(), key=lambda c: (-c["value"], c["name"]))
        name = node["name"]
        return {
            "name": name,
            "short": "all" if name == "all" else short_name(name),
            "value": node["value"],
            "self": node["self"],
            "group": "root" if name == "all" else classify_frame(name),
            "children": [pack(c) for c in children],
        }

    def make_row(name: str) -> dict:
        s_cnt = self_counts.get(name, 0)
        t_cnt = total_counts.get(name, 0)
        return {
            "name": name,
            "short": short_name(name),
            "group": classify_frame(name),
            "self": s_cnt,
            "self_pct": round(100.0 * s_cnt / total, 2) if total else 0.0,
            "total": t_cnt,
            "total_pct": round(100.0 * t_cnt / total, 2) if total else 0.0,
        }

    func_names = [name for name in total_counts if not is_owner(name)]
    top_self = sorted(
        (make_row(name) for name in func_names if self_counts.get(name, 0) > 0),
        key=lambda row: (-row["self"], -row["total"], row["name"]),
    )[:top_n]
    top_total = sorted(
        (make_row(name) for name in func_names),
        key=lambda row: (-row["total"], -row["self"], row["name"]),
    )[:top_n]

    subsystem_breakdown = [
        {
            "group": group,
            "samples": cnt,
            "pct": round(100.0 * cnt / total, 2) if total else 0.0,
        }
        for group, cnt in sorted(group_counts.items(), key=lambda item: (-item[1], item[0]))
    ]
    idle_samples = group_counts.get("idle", 0)
    active_compute_pct = round(100.0 * (total - idle_samples) / total, 1) if total else 0.0

    return {
        "total_samples": total,
        "kernel_samples": kernel_samples,
        "user_samples": user_samples,
        "unique_stacks": len(folded),
        "subsystem_breakdown": subsystem_breakdown,
        "active_compute_pct": active_compute_pct,
        "tree": pack(root),
        "top_self": top_self,
        "top_total": top_total,
    }


def validate_capture_request(payload: dict) -> str:
    """Validates a capture request and returns a safe guest shell command."""
    if not isinstance(payload, dict):
        raise ValueError("capture request must be a JSON object")
    mode = payload.get("mode", "watch")
    if mode not in VALID_MODES:
        raise ValueError(f"unsupported mode: {mode!r}")
    if mode == "demo":
        return "profile"

    seconds = payload.get("seconds", 3)
    if isinstance(seconds, bool) or not isinstance(seconds, int) or not (1 <= seconds <= 30):
        raise ValueError("seconds must be an integer between 1 and 30")
    targets = payload.get("targets", "both")
    if targets not in VALID_TARGETS:
        raise ValueError(f"targets must be one of {', '.join(VALID_TARGETS)}")
    period_us = payload.get("period_us", 1000)
    if isinstance(period_us, bool) or not isinstance(period_us, int) or not (100 <= period_us <= MAX_PERIOD_US):
        raise ValueError("period_us must be an integer between 100 and 100000")

    base = f"profile --seconds {seconds} --targets {targets} --period-us {period_us}"
    if mode == "watch":
        return base

    # The command by itself first: with the profiler's words before it, it always
    # starts with a program.
    return fitting(f"{base} --exec {fitting(str(payload.get('command') or ''))}")


def further_apart(command: str, meta: dict) -> str | None:
    """|command| with its samples so far apart that a run like the one of |meta|
    loses none; None when that one lost few. The guest keeps what fits its
    buffers and drops what comes later, so a run with losses shows how a program
    began and not where its time went."""
    kept, lost = meta.get("samples", 0), meta.get("dropped", 0)
    if not kept or lost <= FEW_LOST * (kept + lost):
        return None
    # A quarter more, since two runs are not alike.
    return PERIOD_RE.sub(lambda found: f"--period-us "
                         f"{min(MAX_PERIOD_US, int(found[1]) * (kept + lost) * 5 // (kept * 4))}",
                         command, count=1)


def hottest(capture: dict, count: int = 5) -> tuple[int, list[dict]]:
    """How many samples of |capture| found something running, and the functions
    that most of those found, with their share of them."""
    busy = capture["total_samples"] - sum(part["samples"] for part in capture["subsystem_breakdown"]
                                          if part["group"] == "idle")
    rows = [row for row in capture["top_self"] if row["group"] != "idle"][:count]
    return busy, [{"name": row["name"], "short": row["short"], "group": row["group"],
                   "pct": round(100.0 * row["self"] / busy, 1)} for row in rows]


def _is_dump_line(line: str) -> bool:
    stripped = line.strip()
    return (
        stripped.startswith("PROFP ")
        or stripped.startswith("{{{")
        or stripped.startswith("PROF1 ")
        or stripped.startswith("SAMP ")
        or stripped.startswith("SAMPB ")
    )


def extract_latest_dump(log_text: str) -> str | None:
    """Extracts the latest complete PROF1/SAMP(B) dump block from console output."""
    lines = log_text.splitlines()

    # Prefer explicit PROF_BEGIN .. PROF_END markers when present.
    end_idx = None
    for idx in range(len(lines) - 1, -1, -1):
        if lines[idx].strip() == "PROF_END":
            end_idx = idx
            break
    if end_idx is not None:
        for start_idx in range(end_idx - 1, -1, -1):
            if lines[start_idx].strip() == "PROF_BEGIN":
                body = [line.strip() for line in lines[start_idx + 1:end_idx] if _is_dump_line(line)]
                if any(line.startswith("PROF1 ") for line in body):
                    return "\n".join(body) + "\n"
                break

    # Fallback: locate the last PROF1 header and pull adjacent PROFP/markup + SAMP(B) lines.
    prof1_idx = None
    for idx in range(len(lines) - 1, -1, -1):
        if lines[idx].strip().startswith("PROF1 "):
            prof1_idx = idx
            break
    if prof1_idx is None:
        return None

    start = prof1_idx
    while start > 0:
        prev = lines[start - 1].strip()
        if prev.startswith("PROFP ") or prev.startswith("{{{") or prev == "":
            start -= 1
        else:
            break

    end = prof1_idx + 1
    while end < len(lines):
        curr = lines[end].strip()
        if curr.startswith("SAMP ") or curr.startswith("SAMPB "):
            end += 1
        elif curr.startswith("profile:") or curr == "PROF_END" or curr.startswith("ours>"):
            break
        elif curr == "":
            end += 1
        else:
            break

    body = [line.strip() for line in lines[start:end] if _is_dump_line(line)]
    return "\n".join(body) + "\n" if body else None


def parse_prof_fold_stats(stderr: str) -> dict:
    meta: dict = {"samples": 0, "dropped": 0, "unmatched": 0, "processes": 0, "elfs": 0}
    m = PROF_STATS_RE.search(stderr)
    if m:
        meta["samples"] = int(m.group(1))
        meta["dropped"] = int(m.group(2))
        meta["unmatched"] = int(m.group(3))
        if m.group(4):
            meta["load_base"] = m.group(4)
    p = PROF_PROCS_RE.search(stderr)
    if p:
        meta["processes"] = int(p.group(1))
        meta["elfs"] = int(p.group(2))
    return meta


def locate_prof_fold(image: Path) -> Path | None:
    candidate = image.parent / "host/obj/kernel/lib/sampler/cli/prof-fold"
    return candidate if candidate.is_file() else None


class Profiler:
    """Single-flight sampler controller, log parser, and capture history store."""

    def __init__(
        self,
        kernel_elf: Path | None = None,
        debug_json: Path | None = None,
        prof_fold: Path | None = None,
        console: Console | None = None,
        history: int = 20,
        fold_runner: Callable[[str], tuple[str, dict]] | None = None,
    ):
        self._kernel_elf = kernel_elf
        self._debug_json = debug_json
        self._prof_fold = prof_fold
        self._console = console or Console(None, None)
        self._fold_runner = fold_runner

        self._lock = threading.Lock()
        self._state = "idle"
        self._message = ""
        self._error: str | None = None
        self._started_at: float | None = None
        self._worker: threading.Thread | None = None
        # Whose samples are being taken, or were last.
        self._program: str | None = None
        self._captures: deque = deque(maxlen=history)
        self._active_id: str | None = None

    @property
    def has_prof_fold(self) -> bool:
        return self._fold_runner is not None or (
            self._prof_fold is not None and self._prof_fold.is_file()
            and self._kernel_elf is not None and self._kernel_elf.is_file()
        )

    @property
    def can_capture(self) -> bool:
        return self.has_prof_fold and self._console.usable

    def wait_idle(self, timeout: float = 10.0) -> None:
        worker = self._worker
        if worker is not None:
            worker.join(timeout=timeout)

    def _run_prof_fold(self, dump_text: str) -> tuple[str, dict]:
        if self._fold_runner is not None:
            return self._fold_runner(dump_text)
        if not self.has_prof_fold:
            raise RuntimeError("prof-fold 或内核 ELF 不可用，请先执行 `./ours build`")
        assert self._prof_fold is not None and self._kernel_elf is not None
        with tempfile.NamedTemporaryFile("w", suffix=".txt", encoding="utf-8", delete=False) as tmp:
            tmp.write(dump_text)
            tmp_path = Path(tmp.name)
        try:
            cmd = [str(self._prof_fold), "--elf", str(self._kernel_elf),
                   "--samples", str(tmp_path)]
            if self._debug_json is not None and self._debug_json.is_file():
                cmd += ["--debug-json", str(self._debug_json)]
            proc = subprocess.run(cmd, capture_output=True, text=True, errors="replace", timeout=30)
            if proc.returncode != 0:
                raise RuntimeError(proc.stderr.strip() or f"prof-fold 失败 ({proc.returncode})")
            return proc.stdout, parse_prof_fold_stats(proc.stderr)
        finally:
            tmp_path.unlink(missing_ok=True)

    def _record_capture(self, folded_text: str, meta: dict, source: str, label: str,
                        command: str = "", dump: str = "", output: Iterable[str] = ()) -> dict:
        folded = by_program(parse_folded(folded_text), process_names(dump, self._debug_json))
        flame = build_flame_data(folded)
        meta = dict(meta)
        if meta.get("samples", 0) == 0:
            meta["samples"] = flame["total_samples"]
        samples = int(meta.get("samples") or 0)
        dropped = int(meta.get("dropped") or 0)
        attempted = samples + dropped
        meta["drop_rate_pct"] = round(100.0 * dropped / attempted, 2) if attempted > 0 else 0.0
        line = command.partition(" --exec ")[2]
        capture = {
            "id": uuid.uuid4().hex[:8],
            "created_at": time.strftime("%H:%M:%S"),
            "source": source,
            "label": label,
            "command": command,
            "ended": time.time(),
            "program": line.partition(" ")[0] or None,
            "line": line,
            "output": list(output),
            "meta": meta,
            **flame,
        }
        with self._lock:
            self._captures.appendleft(capture)
            self._active_id = capture["id"]
            self._state = "ready"
            self._error = None
            self._message = f"完成：{flame['total_samples']} 条样本"
            self._started_at = None
        return capture

    def start_capture(self, payload: dict) -> tuple[int, dict]:
        try:
            command = validate_capture_request(payload)
        except ValueError as error:
            return 400, {"error": str(error)}
        if not self.can_capture:
            return 400, {"error": "当前模拟器不支持串口触发采样（缺少 console、log 或 prof-fold）"}

        seconds = int(payload.get("seconds", 3)) if payload.get("mode", "watch") != "demo" else 8
        mode = payload.get("mode", "watch")
        program = command.partition(" --exec ")[2].split(" ")[0] or None
        label = {
            "demo": "演示",
            "watch": f"看现在 {seconds} 秒",
            "exec": f"程序 {str(payload.get('command') or '').strip()}",
        }[mode]

        with self._lock:
            if self._state in ("capturing", "folding"):
                return 409, {"error": "已有采样正在进行中"}
            self._state = "capturing"
            self._program = program
            self._error = None
            self._message = f"正在执行 `{command}`..."
            self._started_at = time.monotonic()

        worker = threading.Thread(
            target=self._capture_worker,
            args=(command, seconds, label, program),
            daemon=True,
        )
        self._worker = worker
        worker.start()
        return 202, self.status()

    def _capture_worker(self, command: str, seconds: int, label: str, program: str | None) -> None:
        try:
            with self._console.held():
                programs.prepare(self._console, command)
                folded_text, meta, dump, output = self._captured(command, seconds)
                if program and (slower := further_apart(command, meta)):
                    command = slower
                    self._enter("capturing", "丢了一部分样本，正在放慢重采一次...")
                    folded_text, meta, dump, output = self._captured(command, seconds)
            self._record_capture(folded_text, meta, source="capture", label=label, command=command,
                                 dump=dump, output=output)
        except Exception as error:
            with self._lock:
                self._state = "error"
                self._error = str(error)
                self._message = str(error)
                self._started_at = None

    def _enter(self, state: str, message: str) -> None:
        with self._lock:
            self._state = state
            self._message = message

    def _captured(self, command: str, seconds: int) -> tuple[str, dict, str, list[str]]:
        """The folded stacks, the numbers and the dump of one sampled run, and the
        last lines of the program in it. The caller holds the console."""
        # The guest prints the samples once it has them all.
        captured = self._console.run(command, seconds + PRINTING)
        dump = extract_latest_dump(captured)
        if not dump:
            raise RuntimeError(f"采样程序没有交出结果。它说：{complaint(captured)}")
        self._enter("folding", "正在把地址换成函数名并合并调用栈...")
        # The samples come once the program has ended.
        output = programs.printed(captured.partition("PROF_BEGIN")[0])[-programs.LINES_KEPT:]
        return (*self._run_prof_fold(dump), dump, output)

    def load_from_log(self) -> tuple[int, dict]:
        if not self._console.has_log:
            return 404, {"error": "当前模拟器没有可读的串口日志"}
        dump = extract_latest_dump(self._console.whole_log())
        if not dump:
            return 404, {"error": "串口日志中还没有找到 PROF1/SAMPB 采样记录"}
        try:
            folded_text, meta = self._run_prof_fold(dump)
            self._record_capture(folded_text, meta, source="log", label="串口最近采样", dump=dump)
        except Exception as error:
            return 400, {"error": str(error)}
        return 200, self.status()

    def import_text(self, text: str, label: str = "导入采样") -> tuple[int, dict]:
        if not text or not text.strip():
            return 400, {"error": "导入内容不能为空"}
        clean_label = (label or "导入采样").strip()[:60]
        try:
            if "PROF1 " in text:
                dump = extract_latest_dump(text)
                if not dump:
                    return 400, {"error": "未找到完整的 PROF1/SAMPB 采样块"}
                folded_text, meta = self._run_prof_fold(dump)
            else:
                folded_text = text
                dump = ""
                meta = {"samples": 0, "dropped": 0, "unmatched": 0, "processes": 0, "elfs": 0}
            self._record_capture(folded_text, meta, source="import", label=clean_label, dump=dump)
        except Exception as error:
            return 400, {"error": str(error)}
        return 200, self.status()

    def select(self, capture_id: str) -> tuple[int, dict]:
        with self._lock:
            if not any(item["id"] == capture_id for item in self._captures):
                return 404, {"error": f"未找到采样记录 {capture_id}"}
            self._active_id = capture_id
        return 200, self.status()

    def status(self) -> dict:
        with self._lock:
            active = next((item for item in self._captures if item["id"] == self._active_id), None)
            elapsed = (round(time.monotonic() - self._started_at, 1)
                       if self._started_at is not None else None)
            history = []
            for item in self._captures:
                busy, hot = hottest(item)
                history.append({
                    "id": item["id"],
                    "created_at": item["created_at"],
                    "source": item["source"],
                    "label": item["label"],
                    "command": item["command"],
                    "total_samples": item["total_samples"],
                    "dropped": item["meta"].get("dropped", 0),
                    "active_compute_pct": item["active_compute_pct"],
                    "drop_rate_pct": item["meta"].get("drop_rate_pct", 0.0),
                    "ended": item["ended"],
                    "program": item["program"],
                    "line": item["line"],
                    "output": item["output"],
                    "busy_samples": busy,
                    "hot": hot,
                })
            return {
                "state": self._state,
                "message": self._message,
                "error": self._error,
                "elapsed": elapsed,
                "program": self._program,
                "can_capture": self.can_capture,
                "has_log": self._console.has_log,
                "has_prof_fold": self.has_prof_fold,
                "active_id": self._active_id,
                "history": history,
                "active": active,
            }
