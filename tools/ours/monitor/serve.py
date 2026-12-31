"""The samples of a running machine and the HTTP server that hands them to the
page."""
from __future__ import annotations

import json
import struct
import threading
import time
from collections import deque
from contextlib import AbstractContextManager
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
from typing import Callable

from ours.emu.qmp import QmpError
from ours.monitor import analysis, catalogue, explain, health, model, programs, runtime, tasks
from ours.monitor import profiler as monitor_profiler
from ours.monitor.console import Console

HERE = Path(__file__).resolve().parent
DIST = HERE / "dist"
# Built from web/ by `npm run build` there, and checked in. Nothing else is served.
ASSETS = {
    "/": (DIST / "index.html", "text/html; charset=utf-8"),
    "/app.js": (DIST / "app.js", "text/javascript; charset=utf-8"),
    "/app.css": (DIST / "app.css", "text/css; charset=utf-8"),
}
MAX_POST_BYTES = 16 << 20

# A way into the guest's memory, held only while one sample is taken.
Session = Callable[[], AbstractContextManager[model.Read]]


# What a reading of the guest's memory may fail with.
FAILURES = (OSError, ValueError, QmpError, model.Mismatch, model.NotReady)


class Monitor:
    """The last |history| points of one machine. sample() and poll() are called
    from one thread; snapshot() from any."""

    def __init__(self, layout: model.Layout, cpus: int, session: Session, history: int = 120,
                 interval: float = 1.0, clock: Callable[[], float] = time.monotonic,
                 runtime_layout: runtime.RuntimeLayout | None = None,
                 runtime_reason: str | None = None,
                 instance_name: str | None = None):
        self._layout = layout
        self._cpus = cpus
        self._session = session
        self._interval = interval
        self._clock = clock
        self._instance_name = instance_name
        self._reader: model.Reader | None = None
        self._runtime_reader = (runtime.RuntimeReader(runtime_layout, cpus)
                                if runtime_layout is not None else None)
        self._runtime_reason = runtime_reason
        self._runtime_state: dict = {
            "available": False,
            "reason": runtime_reason or ("waiting for first sample" if runtime_layout else "not configured"),
            "cpus": [],
            "nodes": [],
        }
        self._previous: tuple[float, list, tuple[int, int, int] | None] | None = None
        # Looks since the last sample, and how many found each CPU halted.
        self._looks = 0
        self._halted = [0] * cpus
        self._lock = threading.Lock()
        self._counters: list[model.Counter] = []
        self._metrics: list[catalogue.Metric] = []
        self._points: deque = deque(maxlen=history)
        self._error: str | None = None

    def poll(self) -> None:
        """Looks once at which CPUs are halted. A point's busy share is that of
        the looks since the point before it."""
        if self._reader is None:
            return
        try:
            with self._session() as read:
                halted = self._reader.halted(read)
        except FAILURES as error:
            self._fail(error)
            return
        self._looks += 1
        self._halted = [count + now for count, now in zip(self._halted, halted)]

    def _fail(self, error: Exception) -> None:
        # What was found may not hold for the machine that answers next.
        self._reader = None
        self._previous = None
        with self._lock:
            self._error = str(error)

    def sample(self) -> None:
        rt_state: dict | None = None
        try:
            with self._session() as read:
                if self._reader is None:
                    self._reader = model.Reader(self._layout, read, self._cpus)
                began = self._clock()
                counts = self._reader.sample(read)
                at = (began + self._clock()) / 2
                if self._runtime_reader is not None:
                    try:
                        rt_state = self._runtime_reader.sample(read)
                    except (OSError, ValueError, KeyError, struct.error, QmpError,
                            model.Mismatch, model.NotReady) as rt_err:
                        rt_state = {"available": False, "reason": str(rt_err),
                                    "cpus": [], "nodes": []}
        except FAILURES as error:
            self._fail(error)
            return
        busy = [100.0 * (self._looks - halted) / self._looks if self._looks else None
                for halted in self._halted]
        self._looks = 0
        self._halted = [0] * self._cpus
        mem_now = catalogue.zone_memory_totals(rt_state)
        with self._lock:
            self._error = None
            self._counters = self._reader.counters
            self._metrics = catalogue.offered(self._counters)
            if rt_state is not None:
                self._runtime_state = rt_state
            if self._previous:
                before_at, before, before_mem = self._previous
                dt = at - before_at
                if mem_now is not None and before_mem is not None and dt > 0:
                    pm_net_bw: float | None = (mem_now[0] - before_mem[0]) * 4.0 / dt
                else:
                    pm_net_bw = None
                self._points.append(
                    (at, model.points(self._counters, before, counts, dt),
                     catalogue.values(self._metrics, self._counters, before, counts, dt),
                     busy, mem_now, pm_net_bw))
        self._previous = (at, counts, mem_now)

    def snapshot(self) -> dict:
        with self._lock:
            raw_points = [raw for _, raw, _, _, _, _ in self._points]
            derived_points = [derived for _, _, derived, _, _, _ in self._points]
            busy_rows = [busy for _, _, _, busy, _, _ in self._points]
            pm_net_bw = [net_bw for _, _, _, _, _, net_bw in self._points]
            snapshot = {
                "schema": 1,
                "name": self._instance_name,
                "cpus": self._cpus,
                "interval": self._interval,
                "history": self._points.maxlen,
                "error": self._error,
                "counters": [{"name": c.name, "module": catalogue.module_of(c.name),
                              "rate": c.is_rate, "fold": model.FOLDS[c.kind],
                              **explain.counter(c.name)}
                             for c in self._counters],
                "derived": [{"title": m.title, "module": m.module, "unit": m.unit,
                             "per_cpu": m.per_cpu, **explain.metric(m.title)} for m in self._metrics],
                "times": [at for at, _, _, _, _, _ in self._points],
                "points": raw_points,
                "derived_points": derived_points,
                "busy": busy_rows,
                "totals": [{**total, "meaning": explain.TOTALS[total["title"]]}
                           for total in catalogue.totals(self._counters, raw_points)],
                "runtime": self._runtime_state,
                "analytics": catalogue.analytics(
                    self._counters, raw_points, self._metrics, derived_points,
                    busy_rows, self._cpus, self._runtime_state, pm_net_bw),
            }
        snapshot["findings"] = analysis.findings(snapshot)
        snapshot["health"] = health.health(snapshot)
        return snapshot


