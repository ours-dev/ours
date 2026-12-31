"""The serial line of a running emulator, as the monitor types at it."""
from __future__ import annotations

import contextlib
import fcntl
import os
import re
import select
import time
from pathlib import Path
from typing import Callable, Iterator

# The shell's own, at the start of a line: a program's output may hold the words.
PROMPT = b"\nours> "
# What system/app/shell takes of one line.
MAX_LINE = 127
MAX_WORDS = 16
# A program and plain words: nothing by which the shell would start a second one.
PLAIN = re.compile(r"[A-Za-z0-9._/-]+(?: [A-Za-z0-9._=:,+/-]+)*")


class Busy(RuntimeError):
    """The console is not free: someone else types, or a program still runs."""


class Overdue(RuntimeError):
    """A program did not end in time, and still runs."""


def fitting(line: str) -> str:
    """|line| with one space between its words. Raises ValueError when it is not
    one program with plain words after it, or is more than the shell takes."""
    # Not split() alone, which would make a line break a space.
    line = " ".join(line.split()) if line.isprintable() else line
    if not PLAIN.fullmatch(line):
        raise ValueError("命令只能是一个程序名加参数，参数里只能有字母、数字和 . _ = : , + / -")
    if len(line) > MAX_LINE or line.count(" ") >= MAX_WORDS:
        raise ValueError(f"命令太长：系统里的 shell 一行最多收 {MAX_LINE} 个字符、{MAX_WORDS} 个词")
    return line


class Console:
    """Types lines into |pipe| and reads what the machine says from |log|. One
    client at a time holds the pipe, by the lock `./ours emu console` takes too."""

    def __init__(self, pipe: Path | None, log: Path | None,
                 send: Callable[[str], None] | None = None, poll: float = 0.02):
        self._pipe = pipe
        self._log = log
        self._send = send
        self._poll = poll
        # Where in the log the line began whose prompt has not come in time.
        self._overdue: int | None = None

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

    def run(self, line: str, patience: float) -> str:
        """Types |line| and returns what was said until the shell asked for the
        next one. The caller holds the console. Raises Overdue after |patience|
        seconds; until that prompt comes it would answer the line typed next, so
        every run() before it raises Busy."""
        if self._overdue is not None:
            if self._until_prompt(self._overdue, 0.0) is None:
                raise Busy("系统里上一个程序还没跑完，等它结束再来")
            self._overdue = None
        start = self._log.stat().st_size
        self._type(line)
        said = self._until_prompt(start, patience)
        if said is None:
            self._overdue = start
            raise Overdue(f"等了 {patience:.0f} 秒还没结束，它还在系统里跑")
        return said

    def _type(self, line: str) -> None:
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

    def _until_prompt(self, start: int, patience: float) -> str | None:
        """The log from |start| to the next prompt; None when none comes."""
        deadline = time.monotonic() + patience
        said = bytearray()
        with self._log.open("rb") as log:
            log.seek(start)
            while True:
                seen = max(0, len(said) - len(PROMPT))
                said += log.read().replace(b"\0", b"")
                end = said.find(PROMPT, seen)
                if end >= 0:
                    return _text(said[:end])
                if time.monotonic() >= deadline:
                    return None
                time.sleep(self._poll)

    def whole_log(self) -> str:
        return _text(self._log.read_bytes().replace(b"\0", b""))


def _text(said: bytes) -> str:
    return said.decode("utf-8", errors="replace")
