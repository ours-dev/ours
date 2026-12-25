#!/usr/bin/env python3
# Copyright 2026 The Ours Authors. All rights reserved.
# Use of this source code is governed by a BSD-style license that can be
# found in the LICENSE file.
"""GN trampoline — invokes `obit pack` and records all read inputs in a depfile.

Usage: pack_action.py --obit OBIT_PATH [--depfile DEPFILE] @RESPONSE.rsp \
           --output OUT [--bootable=ARCH] [--compressed=X]

Everything after --obit/--depfile is forwarded unchanged to `obit pack`.
When --depfile is provided and `obit pack` succeeds, every input file read from
@RESPONSE.rsp (the rsp itself, every --files FINI manifest, every `dest=src`
source listed inside those manifests, and every --type=container or
--type=executable payload) is written to DEPFILE so Ninja rebuilds the .obi
whenever any source file changes.
"""

from __future__ import annotations

import argparse
from pathlib import Path
import subprocess
import sys


def _escape_depfile_path(path: str) -> str:
    return path.replace("\\", "\\\\").replace(" ", "\\ ")


def _fini_sources(fini_path: str) -> list[str]:
    sources: list[str] = []
    with open(fini_path, "r", encoding="utf-8") as fini_file:
        for raw in fini_file:
            line = raw.rstrip("\r\n")
            if not line or line.startswith("#"):
                continue
            eq = line.find("=")
            if eq == -1:
                continue
            sources.append(line[eq + 1 :])
    return sources


def collect_pack_inputs(rsp_path: str) -> list[str]:
    """Return all build-dir-relative files read by `obit pack @rsp_path`."""
    deps: set[str] = {rsp_path}
    with open(rsp_path, "r", encoding="utf-8") as rsp_file:
        tokens = [
            line
            for raw in rsp_file
            if (line := raw.rstrip("\r\n")) and not line.startswith("#")
        ]

    index = 0
    while index < len(tokens):
        token = tokens[index]
        if token == "--files" and index + 1 < len(tokens):
            fini_path = tokens[index + 1]
            deps.add(fini_path)
            deps.update(_fini_sources(fini_path))
            index += 2
        elif token.startswith("--files="):
            fini_path = token[len("--files=") :]
            deps.add(fini_path)
            deps.update(_fini_sources(fini_path))
            index += 1
        elif token in ("--type=container", "--type=executable") and index + 1 < len(
            tokens
        ):
            deps.add(tokens[index + 1])
            index += 2
        else:
            index += 1

    return sorted(deps)


def _extract_rsp_and_output(remaining: list[str]) -> tuple[str | None, str | None]:
    rsp_path: str | None = None
    output_path: str | None = None
    index = 0
    while index < len(remaining):
        arg = remaining[index]
        if arg.startswith("@") and rsp_path is None:
            rsp_path = arg[1:]
            index += 1
        elif arg == "--output" and index + 1 < len(remaining):
            output_path = remaining[index + 1]
            index += 2
        elif arg.startswith("--output="):
            output_path = arg[len("--output=") :]
            index += 1
        else:
            index += 1
    return rsp_path, output_path


def write_depfile(depfile_path: str, output_path: str, rsp_path: str) -> None:
    deps = collect_pack_inputs(rsp_path)
    target = _escape_depfile_path(output_path)
    dep_list = " ".join(_escape_depfile_path(p) for p in deps)
    Path(depfile_path).write_text(f"{target}: {dep_list}\n", encoding="utf-8")


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--obit", required=True, help="path to the obit binary")
    parser.add_argument("--depfile", help="path to Ninja depfile to write")
    args, remaining = parser.parse_known_args(argv)

    result = subprocess.run([args.obit, "pack"] + remaining)
    if result.returncode != 0:
        return result.returncode

    if args.depfile:
        rsp_path, output_path = _extract_rsp_and_output(remaining)
        if not rsp_path or not output_path:
            print(
                "pack_action.py: --depfile requires @RESPONSE.rsp and --output",
                file=sys.stderr,
            )
            return 2
        write_depfile(args.depfile, output_path, rsp_path)

    return 0


if __name__ == "__main__":
    raise SystemExit(main())
