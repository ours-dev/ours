# Copyright 2026 The Ours Authors. All rights reserved.
# Use of this source code is governed by a BSD-style license that can be
# found in the LICENSE file.
"""Reading an item of docs/repairs/, the records from before tickets.

An item is a `## ` section of docs/repairs/<date>/<module>.md, most of them
numbered `## 3. Title`. Numbers are not reliable names: some items have none
and some are used twice, so an item can also be named by the start of its
title. Nothing here writes to those files.
"""
from __future__ import annotations

import re
from dataclasses import dataclass

DIRECTORY = "docs/repairs/"
_HEADING = re.compile(r"(\d+[a-z]?)\. (.*)")
_SEVERITY = re.compile(r"\*\*(?:Severity|严重程度|严重性)\*\*\s*[：:]?\s*(.*)")
_SEVERITIES = {"High": "High", "Medium": "Medium", "Low": "Low",
               "高": "High", "中": "Medium", "低": "Low"}


@dataclass(frozen=True)
class Item:
    heading: str  # the line after `## `
    number: str | None
    title: str
    body: str

    @property
    def severity(self) -> str | None:
        """What the item says, or None when it says nothing that can be read."""
        lines = self.body.split("\n")
        for at, line in enumerate(lines):
            if match := _SEVERITY.match(line):
                value = match.group(1) or next((l for l in lines[at + 1:] if l.strip()), "")
                return next((ours for word, ours in _SEVERITIES.items()
                             if value.lstrip().startswith(word)), None)
        return None


def _item(heading: str, body: list[str]) -> Item:
    numbered = _HEADING.fullmatch(heading)
    number, title = numbered.groups() if numbered else (None, heading)
    # The rule that separates an item from the next is no part of it.
    text = re.sub(r"(\n\s*(---)?)+\Z", "", "\n".join(body)).strip("\n")
    return Item(heading, number, title.strip(), text)


def items(text: str) -> list[Item]:
    found: list[tuple[str, list[str]]] = []
    fenced = False
    for line in text.split("\n"):
        if line.lstrip().startswith("```"):
            fenced = not fenced
        if not fenced and line.startswith("## "):
            found.append((line[3:].strip(), []))
        elif found:
            found[-1][1].append(line)
    return [_item(heading, body) for heading, body in found]


def title_of(heading: str) -> str:
    return _item(heading, []).title


def find(text: str, key: str) -> list[Item]:
    """The items |key| names: those with that number, or else those whose title
    starts with it."""
    all_items = items(text)
    return ([item for item in all_items if item.number == key]
            or [item for item in all_items if key and item.title.startswith(key)])
