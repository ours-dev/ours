"""Fetches the pinned tools the build and the checks use.

    ./ours setup prebuilt [...]        the whole toolchain (build/prebuilt.json)
    ./ours setup ccache [--force]      the compiler cache alone
    ./ours setup llvm-coverage [...]   what `./ours coverage` needs
    ./ours setup llvm-runtimes [...]   the sanitizer and fuzzer runtimes

ccache is the compiler cache the build can put in front of every compile, so
that a source one worktree has compiled is not compiled again in another. A
checkout under .worktrees/ links prebuilt/ to the project root's, so one fetch
serves every worktree.

`./ours setup <what> --help` lists the options of each.
"""

from __future__ import annotations

import argparse
import sys

from ours.setup import llvm_coverage, llvm_runtimes, prebuilt


def ccache(argv: list[str]) -> int:
    parser = argparse.ArgumentParser(description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--force", action="store_true",
                        help="download and unpack again even if a ccache is in place")
    args = parser.parse_args(argv)
    return prebuilt.main(["--only", "ccache", *(["--force"] if args.force else [])])


TARGETS = {"prebuilt": prebuilt.main, "ccache": ccache, "llvm-coverage": llvm_coverage.main,
           "llvm-runtimes": llvm_runtimes.main}


def main(argv: list[str]) -> int:
    if not argv or argv[0] not in TARGETS:
        print(f"ours: setup fetches one of: {', '.join(TARGETS)}", file=sys.stderr)
        return 2
    return TARGETS[argv[0]](argv[1:])
