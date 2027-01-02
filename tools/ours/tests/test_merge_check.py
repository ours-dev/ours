#!/usr/bin/env python3
"""`./ours merge-check`: what stands between a branch and the baseline."""
from __future__ import annotations

import contextlib
import io
import json
import os
import re
import subprocess
import sys
import tempfile
import unittest
from datetime import datetime, timedelta, timezone
from pathlib import Path
from unittest import mock

sys.path.insert(0, str(Path(__file__).resolve().parents[2]))
from ours import merge_check  # noqa: E402
from ours.common.gitdiff import git_env  # noqa: E402
from ours.merge_check import FEW, FEW_COLLIDE, LANDED, MERGE, NEW_TREE, NOTHING, QUIET, STOP, UNCHECKED  # noqa: E402
from ours.test import ledger  # noqa: E402

NOW = datetime(2026, 12, 31, 12, tzinfo=timezone.utc)
BASELINE = "baseline/20261201"
SPACED = "docs/a name.md"
CHINESE = "docs/索引.md"


class Repository(unittest.TestCase):
    """The baseline in one checkout and feat/x, one commit ahead, in another."""

    auto_verify = True

    def setUp(self):
        scratch = tempfile.TemporaryDirectory()
        self.addCleanup(scratch.cleanup)
        verified = tempfile.TemporaryDirectory()
        self.addCleanup(verified.cleanup)
        patch = mock.patch.dict(os.environ, {"OURS_VERIFIED_DIR": verified.name})
        patch.start()
        self.addCleanup(patch.stop)
        self.root = Path(scratch.name).resolve() / "root"
        self.branch = self.root.parent / "branch"
        self.root.mkdir()
        self.git("init", "-q", "-b", "main")
        for name, value in (("user.name", "t"), ("user.email", "t@t"), ("commit.gpgsign", "false")):
            self.git("config", name, value)
        for name in ("one", "two", "gone", "old", "other", SPACED, CHINESE):
            self.write(self.root, name, f"{name}\n" * 5)
        self.commit(self.root)
        self.git("branch", "baseline/20260101")
        self.git("switch", "-q", "-c", BASELINE)
        self.git("worktree", "add", "-q", "-b", "feat/x", str(self.branch))
        self.write(self.branch, "one", "the branch's\n")
        self.commit(self.branch)

    def git(self, *args: str, cwd: Path | None = None, check: bool = True) -> str:
        done = subprocess.run(["git", *args], cwd=cwd or self.root, env=git_env(), capture_output=True, text=True)
        if check and done.returncode:
            raise AssertionError(done.stderr)
        return done.stdout.strip()

    def write(self, tree: Path, name: str, text: str, age: timedelta = timedelta(days=1)) -> None:
        path = tree / name
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(text, encoding="utf-8")
        stamp = (NOW - age).timestamp()
        os.utime(path, (stamp, stamp))

    def commit(self, tree: Path) -> None:
        self.git("add", "-A", cwd=tree)
        self.git("commit", "-q", "-m", "change", cwd=tree)
        if self.auto_verify and tree == self.branch:
            self.mark_verified("HEAD", cwd_tree=tree)

    def mark_verified(
        self,
        rev: str = "feat/x",
        mode: str | None = "all",
        suites: tuple[str, ...] = (),
        *,
        tools_ok: bool = True,
        cwd_tree: Path | None = None,
    ) -> str:
        tree_oid = self.git("rev-parse", f"{rev}^{{tree}}", cwd=cwd_tree)
        ledger.record_tree(tree_oid, mode, suites, cwd_tree or self.branch, tools_ok=tools_ok)
        return tree_oid

    def land(self) -> None:
        self.git("merge", "-q", "--no-ff", "-m", "land", "feat/x")

    def check(self, *argv: str, cwd: Path | None = None) -> tuple[int, str]:
        out = io.StringIO()
        with contextlib.redirect_stdout(out), contextlib.redirect_stderr(out):
            status = merge_check.main(list(argv or ("feat/x",)), now=NOW, cwd=cwd or self.root)
        return status, out.getvalue()


