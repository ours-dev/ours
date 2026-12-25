#!/usr/bin/env python3
"""Unit tests for `./ours ktest`'s `ktest` verdict, the death tests'
included.

The verdict is pure logic over the lines a command printed, so it runs here
rather than on a booted image; the booted runs themselves are exercised by
hand (and by the pilot migration's change record).
"""
from __future__ import annotations

import io
import sys
import unittest
from contextlib import redirect_stdout
from pathlib import Path
from types import SimpleNamespace
from unittest import mock


sys.path.insert(0, str(Path(__file__).resolve().parents[2]))
from ours.test import kshell  # noqa: E402
from ours.test.console import Console, LINE_BUFFER, line_capacity, max_arguments, refusal  # noqa: E402
from ours.test.serial_log import KTEST_END  # noqa: E402
from ours.test.verdict import (ends_machine, is_ktest, judge_crash, judge_ktest_death, judge_ktest_list, judge_ktest_run, ktest_count_varies, KTEST_DEATH_DONE, ktest_death_names, ktest_deaths, ktest_filter_matches, ktest_listed, ktest_lists, ktest_runs_all, ktest_summaries)  # noqa: E402


def quiet(function, *args):
    with redirect_stdout(io.StringIO()):
        return function(*args)


def info(text: str) -> str:
    return f"   [6351527000 cpu0 info] {text}"


def error(text: str) -> str:
    return f"   [6351527000 cpu0 error] {text}"


class Classify(unittest.TestCase):
    def test_ktest_commands(self):
        for command in ("ktest", "ktest sel=all", "ktest sel=list", "ktest sel=?",
                        "ktest sel=Ktest.*", "ktest sel=Sched.*:-Sched.Slow"):
            self.assertTrue(is_ktest(command), command)
        for command in ("lockup status", "samplerclaim.test", "ktestx", ""):
            self.assertFalse(is_ktest(command), command)

    def test_list_and_run_forms(self):
        for command in ("ktest sel=list", "ktest sel=?"):
            self.assertTrue(ktest_lists(command))
            self.assertFalse(ktest_runs_all(command))
        self.assertFalse(ktest_lists("ktest sel=all"))
        for command in ("ktest", "ktest sel=all", "ktest sel=all rounds=256"):
            self.assertTrue(ktest_runs_all(command))
        for command in ("ktest sel=Ktest.*", "ktest sel=Ktest.* rounds=256"):
            self.assertFalse(ktest_runs_all(command))

    def test_count_varies_for_repeat_and_shard(self):
        for command in ("ktest sel=all repeat=2", "ktest sel=all repeat", "ktest sel=all shard=1/2",
                        "ktest sel=all shard", "ktest sel=all shuffle repeat=2",
                        "ktest sel=all shuffle=5 shard=0/3"):
            self.assertTrue(ktest_count_varies(command), command)
        for command in ("ktest", "ktest sel=all", "ktest sel=list", "ktest sel=all shuffle",
                        "ktest sel=all shuffle=305419896", "ktest sel=all rounds=256",
                        "ktest sel=Ktest.* repeat=2"):
            self.assertFalse(ktest_count_varies(command), command)


class EndPattern(unittest.TestCase):
    def test_a_run_ends_at_its_summary_or_its_error(self):
        self.assertTrue(KTEST_END.search("x ktest: SUMMARY ran=1 passed=1 failed=0 skipped=0\n"))
        self.assertTrue(KTEST_END.search("x ktest: ERROR no tests are linked into this kernel\n"))
        self.assertFalse(KTEST_END.search("x ktest: RUN Ktest.Foo\n"))


class Settle(unittest.TestCase):
    """After a verdict the console waits for the prompt, not for a fixed time."""

    def settle(self, after: str, *reads: str) -> int:
        console = Console.__new__(Console)
        console.after, console.gone = after, False
        pending = list(reads)
        console._pump = lambda wait: pending.pop(0) if pending else ""
        with mock.patch("ours.test.console.AFTER_VERDICT", 0.05):
            console.settle()
        return len(reads) - len(pending)

    def test_a_prompt_behind_the_verdict_ends_it_at_once(self):
        self.assertEqual(self.settle("kshell> ", "unread"), 0)

    def test_a_prompt_split_over_two_reads_is_seen(self):
        self.assertEqual(self.settle("", "noise ksh", "ell> ", "unread"), 2)

    def test_without_one_it_gives_up(self):
        self.assertEqual(self.settle("", "noise"), 1)


