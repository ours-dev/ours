#!/usr/bin/env python3
"""Run boot_check.py across a matrix of kernel build variants and QEMU topologies.

    python3 scripts/verify_matrix.py [--profile quick|full] [--cell NAME ...]
                                     [--timeout 90] [--no-tests] [--list]

Composes tools/set.py and .agents/skills/verify/scripts/boot_check.py without
duplicating boot log parsing or lockup detection. Cells execute sequentially so
multiple QEMU instances never contend for host CPUs and skew timer-sensitive
ktest suites.
"""
from __future__ import annotations

import argparse
import os
import re
import subprocess
import sys
import time
from dataclasses import dataclass
from pathlib import Path
from typing import Optional

ROOT = Path(__file__).resolve().parent.parent
BOOT_CHECK = Path(".agents/skills/verify/scripts/boot_check.py")


class MatrixError(Exception):
    """The matrix run could not be configured or started."""


@dataclass(frozen=True)
class MatrixCell:
    name: str
    out_dir: str
    gn_args: tuple[str, ...]
    arg_patterns: tuple[str, ...]
    env: tuple[tuple[str, str], ...]
    profiles: tuple[str, ...]
    description: str


@dataclass(frozen=True)
class CellResult:
    name: str
    ok: bool
    elapsed_s: float
    detail: str


CELLS: tuple[MatrixCell, ...] = (
    MatrixCell(
        name="default",
        out_dir="out/matrix-default.x86",
        gn_args=(),
        arg_patterns=(),
        env=(("SMP", "4"), ("MEM", "512")),
        profiles=("quick", "full"),
        description="Baseline bringup.x86 (4 CPUs, 512 MiB)",
    ),
    MatrixCell(
        name="up",
        out_dir="out/matrix-default.x86",
        gn_args=(),
        arg_patterns=(),
        env=(("SMP", "1"), ("MEM", "512")),
        profiles=("quick", "full"),
        description="Uniprocessor (1 CPU, 512 MiB)",
    ),
    MatrixCell(
        name="low-mem",
        out_dir="out/matrix-default.x86",
        gn_args=(),
        arg_patterns=(),
        env=(("SMP", "2"), ("MEM", "128")),
        profiles=("quick", "full"),
        description="Low-memory pressure / reclaim (2 CPUs, 128 MiB)",
    ),
    MatrixCell(
        name="ubsan-kernel",
        out_dir="out/matrix-ubsan.x86",
        gn_args=('select_variant=["ubsan-trap"]',),
        arg_patterns=(r'select_variant\s*=\s*\[\s*"ubsan-trap"\s*\]',),
        env=(("SMP", "4"), ("MEM", "512")),
        profiles=("quick", "full"),
        description="Kernel ubsan-trap variant (zero runtime dependency)",
    ),
    MatrixCell(
        name="high-mem",
        out_dir="out/matrix-default.x86",
        gn_args=(),
        arg_patterns=(),
        env=(("SMP", "4"), ("MEM", "3072")),
        profiles=("full",),
        description="RAM above 4 GiB PCI hole (4 CPUs, 3072 MiB)",
    ),
    MatrixCell(
        name="numa-4",
        out_dir="out/matrix-numa.x86",
        gn_args=("mm_numa=true",),
        arg_patterns=(r"\bmm_numa\s*=\s*true\b",),
        env=(("NUMA", "1"),),
        profiles=("full",),
        description="Asymmetric 4-node NUMA with SLIT distances (mm_numa=true, NUMA=1)",
    ),
    MatrixCell(
        name="numa-trunc",
        out_dir="out/matrix-numa.x86",
        gn_args=("mm_numa=true",),
        arg_patterns=(r"\bmm_numa\s*=\s*true\b",),
        env=(("NUMA", "33"),),
        profiles=("full",),
        description="SRAT > MAX_NODES truncation path without SLIT (mm_numa=true, NUMA=33)",
    ),
)

CELL_BY_NAME: dict[str, MatrixCell] = {cell.name: cell for cell in CELLS}


def select_cells(profile: str, explicit: Optional[list[str]]) -> list[MatrixCell]:
    if explicit:
        chosen: list[MatrixCell] = []
        for name in explicit:
            if name not in CELL_BY_NAME:
                available = ", ".join(c.name for c in CELLS)
                raise MatrixError(f"unknown matrix cell {name!r}; available: {available}")
            cell = CELL_BY_NAME[name]
            if cell not in chosen:
                chosen.append(cell)
        return chosen
    return [cell for cell in CELLS if profile in cell.profiles]


