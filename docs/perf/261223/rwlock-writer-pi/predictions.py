#!/usr/bin/env python3
"""Every sample of an rwlock.bench run against the figure predicted for it (../rwlock-writer-pi.md).

usage: predictions.py [--stage1] FILE.csv

Without --stage1 the figures of the lock as it was; with it those predicted for stage 1, where
the load's formulas are the same, the inversion's are not and the writers-only case has its own.
"""

import collections
import csv
import statistics
import sys

HOLD_US, PAUSE_US = 500.0, 20.0
# The chunks done during the high thread's wait over the holder's own.
STRETCH = {"1-medium": 6.07, "2-medium": 11.14, "2-medium-boosted": 1.394}
RATIO = {"3r-1w": 3, "2r-2w": 2, "6r-2w": 6}
TOGETHER = {"3r-1w": 3, "2r-2w": 2, "6r-2w": 4}
STAGE1_STRETCH = {"1-medium": 1.19, "2-medium": 1.38, "2-medium-boosted": 1.20}
LONGEST_WAIT_US = 10_000


def row(figure, errors, tolerance):
    within = sum(abs(e) <= tolerance for e in errors)
    print(f"| {figure} | {statistics.median(errors):+.1%} | {within}/{len(errors)} "
          f"| {min(errors):+.1%} {max(errors):+.1%} |")


def writers_only(values):
    """The case 0r-2w, handed the lock: no pause, L and R each window's own."""
    case = "0r-2w"
    wakes, releases = values[case, "w wake"], values[case, "w release"]
    writes, waits = values[case, "writes"], values[case, "w wait mean"]
    off = [abs(x - 50) for x in values[case, "least"]]
    print(f"| {case} less-served share | worst {max(off):.1f} points "
          f"| {sum(o <= 5 for o in off)}/{len(off)} | |")
    longest = values[case, "w wait longest"]
    print(f"| {case} w wait longest | worst {max(longest):.0f} us "
          f"| {sum(x <= LONGEST_WAIT_US for x in longest)}/{len(longest)} | |")
    # A window in which no writer was woken has no L of its own.
    if not len(wakes) == len(releases) == len(writes) == len(waits):
        print(f"| {case} writes/s, w wait mean | {len(writes) - len(wakes)} samples without w wake "
              "| - | |")
        return
    row(f"{case} writes/s", [w / (1e6 / (HOLD_US + l)) - 1 for w, l in zip(writes, wakes)], 0.10)
    row(f"{case} w wait mean",
        [w / (HOLD_US + 2 * l - r) - 1 for w, l, r in zip(waits, wakes, releases)], 0.10)


def main(path, stage1):
    values = collections.defaultdict(list)
    with open(path) as file:
        rows = list(csv.reader(line for line in file if not line.startswith("#")))[1:]
    for case, metric, _, value in rows:
        values[case, metric].append(float(value))

    print("| figure | median error | within | range |\n|---|---|---|---|")
    for side in ("read", "write"):
        stretches, tolerance = (STAGE1_STRETCH, 0.16) if stage1 else (STRETCH, 0.08)
        for case, predicted in stretches.items():
            got = values[f"{side}-{case}", "stretch"]
            row(f"{side}-{case} stretch", [g / predicted - 1 for g in got], tolerance)

    for case, ratio in RATIO.items():
        reads, writes = values[case, "reads"], values[case, "writes"]
        row(f"{case} reads/writes", [r / w / ratio - 1 for r, w in zip(reads, writes)], 0.03)
        off = [abs(x - TOGETHER[case]) for x in values[case, "together"]]
        print(f"| {case} together | worst {max(off):.2f} readers "
              f"| {sum(o <= 0.2 for o in off)}/{len(off)} | |")

        # What the model writes as 2L.
        wakes = [r + w for r, w in zip(values[case, "r wake"], values[case, "w wake"])]
        base = 3 * HOLD_US + PAUSE_US if case == "6r-2w" else 2 * HOLD_US
        periods = [base + w for w in wakes]
        readers = [t - HOLD_US - PAUSE_US for t in periods]
        if case == "3r-1w":
            writers = readers
        elif case == "2r-2w":
            writers = [3 * HOLD_US + 2 * w - PAUSE_US for w in wakes]
        else:
            writers = [2 * t - HOLD_US - PAUSE_US for t in periods]

        row(f"{case} writes/s", [w / (1e6 / t) - 1 for w, t in zip(writes, periods)], 0.10)
        for metric, predicted in (("r wait mean", readers), ("w wait mean", writers)):
            got = values[case, metric]
            row(f"{case} {metric}", [g / p - 1 for g, p in zip(got, predicted)], 0.10)


    if stage1:
        writers_only(values)


if __name__ == "__main__":
    main(sys.argv[-1], "--stage1" in sys.argv[1:-1])
