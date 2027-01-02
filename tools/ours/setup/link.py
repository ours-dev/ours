#!/usr/bin/env python3
"""Install a global `ours` launcher so `ours <cmd>` works from any subdirectory.

    ./ours setup link              install ~/.local/bin/ours
    ./ours setup link --dir DIR    install into DIR/ours
    ./ours setup link --check      exit 0 if the launcher is installed
    ./ours setup link --uninstall  remove the launcher

The launcher walks upward from $PWD to find the nearest worktree containing
an executable `./ours` and `tools/ours/cli.py`, then execs it. That way every
worktree runs its own version of the CLI without typing `./ours` from the root.
"""
from __future__ import annotations

import argparse
import os
import sys
from pathlib import Path

DEFAULT_DIR = Path.home() / ".local/bin"
MARKER = "# ours-global-launcher"

LAUNCHER = f"""#!/bin/sh
{MARKER}
dir="$PWD"
while [ "$dir" != "/" ]; do
    if [ -x "$dir/ours" ] && [ -f "$dir/tools/ours/cli.py" ]; then
        exec "$dir/ours" "$@"
    fi
    dir="$(dirname "$dir")"
done
echo "ours: not inside an ours worktree" >&2
exit 127
"""


def is_ours_launcher(path: Path) -> bool:
    try:
        return path.is_file() and MARKER in path.read_text(encoding="utf-8", errors="replace")
    except OSError:
        return False


def main(argv: list[str]) -> int:
    parser = argparse.ArgumentParser(
        prog="ours setup link",
        description=__doc__,
        formatter_class=argparse.RawDescriptionHelpFormatter,
    )
    parser.add_argument("--dir", type=Path, default=DEFAULT_DIR,
                        help=f"directory for the `ours` launcher (default: {DEFAULT_DIR})")
    parser.add_argument("--check", action="store_true",
                        help="report whether the launcher is installed; exit 1 if not")
    parser.add_argument("--uninstall", action="store_true",
                        help="remove the installed `ours` launcher")
    args = parser.parse_args(argv)

    target = args.dir.expanduser().resolve() / "ours"
    if args.check:
        if is_ours_launcher(target):
            print(f"installed: {target}")
            return 0
        print(f"not installed: {target}")
        return 1

    if args.uninstall:
        if is_ours_launcher(target):
            target.unlink()
            print(f"removed: {target}")
            return 0
        if target.exists():
            print(f"refusing to remove {target}: not created by `./ours setup link`",
                  file=sys.stderr)
            return 1
        print(f"already absent: {target}")
        return 0

    if target.exists() and not is_ours_launcher(target):
        print(f"refusing to overwrite {target}: exists and was not created by `./ours setup link`",
              file=sys.stderr)
        return 1
    target.parent.mkdir(parents=True, exist_ok=True)
    target.write_text(LAUNCHER, encoding="utf-8")
    target.chmod(0o755)
    print(f"installed: {target}")

    path_dirs = [Path(p).expanduser().resolve() for p in os.environ.get("PATH", "").split(os.pathsep) if p]
    if target.parent not in path_dirs:
        print(f"note: add {target.parent} to PATH, e.g.:\n"
              f'  export PATH="{target.parent}:$PATH"')
    return 0
