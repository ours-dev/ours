#!/usr/bin/env python3
# Copyright 2026 The Ours Authors. All rights reserved.
# Use of this source code is governed by a BSD-style license that can be
# found in the LICENSE file.

"""Pack hermetic code-patching alternative blobs into one BootFS payload.

Reads the JSON metadata collected from `code_patching_hermetic_alternatives`,
assigns numeric case IDs (`entry["case_num"]` when provided, otherwise sorted
`case_id` order starting at 1), and emits 8-byte-aligned records matching
`code_patching::PackedCodePatchHeader`:

    uint64_t case_id   (little-endian)
    uint64_t size      (little-endian, unpadded byte length of blob)
    uint8_t  code[size]
    uint8_t  pad[(8 - (size % 8)) % 8]
"""

from __future__ import annotations

import argparse
import json
import pathlib
import struct


def assign_case_numbers(entries: list[dict]) -> dict[str, int]:
    explicit: dict[str, int] = {}
    all_cases: set[str] = set()
    for entry in entries:
        case_id = entry["case_id"]
        all_cases.add(case_id)
        if "case_num" in entry and entry["case_num"] is not None:
            num = int(entry["case_num"])
            if case_id in explicit and explicit[case_id] != num:
                raise ValueError(f"conflicting case_num for {case_id}: {explicit[case_id]} vs {num}")
            explicit[case_id] = num

    used = set(explicit.values())
    next_id = 1
    for case_id in sorted(all_cases):
        if case_id in explicit:
            continue
        while next_id in used:
            next_id += 1
        explicit[case_id] = next_id
        used.add(next_id)
    return explicit


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    parser.add_argument("--metadata-file", required=True, help="JSON file of alternative entries")
    parser.add_argument("--depfile", required=True, help="Ninja depfile output")
    parser.add_argument("--outfile", required=True, help="Packed binary output")
    args = parser.parse_args()

    meta_path = pathlib.Path(args.metadata_file)
    entries = json.loads(meta_path.read_text(encoding="utf-8"))

    out_path = pathlib.Path(args.outfile)
    out_path.parent.mkdir(parents=True, exist_ok=True)
    dep_path = pathlib.Path(args.depfile)
    dep_path.parent.mkdir(parents=True, exist_ok=True)

    deps = [str(meta_path)]
    if not entries:
        out_path.write_bytes(b"")
        dep_path.write_text(f"{out_path}: {' '.join(deps)}\n", encoding="utf-8")
        return 0

    case_nums = assign_case_numbers(entries)
    ordered = sorted(entries, key=lambda item: (case_nums[item["case_id"]], item["name"]))

    chunks: list[bytes] = []
    for entry in ordered:
        blob_path = pathlib.Path(entry["path"])
        deps.append(str(blob_path))
        payload = blob_path.read_bytes()
        pad_len = (8 - (len(payload) % 8)) % 8
        header = struct.pack("<QQ", case_nums[entry["case_id"]], len(payload))
        chunks.append(header)
        chunks.append(payload)
        if pad_len:
            chunks.append(b"\x90" * pad_len)

    out_path.write_bytes(b"".join(chunks))
    dep_path.write_text(f"{out_path}: {' '.join(deps)}\n", encoding="utf-8")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
