#!/usr/bin/env python3
"""Tests of `./ours emu add-disk` (scripts/qemu_device.py), against the QEMU of
prebuilt/. What the script sends is right only if QEMU takes it, so a stand-in
would test nothing. The machine is held before its first instruction: it needs
no image, and uses no CPU."""
from __future__ import annotations

import os
import subprocess
import sys
import tempfile
import time
import unittest
from pathlib import Path

SCRIPTS = Path(__file__).resolve().parent
ROOT = SCRIPTS.parent
QEMU = ROOT / "prebuilt/qemu/bin/qemu-system-x86_64"


@unittest.skipUnless(QEMU.exists(), "no prebuilt/qemu")
class AddDisk(unittest.TestCase):
    def setUp(self):
        temporary = tempfile.TemporaryDirectory()
        self.addCleanup(temporary.cleanup)
        self.directory = Path(temporary.name).resolve()
        self.qmp = self.directory / "qmp"
        self.machine = subprocess.Popen(
            [str(QEMU), "-M", "q35", "-S", "-display", "none",
             "-qmp", f"unix:{self.qmp},server,nowait",
             "-device", "pcie-root-port,id=rp0,chassis=1,slot=1",
             "-device", "pcie-root-port,id=rp1,chassis=2,slot=2"],
            env={**os.environ, "DYLD_FALLBACK_LIBRARY_PATH": f"{ROOT}/prebuilt/qemu/lib"})
        self.addCleanup(self.machine.wait)
        self.addCleanup(self.machine.kill)
        deadline = time.monotonic() + 30
        while not self.qmp.exists():
            self.assertIsNone(self.machine.poll(), "QEMU ended")
            self.assertLess(time.monotonic(), deadline, "QEMU serves no QMP")
            time.sleep(0.05)

    def image(self, name: str) -> str:
        path = self.directory / name
        path.write_bytes(bytes(1 << 20))
        return str(path)

    def add_disk(self, *argv: str) -> tuple[int, str]:
        done = subprocess.run(
            [sys.executable, str(SCRIPTS / "emu.py"), "add-disk", "--qmp", str(self.qmp), *argv],
            stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, timeout=30)
        return done.returncode, done.stdout.strip()

    def test_each_disk_gets_an_id_of_its_own_and_is_listed_under_it(self):
        first, second = self.image("first.img"), self.image("second.img")
        self.assertEqual(self.add_disk("add", first, "--bus", "rp0"), (0, "ours-hot0"))
        self.assertEqual(self.add_disk("add", second, "--kind", "virtio", "--bus", "rp1"),
                         (0, "ours-hot1"))
        status, printed = self.add_disk("list")
        self.assertEqual(status, 0, printed)
        self.assertIn(f"ours-hot0: {first}", printed)
        self.assertIn(f"ours-hot1: {second}", printed)

    def test_an_add_that_was_refused_can_be_repeated_with_a_bus(self):
        image = self.image("disk.img")
        status, printed = self.add_disk("add", image)
        self.assertEqual(status, 1)
        self.assertIn("does not support hotplugging", printed)
        status, printed = self.add_disk("add", image, "--bus", "rp0")
        self.assertEqual(status, 0, printed)


if __name__ == "__main__":
    unittest.main()
