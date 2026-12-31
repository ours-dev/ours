#!/usr/bin/env python3
"""Tests of `./ours monitor` (ours/monitor): the guest's memory is a table of
bytes, so no QEMU is started."""
from __future__ import annotations

import contextlib
import json
import struct
import sys
import tempfile
import threading
import unittest
import urllib.request
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[2]))
from ours.monitor import catalogue, model, run, serve  # noqa: E402

SUM, MIN, MAX = 0, 1, 2
SLIDE = model.SLIDE
NM = """\
0000000000001000 0000000000000080 r __gktl_counter_desc_placeholder
0000000000001000 r __gktl_counter_desc_start
00000000000010c0 r __gktl_counter_desc_end
0000000000002000 d __gktl_counter_start
0000000000003000 0000000000000020 b ours::mm::CpuLocal::CPU_OFFSETS
0000000000004000 0000000000000018 d ours::task::(anonymous namespace)::HALT_CLOCK
"""


def descriptor(name: str, kind: int = SUM, monotonic: bool = True) -> bytes:
    return struct.pack("<61sBBB", name.encode(), kind, 0, int(monotonic))


DESCRIPTORS = (descriptor("schedule.steals") + descriptor("schedule.steal_max_ns", MAX, False)
               + descriptor("sync.spinlock.num_held", SUM, False))


class Memory:
    """Two CPUs' counters where the kernel would keep them."""

    # CPU 1's unit is below the template, as in the physmap layout.
    OFFSETS = (0x10000, -0x1800)
    broken: str | None = None

    def __init__(self, counts=((5, 70, 1), (8, 90, 0))):
        self.regions = {
            SLIDE + 0x1000: DESCRIPTORS,
            SLIDE + 0x3000: struct.pack("<4q", *self.OFFSETS, 0, 0),
        }
        self.set(counts)
        self.halt(0, 0)

    def halt(self, *since_ns):
        """When each CPU's halt in progress began, 0 for none."""
        for offset, since in zip(self.OFFSETS, since_ns):
            self.regions[SLIDE + 0x4000 + offset] = struct.pack("<I4xqq", 2, 7, since)

    def set(self, counts):
        for offset, row in zip(self.OFFSETS, counts):
            self.regions[SLIDE + 0x2000 + offset] = struct.pack(f"<{len(row)}q", *row)

    def read(self, address: int, size: int) -> bytes:
        if self.broken:
            raise OSError(self.broken)
        return self.regions[address][:size]


class Model(unittest.TestCase):
    def test_the_symbols_are_found_with_and_without_a_size(self):
        self.assertEqual(model.parse_symbols(NM),
                         model.Layout(0x1000, 0x10c0, 0x2000, 0x3000, 0x20, 0x4000))

    def test_a_halt_clock_of_another_size_is_refused(self):
        with self.assertRaisesRegex(model.Mismatch, "HALT_CLOCK"):
            model.parse_symbols(NM.replace("0000000000000018 d", "0000000000000020 d"))

    def test_a_cpu_is_halted_while_its_halt_in_progress_has_a_start(self):
        memory = Memory()
        reader = model.Reader(model.parse_symbols(NM), memory.read, cpus=2)
        memory.halt(0, 123)
        self.assertEqual(reader.halted(memory.read), [False, True])

    def test_an_elf_without_the_counters_is_refused(self):
        with self.assertRaisesRegex(model.Mismatch, "__gktl_counter_start"):
            model.parse_symbols(NM.replace("__gktl_counter_start", "other"))

    def test_descriptors_give_name_type_and_whether_it_only_grows(self):
        self.assertEqual(model.decode_descriptors(DESCRIPTORS), [
            model.Counter("schedule.steals", SUM, True),
            model.Counter("schedule.steal_max_ns", MAX, False),
            model.Counter("sync.spinlock.num_held", SUM, False),
        ])

    def test_bytes_that_are_no_descriptors_are_refused(self):
        for raw in (b"", b"\xff" * 64, bytes(64), descriptor("schedule.steals", kind=7)):
            with self.subTest(raw=raw[:8]), self.assertRaises(model.Mismatch):
                model.decode_descriptors(raw)

    def test_each_cpu_is_read_at_its_own_offset_modulo_the_word(self):
        reader = model.Reader(model.parse_symbols(NM), Memory().read, cpus=2)
        self.assertEqual(reader.sample(Memory().read), [[5, 70, 1], [8, 90, 0]])

    def test_a_cpu_without_a_unit_is_not_ready(self):
        memory = Memory()
        memory.regions[SLIDE + 0x3000] = struct.pack("<4q", 0x10000, 0, 0, 0)
        with self.assertRaisesRegex(model.NotReady, "cpu 1"):
            model.Reader(model.parse_symbols(NM), memory.read, cpus=2)

    def test_a_growing_sum_is_a_rate_and_the_rest_are_their_values(self):
        counters = model.decode_descriptors(DESCRIPTORS)
        points = model.points(counters, [[5, 70, 1], [8, 90, 0]], [[11, 75, 2], [8, 90, 0]], 2.0)
        self.assertEqual(points, [[3.0, 0.0], [75, 90], [2, 0]])

    def test_a_growing_count_that_fell_has_no_rate(self):
        counters = [model.Counter("schedule.steals", SUM, True)]
        self.assertEqual(model.points(counters, [[9]], [[4]], 1.0), [[None]])

    def test_the_elf_is_the_one_the_images_manifest_names(self):
        with tempfile.TemporaryDirectory() as directory:
            out = Path(directory)
            (out / "kernel.dev.dbg_1.debug.json").write_text(json.dumps([
                {"environment": "user", "debug": "user/shell"},
                {"environment": "kernel", "debug": "kernel/vmours"}]))
            self.assertEqual(model.kernel_elf(out / "kernel.dev.dbg_1.obi"), out / "kernel/vmours")
            with self.assertRaisesRegex(model.Mismatch, "kernel.dev.debug.json"):
                model.kernel_elf(out / "kernel.dev.obi")


