"""The kernel shell's end of the serial line: a booted QEMU that says text and
takes commands.

The kernel shell (//kernel/lib/kshell) reads COM1 and runs registered console
commands (//kernel/commands, and `ktest`). A command is done when the shell
prints its "kshell> " prompt again. The prompt ends no line, so the serial port
is read in raw chunks rather than by line, or a quiet image would never show
it.

A command longer than the kernel shell's line (kshell::LineBuffer::CAPACITY),
or with more arguments than a command takes (gktl::MAX_OPTIONS), is refused
before anything boots: the shell would run nothing of it. Both limits are read
from their declarations.

Once the kernel has printed its first line, a console silent for the wait's
limit means every CPU has stopped, and QEMU's monitor, one of this console's
own, is sent `nmi`: the NMI reaches the boot CPU, which asks every CPU for its
state and prints the lockup report, and the panic ends the machine. The wait in
hand then fails, with the report kept in the log. One `nmi` per console, and
none once a panic has begun. A wait whose timeout comes while the console is
already quiet waits for the silence to run its course rather than end without a
report. What the monitor answered is in <image>.monitor.log beside the log.
"""

# macOS still ships Python 3.9 as python3; this keeps the annotations lazy.
from __future__ import annotations

import codecs
import os
import queue
import re
import socket
import subprocess
import threading
import time
from pathlib import Path

from ours import ROOT, command
from ours.emu import instances as emu_instances
from ours.test.serial_log import ANSI, IMAGES, PANIC_BANNER, PROMPT, QUIET, RECENT_END, REPORT_GRACE

# Where the kernel declares how long a line its shell takes, and how many
# arguments a command takes.
LINE_BUFFER = ROOT / "kernel/lib/kshell/include/kshell/line_buffer.hpp"

LINE_CAPACITY = re.compile(r"static constexpr usize CAPACITY = (\d+);")

OPTIONS_HEADER = ROOT / "kernel/lib/gktl/include/gktl/options.hpp"

MAX_OPTIONS = re.compile(r"inline constexpr usize MAX_OPTIONS = (\d+);")

# Any line the kernel logs: the console is watched for silence only from the
# first, since before it there is no kernel to answer an NMI. The kernel's
# tag starts with its timestamp; phys's "[info]" has none, as `./ours test`'s
# "kernel" milestone reads them.
KERNEL_LINE = re.compile(r"\[\d+ (?:cpu\d+ )?(?:info|debug|trace|warn|error)\]")

# The marker lines around a panic's replay of the record ring
# (kernel/top/panic.cpp). The first gives the tail's length, when it is one.
RECENT_START = re.compile(r"--- recent log: (?:the last (\d+) lines|every line kept)[^\n]*\n")

SETTLE = 1.0  # seconds between the end marker and the first command

AFTER_VERDICT = 0.5  # seconds at most for a test to return from its verdict to the prompt

TAIL = 512  # characters searched again, for a match that straddles two reads

BURST = 64  # reads taken in per pump, so that a deadline is looked at in between


def declared(header: Path, constant: re.Pattern[str]) -> int:
    """The value |header| declares where |constant| matches, so that a limit
    kept here cannot disagree with the kernel's."""
    found = constant.search(header.read_text())
    if found is None:
        raise RuntimeError(f"nothing matches /{constant.pattern}/ in {header}")
    return int(found.group(1))


def line_capacity() -> int:
    """The longest line the kernel shell takes."""
    return declared(LINE_BUFFER, LINE_CAPACITY)


def max_arguments() -> int:
    """The most arguments a command takes, its name not counted."""
    return declared(OPTIONS_HEADER, MAX_OPTIONS)


def refusal(line: str) -> str | None:
    """Says why the kernel shell would run nothing of |line|, or None."""
    length, limit = len(line.encode()), line_capacity()
    if length > limit:
        return (f"{line}: FAIL, {length} characters, and the kernel shell takes at most {limit} "
                "(kshell::LineBuffer::CAPACITY); split the command")
    arguments, limit = len(line.split()) - 1, max_arguments()
    if arguments > limit:
        return (f"{line}: FAIL, {arguments} arguments, and a command takes at most {limit} "
                "(gktl::MAX_OPTIONS)")
    return None


