#!/usr/bin/env python3
"""Shared helpers for mining commit-verified files out of upstream LLVM release archives.

Both scripts/fetch_llvm_coverage.py and scripts/fetch_llvm_runtimes.py need the
same compiler discovery, upstream release matching, HTTPS download, source-commit
verification inside the archive's own clang binary, and safe symlink-resolving
tar extraction. Keeping those checks in one module guarantees one verification
contract across every LLVM helper.
"""
from __future__ import annotations

import os
import posixpath
import re
import shutil
import subprocess
import tarfile
import tempfile
from dataclasses import dataclass
from pathlib import Path
from typing import Callable, Optional
from urllib.request import Request, urlopen

ROOT = Path(__file__).resolve().parent.parent
CLANG_ROOT = ROOT / "prebuilt" / "clang"

RELEASE_URL = "https://github.com/llvm/llvm-project/releases/download"

# What `clang --version` prints for an upstream build, and for a distribution's.
CLANG_VERSION = re.compile(r"clang version (\S+)")
SOURCE_COMMIT = re.compile(r"github\.com/llvm/llvm-project ([0-9a-f]{40})")
RELEASE_VERSION = re.compile(r"\d+\.\d+\.\d+(-rc\d+)?")

# Free space wanted beyond the archive itself: the files kept, and slack.
SPACE_MARGIN = 512 * 1024 * 1024

# The archive's compiler is searched in chunks of this size.
CHUNK = 4 * 1024 * 1024


class FetchError(Exception):
    """The requested LLVM artifacts could not be made available or did not match
    the compiler in the tree."""


@dataclass(frozen=True)
class Compiler:
    directory: Path
    version: str
    # The upstream source commit the compiler was built from, when it says.
    commit: Optional[str]

    @property
    def clang(self) -> Path:
        return self.directory / "bin" / "clang"

    @property
    def major(self) -> str:
        return self.version.split(".")[0]


@dataclass(frozen=True)
class ExtractionItem:
    """One file to extract from the upstream archive into the local compiler tree."""
    archive_relative: str
    destination: Path
    mode: int
    optional: bool = False


def probe(directory: Path) -> Optional[Compiler]:
    """The compiler under `directory`, or None if its bin/clang does not run here
    (a broken symlink, or a binary built for another OS)."""
    clang = directory / "bin" / "clang"
    try:
        result = subprocess.run([str(clang), "--version"], capture_output=True, text=True,
                                timeout=60)
    except (OSError, subprocess.SubprocessError):
        return None
    if result.returncode != 0:
        return None
    version = CLANG_VERSION.search(result.stdout)
    if not version:
        return None
    commit = SOURCE_COMMIT.search(result.stdout)
    return Compiler(directory, version.group(1), commit.group(1) if commit else None)


def find_compiler(explicit: Optional[Path], clang_root: Path = CLANG_ROOT) -> Compiler:
    if explicit is not None:
        candidates = [explicit]
    else:
        candidates = sorted(clang_root.glob("llvm-*"),
                            key=lambda path: [int(n) for n in re.findall(r"\d+", path.name)],
                            reverse=True)
    for directory in candidates:
        compiler = probe(directory)
        if compiler is not None:
            return compiler
    where = explicit if explicit is not None else clang_root
    raise FetchError(f"no compiler under {where} runs on this host")


def resource_dir(compiler: Compiler) -> Path:
    result = subprocess.run([str(compiler.clang), "--print-resource-dir"], check=True,
                            capture_output=True, text=True, timeout=60)
    return Path(result.stdout.strip())


def ensure_inside_compiler(compiler: Compiler, target: Path) -> bool:
    """Whether `target` resolves inside `compiler.directory` (so we never write
    into a system directory)."""
    try:
        target.resolve().relative_to(compiler.directory.resolve())
        return True
    except ValueError:
        return False


def archive_name(compiler: Compiler, asset: str) -> str:
    return f"LLVM-{compiler.version}-{asset}"


def check_fetchable(compiler: Compiler, what: str) -> None:
    if compiler.commit is None or not RELEASE_VERSION.fullmatch(compiler.version):
        raise FetchError(
            f"{compiler.clang} reports version {compiler.version} without an upstream "
            f"release commit, so there is no release to fetch matching {what} from. "
            f"Install {what} of exactly that build alongside it.")