class Before(Repository):
    def test_nothing_in_the_way(self):
        self.write(self.root, "other", "someone's\n", timedelta(minutes=1))
        status, out = self.check()
        self.assertEqual(status, MERGE, out)
        self.assertIn("verdict: merge now", out)
        self.assertIn(BASELINE, out)  # not baseline/20260101
        self.assertIn("--after feat/x --dirty 1", out)

    def test_it_runs_from_any_worktree(self):
        self.write(self.root, "one", "someone's\n")
        self.assertEqual(self.check(cwd=self.branch), self.check())

    def test_staged_entries_stop_it(self):
        self.write(self.root, "other", "staged\n")
        self.git("add", "other")
        status, out = self.check()
        self.assertEqual(status, STOP, out)
        self.assertRegex(out, r"staged.*\n\s+other")

    def test_no_stash_is_advised_when_it_says_stop(self):
        self.write(self.root, "one", "the branch's\n")
        self.write(self.root, "other", "staged\n")
        self.git("add", "other")
        status, out = self.check()
        self.assertEqual(status, STOP, out)
        self.assertIn("identical", out)
        self.assertNotIn("git stash", out)

    def test_a_few_quiet_files_are_named_with_their_age(self):
        self.write(self.root, "one", "someone's\n", timedelta(hours=5))
        status, out = self.check()
        self.assertEqual(status, FEW_COLLIDE, out)
        self.assertRegex(out, r"one\b.*5 hours ago")

    def test_a_file_changed_just_now_stops_it(self):
        self.write(self.root, "one", "someone's\n", QUIET - timedelta(minutes=1))
        self.assertEqual(self.check()[0], STOP)

    def test_many_quiet_files_stop_it(self):
        names = [f"many/{n}" for n in range(FEW + 1)]
        for name in names:
            self.write(self.branch, name, "the branch's\n")
            self.write(self.root, name, "someone's\n")
        self.commit(self.branch)
        self.assertEqual(self.check()[0], STOP)
        (self.root / names[0]).unlink()
        self.assertEqual(self.check()[0], FEW_COLLIDE)

    def test_an_untracked_file_the_branch_adds_collides(self):
        self.write(self.branch, "new/file", "the branch's\n")
        self.commit(self.branch)
        self.write(self.root, "new/file", "someone's\n")
        status, out = self.check()
        self.assertEqual(status, FEW_COLLIDE, out)
        self.assertRegex(out, r"new/file.*untracked")

    def test_an_ignored_file_the_branch_adds_collides(self):
        # git status does not show it, and git merge would overwrite it.
        (self.root / ".git/info/exclude").write_text("*.log\n")
        self.write(self.branch, "x.log", "the branch's\n")
        self.git("add", "-f", "x.log", cwd=self.branch)
        self.commit(self.branch)
        self.write(self.root, "x.log", "someone's\n")
        status, out = self.check()
        self.assertEqual(status, FEW_COLLIDE, out)
        self.assertRegex(out, r"x\.log.*ignored")

    def test_an_untracked_directory_where_the_branch_has_a_file_collides(self):
        self.write(self.branch, "place", "the branch's\n")
        self.commit(self.branch)
        self.write(self.root, "place/inside", "someone's\n")
        status, out = self.check()
        self.assertEqual(status, FEW_COLLIDE, out)
        self.assertIn("place/inside", out)

    def test_an_untracked_file_where_the_branch_has_a_directory_collides(self):
        self.write(self.branch, "place/inside", "the branch's\n")
        self.commit(self.branch)
        self.write(self.root, "place", "someone's\n")
        status, out = self.check()
        self.assertEqual(status, FEW_COLLIDE, out)
        self.assertRegex(out, r"(?m)^  place  untracked")

    def test_a_clean_file_both_sides_added_does_not_collide(self):
        for tree in (self.root, self.branch):
            self.write(tree, "both", f"{tree.name}'s\n")
            self.commit(tree)
        self.assertNotIn("in the way", self.check()[1])

    def test_both_ends_of_a_rename_and_a_deletion_collide(self):
        self.git("mv", "old", "renamed", cwd=self.branch)
        self.git("rm", "-q", "gone", cwd=self.branch)
        self.commit(self.branch)
        for name in ("old", "renamed", "gone"):
            self.write(self.root, name, "someone's\n")
        status, out = self.check()
        self.assertEqual(status, FEW_COLLIDE, out)
        for name in ("old", "renamed", "gone"):
            self.assertRegex(out, rf"(?m)^  {name}\b")

    def test_a_change_of_case_only_does_not_collide_with_itself(self):
        self.git("mv", "old", "OLD", cwd=self.branch)
        self.write(self.branch, "OLD", "the branch's\n")
        self.commit(self.branch)
        self.assertEqual(self.check()[0], MERGE)

    def test_a_file_deleted_in_the_checkout_collides(self):
        (self.root / "one").unlink()
        stamp = (NOW - timedelta(hours=5)).timestamp()
        os.utime(self.root, (stamp, stamp))
        status, out = self.check()
        self.assertEqual(status, FEW_COLLIDE, out)
        self.assertRegex(out, r"one\b.*deleted")

    def test_names_with_spaces_and_not_in_ascii(self):
        for name in (SPACED, CHINESE):
            self.write(self.branch, name, "the branch's\n")
            self.write(self.root, name, "someone's\n")
        self.commit(self.branch)
        status, out = self.check()
        self.assertEqual(status, FEW_COLLIDE, out)
        self.assertIn(f"'{SPACED}'", out)  # as a shell takes it
        self.assertIn(CHINESE, out)

    def test_what_the_branch_already_has_is_told_apart(self):
        self.write(self.branch, "new", "same\n")
        self.commit(self.branch)
        # A minute old, which would stop it if it were a real collision.
        self.write(self.root, "one", "the branch's\n", timedelta(minutes=1))
        self.write(self.root, "new", "same\n", timedelta(minutes=1))
        status, out = self.check()
        self.assertEqual(status, FEW_COLLIDE, out)
        self.assertIn("identical", out)
        self.assertIn("--after feat/x --dirty 0", out)
        with self.assertRaises(AssertionError):
            self.land()
        # The command's advice, as it is printed.
        [advice] = re.findall(r"git stash push .*", out)
        subprocess.run(advice, shell=True, cwd=self.root, env=git_env(), check=True, capture_output=True)
        self.land()
        self.assertEqual(self.check("--after", "feat/x", "--dirty", "0")[0], LANDED)

    def test_the_same_text_with_another_mode_is_not_identical(self):
        self.write(self.root, "one", "the branch's\n")
        (self.root / "one").chmod(0o755)
        status, out = self.check()
        self.assertEqual(status, FEW_COLLIDE, out)
        self.assertNotIn("identical", out)

    def test_a_link_is_compared_by_where_it_points(self):
        for tree in (self.branch, self.root):
            (tree / "link").symlink_to("one")
        self.commit(self.branch)
        self.assertIn("identical", self.check()[1])

    def test_the_baseline_goes_into_the_branch_first(self):
        self.write(self.root, "other", "the baseline's\n")
        self.commit(self.root)
        status, out = self.check()
        self.assertEqual(status, STOP, out)
        self.assertIn(f"{BASELINE} is not in feat/x", out)
        self.assertIn("would not conflict", out)

    def test_a_conflict_is_named(self):
        self.write(self.root, "one", "the baseline's\n")
        self.commit(self.root)
        status, out = self.check()
        self.assertEqual(status, STOP, out)
        self.assertRegex(out, r"would conflict.*\n\s+one")

    def test_only_what_the_branch_changed_is_written(self):
        # `git diff baseline feat/x` would name `other`, which only the baseline changed.
        self.write(self.root, "other", "the baseline's\n")
        self.commit(self.root)
        self.write(self.root, "other", "someone's\n")
        self.assertNotRegex(self.check()[1], r"(?m)^  other\b")

    def test_a_merged_branch_has_nothing_to_merge(self):
        self.land()
        status, out = self.check()
        self.assertEqual(status, NOTHING, out)
        self.assertIn("already in", out)

    def test_what_the_branchs_worktree_leaves_out_is_said(self):
        self.write(self.branch, "forgotten", "text\n")
        status, out = self.check()
        self.assertEqual(status, MERGE, out)
        self.assertRegex(out, r"(?m)^  forgotten$")
        self.assertRegex(out, r"verdict: merge now.*left out")

    def test_it_writes_nothing(self):
        self.write(self.root, "one", "the baseline's\n")
        self.commit(self.root)
        self.write(self.root, "one", "someone's\n")
        # Same text, new time: a plain `git status` would write the index.
        self.write(self.root, "two", "two\n" * 5, timedelta(hours=9))

        def everything() -> dict[str, bytes]:
            return {str(path): path.read_bytes() for path in self.root.parent.rglob("*") if path.is_file()}
        before = everything()
        self.assertEqual(self.check()[0], STOP)
        self.assertEqual(self.check("--after", "feat/x")[0], STOP)
        self.assertEqual(everything(), before)

    def test_what_cannot_be_checked_is_not_a_verdict(self):
        self.assertEqual(self.check("feat/none")[0], UNCHECKED)
        with mock.patch.object(merge_check, "MINIMUM_GIT", (99, 0)):
            status, out = self.check()
        self.assertEqual(status, UNCHECKED)
        self.assertIn("99.0", out)
        self.git("switch", "-q", "main")
        status, out = self.check()
        self.assertEqual(status, UNCHECKED)
        self.assertIn("not checked out", out)


