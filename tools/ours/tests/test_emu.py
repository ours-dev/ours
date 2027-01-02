#!/usr/bin/env python3
"""Tests of `./ours emu` (emu/manage.py) and of the records of the emulators
that run or wait to (emu/instances.py). No QEMU is started: a stand-in
takes `./ours qemu`'s place."""
from __future__ import annotations

import argparse
import contextlib
import io
import os
import pty
import select
import signal
import subprocess
import sys
import tempfile
import termios
import threading
import time
import unittest
from pathlib import Path
from unittest import mock

SCRIPTS = Path(__file__).resolve().parent
sys.path.insert(0, str(Path(__file__).resolve().parents[2]))
from ours import command  # noqa: E402
from ours.emu import manage as emu  # noqa: E402
from ours.emu import instances as emu_instances  # noqa: E402
from ours.common import host_gate  # noqa: E402
from ours.emu import qemu as qemu_boot  # noqa: E402

# What `./ours qemu` does, without QEMU: takes a slot unless one is held, takes
# the console's pipe, records itself, prints the end of a boot and then, like a
# shell at the serial line, echoes what it reads.
STAND_IN = f"""
import os, sys
sys.path.insert(0, {str(Path(__file__).resolve().parents[2])!r})
from ours.emu import instances as emu_instances, qemu
for slot in emu_instances.acquire():
    os.set_inheritable(slot.fileno(), True)
console = qemu.take_console(os.environ)
emu_instances.register(os.environ, image="stand-in.obi", smp=4, mem=512, console=console,
                       qmp=os.environ.get("QMP"))
print({emu.END_MARKER!r}, flush=True)
os.execv("/bin/cat", ["cat"])
"""


