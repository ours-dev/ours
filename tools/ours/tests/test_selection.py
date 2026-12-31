#!/usr/bin/env python3
"""Tests of tools/ours/test/selection.py, and of `./ours test` run with test names."""
from __future__ import annotations

import contextlib
import io
import os
import sys
import tempfile
import unittest
from pathlib import Path
from unittest import mock

SCRIPTS = Path(__file__).resolve().parent
sys.path.insert(0, str(Path(__file__).resolve().parents[2]))
from ours.common import jobs  # noqa: E402
from ours.test import run as test_run  # noqa: E402
from ours.test import selection as named_tests  # noqa: E402

TOOLCHAIN = "(//build/toolchain/ours:host)"
HOST = [(f"//kernel/mm/tests:address-smoke{TOOLCHAIN}", "host/address"),
        (f"//kernel/mm/tests:steal{TOOLCHAIN}", "host/steal")]
CASES = {HOST[1][0]: ["Steal.PicksTheBusiest", "Steal.Idles", "Values/Table.Reads/0"]}
KERNEL = ["Steal.IdleCpu", "Sched.Yields", "KtestParam.Positive/0", "KtestParam.Positive/1"]


def select(*names, kernel=KERNEL, **options):
    return named_tests.select(list(names), HOST, CASES, kernel, **options)


class Names(unittest.TestCase):
    def test_a_label_runs_that_program_whole_and_no_kernel_test(self):
        chosen = select("//kernel/mm/tests:address-smoke")
        self.assertEqual(chosen.programs, [(HOST[0][0], "host/address", [])])
        self.assertEqual(chosen.commands, [])
        self.assertEqual(chosen.unmatched, [])

    def test_a_label_may_hold_a_star(self):
        self.assertEqual([p[1] for p in select("//kernel/mm/*").programs],
                         ["host/address", "host/steal"])

    def test_a_case_name_is_looked_for_on_both_sides(self):
        chosen = select("Steal.*")
        self.assertEqual(chosen.programs,
                         [(HOST[1][0], "host/steal", ["--gtest_filter=Steal.*"])])
        self.assertEqual(chosen.commands, ["ktest sel=Steal.*"])
        self.assertEqual(chosen.expected, 1)

    def test_a_name_reaches_every_value_of_a_parameterized_test(self):
        chosen = select("KtestParam.Positive")
        self.assertEqual(chosen.commands, ["ktest sel=KtestParam.Positive/*"])
        self.assertEqual(chosen.expected, 2)

    def test_a_name_that_matches_nothing_is_named_even_beside_one_that_does(self):
        self.assertEqual(select("Sched.Yields", "Stael.*").unmatched, ["Stael.*"])

    def test_a_suite_without_its_case_is_told_how_to_name_it(self):
        self.assertIn("'Steal.*'", select("Steal").hint("Steal"))

    def test_a_program_named_whole_is_not_narrowed_by_a_case_name(self):
        chosen = select("//kernel/mm/tests:steal", "Steal.Idles")
        self.assertEqual(chosen.programs, [(HOST[1][0], "host/steal", [])])

    def test_commands_stay_within_the_shell_s_line(self):
        kernel = [f"Suite.ATestWithARatherLongName{i}" for i in range(6)]
        chosen = select(*kernel, kernel=kernel, line_limit=80)
        self.assertGreater(len(chosen.commands), 1)
        self.assertTrue(all(len(line) <= 80 for line in chosen.commands))
        self.assertEqual(chosen.expected, 6)

    def test_only_suites_selects_wanted_suites_and_respects_skips(self):
        kernel = ["Port.One", "Port.Two", "Steal.Fast", "Steal.Slow", "VmoZero.One"]
        commands, count = named_tests.only_suites(["Port", "Steal"], ["Steal.Slow"], kernel, 100)
        self.assertEqual(commands, ["ktest sel=Port.*:Steal.Fast"])
        self.assertEqual(count, 3)
        commands, count = named_tests.only_suites(["Missing"], [], kernel, 100)
        self.assertEqual((commands, count), ([], 0))


class Listings(unittest.TestCase):
    def test_kernel_tests_are_read_from_the_image_s_symbols(self):
        prefix = "ours::(anonymous namespace)::"
        nm = "\n".join([
            f"0001 0000000000000018 d {prefix}Sched_Yields_Test::record",
            f"0002 0000000000000018 d {prefix}Ktest_Names_MayHaveUnderscores_Test::record",
            f"0003 0000000000000048 d {prefix}KtestParam_Positive_Test::records",
            f"0004 0000000000000018 d {prefix}Panics_OnPurpose_DeathTest::record",
            f"0005 0000000000000100 t {prefix}Sched_Yields_Test::invoke(hsien::Context&)",
        ])
        self.assertEqual(sorted(named_tests.kernel_tests(nm)),
                         ["Ktest.Names_MayHaveUnderscores", "KtestParam.Positive/0",
                          "KtestParam.Positive/1", "KtestParam.Positive/2", "Sched.Yields"])

    def test_host_cases_are_read_from_gtest_s_list(self):
        listing = ("Running main() from gtest_main.cc\n"
                   "Steal.\n  Idles\n  DISABLED_Later\n"
                   "Typed/0.  # TypeParam = int\n  Reads\n"
                   "Values/Table.\n  Reads/0  # GetParam() = 1\n")
        self.assertEqual(named_tests.gtest_cases(listing),
                         ["Steal.Idles", "Typed/0.Reads", "Values/Table.Reads/0"])


