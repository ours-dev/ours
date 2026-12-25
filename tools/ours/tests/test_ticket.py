#!/usr/bin/env python3
"""`./ours ticket` (.agents/tasks/ticket-system/DESIGN.md)."""
from __future__ import annotations

import sys
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[2]))
from ours.ticket import model  # noqa: E402

EXAMPLE = """\
id: T-0001
title: nvme driver reads never-written blocks of a fresh disk as BadState
module: driver/nvme
severity: High
state: claimed
opened: 2026-12-25T14:00:00+08:00
due: 2026-12-28
owner: agents/claude/fadcc1d8
worktree: ~/ours/.worktrees/fix-nvme-dealloc
branch: fix/T-0001
claimed: 2026-12-25T14:02:00+08:00
closed: -
commit: -
source: -

## Detail

Symptom, Cause, Change, Reference, Acceptance.

## Log

- 2026-12-25T14:00:00+08:00 agents/claude/fadcc1d8 opened
- 2026-12-25T14:02:00+08:00 agents/claude/fadcc1d8 claimed: fix/T-0001: see the note
"""


class Record(unittest.TestCase):
    def test_a_record_reads_and_writes_back_unchanged(self):
        ticket = model.parse(EXAMPLE, "T/0001.md")
        self.assertEqual((ticket.name, ticket.severity, ticket.closed), ("T-0001", "High", None))
        self.assertEqual(ticket.log[1].note, "fix/T-0001: see the note")
        self.assertEqual(model.render(ticket), EXAMPLE)

    def test_headings_inside_the_detail_stay_in_it(self):
        detail = "## Log\n\nquoted from a report\n\n## Detail"
        text = EXAMPLE.replace("Symptom, Cause, Change, Reference, Acceptance.", detail)
        self.assertEqual(model.parse(text, "T/0001.md").detail, detail)

    def test_a_missing_field_is_refused_by_file_name(self):
        with self.assertRaisesRegex(model.RecordError, "T/0001.md.*severity"):
            model.parse(EXAMPLE.replace("severity: High\n", ""), "T/0001.md")

    def test_an_unknown_severity_or_state_is_refused(self):
        for old, new in (("severity: High", "severity: Urgent"), ("state: claimed", "state: asleep")):
            with self.assertRaisesRegex(model.RecordError, new.split()[1]):
                model.parse(EXAMPLE.replace(old, new), "T/0001.md")

    def test_a_log_line_that_cannot_be_read_is_refused(self):
        with self.assertRaisesRegex(model.RecordError, "log"):
            model.parse(EXAMPLE + "- yesterday somebody did something\n", "T/0001.md")


if __name__ == "__main__":
    unittest.main()
