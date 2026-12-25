#!/usr/bin/env python3
"""Tests of `./ours emu` (emu/manage.py) and of the records of the emulators
that run or wait to (emu/instances.py). No QEMU is started: a stand-in
takes `./ours qemu`'s place."""
from __future__ import annotations

import argparse
import contextlib
import io
import os
import signal
import subprocess
import sys
import tempfile
import threading
import time
import unittest
from pathlib import Path
from unittest import mock

SCRIPTS = Path(__file__).resolve().parent
sys.path.insert(0, str(Path(__file__).resolve().parents[2]))
from ours.emu import manage as emu  # noqa: E402
from ours.emu import instances as emu_instances  # noqa: E402
from ours.common import host_gate  # noqa: E402
from ours.emu import qemu as qemu_boot  # noqa: E402

# What `./ours qemu` does, without QEMU: takes a slot unless one is held,
# records itself, prints the end of a boot and stays.
STAND_IN = f"""
import os, sys
sys.path.insert(0, {str(Path(__file__).resolve().parents[2])!r})
from ours.emu import instances as emu_instances
for slot in emu_instances.acquire():
    os.set_inheritable(slot.fileno(), True)
emu_instances.register(os.environ, image="stand-in.obi", smp=4, mem=512)
print({emu.END_MARKER!r}, flush=True)
os.execv("/bin/sleep", ["sleep", "60"])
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
                     "OURS_EMU_NAME", "OURS_EMU_KIND", "OURS_EMU_WHAT", "OURS_EMU_LOG"):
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
