"""One boot of one image: QEMU started, its serial console read, and a verdict.

A boot passes when the shell prints its closing "--- end ---" line, every
line the image requires (REQUIRED) appeared, no "FAILED" line appeared, and
nothing logged at error level -- panic() and a failed ASSERT both log at error
level before halting. The kernel never exits, so each QEMU is killed as soon as
its verdict is known or the timeout runs out. Full serial logs stay on disk;
only a summary is printed.

On dev (rel), once the PS/2 keyboard driver says it is ready, keys are typed
into the machine through a QEMU monitor of its own (KEYS), and the driver's
line for each is among the required ones: a key reaches a user-space driver
through the keyboard's interrupt line, end to end.

A boot whose console falls silent for SILENCE seconds between the kernel's
first line and the end marker has stopped: dbg logs thousands of lines a
second while any CPU runs, and rel's whole boot takes a few seconds. Every
image gets a QEMU monitor of its own, and it is then sent `nmi`, once. The
NMI reaches the boot CPU through LINT1, whatever its interrupt flag, and the
lockup detector (//kernel/lib/lockup_detector) takes an NMI that nothing in
the kernel sent as a request for every CPU's state: it prints the lockup
report and panics. The check reads on until the panic has replayed the
ring, or REPORT_GRACE runs out, and the verdict says the boot went silent and
names the report, which is printed and stays in the log. A boot already
quiet when its timeout comes is not killed until its silence has run its
course. A lockup report the detector makes by itself, for a CPU that stopped
taking its tick, is named in the verdict too.
"""

# macOS still ships Python 3.9 as python3; this keeps the annotations lazy.
from __future__ import annotations

import collections
import os
import re
import socket
import subprocess
import threading
import time
from pathlib import Path

from ours import command
from ours.emu import instances as emu_instances
from ours.test import hint
from ours.test.serial_log import (ANSI, END_MARKER, ERROR_LINE, FAILED_LINE, IMAGES, NOISE,
                                  PANIC_BANNER, QUIET, RECENT_END, REPORT_GRACE, SILENCE)

# Lines an image must print besides the end marker, matched as substrings of a
# line. They come from other processes than the shell, so they may arrive
# after END_MARKER: the reader keeps going until the marker and every one of
# them have appeared, or the timeout runs out. On dev (rel), init is the root
# of the component tree and starts routing_checks, which checks the namespace
# it was given and says so
# (.agents/tasks/archive/2610/component-framework/PLAN.md, step 13), and echo,
# which routing_checks reaches through its sibling route and asks to stop, and
# whose exit the root reports (step 17), and files, whose service node `stop`
# routing_checks connects to last, and whose exit the root reports too
# (.agents/tasks/directory-capability, step 5). The root also says it holds the
# roots of the interrupt lines and I/O ports that userboot hands on
# (.agents/tasks/archive/2610/microkernel-interrupts/PLAN.md, step 9); dbg_1
# has no root, and its shell checks those resources itself. And the root starts
# the PS/2 keyboard driver, which says when it holds the keyboard's line and
# hands each key KEYS types to the shell.
REQUIRED = {
    "dbg": [],
    "rel": [
        "routing_checks: passed",
        "counters_checks: passed",
        "syscall_contract: passed",
        "init: echo exited with 0",
        "init: files exited with 0",
        "init: holding the IRQ and I/O port resources",
        "pc-ps2: ready",
        # What the command KEYS types prints. The line as typed has two spaces, so only the
        # command's own output matches: the keys reached the shell and it ran them.
        "ps2 OK",
    ],
}

# Keys typed into an image once a line says its shell takes the keyboard:
# that line, then each key as QEMU's `sendkey` names it. The monitor's
# `sendkey` presses each key and releases it, a modifier first and last, so
# "shift-o" is the driver's shift state. The keys spell `echo ps2  OK`. Only
# dev (rel) has the driver: it is a component of the root.
#
# They go to a monitor of their own, on a socket (Boot.start), and not to
# the one `-serial mon:stdio` puts behind Ctrl-A c (`./ours qemu`).
# That one shares stdout with COM1 and echoes each byte typed into it as a
# write of its own, which can fall between two of the writes, one per
# character, of a line the guest prints meanwhile. The line then has the
# echo inside it and no longer matches: the first key's own line is printed
# about when the second command is echoed, and a FAILED line split that way
# would let a failing boot pass.
KEYS = {
    "dbg": None,
    "rel": ("shell: keyboard ready",
            ["e", "c", "h", "o", "spc", "p", "s", "2", "spc", "spc", "shift-o", "shift-k", "ret"]),
}

