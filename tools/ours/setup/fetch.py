"""Set up toolchains, caches and hooks for this repository.

    ./ours setup                       verify prebuilt toolchain and enable git hooks
    ./ours setup prebuilt [...]        fetch the whole toolchain (build/prebuilt.json)
    ./ours setup ccache [--force]      fetch the shared compiler cache alone
    ./ours setup llvm-coverage [...]   fetch what `./ours test cov` needs
    ./ours setup llvm-runtimes [...]   fetch sanitizer and fuzzer runtimes
    ./ours setup artifacts [...]       fetch artifacts declared in a YAML manifest
    ./ours setup hooks [...]           enable git hooks (current, named, or --all-worktrees)
    ./ours setup link [...]            install global `~/.local/bin/ours` launcher

ccache is the compiler cache the build puts in front of every compile, so that
a source one worktree has compiled is not compiled again in another. A checkout
under .worktrees/ links prebuilt/ to the canonical prebuilt/, so one fetch
serves every worktree.
"""

from __future__ import annotations

import argparse
import sys

from ours.setup import hooks, llvm_coverage, llvm_runtimes, prebuilt


def ccache(argv: list[str]) -> int:
    parser = argparse.ArgumentParser(prog="ours setup ccache", description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--force", action="store_true",
                        help="download and unpack again even if a ccache is in place")
    args = parser.parse_args(argv)
    return prebuilt.main(["--only", "ccache", *(["--force"] if args.force else [])])


def setup_all(argv: list[str]) -> int:
    parser = argparse.ArgumentParser(prog="ours setup", description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--check", action="store_true",
                        help="only verify prebuilt and hooks without modifying anything")
    args = parser.parse_args(argv)
    pre_status = prebuilt.main(["--check"])
    if pre_status != 0 and not args.check:
        pre_status = prebuilt.main([])
    hook_status = hooks.main(["--check"] if args.check else [])
    return 0 if (pre_status == 0 and hook_status == 0) else 1


TARGETS = {
    "all": setup_all,
    "prebuilt": prebuilt.main,
    "ccache": ccache,
    "llvm-coverage": llvm_coverage.main,
    "llvm-runtimes": llvm_runtimes.main,
}


def main(argv: list[str]) -> int:
    if not argv or argv[0] not in TARGETS:
        print(f"ours: setup takes one of: {', '.join(k for k in TARGETS if k != 'all')}",
              file=sys.stderr)
        return 2
    return TARGETS[argv[0]](argv[1:])
