#!/usr/bin/env python3
# Copyright 2026 The Ours Authors. All rights reserved.
# Use of this source code is governed by a BSD-style license that can be
# found in the LICENSE file.
"""Unit tests for build/obi/pack_action.py depfile collection."""

from __future__ import annotations

import os
from pathlib import Path
import sys
import tempfile
import unittest

sys.path.insert(0, os.path.dirname(__file__))
import pack_action


class PackActionDepfileTest(unittest.TestCase):
    def test_collects_rsp_fini_sources_and_binary_items(self):
        with tempfile.TemporaryDirectory() as tmpdir:
            root = Path(tmpdir)
            bootfs_fini = root / "bootfs.fini"
            bootfs_fini.write_text(
                "# comment\n"
                "\n"
                "data/hello.txt=../../tests/hello.txt\n"
                "bin/init=user-x86/obj/init.image.elf\n",
                encoding="utf-8",
            )
            kernel_fini = root / "ours.fini"
            kernel_fini.write_text(
                "vmours/image.elf=kernel_x86.dbg.0/obj/vmours.image.elf\n",
                encoding="utf-8",
            )
            rsp = root / "dev.obi.rsp"
            rsp.write_text(
                "# rsp comment\n"
                "--reset\n"
                "--type=cmdline\n"
                "--entry=userboot.next=bin/init\n"
                "--reset\n"
                "--files\n"
                f"{bootfs_fini}\n"
                "--reset\n"
                f"--files={kernel_fini}\n"
                "--reset\n"
                "--type=executable\n"
                "phys/physload.elf\n"
                "--reset\n"
                "--type=container\n"
                "nested/inner.obi\n",
                encoding="utf-8",
            )

            deps = pack_action.collect_pack_inputs(str(rsp))
            self.assertEqual(
                deps,
                sorted(
                    [
                        str(rsp),
                        str(bootfs_fini),
                        str(kernel_fini),
                        "../../tests/hello.txt",
                        "user-x86/obj/init.image.elf",
                        "kernel_x86.dbg.0/obj/vmours.image.elf",
                        "phys/physload.elf",
                        "nested/inner.obi",
                    ]
                ),
            )

    def test_write_depfile_escapes_spaces(self):
        with tempfile.TemporaryDirectory() as tmpdir:
            root = Path(tmpdir)
            fini = root / "my manifest.fini"
            fini.write_text("data/a=src/my file.txt\n", encoding="utf-8")
            rsp = root / "test.rsp"
            rsp.write_text(f"--files\n{fini}\n", encoding="utf-8")
            depfile = root / "out.obi.d"

            pack_action.write_depfile(str(depfile), "dir/my image.obi", str(rsp))
            text = depfile.read_text(encoding="utf-8")
            self.assertTrue(text.startswith("dir/my\\ image.obi: "))
            self.assertIn("src/my\\ file.txt", text)
            self.assertIn(str(fini).replace(" ", "\\ "), text)


if __name__ == "__main__":
    unittest.main()