def ensure_cell_configured(root: Path, cell: MatrixCell, out: Path) -> None:
    """Configure `out` via tools/set.py if unconfigured; refuse an existing
    build directory whose args.gn lacks the cell's required GN arguments."""
    args_gn = out / "args.gn"
    if not (out / "build.ninja").is_file():
        cmd = [sys.executable, "tools/set.py", "bringup.x86", "--out", str(out)]
        for arg in cell.gn_args:
            cmd += ["--args", arg]
        print(f"configure  [{cell.name}] {out}", flush=True)
        result = subprocess.run(cmd, cwd=root, capture_output=True, text=True)
        if result.returncode != 0:
            raise MatrixError(
                f"configure [{cell.name}] failed:\n" + (result.stdout + result.stderr)[-2000:])
        return

    text = args_gn.read_text() if args_gn.is_file() else ""
    for pattern in cell.arg_patterns:
        if not re.search(pattern, text):
            raise MatrixError(
                f"{out} is missing expected GN arg matching /{pattern}/ for cell "
                f"{cell.name!r}; remove {out} or use a dedicated out directory")


def boot_check_invocation(
    root: Path,
    cell: MatrixCell,
    out: Path,
    *,
    already_built: set[Path],
    timeout: int,
    no_tests: bool,
) -> tuple[list[str], dict[str, str]]:
    cmd = [
        sys.executable,
        str(root / BOOT_CHECK),
        "--out",
        str(out),
        "--timeout",
        str(timeout),
    ]
    if out in already_built:
        cmd.append("--no-build")
    if no_tests:
        cmd.append("--no-tests")
    env = dict(os.environ)
    for key, value in cell.env:
        env[key] = value
    return cmd, env


def run_cell(
    root: Path,
    cell: MatrixCell,
    *,
    already_built: set[Path],
    timeout: int,
    no_tests: bool,
) -> CellResult:
    out = (root / cell.out_dir).resolve()
    ensure_cell_configured(root, cell, out)
    cmd, env = boot_check_invocation(
        root, cell, out, already_built=already_built, timeout=timeout, no_tests=no_tests)
    env_label = " ".join(f"{k}={v}" for k, v in cell.env)
    print(f"\n=== matrix cell: {cell.name} ({env_label}) ===", flush=True)
    start = time.monotonic()
    result = subprocess.run(cmd, cwd=root, env=env)
    elapsed = time.monotonic() - start
    if result.returncode == 0:
        already_built.add(out)
        return CellResult(cell.name, True, elapsed, "passed")
    return CellResult(cell.name, False, elapsed, f"exit {result.returncode}")


def render_summary(results: list[CellResult]) -> str:
    lines = [
        "",
        "Matrix Summary",
        f"{'CELL':<16} {'STATUS':<6} {'TIME':>7}  DETAIL",
        "-" * 52,
    ]
    for row in results:
        status = "PASS" if row.ok else "FAIL"
        lines.append(f"{row.name:<16} {status:<6} {row.elapsed_s:>6.1f}s  {row.detail}")
    return "\n".join(lines)


def main(argv: list[str]) -> int:
    parser = argparse.ArgumentParser(description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--profile", choices=("quick", "full"), default="quick",
                        help="predefined matrix profile (default: quick)")
    parser.add_argument("--cell", action="append", default=None,
                        help="run only named cell(s); repeat for several")
    parser.add_argument("--timeout", type=int, default=90,
                        help="seconds per boot_check image (default: 90)")
    parser.add_argument("--no-tests", action="store_true",
                        help="forward --no-tests to boot_check.py")
    parser.add_argument("--list", action="store_true",
                        help="list matrix cells and exit")
    args = parser.parse_args(argv)

    if args.list:
        for cell in CELLS:
            profiles = ",".join(cell.profiles)
            print(f"{cell.name:<16} [{profiles:<10}] {cell.description}")
        return 0

    try:
        chosen = select_cells(args.profile, args.cell)
        already_built: set[Path] = set()
        results: list[CellResult] = []
        for cell in chosen:
            results.append(run_cell(
                ROOT, cell, already_built=already_built,
                timeout=args.timeout, no_tests=args.no_tests))
        print(render_summary(results), flush=True)
        return 0 if all(r.ok for r in results) else 1
    except (MatrixError, subprocess.SubprocessError, OSError) as error:
        print(f"verify_matrix.py: error: {error}", file=sys.stderr)
        return 1


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