# The lockup report's first line, which says why it was made, and the first
# line of each CPU's block in it (//kernel/lib/lockup_detector/src/report.cpp).
# A CPU's register lines follow its first line; the report ends at the panic
# banner (kernel/top/panic.cpp), and the panic's replay of the ring, which
# repeats it, ends at RECENT_END.
REPORT_HEADER = re.compile(r"lockup: (?:cpu\d+ took no tick for \d+ s, found by cpu\d+"
                           r"|dump asked for by an NMI on cpu\d+)")

REPORT_BLOCK = re.compile(r"lockup: cpu\d+(?: \([^)]*\))? thread ")

REPORT_LINES = 80  # the most of a report kept for the summary; the log has it all

# A line routing_checks prints when it passes without having run the checks a
# disk attached to the boot is there for: the pass stands, but it is not a
# disked pass. Keyed on the variable that attaches the disk, which this
# script and the boot it starts both read from the environment, so the image
# cannot say what only the boot knows. With the variable set, the line is a
# failure; without it, a boot that has no disk must keep passing.
ABSENT_WHEN_ATTACHED = {
    "DISK": "routing_checks: disk checks not run",
}

# Boot stages in order; the summary reports the furthest one reached.
MILESTONES = [
    ("firmware", re.compile(r"Booting `ours'")),
    ("phys", re.compile(r"boot-shim:")),
    ("kernel", re.compile(r"\[\d+ (?:cpu\d+ )?(?:info|debug|trace|warn|error)\]")),
    ("userboot", re.compile(r"^userboot: start")),
    ("init", re.compile(r"^init: started")),
    ("shell", re.compile(r"^shell: ")),
    ("end", re.compile(re.escape(END_MARKER))),
]

# From the kernel's first line there is a kernel to answer an NMI, and a
# console that should not fall silent.
KERNEL_STAGE = [name for name, _ in MILESTONES].index("kernel")

END_GRACE = 1.0    # seconds to keep reading after the end marker

ERROR_GRACE = 3.0  # seconds to keep reading after an error, for the dump


