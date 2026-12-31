#!/usr/bin/env python3
# Copyright 2026 The Ours Authors. All rights reserved.
# Use of this source code is governed by a BSD-style license that can be
# found in the LICENSE file.

"""Tests for gen_ids.py: which definitions it finds, which names it refuses, and the header it writes.

Run from anywhere: python3 system/lib/counters/test/test_gen_ids.py

The sources here are fixtures written to a temporary tree, so the tests do
not move when the kernel gains a counter.
"""

from __future__ import annotations

import contextlib
import io
import pathlib
import sys
import tempfile
import unittest
from typing import Dict, List, Optional

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent.parent))

import gen_ids  # noqa: E402


def tree(files: Dict[str, str]) -> tempfile.TemporaryDirectory:
    """A temporary directory holding |files|, by relative path."""
    directory = tempfile.TemporaryDirectory()
    for name, text in files.items():
        path = pathlib.Path(directory.name) / name
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(text, encoding="utf-8")
    return directory


def definitions(files: Dict[str, str], exclude: Optional[List[str]] = None):
    with tree(files) as root:
        skipped = [str(pathlib.Path(root) / name) for name in (exclude or [])]
        found = gen_ids.scan([root], skipped)
    return [(counter.name, counter.type) for counter in found.counters]


class Scan(unittest.TestCase):
    def test_finds_both_macros_with_their_types(self) -> None:
        found = definitions(
            {
                "a.cpp": 'GKTL_COUNTER(A, "x.sum");\n'
                'GKTL_COUNTER_DEFINE(B, "x.max", Max);\n'
                'GKTL_COUNTER_DEFINE(C, "x.min", Min);\n'
            }
        )
        self.assertEqual(
            found, [("x.max", "Max"), ("x.min", "Min"), ("x.sum", "Sum")]
        )

    def test_finds_a_definition_that_gives_a_unit_and_flags(self) -> None:
        found = definitions(
            {
                "a.cpp": 'GKTL_COUNTER_DEFINE_EX(A, "x.wait_ns", Sum, Nanoseconds, Monotonic);\n'
                'GKTL_COUNTER_DEFINE_EX(B, "x.longest_ns", Max,\n    Nanoseconds, None);\n'
            }
        )
        self.assertEqual(found, [("x.longest_ns", "Max"), ("x.wait_ns", "Sum")])

    def test_a_definition_may_span_lines(self) -> None:
        found = definitions({"a.cpp": 'GKTL_COUNTER(\n    A,\n    "x.y"\n);\n'})
        self.assertEqual(found, [("x.y", "Sum")])

    def test_comments_define_nothing(self) -> None:
        found = definitions(
            {
                "a.cpp": '// GKTL_COUNTER(A, "x.line");\n'
                '/* GKTL_COUNTER(B, "x.block");\n   GKTL_COUNTER(C, "x.more"); */\n'
                'GKTL_COUNTER(D, "x.real");\n'
            }
        )
        self.assertEqual(found, [("x.real", "Sum")])

    def test_the_macro_definition_is_not_a_counter(self) -> None:
        found = definitions(
            {
                "counter.hpp": "#define GKTL_COUNTER(VAR, NAME) GKTL_COUNTER_DEFINE(VAR, NAME, Sum)\n",
                "a.cpp": 'GKTL_COUNTER(A, "x.y");\n',
            }
        )
        self.assertEqual(found, [("x.y", "Sum")])

    def test_walks_directories_and_leaves_out_excluded_ones(self) -> None:
        found = definitions(
            {
                "kernel/a.cpp": 'GKTL_COUNTER(A, "kept.one");\n',
                "kernel/deep/b.hpp": 'GKTL_COUNTER(B, "kept.two");\n',
                "tests/c.cpp": 'GKTL_COUNTER(C, "ktest.left_out");\n',
                "kernel/notes.txt": 'GKTL_COUNTER(D, "not.source");\n',
            },
            exclude=["tests"],
        )
        self.assertEqual(found, [("kept.one", "Sum"), ("kept.two", "Sum")])

    def test_orders_by_segment_and_not_by_character(self) -> None:
        # A dot sorts below a dash, and the index lists a group before a name of its own kind
        # that merely begins with the same characters.
        found = definitions(
            {"a.cpp": 'GKTL_COUNTER(A, "a_b.x");\nGKTL_COUNTER(B, "a.y");\nGKTL_COUNTER(C, "a.x");\n'}
        )
        self.assertEqual([name for name, _ in found], ["a.x", "a.y", "a_b.x"])

    def test_lists_every_file_and_directory_it_looked_at(self) -> None:
        with tree({"k/a.cpp": 'GKTL_COUNTER(A, "x.y");\n', "k/sub/b.cpp": "int x;\n"}) as root:
            found = gen_ids.scan([root + "/k"], [])
            looked = {pathlib.Path(path).relative_to(root).as_posix() for path in found.looked_at}
        self.assertEqual(looked, {"k", "k/a.cpp", "k/sub", "k/sub/b.cpp"})


