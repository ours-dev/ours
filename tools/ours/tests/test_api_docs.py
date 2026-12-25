"""Tests for `./ours docs`."""

from __future__ import annotations

import tempfile
import unittest
from pathlib import Path

import sys
sys.path.insert(0, str(Path(__file__).resolve().parents[2]))
from ours.check import api_docs as gen  # noqa: E402

HEADER = """\
/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#pragma once

namespace mm {
    /// A range of memory.
    class VmObject: public Base<VmObject, Policy> {
      public:
        enum class Flags {
            /// Not a function comment.
            Pinned = 1_bit,
        };

        /// Makes the range read zero.
        ///
        /// Behavior: takes any byte range.
        ///
        /// Returns:
        ///   - Ok: done, also for an empty range.
        ///   - OutOfRange: the range is not inside the object.
        ///
        /// Pre:
        ///   - The node has no page source.
        ///
        /// Post:
        ///   - A clone made before reads what it read.
        TA_REQUIRES(m_lock)
        virtual auto zero(usize offset, usize size) -> Status;

        /// Whether it is cached.
        auto is_cached() const -> bool {
            /// Inside a body.
            return m_cached;
        }

        auto size() const -> usize;

      private:
        /// Hidden helper.
        auto helper() -> void;
        bool m_cached{false};
    };

    /// Old prose that has no slots. It has two sentences.
    ///
    /// OutOfMem when the list cannot grow.
    auto legacy(usize n) -> Status;
}
"""


def items(text: str = HEADER) -> dict:
    return {item.name: item for item in gen.parse(text)}


def problems(comment: str, declaration: str = "auto f() -> void;") -> list[str]:
    lines = "".join(f"///{' ' + line if line else ''}\n" for line in comment.split("\n"))
    (item,) = gen.parse(lines + declaration + "\n")
    return gen.check(item)


class Parse(unittest.TestCase):
    def test_finds_types_and_public_commented_functions_only(self):
        self.assertEqual(list(items()), ["mm::VmObject", "mm::VmObject::zero",
                                         "mm::VmObject::is_cached", "mm::legacy"])

    def test_signature_loses_annotations_and_body(self):
        zero = items()["mm::VmObject::zero"]
        self.assertEqual(zero.signature, "virtual auto zero(usize offset, usize size) -> Status;")
        self.assertEqual(zero.annotations, ["TA_REQUIRES(m_lock)"])
        self.assertEqual(items()["mm::VmObject::is_cached"].signature,
                         "auto is_cached() const -> bool;")


    def test_macros_and_a_name_that_starts_like_a_template(self):
        text = "/// One.\n#define ONE (1)\n/// Two.\ntemplated_id make();\n"
        self.assertEqual([item.name for item in gen.parse(text)], ["make"])


class Render(unittest.TestCase):
    def test_slots_in_order_with_annotations_under_preconditions(self):
        text = gen.render("a/b.hpp", [items()["mm::VmObject::zero"]])
        order = [text.index(mark) for mark in
                 ("Makes the range", "**Behavior**", "**Returns**", "**Preconditions**",
                  "`TA_REQUIRES(m_lock)`", "no page source", "**Postconditions**")]
        self.assertEqual(order, sorted(order))

    def test_old_prose_is_kept_and_lines_fit(self):
        text = gen.render("a/b.hpp", gen.parse(HEADER))
        self.assertIn("OutOfMem when the list cannot grow.", text)
        in_fence = False
        for line in text.split("\n"):
            in_fence ^= line.startswith("```")
            if not in_fence:
                self.assertLessEqual(len(line), 80, line)


class Check(unittest.TestCase):
    def test_conforming_comment(self):
        self.assertEqual(gen.check(items()["mm::VmObject::zero"]), [])
        self.assertEqual(problems("Whether it is cached, e.g. a window."), [])

    def assert_problem(self, needle: str, comment: str, declaration: str = "auto f() -> void;"):
        found = problems(comment, declaration)
        self.assertTrue(any(needle in p for p in found), f"{needle!r} not in {found}")

    def test_structure(self):
        self.assert_problem("no slot", "Does it.\n\nSome more words.")
        self.assert_problem("unknown slot 'Note'", "Does it.\n\nNote: x.")
        self.assert_problem("order", "Does it.\n\nPost:\n  - x.\n\nPre:\n  - y.")
        self.assert_problem("Summary", "Does it. And more.")
        self.assert_problem("'- ' items", "Does it.\n\nPre: inline text.")
        self.assert_problem("tag", "Does it.\n\nBehavior: @param x the x.")

    def test_limits(self):
        self.assert_problem("4 sentences", "Does it.\n\nBehavior: A. B. C. D. E.")
        self.assert_problem("2 lines", "Does it.\n\nPre:\n  - a\n    b\n    c.")
        self.assert_problem("4 items", "Does it.\n\nPost:\n" + "  - a.\n" * 4 + "  - b.")

    def test_status_needs_returns(self):
        self.assert_problem("Returns", "Does it.", "auto f() -> Status;")

    def test_never_words(self):
        self.assert_problem("history", "Does it, refactored.")
        self.assert_problem("task file", "Does it (.agents/tasks/x).")


class Generate(unittest.TestCase):
    def test_writes_the_document_and_reports_only_changed_comments(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            (root / "k").mkdir()
            (root / "k/a.hpp").write_text(HEADER)
            legacy_line = HEADER.split("\n").index("    /// Old prose that has no slots. "
                                                   "It has two sentences.") + 1
            self.assertEqual(gen.generate(root, "k/a.hpp", changed={1}), [])
            self.assertTrue((root / "docs/api/k/a.hpp.md").is_file())
            found = gen.generate(root, "k/a.hpp", changed={legacy_line})
            self.assertTrue(found and all(p.startswith("k/a.hpp:") for p in found), found)


if __name__ == "__main__":
    unittest.main()
