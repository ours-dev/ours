#!/usr/bin/env python3
"""Make host sanitizer and libFuzzer compiler-rt runtimes available for the tree's Clang.

    python3 scripts/fetch_llvm_runtimes.py [--only asan|ubsan|fuzzer|tsan|lsan|tysan ...]
                                           [--clang-dir DIR] [--base-url URL] [--force]

Host sanitizer (ASan, UBSan, TSan, LSan, TySan) and libFuzzer variants
require compiler-rt runtime libraries matching the prebuilt Clang release.
Upstream LLVM archives carry them under `lib/clang/<major>/lib/<host>/`; this
script checks what is missing and mines only the needed runtime files out of
the matching commit-verified release archive into the compiler's own resource
directory (never touching system directories).
"""
from __future__ import annotations

import argparse
import platform
import subprocess
import sys
from dataclasses import dataclass
from pathlib import Path
from typing import Callable, Iterable, Optional

sys.path.insert(0, str(Path(__file__).resolve().parent))

import llvm_archive as archive  # noqa: E402
from llvm_archive import (  # noqa: E402
    CLANG_ROOT,
    RELEASE_URL,
    Compiler,
    ExtractionItem,
    FetchError,
    ensure_inside_compiler,
    probe,
    resource_dir,
)

ALL_KINDS = ("asan", "ubsan", "fuzzer", "tsan", "lsan", "tysan")


@dataclass(frozen=True)
class RuntimeHost:
    # The platform part of upstream's archive name: LLVM-<version>-<asset>.tar.xz
    asset: str
    # Subdirectory under lib/clang/<major>/lib/.
    runtime_dir: str
    # kind -> (filename, mode)
    runtimes: dict[str, tuple[str, int]]


def detect_host() -> RuntimeHost:
    system = platform.system()
    machine = platform.machine().lower()
    if system == "Darwin" and machine == "arm64":
        return RuntimeHost(
            asset="macOS-ARM64",
            runtime_dir="darwin",
            runtimes={
                "asan": ("libclang_rt.asan_osx_dynamic.dylib", 0o755),
                "ubsan": ("libclang_rt.ubsan_osx_dynamic.dylib", 0o755),
                "fuzzer": ("libclang_rt.fuzzer_osx.a", 0o644),
                "tsan": ("libclang_rt.tsan_osx_dynamic.dylib", 0o755),
                "lsan": ("libclang_rt.lsan_osx_dynamic.dylib", 0o755),
                "tysan": ("libclang_rt.tysan_osx_dynamic.dylib", 0o755),
            },
        )
    if system == "Linux" and machine in ("x86_64", "amd64"):
        return RuntimeHost(
            asset="Linux-X64",
            runtime_dir="x86_64-unknown-linux-gnu",
            runtimes={
                "asan": ("libclang_rt.asan.a", 0o644),
                "ubsan": ("libclang_rt.ubsan_standalone.a", 0o644),
                "fuzzer": ("libclang_rt.fuzzer.a", 0o644),
                "tsan": ("libclang_rt.tsan.a", 0o644),
                "lsan": ("libclang_rt.lsan.a", 0o644),
                "tysan": ("libclang_rt.tysan.a", 0o644),
            },
        )
    if system == "Linux" and machine in ("aarch64", "arm64"):
        return RuntimeHost(
            asset="Linux-ARM64",
            runtime_dir="aarch64-unknown-linux-gnu",
            runtimes={
                "asan": ("libclang_rt.asan.a", 0o644),
                "ubsan": ("libclang_rt.ubsan_standalone.a", 0o644),
                "fuzzer": ("libclang_rt.fuzzer.a", 0o644),
                "tsan": ("libclang_rt.tsan.a", 0o644),
                "lsan": ("libclang_rt.lsan.a", 0o644),
                "tysan": ("libclang_rt.tysan.a", 0o644),
            },
        )
    raise FetchError(f"upstream publishes no LLVM archive for {system} {machine}")


def find_compiler(explicit: Optional[Path]) -> Compiler:
    return archive.find_compiler(explicit, clang_root=CLANG_ROOT)


def runtime_path(compiler: Compiler, host: RuntimeHost, kind: str) -> Path:
    if kind not in host.runtimes:
        raise FetchError(f"unknown runtime kind {kind!r}; expected one of {', '.join(ALL_KINDS)}")
    filename, _ = host.runtimes[kind]
    return resource_dir(compiler) / "lib" / host.runtime_dir / filename


def problems(compiler: Compiler, host: RuntimeHost,
             kinds: Iterable[str] = ALL_KINDS) -> list[str]:
    """Missing requested runtime files. Empty means ready."""
    found = []
    for kind in kinds:
        path = runtime_path(compiler, host, kind)
        if not path.is_file():
            found.append(f"{kind} runtime {path} is missing")
    return found


def fetch(compiler: Compiler, host: RuntimeHost, kinds: Iterable[str], base_url: str,
          say: Callable[[str], None]) -> list[Path]:
    items: list[ExtractionItem] = []
    for kind in kinds:
        filename, mode = host.runtimes[kind]
        destination = runtime_path(compiler, host, kind)
        if not ensure_inside_compiler(compiler, destination):
            raise FetchError(
                f"the compiler looks for its {kind} runtime in {destination}, which "
                f"is outside {compiler.directory}; refusing to write there")
        relative = f"lib/clang/{compiler.major}/lib/{host.runtime_dir}/{filename}"
        items.append(ExtractionItem(relative, destination, mode))

    return archive.fetch_items(
        compiler,
        host.asset,
        items,
        base_url,
        say,
        what="compiler-rt runtimes",
        scratch_prefix=".fetch-llvm-runtimes-",
        user_agent="ours-fetch-llvm-runtimes/1",
    )


def main(argv: list[str]) -> int:
    parser = argparse.ArgumentParser(description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--only", action="append", choices=ALL_KINDS,
                        help="fetch only the named runtime kind; repeat for several "
                             "(default: all of them)")
    parser.add_argument("--clang-dir", type=Path,
                        help="the compiler directory to serve (default: the first of "
                             "prebuilt/clang/llvm-* that runs on this host)")
    parser.add_argument("--base-url", default=RELEASE_URL,
                        help="where release archives are downloaded from, as "
                             "<base>/llvmorg-<version>/LLVM-<version>-<host>.tar.xz")
    parser.add_argument("--force", action="store_true",
                        help="download and install again even if the runtimes are in place")
    args = parser.parse_args(argv)

    kinds = tuple(dict.fromkeys(args.only)) if args.only else ALL_KINDS

    def say(message: str) -> None:
        print(message, flush=True)

    try:
        host = detect_host()
        compiler = find_compiler(args.clang_dir)
        say(f"Compiler: {compiler.clang} (LLVM {compiler.version})")
        missing = problems(compiler, host, kinds=kinds)
        if not missing and not args.force:
            say("Already available:")
        else:
            for line in missing:
                say(f"  {line}")
            fetch(compiler, host, kinds, args.base_url, say)
            say("Installed:")
        for kind in kinds:
            say(f"  {kind}: {runtime_path(compiler, host, kind)}")
        return 0
    except (FetchError, subprocess.SubprocessError, OSError) as error:
        print(f"fetch_llvm_runtimes.py: error: {error}", file=sys.stderr)
        return 1


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