class NamedRun(unittest.TestCase):
    """`./ours test` with names, over a host program that records how it ran."""

    def setUp(self):
        temporary = tempfile.TemporaryDirectory()
        self.addCleanup(temporary.cleanup)
        self.out = Path(temporary.name)
        self.ran = self.out / "ran"
        program = self.out / "program"
        program.write_text(f"#!/bin/sh\necho \"$@\" >> '{self.ran}'\n")
        program.chmod(0o755)
        label = HOST[1][0]
        found = ([(label, "program")], {label: ["Steal.Idles"]}, ["Sched.Yields"])
        self.kernel = mock.Mock(return_value=True)
        for patch in (mock.patch.dict(os.environ, {"OURS_GATE": "0"}),
                      mock.patch.object(test_run, "build", return_value=True),
                      mock.patch.object(named_tests, "discover", return_value=found),
                      mock.patch.object(test_run, "run_kernel_tests", self.kernel),
                      mock.patch.object(test_run, "Boot", side_effect=AssertionError)):
            patch.start()
            self.addCleanup(patch.stop)

    def run_names(self, *names) -> tuple[int, str]:
        with contextlib.redirect_stdout(io.StringIO()) as said:
            status = test_run.main(["--out", str(self.out), *names])
        return status, said.getvalue()

    def test_a_host_only_name_runs_its_case_and_boots_nothing(self):
        status, said = self.run_names("Steal.Idles")
        self.assertEqual(status, 0, said)
        self.assertEqual(self.ran.read_text(), "--gtest_filter=Steal.Idles\n")
        self.kernel.assert_not_called()

    def test_a_kernel_name_runs_only_the_ktest_boot(self):
        status, said = self.run_names("Sched.Yields")
        self.assertEqual(status, 0, said)
        self.assertEqual(self.kernel.call_args.kwargs["commands"], ["ktest sel=Sched.Yields"])
        self.assertEqual(self.kernel.call_args.kwargs["expected"], 1)
        self.assertFalse(self.ran.exists())

    def test_a_wrong_name_fails_and_runs_nothing(self):
        status, said = self.run_names("Sched.Yields", "Stael.Idles")
        self.assertEqual(status, 1)
        self.assertIn("no test matches 'Stael.Idles'", said)
        self.kernel.assert_not_called()

    def test_names_do_not_mix_with_flags_that_pick_the_whole_check_s_parts(self):
        with contextlib.redirect_stderr(io.StringIO()), self.assertRaises(SystemExit):
            test_run.main(["--only", "rel", "Sched.Yields"])


class KernelVerdict(unittest.TestCase):
    """The ktest line of a named run, over a serial log written here."""

    def begin(self, name: str, note: str) -> mock.Mock:
        self.stage = mock.Mock(ok=True)
        return self.stage

    def verdict(self, expected: int, *ran: int) -> bool:
        with tempfile.TemporaryDirectory() as directory:
            serial = Path(directory) / "serial.log"
            serial.write_text("".join(
                f"ktest: SUMMARY ran={n} passed={n} failed=0 skipped=0\n" for n in ran))
            done = mock.Mock(returncode=0, stdout=f"log: {serial}\n")
            with mock.patch.dict(os.environ, {"OURS_GATE": "0"}), \
                    mock.patch.object(test_run.subprocess, "run", return_value=done), \
                    mock.patch.object(jobs, "begin", self.begin), \
                    contextlib.redirect_stdout(io.StringIO()):
                return test_run.run_kernel_tests(
                    Path(directory), Path(directory), Path(directory), 1.0, [],
                    commands=["ktest sel=A.*"], expected=expected)

    def test_every_line_typed_counts_towards_the_tests_expected(self):
        self.assertTrue(self.verdict(3, 1, 2))

    def test_the_stage_counts_the_tests_of_every_line(self):
        self.verdict(4, 1, 2)
        self.assertEqual((self.stage.passed, self.stage.failed), (3, 0))
        self.stage.end.assert_called_once_with(False)

    def test_fewer_tests_run_than_the_image_names_is_a_failure(self):
        self.assertFalse(self.verdict(3, 2))


class AllBut(unittest.TestCase):
    """What `--ktest-skip` types: the shell takes one short line, and an
    exclusion cannot be split over two."""

    def test_the_tests_that_are_left_are_named(self):
        kernel = ["Aa.One", "Aa.Two", "Bb.Only", "Cc.Each/0", "Cc.Each/1", "Cc.Plain"]
        lines, expected = named_tests.all_but(["Aa.Two", "Cc.Each"], kernel, 127)
        self.assertEqual(lines, ["ktest sel=Aa.One:Bb.*:Cc.Plain"])
        self.assertEqual(expected, 3)

    def test_every_line_fits_and_nothing_is_lost(self):
        slow = "Slow." + "x" * 90
        kernel = [f"Suite{i}.Case" for i in range(60)] + [slow, "Slow.Quick"]
        lines, expected = named_tests.all_but([slow], kernel, 127)
        self.assertGreater(len(lines), 1)
        self.assertTrue(all(len(line) <= 127 for line in lines))
        patterns = [p for line in lines for p in line.removeprefix("ktest sel=").split(":")]
        run = [test for test in kernel if any(named_tests.glob(p, test) for p in patterns)]
        self.assertEqual((run, expected), ([t for t in kernel if t != slow], 61))


if __name__ == "__main__":
    unittest.main()
