#!/usr/bin/env python3
# Copyright 2026 The Ours Authors. All rights reserved.
# Use of this source code is governed by a BSD-style license that can be
# found in the LICENSE file.

"""Write the enum of the kernel's counters from the places that define them.

The kernel defines a counter where it counts, with one line:

  GKTL_COUNTER(SCHEDULE_STEALS, "schedule.steals");
  GKTL_COUNTER_DEFINE(SCHEDULE_STEAL_MAX_NS, "schedule.steal_max_ns", Max);
  GKTL_COUNTER_DEFINE_EX(MUTEX_WAIT_NS, "sync.mutex.wait_ns", Sum, Nanoseconds, Monotonic);

so the sources are the one list of counters, and this script reads them
rather than a second list that could fall behind. Each counter becomes an
enumerator named from the segments of its name ("schedule.steals" is
ScheduleSteals), so that a program asks for a counter by a name the compiler
checks. The enumerator is not the counter's place in the kernel's table, which
the linker decides and any build may change; a program finds that place by
the counter's name, in the descriptor VMO the kernel hands over.

  gen_ids.py --root kernel --exclude kernel/tests --output ids.hpp [--depfile ids.d]

What it refuses, each naming the offending names: a name that is not
lower-case dotted segments, one given twice, one that is a counter and the
front of another (the tree of names cannot hold a node that is both), two
names with one enumerator, and a tree with no counter in it, which is a wrong
root rather than a kernel with none.

The depfile lists every file and directory it looked at, so ninja runs it
again when a source changes and when one is added or removed.

Standard library only: the host's python3 is 3.9, with nothing installed
beside it.
"""

from __future__ import annotations

import argparse
import os
import re
import sys
from dataclasses import dataclass, field
from typing import Dict, List, Optional, Sequence, Tuple

SOURCE_SUFFIXES = (".cpp", ".cc", ".cxx", ".hpp", ".h")

# The bytes a descriptor holds for a name, one of them its terminating NUL
# (ours::CounterDescriptor::name).
MAX_NAME_LENGTH = 62

SEGMENT = re.compile(r"[a-z][a-z0-9_]*\Z")

# GKTL_COUNTER_DEFINE_EX takes a unit and flags after the type.
_DEFINE = re.compile(
    r'\bGKTL_COUNTER_DEFINE(?:_EX)?\s*\(\s*[A-Za-z_]\w*\s*,\s*"([^"\\]*)"\s*,\s*(Sum|Min|Max)\s*[,)]'
)
_PLAIN = re.compile(r'\bGKTL_COUNTER\s*\(\s*[A-Za-z_]\w*\s*,\s*"([^"\\]*)"\s*\)')


class GenError(Exception):
    """A tree the generator refuses: what is wrong, and with which names."""


@dataclass
class Counter:
    name: str
    type: str
    file: str
    variant: str = ""


@dataclass
class Scan:
    counters: List[Counter] = field(default_factory=list)
    looked_at: List[str] = field(default_factory=list)


def strip_comments(text: str) -> str:
    """|text| with its comments blanked and its string and character literals kept,
    so that a macro named in a comment defines nothing and a "//" in a string
    starts no comment. Newlines stay, so a position keeps its line."""
    out: List[str] = []
    i = 0
    state = "code"
    while i < len(text):
        c = text[i]
        two = text[i : i + 2]
        if state == "code":
            if two == "//":
                state = "line"
                i += 2
            elif two == "/*":
                state = "block"
                i += 2
            else:
                if c == '"':
                    state = "string"
                elif c == "'":
                    state = "char"
                out.append(c)
                i += 1
        elif state == "line":
            if c == "\n":
                out.append(c)
                state = "code"
            i += 1
        elif state == "block":
            if two == "*/":
                state = "code"
                i += 2
            else:
                if c == "\n":
                    out.append(c)
                i += 1
        else:
            quote = '"' if state == "string" else "'"
            out.append(c)
            if c == "\\" and i + 1 < len(text):
                out.append(text[i + 1])
                i += 2
                continue
            if c == quote:
                state = "code"
            i += 1
    return "".join(out)


def counters_in(path: str) -> List[Tuple[str, str]]:
    """The (name, type) of every counter |path| defines, in the order it does."""
    with open(path, encoding="utf-8", errors="replace") as file:
        text = strip_comments(file.read())
    found: List[Tuple[int, str, str]] = []
    for match in _DEFINE.finditer(text):
        found.append((match.start(), match.group(1), match.group(2)))
    for match in _PLAIN.finditer(text):
        found.append((match.start(), match.group(1), "Sum"))
    return [(name, type_) for _, name, type_ in sorted(found)]


def _excluded(path: str, excluded: Sequence[str]) -> bool:
    absolute = os.path.abspath(path)
    return any(absolute == skip or absolute.startswith(skip + os.sep) for skip in excluded)


def variant_of(name: str) -> str:
    """The enumerator for |name|: each segment's words, capitalised, joined."""
    parts: List[str] = []
    for segment in name.split("."):
        parts.extend(word[:1].upper() + word[1:] for word in segment.split("_") if word)
    return "".join(parts)


