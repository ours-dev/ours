"""Files that say what a process is doing, for any other process to read.

A record is JSON in a file its process keeps open and locked. The lock goes with
the last descriptor, however the process ends, so a record nobody has locked is
a dead one's: there is no process id to check and nothing to clean up after a
kill.
"""
from __future__ import annotations

import contextlib
import fcntl
import json
import os
from collections.abc import Iterator
from pathlib import Path


class NameTaken(Exception):
    pass


class Record:
    def __init__(self, path: Path, fd: int):
        self.path = path
        self._fd = fd

    def fileno(self) -> int:
        return self._fd

    def close(self) -> None:
        """Ends the record and removes it."""
        self.path.unlink(missing_ok=True)
        self.leave()

    def leave(self) -> None:
        """Ends the record and leaves the file to be read."""
        os.close(self._fd)


@contextlib.contextmanager
def _dead(path: Path) -> Iterator[int | None]:
    """Yields the descriptor of |path|, locked, if no process holds it, or
    None. A look at a file that is free holds it for that moment."""
    try:
        fd = os.open(path, os.O_RDWR)
    except FileNotFoundError:
        yield None
        return
    try:
        fcntl.flock(fd, fcntl.LOCK_EX | fcntl.LOCK_NB)
    except BlockingIOError:
        yield None
    else:
        yield fd
    finally:
        os.close(fd)


def held(path: Path) -> bool:
    """Whether a process holds |path|, which exists."""
    with _dead(path) as fd:
        return fd is None and path.exists()


def reap(path: Path) -> bool:
    """Removes |path| if nobody holds it. True when there is no record left."""
    with _dead(path) as fd:
        if fd is not None:
            # Not a newer record that took the name since the open.
            with contextlib.suppress(FileNotFoundError):
                if os.stat(path).st_ino == os.fstat(fd).st_ino:
                    os.unlink(path)
            return True
        return not path.exists()


def publish(root: Path, key: str, fields: dict, suffix: str = ".json") -> Record:
    """A record in |root| under |key|, held by this process. Written and locked
    before it gets its name, so no reader sees half of one or takes it for
    dead."""
    root.mkdir(parents=True, exist_ok=True)
    draft = root / f".{key}.{os.getpid()}.draft"
    fd = os.open(draft, os.O_RDWR | os.O_CREAT | os.O_TRUNC, 0o666)
    try:
        fcntl.flock(fd, fcntl.LOCK_EX)
        os.write(fd, json.dumps(fields).encode() + b"\n")
        final = root / f"{key}{suffix}"
        reap(final)
        try:
            os.link(draft, final)  # fails on a name in use, unlike rename
        except FileExistsError:
            raise NameTaken(key) from None
    except BaseException:
        os.close(fd)
        raise
    finally:
        draft.unlink(missing_ok=True)
    return Record(final, fd)


def live(root: Path) -> list[dict]:
    """What the records of |root| say that a process holds; the others are
    removed."""
    found = []
    for path in sorted(root.glob("*.json")):
        if reap(path):
            continue
        with contextlib.suppress(FileNotFoundError):
            found.append(json.loads(path.read_text()))
    return found
