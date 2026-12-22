from __future__ import annotations

import shutil
import sys
import tempfile
import unittest
from pathlib import Path
from unittest import mock

sys.path.insert(0, str(Path(__file__).parent))

import san_host


def touch(path: Path, text: str = "") -> Path:
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(text)
    return path


class SanHost(unittest.TestCase):
    def setUp(self):
        self.root = Path(tempfile.mkdtemp()).resolve()
        self.addCleanup(shutil.rmtree, self.root, ignore_errors=True)
        self.out = self.root / "out" / "san-host"
        self.out.mkdir(parents=True)

    def test_a_directory_without_the_host_selector_is_refused(self):
        touch(self.out / "build.ninja")
        touch(self.out / "args.gn", 'target_cpu = "x86"\n')
        with self.assertRaisesRegex(san_host.SanError, "not configured for host sanitizers"):
            san_host.ensure_configured(self.root, self.out)
        touch(self.out / "args.gn",
              'select_variant = [{variant="asan-ubsan" host=true}]\n')
        san_host.ensure_configured(self.root, self.out)
        touch(self.out / "args.gn", 'select_variant = ["asan-ubsan"]\n')
        with self.assertRaises(san_host.SanError):
            san_host.ensure_configured(self.root, self.out)

    def test_runs_tests_with_sanitizer_env_and_reports_failures(self):
        def program(name: str, body: str) -> None:
            path = touch(self.out / name, "#!/bin/sh\n" + body + "\n")
            path.chmod(0o755)

        program("ok", 'test -n "$ASAN_OPTIONS" && test -n "$UBSAN_OPTIONS"')
        program("bad", 'echo "ERROR: AddressSanitizer: heap-buffer-overflow" >&2\nexit 1')

        failed = san_host.run_tests(self.out, [("//:ok", "ok"), ("//:bad", "bad")], jobs=2)
        self.assertEqual([label for label, _ in failed], ["//:bad"])
        self.assertIn("AddressSanitizer", failed[0][1])

    def test_filter_selects_matching_labels(self):
        tests = [("//system/lib/wire:wire", "a"), ("//system/lib/rpc:rpc", "b")]
        self.assertEqual(san_host.filter_tests(tests, "wire"), [("//system/lib/wire:wire", "a")])
        self.assertEqual(san_host.filter_tests(tests, None), tests)

    def test_missing_runtimes_points_to_fetch_script(self):
        with mock.patch.object(san_host.runtimes, "detect_host"), \
             mock.patch.object(san_host.runtimes, "find_compiler"), \
             mock.patch.object(san_host.runtimes, "problems", return_value=["asan runtime missing"]):
            with self.assertRaisesRegex(san_host.SanError, "fetch_llvm_runtimes.py"):
                san_host.check_runtimes()


if __name__ == "__main__":
    unittest.main()
