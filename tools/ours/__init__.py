"""The tools of this repository, one directory per responsibility. `./ours` runs
them; design in .agents/tasks/ours-layout/DESIGN.md."""
from __future__ import annotations

import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]


def command(*words: object, root: Path = ROOT) -> list[str]:
    """The argument list that runs `./ours words...` of the checkout |root|."""
    return [sys.executable, str(root / "tools/ours/cli.py"), *map(str, words)]
