#!/usr/bin/env python3
"""Raw samples of one in-kernel benchmark on two trees, for a performance report.

    ./ours perf ab --before ROOT --after ROOT --out DIR \
        --image rr=out/pi --image fair=out/pi-fair \
        --command 'switch.bench csv samples=200' --rounds 10 [--icount]

Boots every image of both trees (`ROOT/OUT`, built already), runs the command
on each with `./ours ktest`, and appends the rows it prints as
`<name>: csv: case,metric,unit,value` (docs/perf/TEMPLATE.md) to DIR/before.csv
and DIR/after.csv, the format `./ours perf stats` reads. The images are
visited in an order that alternates between rounds, so that a drift of the
host's load falls on both trees. A boot that fails is reported and left out.

`--icount` boots under QEMU's instruction counter (`./ours ktest --icount`),
where a time the kernel measures is a count of instructions. The trees are
separate checkouts (`./ours worktree`), the "before" one with the change
under measurement reverted.
"""
from __future__ import annotations

import argparse
import os
import re
import subprocess
import time
from pathlib import Path

ROW = re.compile(r"(?:\[[^\]]*\]\s*)?\S+: csv: ([^,\n]+,[^,\n]+,[^,\n]+,[0-9.]+)\s*$", re.M)


def boot(root: Path, out: str, command: str, smp: int, icount: bool) -> list[str]:
    # The tree's own ./ours, whose kernel shell knows its own images. A tree
    # from before `ktest --icount` has the command `ktest-icount`.
    ktest = ["ktest"]
    if icount:
        ktest = ["ktest", "--icount"] if (root / "tools/ours").is_dir() else ["ktest-icount"]
    env = dict(os.environ, SMP=str(smp))
    result = subprocess.run([str(root / "ours"), *ktest, "--out", out, "--silence", "60",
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

