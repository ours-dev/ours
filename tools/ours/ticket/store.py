# Copyright 2026 The Ours Authors. All rights reserved.
# Use of this source code is governed by a BSD-style license that can be
# found in the LICENSE file.
"""Text files on the `tickets` branch, changed by compare-and-swap.

The branch has no history in common with any other and no worktree checks it
out, so a write touches no worktree and no index of one. All worktrees share
the branch ref, which makes replacing it atomic among them: of two writers that
read the same tip, one wins and the other starts over from the new one.
Nothing here knows what the files hold.
"""
from __future__ import annotations

import random
import subprocess
import tempfile
import time
from pathlib import Path
from typing import Callable, TypeVar

from ..common.gitdiff import git_env

BRANCH = "refs/heads/tickets"
Result = TypeVar("Result")
# The files as they are -> the files to write, the commit message, the answer.
Change = Callable[[dict[str, str]], tuple[dict[str, str], str, Result]]


class StoreError(RuntimeError):
    """The branch could not be read or written."""


class Store:
    def __init__(self, root: Path, attempts: int = 200) -> None:
        self.root = root
        self.attempts = attempts

    def _git(self, *args: str, data: bytes | None = None, index: str | None = None,
             check: bool = True) -> subprocess.CompletedProcess:
        env = git_env()
        if index:
            env["GIT_INDEX_FILE"] = index
        done = subprocess.run(["git", *args], cwd=self.root, env=env, input=data,
                              capture_output=True)
        if check and done.returncode:
            raise StoreError(f"git {args[0]}: {done.stderr.decode(errors='replace').strip()}")
        return done

    def _out(self, *args: str, **options) -> str:
        return self._git(*args, **options).stdout.decode().strip()

    def _tip(self) -> str:
        """The branch's commit, or "" before the first write."""
        found = self._git("rev-parse", "--verify", "--quiet", BRANCH, check=False)
        # 1 is "no such ref"; anything else must not read as an empty branch.
        if found.returncode not in (0, 1):
            raise StoreError(found.stderr.decode(errors="replace").strip())
        return found.stdout.decode().strip()

    def _files(self, commit: str) -> dict[str, str]:
        if not commit:
            return {}
        listing = self._git("ls-tree", "-r", "-z", commit).stdout.split(b"\0")
        entries = [line.split(b"\t", 1) for line in listing if line]
        wanted = b"".join(meta.split()[2] + b"\n" for meta, _ in entries)
        blobs, at, files = self._git("cat-file", "--batch", data=wanted).stdout, 0, {}
        for _, path in entries:
            end = blobs.index(b"\n", at)
            size = int(blobs[at:end].split()[2])
            files[path.decode()] = blobs[end + 1:end + 1 + size].decode()
            at = end + size + 2
        return files

    def read(self) -> dict[str, str]:
        """Every file on the branch, by path."""
        return self._files(self._tip())

    def _refuse_checked_out(self) -> None:
        tree = ""
        for line in self._out("worktree", "list", "--porcelain").splitlines():
            if line.startswith("worktree "):
                tree = line.removeprefix("worktree ")
            elif line == f"branch {BRANCH}":
                # Its index and files would silently fall behind the branch.
                raise StoreError(f"the tickets branch is checked out in {tree}; "
                                 "switch that worktree to another branch")

    def _commit(self, parent: str, updates: dict[str, str], message: str) -> str:
        with tempfile.TemporaryDirectory() as temporary:
            index = str(Path(temporary) / "index")
            self._git("read-tree", parent or "--empty", index=index)
            for path, text in updates.items():
                blob = self._out("hash-object", "-w", "--stdin", data=text.encode())
                self._git("update-index", "--add", "--cacheinfo", "100644", blob, path,
                          index=index)
            tree = self._out("write-tree", index=index)
        parents = ["-p", parent] if parent else []
        return self._out("commit-tree", tree, *parents, data=message.encode())

    def transact(self, change: Change) -> Result:
        """Apply |change| to the files and commit what it returns.

        |change| runs again on the new files when another writer got there
        first, so whatever it decides, it decides on the files it replaces. An
        exception from it writes nothing.
        """
        self._refuse_checked_out()
        failure = ""
        for _ in range(self.attempts):
            tip = self._tip()
            updates, message, result = change(self._files(tip))
            new = self._commit(tip, updates, message)
            # An empty old value means: only if the branch still does not exist.
            swap = self._git("update-ref", BRANCH, new, tip, check=False)
            if swap.returncode == 0:
                return result
            failure = swap.stderr.decode(errors="replace").strip()
            time.sleep(random.uniform(0, 0.05))
        raise StoreError(f"could not update the tickets branch in {self.attempts} tries: {failure}")