def server(monitor: Monitor, port: int,
           profiler: monitor_profiler.Profiler | None = None,
           runner: programs.Runner | None = None) -> ThreadingHTTPServer:
    """Serves the page, monitor.snapshot(), the profiler, the guest's programs
    and this machine's builds and tests to this host only."""
    prof = profiler or monitor_profiler.Profiler()
    guest = runner or programs.Runner(Console(None, None), ())

    class Handler(BaseHTTPRequestHandler):
        def do_GET(self) -> None:
            if self.path in ASSETS:
                self._file(*ASSETS[self.path])
            elif self.path == "/data":
                self._send_json(200, monitor.snapshot())
            elif self.path == "/profile":
                self._send_json(200, prof.status())
            elif self.path == "/run":
                self._send_json(200, guest.status())
            elif self.path == "/tasks":
                self._send_json(200, tasks.view())
            else:
                self.send_error(404)

        def do_POST(self) -> None:
            actions = {
                "/run": guest.start,
                "/profile/capture": prof.start_capture,
                "/profile/from-log": lambda _: prof.load_from_log(),
                "/profile/import": lambda payload: prof.import_text(
                    str(payload.get("text") or ""), str(payload.get("label") or "导入采样")),
                "/profile/select": lambda payload: prof.select(str(payload.get("id") or "")),
            }
            if self.path not in actions:
                self.send_error(404)
                return
            # A page of another site can post here too, and a post types at the guest.
            origin = self.headers.get("Origin")
            if origin is not None and origin != f"http://{self.headers.get('Host')}":
                self._send_json(403, {"error": "only this page may do that"})
                return
            payload = self._read_json()
            if payload is None:
                return
            self._send_json(*actions[self.path](payload))

        def _read_json(self) -> dict | None:
            try:
                length = int(self.headers.get("Content-Length", "0"))
            except ValueError:
                self._send_json(400, {"error": "invalid Content-Length"})
                return None
            if length < 0 or length > MAX_POST_BYTES:
                self._send_json(413, {"error": "request body too large"})
                return None
            raw = self.rfile.read(length) if length else b"{}"
            try:
                body = json.loads(raw.decode("utf-8"))
            except (UnicodeDecodeError, json.JSONDecodeError):
                self._send_json(400, {"error": "invalid JSON body"})
                return None
            if not isinstance(body, dict):
                self._send_json(400, {"error": "JSON body must be an object"})
                return None
            return body

        def _file(self, path: Path, kind: str) -> None:
            try:
                body = path.read_bytes()
            except OSError:
                self.send_error(404)
                return
            self._send(200, kind, body)

        def _send_json(self, status: int, data: dict) -> None:
            self._send(status, "application/json",
                       json.dumps(data, allow_nan=False).encode("utf-8"))

        def _send(self, status: int, kind: str, body: bytes) -> None:
            self.send_response(status)
            self.send_header("Content-Type", kind)
            self.send_header("Content-Length", str(len(body)))
            self.send_header("Cache-Control", "no-store")
            self.end_headers()
            self.wfile.write(body)

        def log_message(self, *args) -> None:
            pass

    return ThreadingHTTPServer(("127.0.0.1", port), Handler)