class Emu(unittest.TestCase):
    def setUp(self):
        temporary = tempfile.TemporaryDirectory()
        self.addCleanup(temporary.cleanup)
        self.directory = Path(temporary.name)
        patch = mock.patch.dict(os.environ, {"OURS_GATE_DIR": temporary.name,
                                             "OURS_QEMU_SLOTS": "2"})
        patch.start()
        self.addCleanup(patch.stop)
        for name in ("OURS_GATE", "OURS_GATE_HELD", "CI",
                     "OURS_EMU_NAME", "OURS_EMU_KIND", "OURS_EMU_WHAT", "OURS_EMU_LOG",
                     "OURS_EMU_CONSOLE", "QMP"):
            os.environ.pop(name, None)
        launcher = mock.patch.object(emu, "LAUNCHER", [sys.executable, "-c", STAND_IN])
        launcher.start()
        self.addCleanup(launcher.stop)
        self.addCleanup(self.run_emu, "stop", "--all")

    def run_emu(self, *argv: str) -> tuple[int, str]:
        printed = io.StringIO()
        with contextlib.redirect_stdout(printed), contextlib.redirect_stderr(printed):
            status = emu.main(list(argv))
        return status, printed.getvalue()

    def names(self) -> list[tuple[str, str]]:
        return sorted((i["name"], i["state"]) for i in emu_instances.instances())

    def test_an_emulator_is_named_after_the_command_that_asked_for_it(self):
        # What cli.py sets sys.argv to before it calls a command's module.
        for words, kind in (("ktest", "ktest"), ("test", "boot"), ("debug", "debug"), ("qemu", "emu"),
                            ("coverage kernel", "coverage-kernel")):
            with mock.patch.object(sys, "argv", [f"ours {words}", "--out", "out/x"]):
                self.assertEqual(emu_instances.own_kind(), kind)
                child = emu_instances.child_env({}, [])
                self.assertEqual(child["OURS_EMU_WHAT"], f"ours {words} --out out/x")

    def test_start_runs_in_the_background_until_stopped(self):
        status, printed = self.run_emu("start", "--name", "demo")
        self.assertEqual(status, 0, printed)
        self.assertEqual(self.names(), [("demo", "active")])
        self.assertIn("demo", self.run_emu("list")[1])
        self.assertIn("stand-in.obi", self.run_emu("show", "demo")[1])
        self.assertEqual(self.run_emu("stop", "demo")[0], 0)
        self.assertEqual(self.names(), [])

    def test_each_started_emulator_serves_qmp_on_a_socket_of_its_own(self):
        for name in ("a", "b"):
            self.assertEqual(self.run_emu("start", "--name", name)[0], 0)
        sockets = [i["qmp"] for i in emu_instances.instances()]
        self.assertEqual(len(set(sockets)), 2, sockets)
        for path in sockets:
            # What a Unix socket's address holds.
            self.assertLess(len(path), 104)
            self.assertTrue(Path(path).parent.is_dir())

    def test_a_callers_qmp_socket_is_the_one_served(self):
        with mock.patch.dict(os.environ, {"QMP": "/a/socket"}):
            self.assertEqual(self.run_emu("start", "--name", "demo")[0], 0)
        self.assertEqual(emu_instances.instances()[0]["qmp"], "/a/socket")

    def test_a_name_in_use_is_refused(self):
        self.assertEqual(self.run_emu("start", "--name", "demo")[0], 0)
        status, printed = self.run_emu("start", "--name", "demo")
        self.assertEqual(status, 1)
        self.assertIn("already", printed)
        self.assertEqual(self.names(), [("demo", "active")])

    def test_a_record_dies_with_its_holder(self):
        self.assertEqual(self.run_emu("start", "--name", "demo")[0], 0)
        os.kill(emu_instances.instances()[0]["pid"], signal.SIGKILL)
        deadline = time.monotonic() + 5
        while self.names() and time.monotonic() < deadline:
            time.sleep(0.05)
        self.assertEqual(self.names(), [])
        self.assertEqual(self.run_emu("start", "--name", "demo")[0], 0)

    def test_stop_without_a_name_takes_the_only_one_of_this_tree(self):
        self.assertEqual(self.run_emu("start", "--name", "a")[0], 0)
        self.assertEqual(self.run_emu("start", "--name", "b")[0], 0)
        status, printed = self.run_emu("stop")
        self.assertEqual(status, 1)
        self.assertIn("a", printed)
        self.assertEqual(self.run_emu("stop", "a")[0], 0)
        with mock.patch.object(emu, "ROOT", Path("/another/tree")):
            self.assertEqual(self.run_emu("stop")[0], 1)
        self.assertEqual(self.run_emu("stop")[0], 0)
        self.assertEqual(self.names(), [])

    def test_a_queued_emulator_is_listed_as_waiting(self):
        held = host_gate.acquire("qemu", 2)
        got: list = []

        def queue():
            with contextlib.redirect_stderr(io.StringIO()):
                got.extend(emu_instances.acquire())

        thread = threading.Thread(target=queue, daemon=True)
        thread.start()
        deadline = time.monotonic() + 5
        while not self.names() and time.monotonic() < deadline:
            time.sleep(0.05)
        self.assertEqual([state for _, state in self.names()], ["waiting"])
        self.assertIn("[Waiting]", self.run_emu("list")[1])
        for slot in held:
            slot.close()
        thread.join(5)
        self.assertEqual(len(got), 1)
        self.assertEqual(self.names(), [])
        got[0].close()

    def attach(self, *argv: str, stdin=subprocess.PIPE) -> subprocess.Popen:
        client = subprocess.Popen(command("run", "console", *argv), stdin=stdin,
                                  stdout=subprocess.PIPE, stderr=subprocess.STDOUT, bufsize=0)
        self.addCleanup(client.wait)
        self.addCleanup(client.kill)
        self.addCleanup(client.stdout.close)
        if client.stdin:
            self.addCleanup(client.stdin.close)
        return client

    def read_until(self, client: subprocess.Popen, wanted: str) -> str:
        seen, deadline = b"", time.monotonic() + 10
        while wanted.encode() not in seen and time.monotonic() < deadline:
            if select.select([client.stdout], [], [], 0.1)[0]:
                more = os.read(client.stdout.fileno(), 4096)
                if not more:
                    break
                seen += more
        self.assertIn(wanted.encode(), seen)
        return seen.decode(errors="replace")

    def test_a_background_emulator_is_attached_to_and_left_running(self):
        status, printed = self.run_emu("start", "--name", "demo")
        self.assertEqual(status, 0, printed)
        self.assertIn("emu console demo", printed)
        for words in ("first", "second"):  # and again, once detached
            client = self.attach("demo")
            self.read_until(client, emu.END_MARKER)  # what was printed before
            client.stdin.write(f"{words}\n".encode())
            self.read_until(client, words)
            client.stdin.write(b"\x1d")
            self.read_until(client, "still running")
            self.assertEqual(client.wait(10), 0)
            self.assertEqual(self.names(), [("demo", "active")])

    def test_one_client_at_a_time(self):
        self.assertEqual(self.run_emu("start", "--name", "demo")[0], 0)
        self.read_until(self.attach("demo"), emu.END_MARKER)
        second = self.attach("demo")
        self.read_until(second, "already attached")
        self.assertEqual(second.wait(10), 1)

    def test_the_client_ends_with_the_emulator(self):
        self.assertEqual(self.run_emu("start", "--name", "demo")[0], 0)
        client = self.attach()  # the only one of this tree needs no name
        self.read_until(client, emu.END_MARKER)
        self.assertEqual(self.run_emu("stop", "demo")[0], 0)
        self.read_until(client, "ended")
        self.assertEqual(client.wait(10), 0)

    def test_a_terminal_is_given_back_as_it_was(self):
        self.assertEqual(self.run_emu("start", "--name", "demo")[0], 0)
        master, slave = pty.openpty()
        self.addCleanup(os.close, master)
        self.addCleanup(os.close, slave)
        before = termios.tcgetattr(slave)
        client = self.attach("demo", stdin=slave)
        self.read_until(client, emu.END_MARKER)
        local = termios.tcgetattr(slave)[3]
        self.assertFalse(local & (termios.ICANON | termios.ECHO | termios.ISIG))
        os.write(master, b"\x1d")
        self.assertEqual(client.wait(10), 0)
        after = termios.tcgetattr(slave)
        after[3] &= ~termios.PENDIN  # macOS sets it itself on going back to line editing
        self.assertEqual(after, before)

    def test_what_has_no_console_is_refused(self):
        status, printed = self.run_emu("console", "demo")
        self.assertEqual(status, 1)
        self.assertIn("no emulator called demo", printed)
        record = emu_instances.publish("ktest-1", emu_instances._fields(
            {"OURS_EMU_NAME": "ktest-1"}, "active"))
        self.addCleanup(record.path.unlink)
        status, printed = self.run_emu("console", "ktest-1")
        self.assertEqual(status, 1)
        self.assertIn("no console", printed)

    def test_the_boot_script_takes_the_pipe_as_qemus_input(self):
        files = {name: self.directory / name for name in ("shim", "image")}
        for path in files.values():
            path.write_text("x")
        environment = {"SHIM": str(files["shim"]), "IMAGE": str(files["image"]),
                       "WORK": str(self.directory)}
        with mock.patch.dict(os.environ, environment), \
                mock.patch.object(qemu_boot, "build_esp", return_value=files["image"]), \
                mock.patch.object(qemu_boot.shutil, "copy2"), \
                mock.patch.object(qemu_boot.emu_instances, "acquire", return_value=[]), \
                mock.patch.object(qemu_boot.emu_instances, "register") as register, \
                mock.patch.object(qemu_boot, "take_console", return_value="/a/pipe") as take, \
                mock.patch.object(qemu_boot.os, "execve"):
            qemu_boot.main([])
        take.assert_called_once()
        self.assertEqual(register.call_args.kwargs["console"], "/a/pipe")

    def test_the_record_says_where_qmp_is_served(self):
        files = {name: self.directory / name for name in ("shim", "image")}
        for path in files.values():
            path.write_text("x")
        socket = str(self.directory / "qmp")
        environment = {"SHIM": str(files["shim"]), "IMAGE": str(files["image"]),
                       "WORK": str(self.directory), "QMP": socket}
        with mock.patch.dict(os.environ, environment), \
                mock.patch.object(qemu_boot, "build_esp", return_value=files["image"]), \
                mock.patch.object(qemu_boot.shutil, "copy2"), \
                mock.patch.object(qemu_boot.emu_instances, "acquire", return_value=[]), \
                mock.patch.object(qemu_boot.emu_instances, "register") as register, \
                mock.patch.object(qemu_boot.os, "execve") as execve:
            qemu_boot.main([])
        self.assertEqual(register.call_args.kwargs["qmp"], socket)
        self.assertIn(f"unix:{socket},server,nowait", execve.call_args.args[1])

    def test_every_qemu_is_counted_and_listed_as_it_starts(self):
        files = {name: self.directory / name for name in ("shim", "image")}
        for path in files.values():
            path.write_text("x")
        environment = {"SHIM": str(files["shim"]), "IMAGE": str(files["image"]),
                       "WORK": str(self.directory)}
        with mock.patch.dict(os.environ, environment), \
                mock.patch.object(qemu_boot, "build_esp", return_value=files["image"]), \
                mock.patch.object(qemu_boot.shutil, "copy2"), \
                mock.patch.object(qemu_boot.emu_instances, "acquire", return_value=[]) as acquire, \
                mock.patch.object(qemu_boot.emu_instances, "register") as register, \
                mock.patch.object(qemu_boot.os, "execve") as execve:
            qemu_boot.main([])
        acquire.assert_called_once()
        register.assert_called_once()
        self.assertTrue(execve.call_args.args[0].endswith("qemu-system-x86_64"),
                        execve.call_args.args[1][:4])


class Profiles(unittest.TestCase):
    """What `emu start --profile` hands the boot script."""

    def env(self, **given) -> tuple[dict, Path]:
        args = argparse.Namespace(**{"out": None, "image": None, "gui": False, "name": None,
                                     "profile": None, **given})
        return emu.boot_env(args)

    def test_the_profiles_machine_and_build(self):
        with mock.patch.dict(os.environ, {"SMP": "7"}):
            env, out = self.env(profile="numa")
        self.assertEqual((env["NUMA"], env["SMP"]), ("1", "7"))  # numa says nothing of SMP
        self.assertEqual(out.name, "verify-numa")
        self.assertEqual(env["IMAGE"], str(out / "kernel.dev.obi"))

    def test_without_a_profile_nothing_changes(self):
        env, out = self.env()
        self.assertEqual(out, emu.ROOT / "out/bringup.x86")
        self.assertNotIn("IMAGE", env)

    def test_a_profile_with_no_machine_to_boot_is_refused(self):
        for name in ("tsan", "nope"):
            with self.assertRaises(SystemExit, msg=name), \
                    contextlib.redirect_stderr(io.StringIO()):
                emu.main(["start", "--profile", name])


if __name__ == "__main__":
    unittest.main()