def counted(*names: str) -> list[model.Counter]:
    return [model.Counter(name, SUM, True) for name in names]


class Catalogue(unittest.TestCase):
    def test_a_counters_module_is_that_of_the_longest_prefix_that_names_it(self):
        for name, module in (("schedule.steals", "调度"), ("mem.page_faults", "内存"),
                             ("irq.interrupts", "定时器与中断"), ("syscall.calls", "系统调用"),
                             ("kernel.pi.adjustment.demotions", "同步"),
                             ("ktest.counter_vmo.probe", "其他")):
            with self.subTest(name=name):
                self.assertEqual(catalogue.module_of(name), module)

    def test_a_metric_is_offered_only_when_the_kernel_counts_what_it_needs(self):
        self.assertEqual(catalogue.offered(counted("schedule.steals")), [])
        titles = [m.title for m in
                  catalogue.offered(counted("schedule.steals", "schedule.steal_looks"))]
        self.assertEqual(titles, ["每次偷任务查找拉到的线程"])

    def test_a_ratio_is_of_the_changes_and_has_no_value_without_a_denominator(self):
        counters = counted("pm.node.local.hit", "pm.node.local.miss")
        metrics = catalogue.offered(counters)
        # CPU 0 made 3 allocations from its node and 1 from another; CPU 1 made none.
        self.assertEqual(catalogue.values(metrics, counters, [[10, 5], [7, 7]], [[13, 6], [7, 7]]),
                         [[75.0, None]])

    def test_a_ratio_over_a_count_that_fell_has_no_value(self):
        counters = counted("schedule.steals", "schedule.steal_looks")
        metrics = catalogue.offered(counters)
        self.assertEqual(catalogue.values(metrics, counters, [[9, 9]], [[1, 1]]), [[None]])

    def test_what_is_alive_is_created_less_destroyed_over_all_cpus(self):
        counters = counted("dispatcher.vmo.create", "dispatcher.vmo.destroy")
        metrics = catalogue.offered(counters)
        self.assertFalse(metrics[0].per_cpu)
        # Made on one CPU and destroyed on another.
        self.assertEqual(catalogue.values(metrics, counters, [[0, 0], [0, 0]], [[9, 1], [2, 6]]),
                         [[4]])


class Clock:
    def __init__(self):
        self.now = 100.0

    def __call__(self) -> float:
        return self.now


