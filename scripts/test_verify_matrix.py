from __future__ import annotations

import shutil
import sys
import tempfile
import unittest
from pathlib import Path
from unittest import mock

sys.path.insert(0, str(Path(__file__).parent))

import verify_matrix


class VerifyMatrix(unittest.TestCase):
    def setUp(self):
        self.root = Path(tempfile.mkdtemp()).resolve()
        self.addCleanup(shutil.rmtree, self.root, ignore_errors=True)

    def test_quick_and_full_profiles_select_expected_cells(self):
        quick_names = [c.name for c in verify_matrix.select_cells("quick", None)]
        full_names = [c.name for c in verify_matrix.select_cells("full", None)]
        self.assertIn("default", quick_names)
        self.assertIn("up", quick_names)
        self.assertIn("low-mem", quick_names)
        self.assertIn("ubsan-kernel", quick_names)
        self.assertIn("numa-4", full_names)
        self.assertIn("numa-trunc", full_names)
        self.assertIn("high-mem", full_names)
        self.assertTrue(set(quick_names).issubset(set(full_names)))

    def test_explicit_cells_override_profile_and_reject_unknown(self):
        chosen = verify_matrix.select_cells("quick", ["numa-4", "up"])
        self.assertEqual([c.name for c in chosen], ["numa-4", "up"])
        with self.assertRaisesRegex(verify_matrix.MatrixError, "unknown matrix cell"):
            verify_matrix.select_cells("quick", ["does-not-exist"])

    def test_builds_boot_check_command_and_reuses_built_out_dir(self):
        default_cell = verify_matrix.CELL_BY_NAME["default"]
        up_cell = verify_matrix.CELL_BY_NAME["up"]
        out_default = self.root / default_cell.out_dir
        cmd1, env1 = verify_matrix.boot_check_invocation(
            self.root, default_cell, out_default, already_built=set(), timeout=90, no_tests=False)
        self.assertNotIn("--no-build", cmd1)
        self.assertEqual(env1["SMP"], "4")
        self.assertEqual(env1["MEM"], "512")

        cmd2, env2 = verify_matrix.boot_check_invocation(
            self.root, up_cell, out_default, already_built={out_default}, timeout=90, no_tests=False)
        self.assertIn("--no-build", cmd2)
        self.assertEqual(env2["SMP"], "1")

    def test_ensure_cell_configured_refuses_mismatched_existing_dir(self):
        cell = verify_matrix.CELL_BY_NAME["ubsan-kernel"]
        out = self.root / cell.out_dir
        out.mkdir(parents=True)
        (out / "build.ninja").write_text("")
        (out / "args.gn").write_text('target_cpu = "x86"\n')
        with self.assertRaisesRegex(verify_matrix.MatrixError, "missing expected GN arg"):
            verify_matrix.ensure_cell_configured(self.root, cell, out)

        (out / "args.gn").write_text('select_variant = ["ubsan-trap"]\n')
        verify_matrix.ensure_cell_configured(self.root, cell, out)

    def test_summary_table_formats_pass_and_fail_rows(self):
        rows = [
            verify_matrix.CellResult("default", True, 12.3, "ok"),
            verify_matrix.CellResult("up", False, 5.1, "exit 1"),
        ]
        table = verify_matrix.render_summary(rows)
        self.assertIn("default", table)
        self.assertIn("PASS", table)
        self.assertIn("up", table)
        self.assertIn("FAIL", table)


if __name__ == "__main__":
    unittest.main()