class After(Repository):
    def after(self, *argv: str) -> tuple[int, str]:
        return self.check("--after", "feat/x", *argv)

    def test_the_branchs_own_tree_needs_no_boot(self):
        self.write(self.root, "other", "someone's\n")
        self.land()
        status, out = self.after("--dirty", "1")
        self.assertEqual(status, LANDED, out)
        self.assertIn("no new boot", out)

    def test_a_later_commit_on_the_baseline_does_not_hide_the_merge(self):
        self.land()
        self.write(self.root, "other", "later\n")
        self.commit(self.root)
        self.assertEqual(self.after()[0], LANDED)

    def test_another_tree_is_to_be_booted(self):
        self.write(self.root, "other", "the baseline's\n")
        self.commit(self.root)
        self.land()
        status, out = self.after()
        self.assertEqual(status, NEW_TREE, out)
        self.assertRegex(out, r"(?m)^  other$")

    def test_a_dirty_count_that_did_not_return(self):
        self.write(self.root, "other", "someone's\n")
        self.land()
        status, out = self.after("--dirty", "2")
        self.assertEqual(status, STOP, out)
        self.assertIn("1 dirty path, not the 2", out)

    def test_staged_leftovers(self):
        self.land()
        self.write(self.root, "other", "someone's\n")
        self.git("add", "other")
        status, out = self.after()
        self.assertEqual(status, STOP, out)
        self.assertRegex(out, r"staged.*\n\s+other")

    def test_a_branch_that_did_not_land(self):
        status, out = self.after()
        self.assertEqual(status, STOP, out)
        self.assertIn("feat/x is not in", out)


