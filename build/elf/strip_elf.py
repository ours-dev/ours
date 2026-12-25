#!/usr/bin/env python3
# Copyright 2026 The Ours Authors. All rights reserved.
# Use of this source code is governed by a BSD-style license that can be
# found in the LICENSE file.

"""Strip an ELF image with llvm-objcopy and emit a Ninja depfile."""

import argparse
import pathlib
import subprocess


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--objcopy", required=True)
    parser.add_argument("--mode", choices=("sections", "debug"), default="sections")
    parser.add_argument("--input", required=True)
    parser.add_argument("--output", required=True)
    parser.add_argument("--depfile", required=True)
    args = parser.parse_args()

    flag = "--strip-sections" if args.mode == "sections" else "--strip-debug"
    output = pathlib.Path(args.output)
    output.parent.mkdir(parents=True, exist_ok=True)
    subprocess.run([args.objcopy, flag, args.input, args.output], check=True)

    depfile = pathlib.Path(args.depfile)
    depfile.parent.mkdir(parents=True, exist_ok=True)
    depfile.write_text(f"{output}: {args.input}\n", encoding="utf-8")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
