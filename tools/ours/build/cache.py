#!/usr/bin/env python3
"""Inspect or manage the shared cross-worktree compiler cache (ccache).

    ./ours build cache          show hit/miss statistics and storage usage
    ./ours build cache --check  verify ccache binary and args.gn wiring
    ./ours build cache --zero   reset hit/miss statistics counters
    ./ours build cache --clear  clear all cached objects
"""
from __future__ import annotations

import argparse
import os
import subprocess
import sys
from pathlib import Path

from ours import ROOT

CCACHE = "prebuilt/ccache/ccache"
CONFIG = "build/ccache.conf"
DEFAULT_OUT = "out/bringup.x86"


def cache_env(root: Path) -> dict[str, str]:
    return {**os.environ, "CCACHE_CONFIGPATH": str(root / CONFIG)}


def main(argv: list[str], root: Path = ROOT) -> int:
    parser = argparse.ArgumentParser(
        prog="ours build cache",
        description=__doc__,
        formatter_class=argparse.RawDescriptionHelpFormatter,
    )
    parser.add_argument("--out", default=DEFAULT_OUT,
                        help=f"build directory for --check (default: {DEFAULT_OUT})")
    parser.add_argument("--check", action="store_true",
                        help="exit 0 if ccache is installed and wired into args.gn")
    parser.add_argument("--zero", action="store_true",
                        help="zero ccache statistics counters")
    parser.add_argument("--clear", action="store_true",
                        help="clear all cached objects from the shared cache")
    args = parser.parse_args(argv)

    binary = root / CCACHE
    if not binary.is_file():
        print(f"build cache: missing {CCACHE}; run `./ours setup ccache`", file=sys.stderr)
        return 1

    if args.check:
        args_gn = root / args.out / "args.gn"
        if not args_gn.is_file():
            print(f"build cache: {args_gn} not configured; run `./ours build config bringup.x86`",
                  file=sys.stderr)
            return 1
        text = args_gn.read_text(encoding="utf-8", errors="replace")
        if "compiler_launcher" not in text:
            print(f"build cache: {args_gn} does not set compiler_launcher; "
                  f"re-run `./ours build config bringup.x86 --out {args.out}`", file=sys.stderr)
            return 1
        print(f"build cache: ok ({binary.resolve()} via {CONFIG})")
        return 0

    flags = ["-s"]
    if args.clear:
        flags = ["-C"]
    elif args.zero:
        flags = ["-z"]
    return subprocess.call([str(binary), *flags], cwd=root, env=cache_env(root))