class Targets(Repository):
    def test_develop_is_preferred_over_baseline_when_present(self):
        dev = self.root.parent / "dev"
        self.git("worktree", "add", "-q", "-b", "develop", str(dev))
        self.git("merge", "-q", "develop", cwd=self.branch)
        self.mark_verified("feat/x")
        status, out = self.check("feat/x")
        self.assertEqual(status, MERGE, out)
        self.assertIn("into develop", out)

    def test_into_targets_a_batch_or_main_branch(self):
        batch = self.root.parent / "batch"
        self.git("worktree", "add", "-q", "-b", "batch/sched", str(batch))
        self.git("merge", "-q", "batch/sched", cwd=self.branch)
        status, out = self.check("feat/x", "--into", "batch/sched")
        self.assertEqual(status, MERGE, out)
        self.assertIn("into batch/sched", out)
        self.assertIn("--into batch/sched --dirty 0", out)
        self.git("merge", "-q", "--no-ff", "-m", "land", "feat/x", cwd=batch)
        status2, out2 = self.check("--after", "feat/x", "--into", "batch/sched", "--dirty", "0")
        self.assertEqual(status2, LANDED, out2)


class VerificationGate(Repository):
    """Hard verification gating for protected trunks (`develop`, `main`, `baseline/*`)."""

    auto_verify = False

    def setUp(self):
        super().setUp()
        self.write(self.root, "build/test_scopes.json", json.dumps({
            "smoke": ["Ktest", "Port"],
            "userspace_only_paths": ["system/driver/"],
            "scopes": [
                {"name": "mm", "paths": ["kernel/mm/"], "suites": ["PageQueues", "VmoZero"]},
            ],
        }))
        self.commit(self.root)
        self.git("merge", "-q", BASELINE, cwd=self.branch)

    def test_unverified_code_branch_is_stopped(self):
        status, out = self.check("feat/x")
        self.assertEqual(status, STOP, out)
        self.assertIn(f"./ours commit --base {BASELINE}", out)

    def test_docs_only_branch_passes_without_ledger(self):
        docs_wt = self.root.parent / "docs"
        self.git("worktree", "add", "-q", "-b", "docs/note", str(docs_wt))
        self.write(docs_wt, "docs/guide.md", "# guide\n")
        self.commit(docs_wt)
        status, out = self.check("docs/note")
        self.assertEqual(status, MERGE, out)
        self.assertIn("docs/inert changes only", out)

    def test_scoped_verification_passes_develop_but_not_main(self):
        mm_wt = self.root.parent / "mm"
        self.git("worktree", "add", "-q", "-b", "batch/mm", str(mm_wt))
        self.write(mm_wt, "kernel/mm/pmm.cpp", "int p = 2;\n")
        self.commit(mm_wt)
        # Missing one suite: still stopped.
        self.mark_verified("batch/mm", "suites", ("PageQueues",), tools_ok=False)
        self.assertEqual(self.check("batch/mm")[0], STOP)
        # Full mm scope recorded: allowed into baseline/*.
        self.mark_verified("batch/mm", "suites", ("VmoZero",), tools_ok=False)
        status, out = self.check("batch/mm")
        self.assertEqual(status, MERGE, out)
        self.assertIn("verify: passed", out)
        # Merging into main still requires --full (mode="all"), even for a pure kernel diff.
        main_wt = self.root.parent / "main_wt"
        self.git("worktree", "add", "-q", str(main_wt), "main")
        self.git("merge", "-q", BASELINE, cwd=main_wt)
        self.git("merge", "-q", "main", cwd=mm_wt)
        self.mark_verified("batch/mm", "suites", ("PageQueues", "VmoZero"), tools_ok=False)
        status_main, out_main = self.check("batch/mm", "--into", "main")
        self.assertEqual(status_main, STOP, out_main)
        self.assertIn("./ours commit --full", out_main)
        # Recording an "all" pass satisfies main.
        self.mark_verified("batch/mm", "all", (), tools_ok=False)
        self.assertEqual(self.check("batch/mm", "--into", "main")[0], MERGE)

    def test_tools_only_branch_requires_tools_pass(self):
        tools_wt = self.root.parent / "tools"
        self.git("worktree", "add", "-q", "-b", "chore/ci", str(tools_wt))
        self.write(tools_wt, "tools/ours/ci.py", "x = 1\n")
        self.commit(tools_wt)
        status, out = self.check("chore/ci")
        self.assertEqual(status, STOP, out)
        self.assertIn("tool tests have not passed", out)
        self.mark_verified("chore/ci", None, (), tools_ok=True)
        self.assertEqual(self.check("chore/ci")[0], MERGE)

    def test_batch_target_skips_protected_trunk_gate(self):
        batch = self.root.parent / "batch"
        self.git("worktree", "add", "-q", "-b", "batch/work", str(batch))
        self.git("merge", "-q", "batch/work", cwd=self.branch)
        status, out = self.check("feat/x", "--into", "batch/work")
        self.assertEqual(status, MERGE, out)
        self.assertIn("not a protected trunk", out)

    def test_pre_merge_hook_blocks_unverified_and_allows_verified(self):
        # Stage a merge without committing so MERGE_HEAD is populated.
        self.git("merge", "--no-ff", "--no-commit", "feat/x")
        status, out = self.check("--pre-merge-hook")
        self.assertEqual(status, STOP, out)
        self.assertIn("blocked merge into", out)

        # Record verification for feat/x's tree; hook now passes.
        self.mark_verified("feat/x", "all", (), tools_ok=True)
        status_ok, out_ok = self.check("--pre-merge-hook")
        self.assertEqual(status_ok, MERGE, out_ok)
        self.git("merge", "--abort")

    def test_pre_merge_hook_ignores_non_protected_branch(self):
        batch = self.root.parent / "batch"
        self.git("worktree", "add", "-q", "-b", "batch/work", str(batch))
        self.git("merge", "-q", "batch/work", cwd=self.branch)
        self.git("merge", "--no-ff", "--no-commit", "feat/x", cwd=batch)
        status, out = self.check("--pre-merge-hook", cwd=batch)
        self.assertEqual(status, MERGE, out)
        self.git("merge", "--abort", cwd=batch)


if __name__ == "__main__":
    unittest.main()