def check_name(name: str) -> None:
    if len(name) > MAX_NAME_LENGTH:
        raise GenError(
            f"'{name}': {len(name)} bytes, and a descriptor holds {MAX_NAME_LENGTH}"
        )
    for segment in name.split("."):
        if not SEGMENT.match(segment):
            raise GenError(
                f"'{name}': segment '{segment}' is not a lower-case letter followed by "
                "lower-case letters, digits and underscores"
            )


def scan(roots: Sequence[str], exclude: Sequence[str]) -> Scan:
    """The counters defined under |roots|, leaving out the trees in |exclude|, ordered as the
    tree of names lists them: by segment, so a group's counters are together."""
    skipped = [os.path.abspath(path) for path in exclude]
    result = Scan()
    for root in roots:
        for directory, subdirectories, files in os.walk(root):
            if _excluded(directory, skipped):
                subdirectories[:] = []
                continue
            subdirectories.sort()
            result.looked_at.append(directory)
            for file in sorted(files):
                if not file.endswith(SOURCE_SUFFIXES):
                    continue
                path = os.path.join(directory, file)
                result.looked_at.append(path)
                for name, type_ in counters_in(path):
                    result.counters.append(Counter(name, type_, path))

    if not result.counters:
        raise GenError(f"no counter is defined under {', '.join(roots)}")

    first: Dict[str, Counter] = {}
    for counter in result.counters:
        check_name(counter.name)
        if counter.name in first:
            raise GenError(
                f"'{counter.name}' is defined twice, in {first[counter.name].file} "
                f"and {counter.file}"
            )
        first[counter.name] = counter

    names = set(first)
    for name in sorted(names):
        parts = name.split(".")
        for length in range(1, len(parts)):
            front = ".".join(parts[:length])
            if front in names:
                raise GenError(
                    f"'{front}' is a counter and the front of '{name}'; a node of the tree of "
                    "names cannot be both"
                )

    by_variant: Dict[str, Counter] = {}
    for counter in result.counters:
        counter.variant = variant_of(counter.name)
        if counter.variant in by_variant:
            raise GenError(
                f"'{by_variant[counter.variant].name}' and '{counter.name}' both give the "
                f"enumerator {counter.variant}"
            )
        by_variant[counter.variant] = counter

    result.counters.sort(key=lambda counter: counter.name.split("."))
    return result


def render(found: Scan) -> str:
    """The header: the enumerators, and the name and type of each, in one order."""
    lines = [
        "/// Generated by gen_ids.py from the GKTL_COUNTER definitions in the kernel; do not edit.",
        "#ifndef COUNTERS_IDS_HPP",
        "#define COUNTERS_IDS_HPP 1",
        "",
        "#include <ours/counters.hpp>",
        "#include <ours/types.hpp>",
        "",
        "#include <array>",
        "#include <string_view>",
        "#include <utility>",
        "",
        "namespace counters {",
        "/// The counters the kernel defines, in the order of their names by segment. The value of an",
        "/// enumerator is its place in COUNTER_INFOS and is not the place of the counter in the",
        "/// descriptors the kernel hands over, which the linker chooses: that place is found by the name.",
        "enum class Counter : u32 {",
    ]
    for counter in found.counters:
        lines.append(f'    /// "{counter.name}"')
        lines.append(f"    {counter.variant},")
        lines.append("")
    lines.pop()
    lines += [
        "};",
        "",
        f"inline constexpr auto COUNTER_COUNT = usize{{{len(found.counters)}}};",
        "",
        "struct CounterInfo {",
        "    std::string_view name;",
        "    ours::CounterType type;",
        "};",
        "",
        "inline constexpr std::array<CounterInfo, COUNTER_COUNT> COUNTER_INFOS = {{",
    ]
    for counter in found.counters:
        lines.append(f'    {{"{counter.name}", ours::CounterType::{counter.type}}},')
    lines += [
        "}};",
        "",
        "[[nodiscard]]",
        "constexpr auto info(Counter const counter) -> CounterInfo const & {",
        "    return COUNTER_INFOS[std::to_underlying(counter)];",
        "}",
        "} // namespace counters",
        "",
        "#endif // #ifndef COUNTERS_IDS_HPP",
        "",
    ]
    return "\n".join(lines)


def _escape(path: str) -> str:
    return path.replace("\\", "\\\\").replace(" ", "\\ ")


def main(argv: Optional[Sequence[str]] = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__.split("\n", 1)[0])
    parser.add_argument("--root", action="append", required=True, help="a tree to read")
    parser.add_argument("--exclude", action="append", default=[], help="a tree to leave out")
    parser.add_argument("--output", required=True)
    parser.add_argument("--depfile")
    args = parser.parse_args(argv)

    try:
        found = scan(args.root, args.exclude)
    except GenError as error:
        print(f"gen_ids: {error}", file=sys.stderr)
        return 1

    os.makedirs(os.path.dirname(os.path.abspath(args.output)), exist_ok=True)
    with open(args.output, "w", encoding="utf-8") as file:
        file.write(render(found))
    if args.depfile:
        with open(args.depfile, "w", encoding="utf-8") as file:
            file.write(f"{_escape(args.output)}: {' '.join(_escape(p) for p in found.looked_at)}\n")
    return 0


if __name__ == "__main__":
    sys.exit(main())