class Summaries(unittest.TestCase):
    def test_parses_one_summary(self):
        lines = [info("ktest: RUN Ktest.AssertionsPass"),
                 info("ktest: SUMMARY ran=3 passed=2 failed=0 skipped=1")]
        self.assertEqual(ktest_summaries(lines),
                         [{"ran": 3, "passed": 2, "failed": 0, "skipped": 1}])

    def test_no_summary(self):
        self.assertEqual(ktest_summaries([info("ktest: RUN Ktest.AssertionsPass")]), [])

    def test_counts_listed_tests(self):
        lines = [info("ktest: TEST Ktest.AssertionsPass"),
                 info("ktest: TEST Ktest.SkipIsReported"),
                 info("ktest: RUN Ktest.AssertionsPass")]
        self.assertEqual(ktest_listed(lines), 2)


class JudgeList(unittest.TestCase):
    def test_list_with_tests(self):
        lines = [info("ktest: TEST Ktest.AssertionsPass"),
                 info("ktest: TEST Ktest.SkipIsReported")]
        self.assertTrue(quiet(judge_ktest_list, "ktest list", lines))

    def test_list_without_tests(self):
        self.assertFalse(quiet(judge_ktest_list, "ktest list", []))

    def test_list_with_error_line(self):
        lines = [info("ktest: TEST Ktest.AssertionsPass"),
                 error('ktest: ERROR the test name "A.B" is registered twice')]
        self.assertFalse(quiet(judge_ktest_list, "ktest list", lines))


class JudgeRun(unittest.TestCase):
    def run_lines(self, summary: str, *extra: str) -> list[str]:
        return [info("ktest: RUN Ktest.AssertionsPass"),
                info("ktest: OK Ktest.AssertionsPass (100 us)"),
                info(summary),
                *extra]

    def test_passing_run_of_everything(self):
        lines = self.run_lines("ktest: SUMMARY ran=3 passed=2 failed=0 skipped=1")
        self.assertTrue(quiet(judge_ktest_run, "ktest all", lines, 3))

    def test_passing_filtered_run_has_no_expected_count(self):
        lines = self.run_lines("ktest: SUMMARY ran=1 passed=1 failed=0 skipped=0")
        self.assertTrue(quiet(judge_ktest_run, "ktest Ktest.*", lines, None))

    def test_passing_repeat_run_has_no_expected_count(self):
        # repeat= and shard= runs are passed expected=None: their summary
        # counts executions, which is the option's point, so the list-count
        # equality is not required of them.
        lines = self.run_lines("ktest: SUMMARY ran=6 passed=6 failed=0 skipped=0")
        self.assertTrue(quiet(judge_ktest_run, "ktest all repeat=3", lines, None))
        lines = self.run_lines("ktest: SUMMARY ran=31 passed=30 failed=0 skipped=1")
        self.assertTrue(quiet(judge_ktest_run, "ktest all shard=1/2", lines, None))

    def test_failed_test(self):
        lines = self.run_lines("ktest: SUMMARY ran=1 passed=0 failed=1 skipped=0",
                               error("ktest: FAILED Ktest.AssertionsPass (1 of 2 checks failed)"))
        self.assertFalse(quiet(judge_ktest_run, "ktest all", lines, 1))

    def test_fewer_ran_than_listed(self):
        lines = self.run_lines("ktest: SUMMARY ran=2 passed=2 failed=0 skipped=0")
        self.assertFalse(quiet(judge_ktest_run, "ktest all", lines, 3))

    def test_no_test_ran(self):
        lines = self.run_lines("ktest: SUMMARY ran=0 passed=0 failed=0 skipped=0")
        self.assertFalse(quiet(judge_ktest_run, "ktest NoSuch.*", lines, None))

    def test_missing_summary(self):
        lines = [info("ktest: RUN Ktest.AssertionsPass"),
                 info("ktest: OK Ktest.AssertionsPass (100 us)")]
        self.assertFalse(quiet(judge_ktest_run, "ktest all", lines, 1))

    def test_error_before_a_summary(self):
        lines = [error("ktest: ERROR no tests are linked into this kernel")]
        self.assertFalse(quiet(judge_ktest_run, "ktest all", lines, None))

    def test_inconsistent_summary(self):
        lines = self.run_lines("ktest: SUMMARY ran=3 passed=3 failed=0 skipped=1")
        self.assertFalse(quiet(judge_ktest_run, "ktest all", lines, 3))

    def test_two_summaries(self):
        summary = "ktest: SUMMARY ran=1 passed=1 failed=0 skipped=0"
        lines = self.run_lines(summary, info(summary))
        self.assertFalse(quiet(judge_ktest_run, "ktest all", lines, 1))

    def test_error_line_beside_a_passing_summary(self):
        lines = self.run_lines("ktest: SUMMARY ran=1 passed=1 failed=0 skipped=0",
                               error("some kernel error"))
        self.assertFalse(quiet(judge_ktest_run, "ktest all", lines, 1))


