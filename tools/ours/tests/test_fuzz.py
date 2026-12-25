from __future__ import annotations

import shutil
import sys
import tempfile
import unittest
from pathlib import Path
from unittest import mock


sys.path.insert(0, str(Path(__file__).resolve().parents[2]))
from ours.test import fuzz  # noqa: E402


def touch(path: Path, text: str = "") -> Path:
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(text)
    return path


class FuzzHost(unittest.TestCase):
    def setUp(self):
        self.root = Path(tempfile.mkdtemp()).resolve()
        self.addCleanup(shutil.rmtree, self.root, ignore_errors=True)
        self.out = self.root / "out" / "fuzz-host"
        self.out.mkdir(parents=True)

    def test_a_directory_without_the_fuzzer_selector_is_refused(self):
        touch(self.out / "build.ninja")
        touch(self.out / "args.gn", 'target_cpu = "x86"\n')
        with self.assertRaisesRegex(fuzz.FuzzError, "not configured for host fuzzing"):
            fuzz.ensure_configured(self.root, self.out)
        touch(self.out / "args.gn",
              'select_variant = [{variant="fuzzer" host=true}]\n')
        fuzz.ensure_configured(self.root, self.out)

    def test_select_targets_matches_short_name_or_label(self):
        targets = [
            fuzz.FuzzTarget("//system/lib/wire/fuzz:wire_fuzzer(//build/toolchain/ours:host)",
                                 "host/obj/system/lib/wire/fuzz/wire_fuzzer",
                                 None, None),
            fuzz.FuzzTarget("//kernel/lib/obi/fuzz:container_fuzzer(//build/toolchain/ours:host)",
                                 "host/obj/kernel/lib/obi/fuzz/container_fuzzer",
                                 None, None),
        ]
        self.assertEqual([t.name for t in fuzz.select_targets(targets, ["wire_fuzzer"])],
                         ["wire_fuzzer"])
        self.assertEqual([t.name for t in fuzz.select_targets(targets, None)],
                         ["wire_fuzzer", "container_fuzzer"])
        with self.assertRaisesRegex(fuzz.FuzzError, "no fuzz target"):
            fuzz.select_targets(targets, ["nonexistent"])

    def test_builds_libfuzzer_command_with_corpus_and_time_limit(self):
        seed = self.root / "seeds"
        seed.mkdir()
        work = self.out / "fuzz-corpus" / "wire_fuzzer"
        artifacts = self.out / "fuzz-artifacts" / "wire_fuzzer"
        target = fuzz.FuzzTarget(
            "//system/lib/wire/fuzz:wire_fuzzer(//build/toolchain/ours:host)",
            "host/obj/system/lib/wire/fuzz/wire_fuzzer",
            seed,
            None,
        )
        cmd = fuzz.fuzzer_command(self.out, target, work, artifacts, max_time=15, runs=0)
        self.assertEqual(cmd[0], str(self.out / target.output))
        self.assertIn("-max_total_time=15", cmd)
        self.assertIn(f"-artifact_prefix={artifacts}/", cmd)
        self.assertEqual(cmd[-2:], [str(work), str(seed)])

    def test_missing_runtimes_points_to_fetch_script(self):
        with mock.patch.object(fuzz.runtimes, "detect_host"), \
             mock.patch.object(fuzz.runtimes, "find_compiler"), \
             mock.patch.object(fuzz.runtimes, "problems", return_value=["fuzzer runtime missing"]):
            with self.assertRaisesRegex(fuzz.FuzzError, "ours setup llvm-runtimes"):
                fuzz.check_runtimes()


if __name__ == "__main__":
    unittest.main()
