"""The serial line of a running emulator, as the monitor types at it."""
from __future__ import annotations

import contextlib
import fcntl
import os
import select
from pathlib import Path
from typing import Callable, Iterator


class Busy(RuntimeError):
    """Someone else types at the console."""


class Console:
    """Types lines into |pipe| and reads what the machine says from |log|. One
    client at a time holds the pipe, by the lock `./ours emu console` takes too."""

    def __init__(self, pipe: Path | None, log: Path | None,
                 send: Callable[[str], None] | None = None):
        self._pipe = pipe
        self._log = log
        self._send = send

    @property
    def usable(self) -> bool:
        can_type = self._send is not None or (self._pipe is not None and self._pipe.exists())
        return can_type and self.has_log

    @property
    def has_log(self) -> bool:
        return self._log is not None and self._log.is_file()

    @contextlib.contextmanager
    def held(self) -> Iterator[None]:
        if self._pipe is None:
            yield
            return
        with open(f"{self._pipe}.lock", "a") as lock:
            try:
                fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
            except BlockingIOError:
                raise Busy("串口正被占用：采样、另一个程序或 `./ours emu console` "
                           "还在用它，等它结束或按 Ctrl-] 断开") from None
            yield

    def type(self, line: str) -> None:
        if self._send is not None:
            self._send(line)
            return
        writer = os.open(str(self._pipe), os.O_WRONLY | os.O_NONBLOCK)
        try:
            left = (line + "\n").encode("utf-8")
            while left:
                select.select([], [writer], [], 5.0)
                left = left[os.write(writer, left):]
        finally:
            os.close(writer)

    def end(self) -> int:
        """Where the log ends now, for said_since()."""
        return self._log.stat().st_size

    def said_since(self, offset: int) -> str:
        with self._log.open("rb") as log:
            log.seek(offset)
            return log.read().replace(b"\0", b"").decode("utf-8", errors="replace")