BANNER = "OURS KERNEL PANIC"
DEATH_NAME = "KtestDeath.PanicsOnDemand"


def death_command() -> str:
    return f"ktest sel=death filter={DEATH_NAME}"


def replay() -> str:
    """What a whole panic report looks like behind the banner and its message:
    the record ring between its two markers (kernel/top/panic.cpp)."""
    return ("--- recent log: the last 3 lines ---\n"
            + info(f"ktest: DEATH {DEATH_NAME}") + "\n"
            + "--- end of recent log ---\n")


class DeathClassify(unittest.TestCase):
    def test_death_selection_forms(self):
        for command in ("ktest sel=death", f"ktest sel=death filter={DEATH_NAME}",
                        "ktest sel=death filter=KtestDeath.*"):
            self.assertTrue(ktest_deaths(command), command)
        for command in ("ktest", "ktest sel=all", "ktest sel=list", "ktest sel=Ktest.*",
                        "ktest sel=Death.*"):
            self.assertFalse(ktest_deaths(command), command)

    def test_death_ends_the_machine(self):
        for command in ("ktest sel=death", f"ktest sel=death filter={DEATH_NAME}"):
            self.assertTrue(ends_machine(command), command)
        for command in ("ktest sel=list", "ktest sel=all", "ktest sel=Ktest.*"):
            self.assertFalse(ends_machine(command), command)


class DeathFilter(unittest.TestCase):
    def test_empty_filter_selects_everything(self):
        self.assertTrue(ktest_filter_matches("", DEATH_NAME))

    def test_globs(self):
        self.assertTrue(ktest_filter_matches("KtestDeath.*", DEATH_NAME))
        self.assertTrue(ktest_filter_matches("*Panics*", DEATH_NAME))
        self.assertTrue(ktest_filter_matches(DEATH_NAME, DEATH_NAME))
        self.assertTrue(ktest_filter_matches("KtestDeat?.PanicsOnDemand", DEATH_NAME))
        self.assertFalse(ktest_filter_matches("KtestDeath.*", "Ktest.AssertionsPass"))
        self.assertFalse(ktest_filter_matches("Ktest?", DEATH_NAME))

    def test_colon_tokens_and_exclusions(self):
        self.assertTrue(ktest_filter_matches("Ktest.AssertionsPass:KtestDeath.*",
                                                        DEATH_NAME))
        self.assertFalse(ktest_filter_matches("-KtestDeath.*", DEATH_NAME))
        self.assertTrue(ktest_filter_matches("-Ktest.AssertionsPass", DEATH_NAME))


class DeathList(unittest.TestCase):
    def test_names_from_the_list(self):
        lines = [info("ktest: TEST Ktest.AssertionsPass"),
                 info(f"ktest: DEATH {DEATH_NAME}")]
        self.assertEqual(ktest_death_names(lines), [DEATH_NAME])

    def test_no_death_line(self):
        self.assertEqual(ktest_death_names([info("ktest: TEST Ktest.AssertionsPass")]),
                         [])


class DeathEndPattern(unittest.TestCase):
    def test_done_matches_a_panic_report_or_the_runner_s_own_end(self):
        self.assertTrue(KTEST_DEATH_DONE.search(
            f"{BANNER}\n[1 cpu0 error] ktest: death test reached its panic\n"))
        self.assertTrue(KTEST_DEATH_DONE.search(
            "x ktest: SUMMARY ran=1 passed=0 failed=1 skipped=0\n"))
        self.assertTrue(KTEST_DEATH_DONE.search(
            "x ktest: ERROR no death tests are linked into this kernel\n"))
        self.assertFalse(KTEST_DEATH_DONE.search(f"x ktest: DEATH {DEATH_NAME}\n"))
        self.assertFalse(KTEST_DEATH_DONE.search("x ktest: RUN Ktest.AssertionsPass\n"))


