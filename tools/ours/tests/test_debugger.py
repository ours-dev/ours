#!/usr/bin/env python3
"""Tests of the judgement test/debugger.py passes on what the debugger commands
printed; the commands themselves run against a kernel in `./ours test`."""
from __future__ import annotations

import sys
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[2]))
from ours.test.debugger import judge  # noqa: E402

CPUS = ("cpu  running                      queued  rqweight  note\n"
        "  0  'Idle/0' tid=3 Running [Idle]       0    0.0000  \n"
        "     (15 more with a unit but no scheduler -- never onlined: 1)")
NODES = "node 0 @ 0xffff\n    zone Dma32    @ 0xffff  present=125699 (491 MiB)  free=1 (0 MiB)"
KTHREAD = "'Idle/0' tid=3\n  cpu      on=0 (Running) last=0 wake=0\n  locks    resource=free"
CPUNUM = "cpu0  (ours::CpuNum) ours::mm::CpuLocal::CURRENT_CPUNUM = 0\n  template 0x1"


def report(**changed) -> dict:
    texts = dict(cpus=CPUS, nodes=NODES, kthread=KTHREAD, cl=CPUNUM)
    texts.update(changed)
    return {"vcpus": 1, "runs": [
        ["cpus", True, texts["cpus"]], ["nodes", True, texts["nodes"]],
        ["kthread 0", True, texts["kthread"]], ["cl CpuLocal::CURRENT_CPUNUM 0", True, texts["cl"]]]}


class Judgement(unittest.TestCase):
    def assert_wrong(self, needle: str, judged: dict) -> None:
        self.assertIn(needle, "\n".join(judge(judged)))

    def test_whole_output_passes(self):
        self.assertEqual(judge(report()), [])

    def test_a_field_that_could_not_be_read(self):
        self.assert_wrong("cpus:", report(cpus=CPUS.replace("     0    0.0000", "     ?         ?")))
        self.assert_wrong("resource=?", report(kthread=KTHREAD.replace("free", "?")))

    def test_an_alarm(self):
        self.assert_wrong("!!", report(kthread=KTHREAD + "\n  !!       effective weight is 0"))

    def test_a_command_that_failed(self):
        judged = report()
        judged["runs"][1] = ["nodes", False, "error: nodes: cannot find the table\n"]
        self.assertEqual(judge(judged), ["nodes: error: nodes: cannot find the table"])

    def test_what_each_command_has_to_show(self):
        self.assert_wrong("0 CPUs running", report(cpus=CPUS.splitlines()[0]))
        self.assert_wrong("a note", report(cpus=CPUS.replace("0.0000  ", "0.0000  a note")))
        self.assert_wrong("no zone", report(nodes="node 0 @ 0xffff"))
        self.assert_wrong("CPU 0", report(kthread=KTHREAD.replace("on=0", "on=1")))
        self.assert_wrong("own number", report(cl=CPUNUM.replace("= 0", "= 7")))


if __name__ == "__main__":
    unittest.main()
