"""The samples of a running machine and the HTTP server that hands them to the
page."""
from __future__ import annotations

import json
import threading
import time
from collections import deque
from contextlib import AbstractContextManager
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
from typing import Callable

from ours.emu.qmp import QmpError
from ours.monitor import catalogue, model

PAGE = Path(__file__).with_name("page.html")

# A way into the guest's memory, held only while one sample is taken.
Session = Callable[[], AbstractContextManager[model.Read]]


# What a reading of the guest's memory may fail with.
FAILURES = (OSError, ValueError, QmpError, model.Mismatch, model.NotReady)


class Monitor:
    """The last |history| points of one machine. sample() and poll() are called
    from one thread; snapshot() from any."""

    def __init__(self, layout: model.Layout, cpus: int, session: Session, history: int = 120,
                 interval: float = 1.0, clock: Callable[[], float] = time.monotonic):
        self._layout = layout
        self._cpus = cpus
        self._session = session
        self._interval = interval
        self._clock = clock
        self._reader: model.Reader | None = None
        self._previous: tuple[float, list] | None = None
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
        try:
            with self._session() as read:
                if self._reader is None:
                    self._reader = model.Reader(self._layout, read, self._cpus)
                began = self._clock()
                counts = self._reader.sample(read)
                at = (began + self._clock()) / 2
        except FAILURES as error:
            self._fail(error)
            return
        busy = [100.0 * (self._looks - halted) / self._looks if self._looks else None
                for halted in self._halted]
        self._looks = 0
        self._halted = [0] * self._cpus
        with self._lock:
            self._error = None
            self._counters = self._reader.counters
            self._metrics = catalogue.offered(self._counters)
            if self._previous:
                before_at, before = self._previous
                self._points.append(
                    (at, model.points(self._counters, before, counts, at - before_at),
                     catalogue.values(self._metrics, self._counters, before, counts), busy))
        self._previous = (at, counts)

    def snapshot(self) -> dict:
        with self._lock:
            return {
                "cpus": self._cpus,
                "interval": self._interval,
                "history": self._points.maxlen,
                "error": self._error,
                "counters": [{"name": c.name, "module": catalogue.module_of(c.name),
                              "rate": c.is_rate, "fold": model.FOLDS[c.kind]}
                             for c in self._counters],
                "derived": [{"title": m.title, "module": m.module, "unit": m.unit,
                             "per_cpu": m.per_cpu} for m in self._metrics],
                "times": [at for at, _, _, _ in self._points],
                "points": [raw for _, raw, _, _ in self._points],
                "derived_points": [derived for _, _, derived, _ in self._points],
                "busy": [busy for _, _, _, busy in self._points],
                "totals": catalogue.totals(self._counters,
                                           [raw for _, raw, _, _ in self._points]),
            }


def server(monitor: Monitor, port: int) -> ThreadingHTTPServer:
    """Serves the page and monitor.snapshot() to this host only."""

    class Handler(BaseHTTPRequestHandler):
        def do_GET(self) -> None:
            if self.path == "/":
                self._send("text/html; charset=utf-8", PAGE.read_bytes())
            elif self.path == "/data":
                self._send("application/json", json.dumps(monitor.snapshot()).encode())
            else:
                self.send_error(404)

        def _send(self, kind: str, body: bytes) -> None:
            self.send_response(200)
            self.send_header("Content-Type", kind)
            self.send_header("Content-Length", str(len(body)))
            self.send_header("Cache-Control", "no-store")
            self.end_headers()
            self.wfile.write(body)

        def log_message(self, *args) -> None:
            pass

    return ThreadingHTTPServer(("127.0.0.1", port), Handler)