def download(url: str, path: Path, say: Callable[[str], None],
             user_agent: str = "ours-llvm-archive/1") -> None:
    request = Request(url, headers={"User-Agent": user_agent})
    with urlopen(request, timeout=60) as response, path.open("wb") as output:
        total = int(response.headers.get("Content-Length") or 0)
        free = shutil.disk_usage(path.parent).free
        if total and free < total + SPACE_MARGIN:
            raise FetchError(f"{url} is {total >> 20} MiB and only {free >> 20} MiB is free "
                             f"on the disk holding {path.parent}")
        done = 0
        next_report = 0
        for chunk in iter(lambda: response.read(1024 * 1024), b""):
            output.write(chunk)
            done += len(chunk)
            if done >= next_report:
                say(f"  {done >> 20} MiB of {total >> 20} MiB" if total else f"  {done >> 20} MiB")
                next_report += 128 * 1024 * 1024
        if total and done != total:
            raise FetchError(f"{url}: got {done} bytes of {total}")


def contains(stream, needle: bytes) -> bool:
    """Whether `needle` occurs anywhere in the bytes of `stream`, including across
    the boundary of two reads."""
    keep = len(needle) - 1
    tail = b""
    while True:
        data = stream.read(CHUNK)
        if not data:
            return False
        window = tail + data
        if needle in window:
            return True
        tail = window[-keep:] if keep else b""


def resolve(archive: tarfile.TarFile, top: str, name: str) -> tarfile.TarInfo:
    """The regular file `name` is, following the links upstream's archive uses
    (bin/clang is a link to bin/clang-23). Anything leading outside `top` is refused."""
    try:
        member = archive.getmember(name)
        for _ in range(8):
            if member.issym():
                target = posixpath.normpath(
                    posixpath.join(posixpath.dirname(member.name), member.linkname))
            elif member.islnk():
                target = posixpath.normpath(member.linkname)
            else:
                break
            if not target.startswith(top + "/"):
                raise FetchError(f"{name}: link to {member.linkname!r} leaves {top}/")
            member = archive.getmember(target)
        else:
            raise FetchError(f"{name}: too many links")
    except KeyError as error:
        raise FetchError(f"{top}.tar.xz has no {name!r}") from error
    if not member.isfile():
        raise FetchError(f"{name} is not a regular file in the archive")
    return member


def extract(archive: tarfile.TarFile, member: tarfile.TarInfo, destination: Path,
            mode: int) -> None:
    destination.parent.mkdir(parents=True, exist_ok=True)
    source = archive.extractfile(member)
    if source is None:
        raise FetchError(f"{member.name}: cannot be read")
    with source, destination.open("wb") as output:
        shutil.copyfileobj(source, output, 1024 * 1024)
    destination.chmod(mode)


def fetch_items(
    compiler: Compiler,
    asset: str,
    items: list[ExtractionItem],
    base_url: str,
    say: Callable[[str], None],
    *,
    what: str,
    scratch_prefix: str,
    user_agent: str,
    validate_staged: Optional[Callable[[list[tuple[Path, Path]]], None]] = None,
) -> list[Path]:
    """Download the matching upstream LLVM archive, verify its clang binary carries
    `compiler.commit`, stage every item, run optional `validate_staged`, then move
    all staged files atomically into place."""
    check_fetchable(compiler, what)
    assert compiler.commit is not None
    name = archive_name(compiler, asset)
    url = f"{base_url}/llvmorg-{compiler.version}/{name}.tar.xz"

    with tempfile.TemporaryDirectory(prefix=scratch_prefix,
                                     dir=compiler.directory) as scratch_name:
        scratch = Path(scratch_name)
        archive_path = scratch / f"{name}.tar.xz"
        say(f"Downloading {url}")
        try:
            download(url, archive_path, say, user_agent=user_agent)
        except OSError as error:
            raise FetchError(f"cannot download {url}: {error}") from error

        staged: list[tuple[Path, Path]] = []
        say("Checking the archive and taking out what is needed (this decompresses all of it)")
        try:
            with tarfile.open(archive_path, "r:xz") as archive:
                clang = resolve(archive, name, f"{name}/bin/clang")
                with archive.extractfile(clang) as stream:
                    if not contains(stream, compiler.commit.encode()):
                        raise FetchError(
                            f"the archive's compiler was not built from commit "
                            f"{compiler.commit}, which {compiler.clang} reports; "
                            f"{what} from it could not match this compiler")
                for item in items:
                    try:
                        member = resolve(archive, name, f"{name}/{item.archive_relative}")
                    except FetchError:
                        if item.optional:
                            continue
                        raise
                    stage = scratch / "stage" / item.archive_relative
                    extract(archive, member, stage, item.mode)
                    staged.append((stage, item.destination))
        except (tarfile.TarError, EOFError, OSError) as error:
            raise FetchError(f"{name}.tar.xz: cannot be read: {error}") from error

        if validate_staged is not None:
            validate_staged(staged)

        installed: list[Path] = []
        for stage, destination in staged:
            destination.parent.mkdir(parents=True, exist_ok=True)
            os.replace(stage, destination)
            installed.append(destination)
        return installed