class Boot:
    def __init__(self, tag: str, root: Path, out: Path, logdir: Path, timeout: float):
        self.tag = tag
        self.root = root
        self.out = out
        self.image = out / IMAGES[tag]
        self.log_path = logdir / f"{tag}.log"
        self.monitor_log_path = logdir / f"{tag}.monitor.log"
        self.work = logdir / f"esp-{tag}"
        self.timeout = timeout

        self.reached = -1
        self.passed: list[str] = []
        self.skipped: list[str] = []
        self.failed: list[str] = []
        self.errors: list[str] = []
        self.after_error: list[str] = []
        self.tail: collections.deque[str] = collections.deque(maxlen=15)
        self.required = list(REQUIRED[tag])
        self.seen: set[str] = set()
        # The lines this boot must not print, given the disks it was started
        # with, and the ones it did print.
        self.forbidden = [(line, var) for var, line in ABSENT_WHEN_ATTACHED.items()
                          if os.environ.get(var)]
        self.unexpected: list[tuple[str, str]] = []
        self.keys = KEYS[tag]
        self.typed = False
        self.monitor: socket.socket | None = None  # this end of the image's monitor
        self.last_line = 0.0  # when the console last said anything
        self.nmi_at: float | None = None  # when the monitor was sent `nmi`, once
        self.nmi_quiet = 0.0  # how long the console had been silent then
        self.lockup_report: list[str] = []  # the lockup report, from its header to the banner
        self.in_report = False
        self.panicked = False
        self.end_at: float | None = None
        self.stop_after: float | None = None  # monotonic deadline once verdict is known
        self.timed_out = False
        self.proc: subprocess.Popen[bytes] | None = None
        self.slots: list = []  # the QEMU slot, taken before start()
        self.reader: threading.Thread | None = None

    def start(self) -> None:
        env = dict(os.environ, OUT=str(self.out), IMAGE=str(self.image), WORK=str(self.work))
        self.started = time.monotonic()
        self.last_line = self.started
        # QEMU gets a monitor on one end of a socket pair, a descriptor it
        # inherits (`./ours qemu` passes extra arguments on to QEMU), and this
        # script keeps the other end, to type keys into on rel and `nmi` into
        # on a silent boot. Nothing the monitor writes reaches the serial log.
        self.monitor, far = socket.socketpair()
        qemu_args = ["-chardev", f"socket,id=monitor,fd={far.fileno()}",
                     "-monitor", "chardev:monitor"]
        env = emu_instances.child_env(env, self.slots, log=self.log_path)
        env["OURS_EMU_KIND"] = f"boot-{self.tag}"
        # `./ours qemu` execs QEMU, so this pid becomes QEMU itself, and the
        # inherited descriptor stays open across the exec.
        self.proc = subprocess.Popen(command("run", "qemu", *qemu_args, root=Path()),
                                     cwd=self.root, env=env,
                                     stdin=subprocess.DEVNULL,
                                     pass_fds=[far.fileno(), *(s.fileno() for s in self.slots)],
                                     stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
        # QEMU's alone from here, so its exit is the monitor's end of file.
        far.close()
        self.reader = threading.Thread(target=self.read, daemon=True)
        self.reader.start()

    def type_keys(self) -> None:
        """Types the image's KEYS through its monitor, once."""
        assert self.monitor is not None and self.keys is not None
        self.typed = True
        commands = "".join(f"sendkey {key}\n" for key in self.keys[1]).encode()
        try:
            self.monitor.sendall(commands)
        except OSError:
            # QEMU has gone already: the verdict says why, and the keys'
            # lines are missing from it.
            pass

    def send_nmi(self, now: float) -> None:
        """Sends QEMU's monitor `nmi` once the console has been silent for
        SILENCE seconds, between the kernel's first line and the end marker,
        once per boot, and not once a verdict is in: a panic under way has
        its own report to finish. The boot is then given REPORT_GRACE for the
        report, in place of its timeout."""
        assert self.monitor is not None
        if (self.nmi_at is not None or self.reached < KERNEL_STAGE or self.end_at is not None
                or self.stop_after is not None):
            return
        quiet = now - self.last_line
        if quiet < SILENCE:
            return
        # The deadline before the mark: feed() reads the mark on its own
        # thread, and moves the deadline once the mark is set.
        self.stop_after = now + REPORT_GRACE
        self.nmi_quiet = quiet
        self.nmi_at = now
        try:
            self.monitor.sendall(b"nmi\n")
        except OSError:
            # QEMU has gone already, which the next poll() sees.
            pass

    def falling_silent(self, now: float) -> bool:
        """Whether the console has been quiet for QUIET seconds before the
        end marker, with no `nmi` sent yet: a silence that send_nmi() will
        turn into a report if it lasts, which the timeout waits for."""
        return (self.nmi_at is None and self.end_at is None and self.reached >= KERNEL_STAGE
                and now - self.last_line >= QUIET)

    def read(self) -> None:
        assert self.proc is not None and self.proc.stdout is not None
        with open(self.log_path, "wb") as log:
            for raw in self.proc.stdout:
                log.write(raw)
                self.feed(ANSI.sub("", raw.decode("utf-8", "replace")).rstrip("\r\n"))

    def feed(self, line: str) -> None:
        now = time.monotonic()
        self.last_line = now
        for i in range(self.reached + 1, len(MILESTONES)):
            if MILESTONES[i][1].search(line):
                self.reached = i
        if "checks passed" in line:
            self.passed.append(line)
        elif line.startswith("shell:") and "skipped" in line:
            self.skipped.append(line)
        if FAILED_LINE.search(line):
            self.failed.append(line)
        if self.errors and len(self.after_error) < 25:
            self.after_error.append(line)
        if ERROR_LINE.search(line):
            self.errors.append(line)
            if self.stop_after is None:
                self.stop_after = now + ERROR_GRACE
        self.keep_report(line)
        if self.nmi_at is not None and RECENT_END in line:
            # The panic after the report has replayed the ring: what is left
            # is the crash record and the reset.
            self.stop_after = min(self.stop_after, now + END_GRACE)
        for required in self.required:
            if required in line:
                self.seen.add(required)
        for forbidden, var in self.forbidden:
            if forbidden in line:
                self.unexpected.append((forbidden, var))
        if self.keys and not self.typed and self.keys[0] in line:
            self.type_keys()
        if END_MARKER in line and self.end_at is None:
            self.end_at = now - self.started
        # Done once the shell has finished and every required line is in,
        # whichever came last -- or, once it has finished, as soon as a
        # FAILED line has decided the verdict: a required line may then never
        # come (routing_checks prints "passed" only when nothing failed), and
        # waiting for it would only run the timeout out.
        if (self.end_at is not None and self.stop_after is None
                and (not self.missing() or self.failed or self.unexpected)):
            self.stop_after = now + END_GRACE
        if line.strip() and not NOISE.search(line):
            self.tail.append(line)

    def keep_report(self, line: str) -> None:
        """Keeps the lockup report's lines, from its header to the panic
        banner, for the summary."""
        if not self.lockup_report and REPORT_HEADER.search(line):
            self.in_report = True
        if PANIC_BANNER in line:
            self.panicked = True
            self.in_report = False
        if self.in_report and len(self.lockup_report) < REPORT_LINES and line.strip() \
                and not NOISE.search(line):
            self.lockup_report.append(line)

    def missing(self) -> list[str]:
        """The required lines that have not appeared yet."""
        return [r for r in self.required if r not in self.seen]

    def poll(self) -> bool:
        """Kill QEMU when its time is up; return True once it is gone."""
        assert self.proc is not None
        if self.proc.poll() is not None:
            return True
        now = time.monotonic()
        self.send_nmi(now)
        # Once a deadline is set, it is the one that counts, past the
        # timeout too: the grace for a report that an `nmi` asked for, or
        # the dump after an error, is not cut short.
        if self.stop_after is not None:
            if now >= self.stop_after:
                self.proc.kill()
        elif now - self.started >= self.timeout and not self.falling_silent(now):
            self.timed_out = self.end_at is None or bool(self.missing())
            self.proc.kill()
        return False

    def finish(self) -> None:
        assert self.proc is not None and self.reader is not None
        self.proc.wait()
        for slot in self.slots:
            slot.close()
        self.reader.join(timeout=5)
        assert self.monitor is not None
        # QEMU is gone, so what its monitor answered ends here. It is kept
        # beside the serial log: a key or an `nmi` QEMU refused says why in it.
        with self.monitor, open(self.monitor_log_path, "wb") as log:
            self.monitor.settimeout(1)
            try:
                while chunk := self.monitor.recv(4096):
                    log.write(chunk)
            except OSError:
                pass

    def lockup_summary(self) -> str:
        """What the lockup report says about itself: its header and how many
        CPU blocks it has. Only for a report that came."""
        # The report is kept from its header on.
        header = REPORT_HEADER.search(self.lockup_report[0])
        assert header is not None
        blocks = sum(1 for l in self.lockup_report if REPORT_BLOCK.search(l))
        return f"lockup report, {header.group(0)}, {blocks} CPU blocks"

    def verdict(self) -> tuple[bool, str]:
        if self.nmi_at is not None:
            what = f"no lockup report within {REPORT_GRACE:.0f}s"
            if self.lockup_report:
                what = f"{self.lockup_summary()} (printed below, kept in the log)"
            return False, (f"console silent for {self.nmi_quiet:.0f}s before the end, so QEMU was "
                           f"sent `nmi`: {what}")
        if self.lockup_report:
            return False, f"{self.lockup_summary()} (printed below, kept in the log)"
        if self.errors:
            return False, "error-level line (panic or failed ASSERT)"
        if self.failed:
            return False, f"{len(self.failed)} FAILED line(s)"
        if self.unexpected:
            line, var = self.unexpected[0]
            return False, f'"{line}" with {var} attached: the pass is not a disked pass'
        if self.end_at is None:
            if self.timed_out:
                return False, f'no "{END_MARKER}" within {self.timeout:.0f}s (hung or looping)'
            return False, f"QEMU exited (rc {self.proc.returncode}) before the shell finished -- reset or triple fault?"
        if self.missing():
            lines = ", ".join(f'"{r}"' for r in self.missing())
            return False, f"no {lines} within {self.timeout:.0f}s"
        return True, f"shell finished at {self.end_at:.1f}s"

    def report(self) -> bool:
        ok, why = self.verdict()
        stage = MILESTONES[self.reached][0] if self.reached >= 0 else "nothing"
        required = ""
        if self.required:
            required = f" · {len(self.seen)}/{len(self.required)} required"
        print(f"{self.tag:<10} {'PASS' if ok else 'FAIL'}  {why} · "
              f"{len(self.passed)} passed, {len(self.skipped)} skipped, {len(self.failed)} failed"
              f"{required} · {len(self.errors)} error line(s) · reached: {stage}")
        if not ok:
            sections = [("FAILED lines", self.failed[:10]),
                        ("error lines", self.errors[:5]),
                        ("after the first error", self.after_error),
                        ("last lines (debug/trace hidden)", list(self.tail))]
            if self.lockup_report:
                # The report is the error lines and more, and the last lines
                # are the panic's replay of it: it is shown whole instead.
                sections = [("FAILED lines", self.failed[:10]),
                            ("lockup report", self.lockup_report)]
            for title, lines in sections:
                if lines:
                    print(f"  {title}:")
                    for l in lines:
                        print(f"    {l[:200]}")
            # A hang is read off the lockup report, which no breakpoint adds to.
            if self.panicked and not self.lockup_report:
                print(f"  look: {hint.boot(self.root, self.out, self.tag)}")
        return ok