class JudgeDeath(unittest.TestCase):
    def panic_lines(self, *extra: str) -> list[str]:
        return [info(f"ktest: DEATH {DEATH_NAME}"),
                BANNER,
                error("ktest: death test reached its panic"),
                *extra]

    def test_panic_report_after_the_marker_passes(self):
        lines = self.panic_lines()
        self.assertTrue(quiet(judge_ktest_death, death_command(), lines, replay(),
                              DEATH_NAME))

    def test_panic_without_the_marker_fails(self):
        lines = [BANNER, error("crash: deliberate panic from the kernel shell")]
        self.assertFalse(quiet(judge_ktest_death, death_command(), lines, replay(),
                               DEATH_NAME))

    def test_panic_before_the_marker_fails(self):
        lines = [BANNER, error("crash: deliberate panic from the kernel shell"),
                 info(f"ktest: DEATH {DEATH_NAME}")]
        self.assertFalse(quiet(judge_ktest_death, death_command(), lines, replay(),
                               DEATH_NAME))

    def test_prompt_between_marker_and_banner_fails(self):
        # The shell coming back means the body returned and something else
        # died later: not the death test's panic.
        lines = [info(f"ktest: DEATH {DEATH_NAME}"), "kshell> ", BANNER,
                 error("some unrelated panic")]
        self.assertFalse(quiet(judge_ktest_death, death_command(), lines, replay(),
                               DEATH_NAME))

    def test_survivor_fails(self):
        lines = [info(f"ktest: DEATH {DEATH_NAME}"),
                 error(f"ktest: FAILED {DEATH_NAME} (a death test must panic; it returned)"),
                 info("ktest: SUMMARY ran=1 passed=0 failed=1 skipped=0")]
        self.assertFalse(quiet(judge_ktest_death, death_command(), lines, "",
                               DEATH_NAME))

    def test_message_not_error_level_fails(self):
        lines = [info(f"ktest: DEATH {DEATH_NAME}"), BANNER, info("not the message")]
        self.assertFalse(quiet(judge_ktest_death, death_command(), lines, replay(),
                               DEATH_NAME))

    def test_two_banners_fail(self):
        lines = self.panic_lines(BANNER)
        self.assertFalse(quiet(judge_ktest_death, death_command(), lines, "",
                               DEATH_NAME))


class JudgeCrash(unittest.TestCase):
    OVERFLOW = "crash how=stack-overflow"

    def judge(self, command: str, message: str) -> bool:
        lines = [error("  rip=0xffffff8800043753 (+0x43753)"), BANNER, error(message)]
        return quiet(judge_crash, command, lines, replay())

    def test_a_stack_overflow_is_named(self):
        self.assertTrue(self.judge(self.OVERFLOW, "Kernel stack overflow: thread kshell"))

    def test_a_double_fault_alone_does_not_name_it(self):
        self.assertFalse(self.judge(self.OVERFLOW, "Double fault: vector=8, rip=+0x43753"))

    def test_an_invalid_opcode_is_named(self):
        self.assertTrue(self.judge("crash how=exception", "#UD Invalid opcode: vector=6"))
        self.assertFalse(self.judge("crash how=exception", "Double fault: vector=8"))


class ShellLimits(unittest.TestCase):
    def test_the_limit_is_the_shell_s_own(self):
        source = LINE_BUFFER.read_text()
        self.assertIn(f"CAPACITY = {line_capacity()};", source)

    def test_a_line_at_the_limit_is_typed(self):
        self.assertIsNone(refusal("a" * line_capacity()))

    def test_a_longer_line_is_refused_naming_the_limit(self):
        limit = line_capacity()
        message = refusal("a" * (limit + 1))
        self.assertIn(f"at most {limit}", message)

    def test_an_overlong_command_fails_the_run_before_any_boot(self):
        # No such build directory: reaching the image check would say so.
        command = "ktest sel=" + "A.*:" * line_capacity()
        output = io.StringIO()
        with redirect_stdout(output):
            status = kshell.main(["--out", "out/no-such-build", "ktest sel=list", command])
        self.assertNotEqual(status, 0)
        self.assertIn(f"at most {line_capacity()}", output.getvalue())
        self.assertNotIn("missing image", output.getvalue())

    def test_a_command_with_every_argument_it_can_take_is_typed(self):
        self.assertIsNone(refusal("name" + " a" * max_arguments()))

    def test_one_argument_more_fails_the_run_before_any_boot(self):
        limit = max_arguments()
        output = io.StringIO()
        with redirect_stdout(output):
            status = kshell.main(["--out", "out/no-such-build", "name" + " a" * (limit + 1)])
        self.assertNotEqual(status, 0)
        self.assertIn(f"at most {limit}", output.getvalue())
        self.assertNotIn("missing image", output.getvalue())

    def test_the_console_types_no_overlong_line(self):
        # Every caller of Console types through this, composed lines included.
        console = Console.__new__(Console)
        console.proc = SimpleNamespace(stdin=io.BytesIO())
        with self.assertRaises(ValueError):
            console.type("a" * (line_capacity() + 1))
        self.assertEqual(console.proc.stdin.getvalue(), b"")


if __name__ == "__main__":
    unittest.main()