class Monitoring(unittest.TestCase):
    def setUp(self):
        self.memory = Memory()
        self.clock = Clock()
        self.sessions = 0

        @contextlib.contextmanager
        def session():
            self.sessions += 1
            yield self.memory.read
            self.sessions -= 1

        self.monitor = serve.Monitor(model.parse_symbols(NM), 2, session, history=3,
                                     clock=self.clock)

    def tick(self, counts, seconds=1.0):
        self.memory.set(counts)
        self.clock.now += seconds
        self.monitor.sample()

    def test_the_first_reading_is_no_point_and_the_second_is(self):
        self.tick(((0, 0, 0), (0, 0, 0)))
        self.assertEqual(self.monitor.snapshot()["times"], [])
        self.tick(((4, 0, 0), (2, 0, 0)), seconds=2.0)
        snapshot = self.monitor.snapshot()
        self.assertEqual(snapshot["cpus"], 2)
        self.assertEqual([c["name"] for c in snapshot["counters"]],
                         ["schedule.steals", "schedule.steal_max_ns", "sync.spinlock.num_held"])
        self.assertEqual([c["rate"] for c in snapshot["counters"]], [True, False, False])
        self.assertEqual(snapshot["points"][0], [[2.0, 1.0], [0, 0], [0, 0]])

    def test_the_way_into_the_guest_is_held_for_one_sample_only(self):
        self.tick(((0, 0, 0), (0, 0, 0)))
        self.assertEqual(self.sessions, 0)

    def test_each_counter_and_metric_says_its_module(self):
        self.memory.regions[SLIDE + 0x1000] = (descriptor("schedule.steals")
                                               + descriptor("schedule.steal_looks")
                                               + descriptor("sync.spinlock.num_held", SUM, False))
        self.tick(((0, 0, 0), (0, 0, 0)))
        self.tick(((2, 4, 0), (0, 0, 0)))
        snapshot = self.monitor.snapshot()
        self.assertEqual([c["module"] for c in snapshot["counters"]], ["调度", "调度", "同步"])
        self.assertEqual(snapshot["derived"], [{"title": "每次偷任务查找拉到的线程", "module": "调度",
                                                "unit": "个", "per_cpu": True}])
        self.assertEqual(snapshot["derived_points"], [[[0.5, None]]])

    def look(self, *since_ns):
        self.memory.halt(*since_ns)
        self.monitor.poll()

    def test_busy_is_the_share_of_looks_since_the_last_sample_that_found_a_cpu_running(self):
        self.tick(((0, 0, 0), (0, 0, 0)))
        for first in (5, 0, 0, 0):
            self.look(first, 9)
        self.assertEqual(self.sessions, 0)
        self.tick(((0, 0, 0), (0, 0, 0)))
        self.tick(((0, 0, 0), (0, 0, 0)))
        # The second interval had no look.
        self.assertEqual(self.monitor.snapshot()["busy"], [[75.0, 0.0], [None, None]])

    def test_a_look_before_the_first_sample_counts_for_nothing(self):
        self.look(9, 9)
        self.tick(((0, 0, 0), (0, 0, 0)))
        self.tick(((0, 0, 0), (0, 0, 0)))
        self.assertEqual(self.monitor.snapshot()["busy"], [[None, None]])

    def test_a_failed_look_is_reported_and_leaves_no_point_across_the_gap(self):
        self.tick(((0, 0, 0), (0, 0, 0)))
        self.memory.broken = "gone"
        self.monitor.poll()
        self.assertIn("gone", self.monitor.snapshot()["error"])
        self.memory.broken = None
        self.tick(((9, 0, 0), (0, 0, 0)))
        self.assertEqual(self.monitor.snapshot()["times"], [])

    def test_a_total_is_a_counts_rate_over_all_cpus(self):
        self.memory.regions[SLIDE + 0x1000] = (descriptor("irq.interrupts")
                                               + descriptor("syscall.calls")
                                               + descriptor("sync.spinlock.num_held", SUM, False))
        self.tick(((0, 0, 0), (0, 5, 0)))
        self.tick(((1, 2, 0), (3, 9, 0)))
        # A count that fell has no rate, so there is no total of it either.
        self.tick(((4, 0, 0), (3, 9, 0)))
        # In the page's order, and only of what this kernel counts.
        self.assertEqual(self.monitor.snapshot()["totals"],
                         [{"title": "系统调用", "values": [6.0, None]},
                          {"title": "中断", "values": [4.0, 3.0]}])

    def test_only_the_last_points_are_kept(self):
        for count in range(6):
            self.tick(((count, 0, 0), (0, 0, 0)))
        snapshot = self.monitor.snapshot()
        self.assertEqual(len(snapshot["times"]), 3)
        self.assertEqual(len(snapshot["points"]), 3)

    def test_a_failed_reading_is_reported_and_leaves_no_point_across_the_gap(self):
        self.tick(((0, 0, 0), (0, 0, 0)))
        self.memory.broken = "gone"
        self.tick(((1, 0, 0), (0, 0, 0)))
        self.assertIn("gone", self.monitor.snapshot()["error"])
        self.memory.broken = None
        self.tick(((9, 0, 0), (0, 0, 0)))
        snapshot = self.monitor.snapshot()
        self.assertIsNone(snapshot["error"])
        self.assertEqual(snapshot["times"], [])

    def test_the_page_and_its_data_are_served(self):
        self.tick(((0, 0, 0), (0, 0, 0)))
        self.tick(((1, 0, 0), (0, 0, 0)))
        server = serve.server(self.monitor, port=0)
        self.addCleanup(server.server_close)
        threading.Thread(target=server.serve_forever, daemon=True).start()
        self.addCleanup(server.shutdown)
        self.assertEqual(server.server_address[0], "127.0.0.1")
        base = f"http://127.0.0.1:{server.server_address[1]}"
        with urllib.request.urlopen(base + "/") as page:
            self.assertIn(b"<title>ours monitor</title>", page.read())
        with urllib.request.urlopen(base + "/data") as data:
            self.assertEqual(json.load(data), self.monitor.snapshot())


class Schedule(unittest.TestCase):
    def test_looks_are_taken_between_the_samples_that_are_an_interval_apart(self):
        clock = Clock()
        taken: list[tuple[str, float]] = []

        class Recorder:
            def sample(self):
                taken.append(("sample", clock.now - 100.0))

            def poll(self):
                taken.append(("poll", clock.now - 100.0))

        def sleep(seconds):
            clock.now += seconds
            if clock.now > 102.005:
                raise StopIteration

        with self.assertRaises(StopIteration):
            run.sample_every(Recorder(), 1.0, clock=clock, sleep=sleep)
        samples = [round(at, 1) for what, at in taken if what == "sample"]
        self.assertEqual(samples, [0.0, 1.0, 2.0])
        self.assertGreaterEqual(sum(what == "poll" for what, _ in taken), 90)


if __name__ == "__main__":
    unittest.main()
