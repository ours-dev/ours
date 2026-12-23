import contextlib
import io
import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path
from unittest import mock

sys.path.insert(0, str(Path(__file__).parent))

import lint_eyesight_comments

# Split so that this file does not itself carry the comment the script looks for.
FLAGGED = "//" + " Adjust the pointer\nint x;\n"


class ChangedOnly(unittest.TestCase):
    def setUp(self):
        self.top = Path(tempfile.mkdtemp()).resolve()
        self.addCleanup(shutil.rmtree, self.top, ignore_errors=True)
        self.git("init", "-q")
        self.write("kernel/old.cpp", FLAGGED)
        self.write("kernel/edited.cpp", "int y;\n")
        self.git("add", ".")
        self.git("-c", "user.name=t", "-c", "user.email=t@t", "-c", "core.hooksPath=/dev/null",
                 "commit", "-qm", "base")

    def git(self, *args):
        subprocess.run(["git", *args], cwd=self.top, check=True)

    def write(self, rel, text):
        p = self.top / rel
        p.parent.mkdir(parents=True, exist_ok=True)
        p.write_text(text)

    def lint(self, *args):
        out = io.StringIO()
        with mock.patch.object(lint_eyesight_comments, "ROOT", self.top), \
             mock.patch.object(sys, "argv", ["lint_eyesight_comments.py", *args]), \
             contextlib.redirect_stdout(out):
            code = lint_eyesight_comments.main()
        return code, out.getvalue()

    def test_a_file_that_did_not_change_is_not_judged(self):
        self.write("kernel/edited.cpp", "int y = 0;\n")
        self.assertEqual(self.lint("--changed"), (0, ""))
        self.git("add", ".")
        self.assertEqual(self.lint("--changed", "--staged"), (0, ""))

    def test_a_changed_file_is_judged(self):
        self.write("kernel/edited.cpp", FLAGGED)
        self.git("add", ".")
        code, out = self.lint("--changed", "--staged")
        self.assertEqual(code, 1)
        self.assertIn("kernel/edited.cpp", out)
        self.assertNotIn("kernel/old.cpp", out)


if __name__ == "__main__":
    unittest.main()
