#!/usr/bin/env python3
"""Raw samples of one in-kernel benchmark on two trees, for a performance report.

    python3 scripts/bench_ab.py --before ROOT --after ROOT --out DIR \
        --image rr=out/pi --image fair=out/pi-fair \
        --command 'switch.bench csv samples=200' --rounds 10 [--icount]

Boots every image of both trees (`ROOT/OUT`, built already), runs the command
on each with scripts/kshell_run.py, and appends the rows it prints as
`<name>: csv: case,metric,unit,value` (docs/perf/TEMPLATE.md) to DIR/before.csv
and DIR/after.csv, the format scripts/perf_stats.py reads. The images are
visited in an order that alternates between rounds, so that a drift of the
host's load falls on both trees. A boot that fails is reported and left out.

`--icount` boots under QEMU's instruction counter (scripts/kshell_run_icount.py),
where a time the kernel measures is a count of instructions. The trees are
separate checkouts (scripts/new_worktree.py), the "before" one with the change
under measurement reverted.
"""
from __future__ import annotations

import argparse
import os
import re
import subprocess
import sys
import time
from pathlib import Path

ROW = re.compile(r"(?:\[[^\]]*\]\s*)?\S+: csv: ([^,\n]+,[^,\n]+,[^,\n]+,[0-9.]+)\s*$", re.M)


def boot(root: Path, out: str, command: str, smp: int, icount: bool) -> list[str]:
    # The tree's own kshell_run.py, which knows its own images. The icount
    # shim is this tree's, and takes the module of the directory it is run in.
    runner = (Path(__file__).with_name("kshell_run_icount.py") if icount
              else root / "scripts/kshell_run.py")
    env = dict(os.environ, SMP=str(smp))
    result = subprocess.run([sys.executable, str(runner), "--out", out, "--silence", "60",
                             "--command-timeout", "300", command],
                            cwd=root, env=env, capture_output=True, text=True)
    text = result.stdout + result.stderr
    if result.returncode != 0:
        return []
    return ROW.findall(text)


def main(argv: list[str]) -> int:
    parser = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    parser.add_argument("--before", type=Path, required=True)
    parser.add_argument("--after", type=Path, required=True)
    parser.add_argument("--out", type=Path, required=True)
    parser.add_argument("--image", action="append", required=True, metavar="NAME=OUTDIR",
                        help="an image to run on both trees, as a label and its build directory")
    parser.add_argument("--command", required=True)
    parser.add_argument("--rounds", type=int, default=10)
    parser.add_argument("--smp", type=int, default=2)
    parser.add_argument("--icount", action="store_true")
    args = parser.parse_args(argv)

    images = [tuple(spec.split("=", 1)) for spec in args.image]
    runs = [(tree, root, name, out) for name, out in images
            for tree, root in (("before", args.before), ("after", args.after))]
    args.out.mkdir(parents=True, exist_ok=True)
    for tree in ("before", "after"):
        path = args.out / f"{tree}.csv"
        if not path.exists():
            path.write_text("case,metric,unit,value\n")

    failed = 0
    for rnd in range(args.rounds):
        for tree, root, name, out in (runs if rnd % 2 == 0 else runs[::-1]):
            started = time.time()
            rows = boot(root, out, args.command, args.smp, args.icount)
            if rows:
                with (args.out / f"{tree}.csv").open("a") as sink:
                    sink.write("\n".join(rows) + "\n")
            else:
                failed += 1
            print(f"round {rnd} {tree} {name}: {len(rows)} rows, {time.time() - started:.0f}s",
                  flush=True)
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
