#!/usr/bin/env python3
"""Verify comment rules on all non-test C++ under kernel/ and system/.

Usage:
    python3 scripts/verify_production_comments.py
"""

from __future__ import annotations

import importlib.util
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent


def main() -> int:
    spec = importlib.util.spec_from_file_location(
        "lint_eyesight", ROOT / "scripts" / "lint_eyesight_comments.py"
    )
    lint = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(lint)
    sources = lint.iter_sources([], all_roots=False, production=True)
    print(f"production C++ files: {len(sources)}")

    failed = False
    for path in sources:
        reports = lint.process_cpp(path, fix=False, heuristic=True)
        reports.extend(lint.audit_discouragement_cpp(path))
        reports.extend(lint.audit_cpp(path))
        if reports:
            failed = True
            for report in reports:
                print(report, file=sys.stderr)

    ext = subprocess.run(
        [sys.executable, str(ROOT / "scripts" / "clean_external_comment_refs.py"), "--production"],
        cwd=ROOT,
        capture_output=True,
        text=True,
        check=False,
    )
    if ext.stdout.strip():
        failed = True
        print(ext.stdout, file=sys.stderr)
    if ext.returncode != 0 and not ext.stdout.strip():
        print("clean_external_comment_refs failed", file=sys.stderr)
        failed = True

    return 1 if failed else 0


if __name__ == "__main__":
    raise SystemExit(main())