#!/usr/bin/env python3
"""Tests of where emu/qemu.py takes QEMU, the firmware and GRUB from on each
host."""
from __future__ import annotations

import sys
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[2]))
from ours.emu import qemu  # noqa: E402

ROOT = Path("/checkout")


class HostTools(unittest.TestCase):
    def test_macos_uses_what_prebuilt_holds(self):
        tools = qemu.host_tools("Darwin", ROOT)
        for path in (tools.qemu, tools.firmware_code, tools.firmware_vars, tools.grub_modules):
            self.assertTrue(str(path).startswith("/checkout/prebuilt/"), path)
        env = tools.environ({"PATH": "/usr/bin"})
        self.assertEqual(env["PATH"], "/checkout/prebuilt/grub/bin:/usr/bin")
        self.assertIn("/checkout/prebuilt/qemu/lib", env["DYLD_FALLBACK_LIBRARY_PATH"])

    def test_linux_uses_the_distributions_packages(self):
        tools = qemu.host_tools("Linux", ROOT)
        self.assertEqual(str(tools.qemu), "/usr/bin/qemu-system-x86_64")
        self.assertEqual(tools.grub_mkimage, "grub-mkimage")
        for path in (tools.firmware_code, tools.firmware_vars, tools.grub_modules):
            self.assertTrue(str(path).startswith("/usr/"), path)
        self.assertEqual(tools.environ({"PATH": "/usr/bin"}), {"PATH": "/usr/bin"})

    def test_what_is_not_installed_is_named_with_how_to_get_it(self):
        with self.assertRaises(SystemExit) as stopped:
            qemu.host_tools("Linux", ROOT).require(exists=lambda path: False)
        self.assertIn("/usr/bin/qemu-system-x86_64", str(stopped.exception))
        self.assertIn("apt-get install qemu-system-x86 ovmf", str(stopped.exception))

    def test_another_system_is_refused(self):
        with self.assertRaises(SystemExit):
            qemu.host_tools("FreeBSD", ROOT)


if __name__ == "__main__":
    unittest.main()
