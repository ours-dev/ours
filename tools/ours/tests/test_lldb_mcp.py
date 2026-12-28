#!/usr/bin/env python3
"""Test of how emu/lldb_mcp.py gets lldb's Python module, which no
interpreter has on its path by itself. A stand-in module, so no lldb is run."""
from __future__ import annotations

import subprocess
import sys
import tempfile
import unittest
from pathlib import Path
from unittest import mock

sys.path.insert(0, str(Path(__file__).resolve().parents[2]))
from ours.emu import lldb_mcp  # noqa: E402


class LldbModule(unittest.TestCase):
    def test_it_is_imported_from_the_directory_lldb_names(self):
        with tempfile.TemporaryDirectory() as named:
            Path(named, "lldb.py").write_text("NAMED_BY_LLDB = True\n")
            said = subprocess.CompletedProcess([], 0, stdout=f"{named}\n")
            with mock.patch.object(lldb_mcp.subprocess, "run", return_value=said), \
                    mock.patch.object(lldb_mcp.os, "execve",
                                      side_effect=AssertionError("not importable there")), \
                    mock.patch.object(sys, "path", list(sys.path)), mock.patch.dict(sys.modules):
                sys.modules.pop("lldb", None)
                self.assertTrue(lldb_mcp.import_lldb().NAMED_BY_LLDB)


if __name__ == "__main__":
    unittest.main()
