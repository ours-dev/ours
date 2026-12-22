#!/usr/bin/env python3
"""Make llvm-cov, llvm-profdata and the profile runtime available for the compiler in the tree.

    python3 scripts/fetch_llvm_coverage.py [--clang-dir DIR] [--base-url URL] [--force]

Source-based coverage needs three things the vendored compilers do not carry:
`llvm-profdata` merges raw profiles, `llvm-cov` turns them into a report, and
the profile runtime (libclang_rt.profile_osx.a on macOS) is what the clang
driver links into a program built with -fprofile-instr-generate.

Nothing here is pinned. A coverage map can only be read by the LLVM release
that wrote it, so the compiler decides: the script runs `clang --version`
(`clang version 23.1.0-rc3 (https://github.com/llvm/llvm-project <commit>)`),
turns the version into the release tag `llvmorg-23.1.0-rc3` and the host into
upstream's archive name, and downloads that. When the compiler is replaced, the
tools in place no longer report its version, so the next run fetches again; no
edit to this file is involved.

The compiler it looks at is the first of prebuilt/clang/llvm-* (highest number
first) whose bin/clang runs on this host, so on macOS that is llvm-23 and in the
dev container llvm-22. When the tools already work for it, including the case
where they sit next to the real compiler that bin/clang points into, nothing is
downloaded.

The archive verification and extraction mechanics live in scripts/llvm_archive.py.
"""
from __future__ import annotations

import argparse
import platform
import re
import subprocess
import sys
from dataclasses import dataclass
from pathlib import Path
from typing import Callable, Optional

sys.path.insert(0, str(Path(__file__).resolve().parent))

import llvm_archive as archive  # noqa: E402
from llvm_archive import (  # noqa: E402
    CHUNK,
    CLANG_ROOT,
    RELEASE_URL,
    Compiler,
    ExtractionItem,
    FetchError,
    contains,
    ensure_inside_compiler,
    probe,
    resource_dir,
)

TOOLS = ("llvm-cov", "llvm-profdata")

# What `llvm-cov --version` prints: "LLVM version 23.1.0-rc3", with any
# distribution's name in front.
TOOL_VERSION = re.compile(r"LLVM version (\S+)")


@dataclass(frozen=True)
class Host:
    # The platform part of upstream's archive name: LLVM-<version>-<asset>.tar.xz
    asset: str
    # Where upstream puts the profile runtime, under lib/clang/<major>/lib/.
    runtime_dir: str
    runtime_name: str
    # Whether the tree's compiler needs the runtime installed to link at all.
    runtime_required: bool


def detect_host() -> Host:
    system = platform.system()
    machine = platform.machine().lower()
    if system == "Darwin" and machine == "arm64":
        return Host("macOS-ARM64", "darwin", "libclang_rt.profile_osx.a", True)
    if system == "Linux" and machine in ("x86_64", "amd64"):
        return Host("Linux-X64", "x86_64-unknown-linux-gnu", "libclang_rt.profile.a", False)
    if system == "Linux" and machine in ("aarch64", "arm64"):
        return Host("Linux-ARM64", "aarch64-unknown-linux-gnu", "libclang_rt.profile.a", False)
    raise FetchError(f"upstream publishes no LLVM archive for {system} {machine}")


def find_compiler(explicit: Optional[Path]) -> Compiler:
    return archive.find_compiler(explicit, clang_root=CLANG_ROOT)


def runtime_path(compiler: Compiler, host: Host) -> Path:
    return resource_dir(compiler) / "lib" / host.runtime_dir / host.runtime_name


def locate_tool(compiler: Compiler, tool: str) -> Optional[Path]:
    """The tool next to the compiler, or next to the real compiler bin/clang
    points into (the dev container's bin/ holds only symlinks to some tools)."""
    directories = [compiler.directory / "bin", compiler.clang.resolve().parent]
    for directory in directories:
        path = directory / tool
        if path.is_file():
            return path
    return None


def reported_release(tool: Path) -> Optional[str]:
    try:
        result = subprocess.run([str(tool), "--version"], capture_output=True, text=True,
                                timeout=60)
    except (OSError, subprocess.SubprocessError):
        return None
    match = TOOL_VERSION.search(result.stdout + result.stderr)
    return match.group(1) if match else None


def problems(compiler: Compiler, host: Host) -> list[str]:
    """What is missing or does not belong to this compiler. Empty means ready."""
    found = []
    for tool in TOOLS:
        path = locate_tool(compiler, tool)
        if path is None:
            found.append(f"{tool} is not next to the compiler")
            continue
        release = reported_release(path)
        if release != compiler.version:
            found.append(f"{path} reports LLVM {release}, the compiler is {compiler.version}")
    if host.runtime_required:
        runtime = runtime_path(compiler, host)
        if not runtime.is_file():
            found.append(f"{runtime} is missing")
    return found


def fetch(compiler: Compiler, host: Host, base_url: str, say: Callable[[str], None]) -> None:
    runtime_target = runtime_path(compiler, host)
    install_runtime = ensure_inside_compiler(compiler, runtime_target)
    if not install_runtime and host.runtime_required:
        raise FetchError(f"the compiler looks for its runtime in {runtime_target}, which "
                         f"is outside {compiler.directory}; refusing to write there")

    items = [
        ExtractionItem(f"bin/{tool}", compiler.directory / "bin" / tool, 0o755)
        for tool in TOOLS
    ]
    if install_runtime:
        runtime_source = f"lib/clang/{compiler.major}/lib/{host.runtime_dir}/{host.runtime_name}"
        items.append(ExtractionItem(
            runtime_source,
            runtime_target,
            0o644,
            optional=not host.runtime_required,
        ))

    def check_tool_releases(staged: list[tuple[Path, Path]]) -> None:
        for stage, destination in staged:
            if destination.name in TOOLS:
                release = reported_release(stage)
                if release != compiler.version:
                    raise FetchError(f"{destination.name} from the archive reports LLVM "
                                     f"{release}, the compiler is {compiler.version}")

    archive.fetch_items(
        compiler,
        host.asset,
        items,
        base_url,
        say,
        what="tools",
        scratch_prefix=".fetch-llvm-coverage-",
        user_agent="ours-fetch-llvm-coverage/1",
        validate_staged=check_tool_releases,
    )


def main(argv: list[str]) -> int:
    parser = argparse.ArgumentParser(description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--clang-dir", type=Path,
                        help="the compiler directory to serve (default: the first of "
                             "prebuilt/clang/llvm-* that runs on this host)")
    parser.add_argument("--base-url", default=RELEASE_URL,
                        help="where release archives are downloaded from, as "
                             "<base>/llvmorg-<version>/LLVM-<version>-<host>.tar.xz")
    parser.add_argument("--force", action="store_true",
                        help="download and install again even if the tools are in place")
    args = parser.parse_args(argv)

    def say(message: str) -> None:
        print(message, flush=True)

    try:
        host = detect_host()
        compiler = find_compiler(args.clang_dir)
        say(f"Compiler: {compiler.clang} (LLVM {compiler.version})")
        missing = problems(compiler, host)
        if not missing and not args.force:
            say("Already available:")
        else:
            for line in missing:
                say(f"  {line}")
            fetch(compiler, host, args.base_url, say)
            say("Installed:")
        for tool in TOOLS:
            say(f"  {locate_tool(compiler, tool)}")
        if host.runtime_required:
            say(f"  {runtime_path(compiler, host)}")
        return 0
    except (FetchError, subprocess.SubprocessError, OSError) as error:
        print(f"fetch_llvm_coverage.py: error: {error}", file=sys.stderr)
        return 1


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
