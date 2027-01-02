"""Tests for `./ours docs`."""

from __future__ import annotations

import contextlib
import io
import os
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path
from unittest import mock

sys.path.insert(0, str(Path(__file__).resolve().parents[2]))
from ours.check import api_docs as gen  # noqa: E402
from ours.common import gitdiff  # noqa: E402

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


class CheckDocuments(unittest.TestCase):
    """`./ours docs --check`, in a scratch repository whose k/a.hpp and k/old.hpp have documents
    and whose k/bare.hpp has none."""

    def setUp(self):
        temporary = tempfile.TemporaryDirectory()
        self.addCleanup(temporary.cleanup)
        self.root = Path(temporary.name).resolve()
        # Under a hook git exports GIT_INDEX_FILE too, which names the real repository's index.
        clean = {name: value for name, value in os.environ.items()
                 if not name.startswith("GIT_") and name != gitdiff.BASE_VARIABLE}
        patch = mock.patch.dict(os.environ, clean, clear=True)
        patch.start()
        self.addCleanup(patch.stop)
        self.addCleanup(os.chdir, os.getcwd())
        os.chdir(self.root)
        self.git("init", "-q")
        for name in ("k/a.hpp", "k/old.hpp", "k/bare.hpp"):
            self.write(name, HEADER)
        for name in ("k/a.hpp", "k/old.hpp"):
            gen.generate(self.root, name, changed=set())
        self.commit()

    def git(self, *arguments):
        return subprocess.run(["git", "-c", "user.name=t", "-c", "user.email=t@t", *arguments],
                              cwd=self.root, check=True, capture_output=True, text=True).stdout

    def commit(self):
        self.git("add", "-A")
        self.git("commit", "-q", "-m", "c")

    def write(self, name, text):
        path = self.root / name
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(text)

    def change(self, name):
        self.write(name, HEADER.replace("A range of memory.", "A span of memory."))

    def check(self, *arguments):
        with contextlib.redirect_stdout(io.StringIO()) as said:
            status = gen.main(["--check", *arguments])
        return status, said.getvalue()

    def test_a_changed_header_is_refused_until_its_document_is_regenerated(self):
        document = self.root / "docs/api/k/a.hpp.md"
        before = document.read_text()
        self.change("k/a.hpp")
        status, said = self.check()
        self.assertEqual(status, 1)
        self.assertIn("docs/api/k/a.hpp.md", said)
        self.assertIn("  ./ours check api k/a.hpp\n", said)
        self.assertNotIn("old.hpp", said)
        self.assertEqual(document.read_text(), before)  # it reports, it never writes
        gen.generate(self.root, "k/a.hpp", changed=set())
        self.assertEqual(self.check()[0], 0)

    def test_a_header_without_a_document_is_left_alone(self):
        self.change("k/bare.hpp")
        self.write("k/new.hpp", HEADER)
        self.assertEqual(self.check()[0], 0)
        self.assertEqual(self.check("k/bare.hpp")[0], 0)

    def test_a_document_that_was_stale_before_is_caught_when_its_header_changes(self):
        self.write("docs/api/k/old.hpp.md", "# stale\n")
        self.commit()
        self.change("k/bare.hpp")
        self.assertEqual(self.check()[0], 0)
        self.write("k/old.hpp", HEADER + "\n")
        self.assertEqual(self.check()[0], 1)

    def test_a_document_edited_by_hand_is_refused(self):
        with (self.root / "docs/api/k/a.hpp.md").open("a") as document:
            document.write("More.\n")
        status, said = self.check()
        self.assertEqual(status, 1)
        self.assertIn("  ./ours check api k/a.hpp\n", said)

    def test_a_document_whose_header_has_nothing_left_to_document_is_refused(self):
        self.write("k/a.hpp", "#pragma once\n")
        self.assertEqual(self.check()[0], 1)
        gen.generate(self.root, "k/a.hpp", changed=set())
        self.assertEqual(self.check()[0], 0)

    def test_a_deleted_header_must_take_its_document_along(self):
        self.git("rm", "-q", "k/a.hpp")
        status, said = self.check()
        self.assertEqual(status, 1)
        self.assertIn("  git rm docs/api/k/a.hpp.md\n", said)
        self.git("rm", "-q", "docs/api/k/a.hpp.md")
        self.assertEqual(self.check()[0], 0)

    def test_a_renamed_header_names_both_halves_of_the_fix(self):
        self.git("mv", "k/a.hpp", "k/moved.hpp")
        status, said = self.check()
        self.assertEqual(status, 1)
        self.assertIn("  git rm docs/api/k/a.hpp.md\n", said)
        self.assertIn("  ./ours check api k/moved.hpp\n", said)
        # Moving the document by hand leaves the old path inside it.
        self.git("mv", "docs/api/k/a.hpp.md", "docs/api/k/moved.hpp.md")
        self.assertEqual(self.check()[0], 1)
        gen.generate(self.root, "k/moved.hpp", changed=set())
        self.assertEqual(self.check()[0], 0)

    def test_a_base_adds_what_was_committed_since(self):
        self.change("k/a.hpp")
        self.git("rm", "-q", "k/old.hpp")
        self.commit()
        self.assertEqual(self.check()[0], 0)
        with mock.patch.dict(os.environ, {gitdiff.BASE_VARIABLE: "HEAD~1"}):
            status, said = self.check()
        self.assertEqual(status, 1)
        self.assertIn("docs/api/k/a.hpp.md", said)
        self.assertIn("docs/api/k/old.hpp.md", said)

    def test_staged_judges_only_what_is_staged(self):
        self.change("k/a.hpp")
        self.assertEqual(self.check("--staged")[0], 0)
        self.git("add", "k/a.hpp")
        status, said = self.check("--staged")
        self.assertEqual(status, 1)
        self.assertIn("  git add docs/api/k/a.hpp.md\n", said)

    def test_a_regenerated_document_left_out_of_the_commit_is_refused(self):
        self.change("k/a.hpp")
        gen.generate(self.root, "k/a.hpp", changed=set())
        self.git("add", "k/a.hpp")
        status, said = self.check("--staged")
        self.assertEqual(status, 1)
        self.assertIn("not staged", said)
        self.assertIn("  git add docs/api/k/a.hpp.md\n", said)
        self.assertNotIn("./ours check api", said.split("\n", 1)[1])
        self.git("add", "docs/api/k/a.hpp.md")
        self.assertEqual(self.check("--staged")[0], 0)

    def test_named_headers_are_compared_whether_or_not_they_changed(self):
        self.write("docs/api/k/old.hpp.md", "# stale\n")
        self.commit()
        self.assertEqual(self.check("k/old.hpp")[0], 1)
        self.assertEqual(self.check("k/a.hpp")[0], 0)

    def test_a_listing_git_cannot_give_is_not_a_pass(self):
        (self.root / ".git/index").write_text("broken")
        with self.assertRaises(SystemExit) as stopped:
            self.check("--staged")
        self.assertIn("git diff", str(stopped.exception.code))


if __name__ == "__main__":
    unittest.main()
