#!/usr/bin/env python3
# Copyright 2026 The Ours Authors. All rights reserved.
# Use of this source code is governed by a BSD-style license that can be
# found in the LICENSE file.

"""Expand a GN-generated partial distribution manifest into a collision-checked FINI file."""

from __future__ import annotations

import argparse
import json
import sys

# Import from the current directory.
import distribution_manifest


def escape_depfile_path(path: str) -> str:
    """Escape a path for Makefile/Ninja depfile syntax."""
    return path.replace("\\", "\\\\").replace(" ", "\\ ")


def format_fini_lines(entries: list[distribution_manifest.Entry]) -> list[str]:
    """Render expanded entries as sorted `destination=source` FINI lines."""
    return sorted(f"{e.destination}={e.source}\n" for e in entries)


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument(
        "--input", help="Path to GN-generated partial manifest (JSON)", required=True
    )
    parser.add_argument(
        "--output", help="Path to the output FINI manifest", required=True
    )
    parser.add_argument("--depfile", help="Path to GN/Ninja style depfile")
    parser.add_argument(
        "--prefix",
        metavar="PREFIX",
        help="Prepend PREFIX verbatim to each destination path",
    )
    args = parser.parse_args(argv)

    with open(args.input, "r", encoding="utf-8") as input_file:
        try:
            contents = json.load(input_file)
        except Exception as exc:
            print(f"while reading:\n\t{args.input}:\n\t{exc}", file=sys.stderr)
            return 1

    opened_files: set[str] = set()
    entries, error = distribution_manifest.expand_manifest(
        contents, opened_files
    )
    if error:
        print(error, file=sys.stderr)
        return 1

    if args.prefix:
        entries = [
            distribution_manifest.Entry(
                destination=args.prefix + entry.destination,
                source=entry.source,
                label=entry.label,
            )
            for entry in entries
        ]

    with open(args.output, "w", encoding="utf-8") as output_file:
        output_file.writelines(format_fini_lines(entries))

    if args.depfile:
        deps = sorted(opened_files | {args.input})
        with open(args.depfile, "w", encoding="utf-8") as depfile:
            depfile.write(
                f"{escape_depfile_path(args.output)}: "
                f"{' '.join(escape_depfile_path(d) for d in deps)}\n"
            )

    return 0


if __name__ == "__main__":
    sys.exit(main())