class Refusals(unittest.TestCase):
    def refused(self, files: Dict[str, str]) -> str:
        with tree(files) as root:
            with self.assertRaises(gen_ids.GenError) as caught:
                gen_ids.scan([root], [])
        return str(caught.exception)

    def test_no_counters_at_all_is_a_wrong_root(self) -> None:
        self.assertIn("no counter", self.refused({"a.cpp": "int x;\n"}))

    def test_a_name_given_twice_names_both_files(self) -> None:
        message = self.refused(
            {"a.cpp": 'GKTL_COUNTER(A, "x.y");\n', "b.cpp": 'GKTL_COUNTER(B, "x.y");\n'}
        )
        self.assertIn("x.y", message)
        self.assertIn("a.cpp", message)
        self.assertIn("b.cpp", message)

    def test_a_counter_that_is_also_a_group(self) -> None:
        message = self.refused(
            {"a.cpp": 'GKTL_COUNTER(A, "x");\nGKTL_COUNTER(B, "x.y");\n'}
        )
        self.assertIn("'x'", message)
        self.assertIn("x.y", message)

    def test_a_segment_that_cannot_be_an_identifier(self) -> None:
        for name in ("X.y", "x..y", ".x", "x.", "x.9y", "x-y.z", "x/y", ""):
            with self.subTest(name=name):
                self.assertIn("segment", self.refused({"a.cpp": f'GKTL_COUNTER(A, "{name}");\n'}))

    def test_a_name_longer_than_a_descriptor_holds(self) -> None:
        self.assertIn("62", self.refused({"a.cpp": f'GKTL_COUNTER(A, "{"a" * 63}");\n'}))

    def test_two_names_with_one_variant(self) -> None:
        message = self.refused(
            {"a.cpp": 'GKTL_COUNTER(A, "a_b.c");\nGKTL_COUNTER(B, "a.b_c");\n'}
        )
        self.assertIn("ABC", message)
        self.assertIn("a_b.c", message)
        self.assertIn("a.b_c", message)

    def test_the_same_name_with_another_type_is_still_given_twice(self) -> None:
        # Two definitions of one name with different types are still the name given twice.
        message = self.refused(
            {"a.cpp": 'GKTL_COUNTER(A, "x.y");\nGKTL_COUNTER_DEFINE(B, "x.y", Max);\n'}
        )
        self.assertIn("x.y", message)


class Header(unittest.TestCase):
    def header(self) -> str:
        with tree(
            {
                "a.cpp": 'GKTL_COUNTER(A, "schedule.steals");\n'
                'GKTL_COUNTER_DEFINE(B, "schedule.steal_max_ns", Max);\n'
                'GKTL_COUNTER(C, "dispatcher.vmo.create");\n'
            }
        ) as root:
            return gen_ids.render(gen_ids.scan([root], []))

    def test_names_each_variant_from_the_segments(self) -> None:
        text = self.header()
        for variant in ("DispatcherVmoCreate", "ScheduleStealMaxNs", "ScheduleSteals"):
            self.assertIn(f"    {variant},\n", text)

    def test_variants_and_the_table_agree_in_order(self) -> None:
        text = self.header()
        order = [
            text.index(f"    {variant},\n")
            for variant in ("DispatcherVmoCreate", "ScheduleStealMaxNs", "ScheduleSteals")
        ]
        self.assertEqual(order, sorted(order))
        table = [
            text.index(f'{{"{name}", ours::CounterType::{kind}}}')
            for name, kind in (
                ("dispatcher.vmo.create", "Sum"),
                ("schedule.steal_max_ns", "Max"),
                ("schedule.steals", "Sum"),
            )
        ]
        self.assertEqual(table, sorted(table))

    def test_counts_the_variants(self) -> None:
        self.assertIn("COUNTER_COUNT = usize{3}", self.header())

    def test_is_the_same_every_time(self) -> None:
        self.assertEqual(self.header(), self.header())


class CommandLine(unittest.TestCase):
    def test_writes_the_header_and_the_depfile(self) -> None:
        with tree({"k/a.cpp": 'GKTL_COUNTER(A, "x.y");\n'}) as root:
            out = pathlib.Path(root) / "out" / "ids.hpp"
            depfile = pathlib.Path(root) / "out" / "ids.d"
            code = gen_ids.main(
                ["--root", f"{root}/k", "--output", str(out), "--depfile", str(depfile)]
            )
            self.assertEqual(code, 0)
            self.assertIn("XY,", out.read_text(encoding="utf-8"))
            deps = depfile.read_text(encoding="utf-8")
            self.assertTrue(deps.startswith(f"{out}:"))
            self.assertIn(f"{root}/k/a.cpp", deps)

    def test_a_refusal_writes_nothing_and_fails(self) -> None:
        with tree({"k/a.cpp": "int x;\n"}) as root:
            out = pathlib.Path(root) / "ids.hpp"
            with contextlib.redirect_stderr(io.StringIO()) as errors:
                code = gen_ids.main(["--root", f"{root}/k", "--output", str(out)])
            self.assertNotEqual(code, 0)
            self.assertFalse(out.exists())
            self.assertIn("no counter", errors.getvalue())


if __name__ == "__main__":
    unittest.main()
