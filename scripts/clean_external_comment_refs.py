#!/usr/bin/env python3
"""Report single-line comments that name external OS or test frameworks.

Does not edit files. Rewrite or delete those comments by hand.

Usage:
    python3 scripts/clean_external_comment_refs.py --production
    python3 scripts/clean_external_comment_refs.py PATH...
"""

from __future__ import annotations

import argparse
import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
PRODUCTION_ROOTS = ("kernel", "system")
SKIP_PATH_PARTS = ("vendor", "prebuilt", "out", "node_modules")
CPP_SUFFIXES = {".cpp", ".hpp", ".h", ".cc", ".cxx", ".c"}
TEST_PATH = re.compile(r"(^|/)(tests?|test)/|_test\.(cpp|hpp)$|/test/")

EXTERNAL = re.compile(
    r"\bZircon\b|\bFuchsia\b|zircon/|fuchsia-boot|\bGoogleTest\b",
    re.IGNORECASE,
)


def iter_sources(*, production: bool, paths: list[Path]) -> list[Path]:
    if production or not paths:
        found: list[Path] = []
        for name in PRODUCTION_ROOTS:
            root = ROOT / name
            if not root.is_dir():
                continue
            for path in root.rglob("*"):
                if not path.is_file() or path.suffix not in CPP_SUFFIXES:
                    continue
                rel = path.relative_to(ROOT).as_posix()
                if any(part in rel for part in SKIP_PATH_PARTS):
                    continue
                if TEST_PATH.search(rel):
                    continue
                found.append(path)
        return sorted(found)
    return [p if p.is_absolute() else ROOT / p for p in paths]


def cpp_comment_text(line: str) -> str | None:
    if line.lstrip().startswith("/*") or line.lstrip().startswith("*"):
        return None
    match = re.match(r"^(\s*(?://|///))(?![/!])(.*)$", line)
    return match.group(2) if match else None


def process_file(path: Path) -> list[str]:
    rel = path.relative_to(ROOT).as_posix()
    reports: list[str] = []
    for idx, line in enumerate(path.read_text(encoding="utf-8").splitlines()):
        body = cpp_comment_text(line)
        if body and EXTERNAL.search(body):
            reports.append(f"{rel}:{idx + 1}: {body.strip()[:90]}")
    return reports


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("paths", nargs="*", type=Path)
    parser.add_argument(
        "--production",
        action="store_true",
        help="all non-test C/C++ under kernel/ and system/",
    )
    args = parser.parse_args()
    if not args.paths and not args.production:
        parser.print_help()
        return 2
    sources = iter_sources(production=args.production, paths=args.paths)
    reports: list[str] = []
    for path in sources:
        reports.extend(process_file(path))
    for report in reports:
        print(report)
    return 1 if reports else 0


if __name__ == "__main__":
    sys.exit(main())