class Console:
    """QEMU's COM1: what it says, as text, and a way to type into it; and
    QEMU's monitor, which is sent `nmi` once COM1 has been silent too long.

    A dbg boot logs at debug level, a great deal, so nothing is kept by
    default: only what arrives between keep() and the needle wait_for()
    finds, which is one command's output, and what arrives after the `nmi`.
    Everything still goes to the log file."""

    def __init__(self, out: Path, tag: str, logdir: Path, silence: float,
                 qemu_args: tuple[str, ...] = (), image: Path | None = None) -> None:
        env = dict(os.environ, OUT=str(out), IMAGE=str(image or out / IMAGES[tag]),
                   WORK=str(logdir / f"esp-{tag}"))
        # The monitor is one end of a socket pair that QEMU inherits, as in
        # `./ours test`, and not the one behind Ctrl-A c on COM1: that one
        # echoes what is typed into it onto COM1, into the log's lines.
        self.monitor, far = socket.socketpair()
        # `./ours qemu` execs QEMU, so this pid becomes QEMU itself, and the
        # inherited descriptor stays open across the exec. The QEMU slot is
        # waited for here, before any deadline for the boot is set.
        self.slots = emu_instances.acquire()
        env = emu_instances.child_env(env, self.slots, log=logdir / f"{tag}.log")
        self.proc = subprocess.Popen([*command("run", "qemu"),
                                      "-chardev", f"socket,id=monitor,fd={far.fileno()}",
                                      "-monitor", "chardev:monitor", *qemu_args], cwd=ROOT, env=env,
                                     stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                     stderr=subprocess.STDOUT,
                                     pass_fds=[far.fileno(), *(s.fileno() for s in self.slots)])
        far.close()
        self.monitor_log_path = logdir / f"{tag}.monitor.log"
        self.silence = silence
        self.last_input = time.monotonic()  # when the last read came in
        self.kernel_seen = False  # the kernel has printed a line: silence counts
        self.panicked = False  # a panic banner has come: silence no longer counts
        self.nmi_at: float | None = None  # when `nmi` was sent, once
        self.nmi_quiet = 0.0  # how long the console had been silent then
        self.since_nmi: list[str] = []  # what came in after it
        self.nmi_tail = ""  # the end of it, for a marker that straddles two reads
        self.report_done = False  # the panic after the report has replayed the ring
        self.log_path = logdir / f"{tag}.log"
        self.log = open(self.log_path, "wb")
        self.decoder = codecs.getincrementaldecoder("utf-8")("replace")
        self.pending = ""  # the start of an escape sequence not yet whole
        self.parts: list[str] = []
        self.keeping = False
        self.after = ""  # what came in behind wait_for()'s last match
        self.gone = False
        self.closed = False  # close() has run: a second one is a no-op
        self.chunks: queue.Queue[bytes | None] = queue.Queue()
        threading.Thread(target=self._read, daemon=True).start()

    def _read(self) -> None:
        assert self.proc.stdout is not None
        fd = self.proc.stdout.fileno()
        while True:
            chunk = os.read(fd, 65536)
            if not chunk:
                self.chunks.put(None)
                return
            self.last_input = time.monotonic()
            self.chunks.put(chunk)

    def _pump(self, wait: float) -> str:
        """What arrives within |wait| seconds, escapes stripped, taken a burst
        at a time: a port that never goes quiet must not hold a deadline off.
        An escape split across two reads is held back until it is whole,
        unless it never becomes one. Sets |gone| once QEMU has gone. With
        nothing to take in, sees whether the silence has lasted long enough
        to send `nmi`."""
        try:
            chunks = [self.chunks.get(timeout=wait)]
        except queue.Empty:
            self._watch()
            return ""
        while len(chunks) < BURST:
            try:
                chunks.append(self.chunks.get_nowait())
            except queue.Empty:
                break
        decoded = []
        for chunk in chunks:
            if chunk is None:
                self.gone = True
                break
            self.log.write(chunk)
            decoded.append(self.decoder.decode(chunk))
        text = self.pending + "".join(decoded)
        cut = text.rfind("\x1b")
        if cut >= 0 and not ANSI.match(text, cut) and len(text) - cut < 64:
            text, self.pending = text[:cut], text[cut:]
        else:
            self.pending = ""
        text = ANSI.sub("", text)
        if not self.kernel_seen and KERNEL_LINE.search(text):
            self.kernel_seen = True
        if PANIC_BANNER in text:
            self.panicked = True
        if self.nmi_at is not None:
            self.since_nmi.append(text)
            window = self.nmi_tail + text
            self.report_done = self.report_done or RECENT_END in window
            self.nmi_tail = window[-TAIL:]
        return text

    def _watch(self) -> None:
        """Sends `nmi` to QEMU's monitor once the console has been silent for
        |silence| seconds, after the kernel's first line and before any
        panic, once per run.

        Silence counts only while it means no CPU is running: during the
        boot, which logs as it goes, and during `lockup spin all`. The NMI
        reaches the boot CPU through LINT1, whatever its interrupt flag,
        and the lockup detector takes an NMI nothing in the kernel sent as a
        request for its report."""
        if (self.silence <= 0 or self.nmi_at is not None or not self.kernel_seen
                or self.panicked or self.gone):
            return
        now = time.monotonic()
        quiet = now - self.last_input
        if quiet < self.silence:
            return
        self.nmi_at = now
        self.nmi_quiet = quiet
        print(f"silence: nothing on the console for {quiet:.0f}s; sent QEMU's monitor `nmi` "
              f"for a lockup report", flush=True)
        try:
            self.monitor.sendall(b"nmi\n")
        except OSError:
            # QEMU has gone already, which the next read says.
            pass

    def falling_silent(self) -> bool:
        """Whether the console has been quiet for QUIET seconds while
        silence counts, with no `nmi` sent yet: a silence that _watch() will
        turn into a report if it lasts, which a deadline waits for."""
        return (self.silence > 0 and self.nmi_at is None and self.kernel_seen
                and not self.panicked and not self.gone
                and time.monotonic() - self.last_input >= QUIET)

    def nmi_text(self) -> str:
        """What came in after the `nmi`, if one was sent."""
        return "".join(self.since_nmi)

    def report_over(self) -> bool:
        """Whether the report an `nmi` asked for is out, or never will be:
        the panic after it has replayed the ring, QEMU has gone, or
        REPORT_GRACE has passed. False if no `nmi` was sent."""
        if self.nmi_at is None:
            return False
        return self.gone or self.report_done or time.monotonic() >= self.nmi_at + REPORT_GRACE

    def keep(self) -> None:
        """Keeps what arrives from now on, until wait_for() finds its needle."""
        self.parts = []
        self.keeping = True

    def kept(self) -> str:
        return "".join(self.parts)

    def take(self, seconds: float) -> str:
        """Takes in whatever arrives for |seconds|, and returns it, starting
        with what came in behind wait_for()'s last match: a panic report
        often arrives in one read, and the match is only its first lines."""
        parts = [self.after]
        self.after = ""
        until = time.monotonic() + seconds
        while time.monotonic() < until and not self.gone:
            parts.append(self._pump(0.2))
        return "".join(parts)

    def settle(self) -> None:
        """Takes in, and drops, what arrives until the shell asks for the next
        command, which it does a moment after a verdict. AFTER_VERDICT at the
        most, for a prompt another CPU's line cut in two."""
        seen = self.after
        until = time.monotonic() + AFTER_VERDICT
        while PROMPT not in seen and not self.gone and time.monotonic() < until:
            seen = seen[-len(PROMPT):] + self._pump(0.2)

    def drain(self, seconds: float) -> None:
        """Takes in, and drops, whatever arrives for |seconds|."""
        until = time.monotonic() + seconds
        while time.monotonic() < until and not self.gone:
            self._pump(0.2)

    def wait_for(self, pattern: re.Pattern[str], deadline: float, through: bool = False) -> bool:
        """Takes in what arrives until |pattern| matches it, then stops
        keeping: what was kept is what came before the match, or what came up
        to its end with |through|. False if |deadline| passes or QEMU goes
        first, or once the report an `nmi` asked for is over: after an
        `nmi`, |deadline| waits for that report, and a deadline that comes
        while the console is falling silent waits for the `nmi`. A wait that
        begins once that report is already over keeps its own deadline."""
        tail = ""  # the end of what was searched, kept already
        # A report already over was waited for by an earlier wait, the one
        # it ended. Ending this one too would fail --reboot's wait for the
        # next boot's crash record after `lockup spin all` at its first
        # look, unless that boot had already logged it during PANIC_SETTLE.
        report_waited = self.report_over()
        while True:
            fresh = self._pump(0.2)
            window = tail + fresh
            match = pattern.search(window)
            if match:
                self.after = window[match.end():]
                if self.keeping:
                    stop = (match.end() if through else match.start()) - len(tail)
                    if stop >= 0:
                        self.parts.append(fresh[:stop])
                    else:
                        whole = self.kept()
                        self.parts = [whole[:len(whole) + stop]]
                    self.keeping = False
                return True
            if self.keeping:
                self.parts.append(fresh)
            tail = window[-TAIL:]
            if self.gone:
                return False
            if self.nmi_at is not None and not report_waited:
                if self.report_over():
                    return False
            elif time.monotonic() >= deadline and not self.falling_silent():
                return False

    def type(self, line: str) -> None:
        if refused := refusal(line):
            raise ValueError(refused)
        assert self.proc.stdin is not None
        self.proc.stdin.write((line + "\n").encode())
        self.proc.stdin.flush()

    def close(self) -> None:
        if self.closed:
            return
        self.closed = True
        self.proc.kill()
        self.proc.wait()
        for slot in self.slots:
            slot.close()
        self.log.close()
        # QEMU is gone, so what its monitor answered ends here: an `nmi` it
        # refused says why in it.
        with self.monitor, open(self.monitor_log_path, "wb") as log:
            self.monitor.settimeout(1)
            try:
                while chunk := self.monitor.recv(4096):
                    log.write(chunk)
            except OSError:
                pass
