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
import urllib.error
import urllib.request
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[2]))
from ours.monitor import analysis, catalogue, console, explain, model, profiler, run, runtime, serve  # noqa: E402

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
                             ("channel.messages", "对象与端口"), ("sync.mutex.wait_ns", "同步"),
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

    def test_waiting_is_worked_out_per_event_and_over_the_machine(self):
        counters = counted("sync.mutex.contended", "sync.mutex.wait_ns",
                           "sync.rwlock.contended", "sync.rwlock.wait_ns",
                           "mem.tlb.shootdowns", "mem.tlb.shootdown_ns",
                           "channel.messages", "channel.bytes")
        metrics = catalogue.offered(counters)
        at = {metric.title: index for index, metric in enumerate(metrics)}
        # Over 2 s, CPU 0: 4 mutex waits of 6 ms in all, 2 rwlock waits of 1 ms, 10 shootdowns
        # of 20 ms, 8 messages of 512 bytes. CPU 1: one mutex wait of 3 ms and nothing else.
        after = [[4, 6_000_000, 2, 1_000_000, 10, 20_000_000, 8, 512],
                 [1, 3_000_000, 0, 0, 0, 0, 0, 0]]
        values = catalogue.values(metrics, counters, [[0] * 8, [0] * 8], after, seconds=2.0)
        self.assertEqual(values[at["每次等互斥锁多久"]], [1500.0, 3000.0])
        self.assertEqual(values[at["每次等读写锁多久"]], [500.0, None])
        # (6 + 1 + 3) ms in 2 s.
        self.assertEqual(values[at["线程等锁的总时间"]], [5.0])
        self.assertEqual(values[at["每次 TLB 失效多久"]], [2000.0, None])
        self.assertEqual(values[at["TLB 失效耗时占比"]], [1.0, 0.0])
        self.assertEqual(values[at["平均消息大小"]], [64.0, None])

    def test_no_metric_is_worked_out_from_a_counter_the_kernel_never_moves(self):
        # T-0011: declared, with nothing that adds to them.
        never = {"schedule.idle_past", "schedule.preempt_past", "thread.suspend"}
        for metric in catalogue.METRICS:
            with self.subTest(metric=metric.title):
                self.assertFalse(never.intersection(metric.needs))
        self.assertFalse(never.intersection(catalogue.RESCHED_COUNTERS))

    def test_derived_rate_metrics_for_bandwidth_steal_overhead_and_resched_rate(self):
        counters = counted(
            "pm.node.local.hit", "pm.node.local.miss", "pm.zone.relief",
            "schedule.steal_ns",
            "schedule.context_switches", "schedule.kept",
            "ipi.resched_sends", "tick.broadcast.ipi_sent",
            "timer.queue.programs", "timer.queue.runs", "timer.queue.held_off_ns",
            "mem.object_cache.allocate.fast_path", "mem.object_cache.allocate.slow_path",
        )
        metrics = catalogue.offered(counters)
        by_title = {m.title: i for i, m in enumerate(metrics)}
        for title in (
            "页分配带宽", "偷任务耗时占比", "总调度速率", "IPI 发送速率",
            "定时器重编程比", "定时器推迟耗时占比", "对象缓存分配快路径命中率",
        ):
            self.assertIn(title, by_title)

        before = [[0] * len(counters), [0] * len(counters)]
        after = [
            # CPU 0: 6 hit + 2 miss = 8 pages over 2s -> 4 pages/s; CPU 1: 2 hit + 0 miss -> 1 page/s => 20 KiB/s
            [6, 2, 0,
             200_000_000,   # steal_ns: 0.2s over 2s => 10% on CPU 0
             20, 20,        # resched CPU 0: 40 over 2s => 20/s
             8, 2,          # ipi CPU 0: 10 over 2s => 5/s
             30, 10, 40_000_000,  # timer CPU 0: ratio 3.0, held 2%
             90, 10],       # cache fast hit 90%
            [2, 0, 0,
             100_000_000,   # steal_ns: 0.1s over 2s => 5% on CPU 1
             2, 8,          # resched CPU 1: 10 over 2s => 5/s (total 25/s)
             4, 6,          # ipi CPU 1: 10 over 2s => 5/s (total 10/s)
             10, 20, 0,     # timer CPU 1: ratio 0.5, held 0%
             50, 50],       # cache fast hit 50%
        ]
        vals = catalogue.values(metrics, counters, before, after, seconds=2.0)
        self.assertEqual(vals[by_title["页分配带宽"]], [20.0])
        self.assertFalse(metrics[by_title["页分配带宽"]].per_cpu)
        self.assertEqual(vals[by_title["偷任务耗时占比"]], [10.0, 5.0])
        self.assertTrue(metrics[by_title["偷任务耗时占比"]].per_cpu)
        self.assertEqual(vals[by_title["总调度速率"]], [25.0])
        self.assertEqual(vals[by_title["IPI 发送速率"]], [10.0])
        self.assertEqual(vals[by_title["定时器重编程比"]], [3.0, 0.5])
        self.assertEqual(vals[by_title["定时器推迟耗时占比"]], [2.0, 0.0])
        self.assertEqual(vals[by_title["对象缓存分配快路径命中率"]], [90.0, 50.0])

        # Falling counter produces None rather than a negative bandwidth or percentage.
        regressed = catalogue.values(metrics, counters, after, before, seconds=2.0)
        self.assertEqual(regressed[by_title["页分配带宽"]], [None])
        self.assertEqual(regressed[by_title["偷任务耗时占比"]], [None, None])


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
        self.assertEqual(snapshot["schema"], 1)
        self.assertEqual(snapshot["cpus"], 2)
        self.assertEqual(snapshot["findings"], analysis.findings(snapshot))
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
        self.assertEqual(snapshot["derived"], [{
            "title": "每次偷任务查找拉到的线程", "module": "调度", "unit": "个", "per_cpu": True,
            **explain.metric("每次偷任务查找拉到的线程")}])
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
                         [{"title": "系统调用", "values": [6.0, None],
                           "meaning": explain.TOTALS["系统调用"]},
                          {"title": "中断", "values": [4.0, 3.0],
                           "meaning": explain.TOTALS["中断"]}])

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
            body = page.read()
            self.assertIn(b'<div id="root">', body)
        with urllib.request.urlopen(base + "/data") as data:
            self.assertEqual(json.load(data), self.monitor.snapshot())

    def test_the_snapshot_and_data_carry_schema_and_findings(self):
        self.tick(((0, 0, 0), (0, 0, 0)))
        self.tick(((1, 0, 0), (0, 0, 0)))
        snapshot = self.monitor.snapshot()
        self.assertEqual(snapshot["schema"], 1)
        self.assertEqual(snapshot["findings"], analysis.findings(snapshot))
        server = serve.server(self.monitor, port=0)
        self.addCleanup(server.server_close)
        threading.Thread(target=server.serve_forever, daemon=True).start()
        self.addCleanup(server.shutdown)
        base = f"http://127.0.0.1:{server.server_address[1]}"
        with urllib.request.urlopen(base + "/data") as data:
            self.assertEqual(data.headers["Content-Type"], "application/json")
            self.assertEqual(data.headers["Cache-Control"], "no-store")
            body = json.load(data)
        self.assertEqual(body["schema"], 1)
        self.assertEqual(body["findings"], snapshot["findings"])
        self.assertEqual(body, snapshot)


def snapshot(*, cpus=2, names=(), points=None, busy=None, times=None):
    """A monitor snapshot with one rate a counter, for analysis.findings."""
    points = points if points is not None else []
    busy = busy if busy is not None else [[0.0] * cpus for _ in points]
    times = times if times is not None else [float(i) for i in range(len(points))]
    return {
        "cpus": cpus,
        "interval": 1.0,
        "history": 120,
        "error": None,
        "counters": [{"name": name, "module": "其他", "rate": True, "fold": "sum"}
                     for name in names],
        "derived": [],
        "times": times,
        "points": points,
        "derived_points": [],
        "busy": busy,
        "totals": [],
    }


def ids(found):
    return [item["id"] for item in found]


class Analysis(unittest.TestCase):
    def test_an_empty_history_has_no_finding(self):
        self.assertEqual(analysis.findings(snapshot()), [])

    def test_schema_and_other_extra_fields_are_ignored(self):
        body = snapshot(
            names=("object.handle.arena_exhausted",),
            points=[[[1.0, 0.0]]])
        body["schema"] = 1
        body["unknown"] = "ignored"
        self.assertEqual(ids(analysis.findings(body)), ["error.arena_exhausted"])

    def test_an_error_counter_that_grew_is_a_finding(self):
        found = analysis.findings(snapshot(
            names=("object.handle.arena_exhausted",),
            points=[[[1.0, 0.0]]]))
        self.assertEqual(ids(found), ["error.arena_exhausted"])
        self.assertEqual(found[0]["kind"], "error")
        self.assertTrue(found[0]["title"])
        self.assertTrue(found[0]["detail"])

    def test_timer_and_tick_refusals_are_findings(self):
        found = analysis.findings(snapshot(
            names=("timer.queue.program_refused", "tick.broadcast.program_refused"),
            points=[[[0.0, 1.0], [2.0, 0.0]]]))
        self.assertEqual(ids(found),
                         ["error.timer_program_refused", "error.tick_program_refused"])

    def test_a_missing_error_counter_is_not_a_finding(self):
        found = analysis.findings(snapshot(
            names=("schedule.steal_looks",),
            points=[[[0.0, 0.0]]],
            busy=[[50.0, 50.0]]))
        self.assertEqual(ids(found), [])

    def test_an_error_older_than_the_window_is_not_a_finding(self):
        quiet = [[[0.0, 0.0]]]
        found = analysis.findings(snapshot(
            names=("object.handle.arena_exhausted",),
            points=[[[4.0, 0.0]]] + quiet * 5,
            busy=[[10.0, 10.0]] * 6))
        self.assertEqual(ids(found), [])

    def test_busy_shares_thirty_points_apart_are_an_imbalance(self):
        found = analysis.findings(snapshot(
            names=(),
            points=[[]],
            busy=[[10.0, 40.0]]))
        self.assertEqual(ids(found), ["utilization.busy_imbalance"])
        self.assertEqual(found[0]["kind"], "utilization")

    def test_busy_shares_closer_than_thirty_points_are_not_an_imbalance(self):
        found = analysis.findings(snapshot(points=[[]], busy=[[10.0, 39.0]]))
        self.assertEqual(ids(found), [])

    def test_an_idle_cpu_that_does_not_look_for_work_is_not_that_finding(self):
        found = analysis.findings(snapshot(
            names=("schedule.steal_looks",),
            points=[[[0.0, 0.0]]],
            busy=[[0.0, 0.0]]))
        self.assertNotIn("saturation.idle_steal", ids(found))

    def test_steal_cost_twice_as_high_on_one_cpu_is_a_skew(self):
        found = analysis.findings(snapshot(
            names=("schedule.steal_ns", "schedule.steal_looks"),
            points=[[[10e6, 40e6], [1.0, 1.0]]],
            busy=[[50.0, 50.0]]))
        self.assertEqual(ids(found), ["saturation.steal_cost_skew"])

    def test_timer_hold_off_twice_as_high_on_one_cpu_is_a_skew(self):
        found = analysis.findings(snapshot(
            names=("timer.queue.held_off_ns", "timer.queue.held_passes"),
            points=[[[10e6, 30e6], [1.0, 1.0]]],
            busy=[[50.0, 50.0]]))
        self.assertEqual(ids(found), ["saturation.timer_hold_skew"])

    def test_errors_come_before_utilization_and_saturation(self):
        found = analysis.findings(snapshot(
            names=("object.handle.arena_exhausted", "schedule.steal_looks"),
            points=[[[1.0, 0.0], [1.0, 0.0]]],
            busy=[[0.0, 40.0]]))
        self.assertEqual(ids(found)[0], "error.arena_exhausted")
        kinds = [item["kind"] for item in found]
        self.assertEqual(kinds, sorted(kinds, key=("error", "utilization", "saturation").index))

    def test_runtime_thread_alarm_is_an_error_finding(self):
        body = snapshot(points=[[]], busy=[[20.0, 20.0]])
        body["runtime"] = {
            "available": True,
            "reason": None,
            "cpus": [
                {"cpu": 0, "online": True, "sched_ok": True, "which_cpu": 0,
                 "queued": 0, "runnable": 1, "curr_mismatch": False, "notes": [],
                 "thread": {"name": "worker", "tid": 7, "idle": False,
                            "alarms": ["Parked 状态但没有等待队列"]}},
                {"cpu": 1, "online": True, "sched_ok": True, "which_cpu": 1,
                 "queued": 0, "runnable": 0, "curr_mismatch": False, "notes": [],
                 "thread": {"name": "idle 1", "tid": 2, "idle": True, "alarms": []}},
            ],
            "nodes": [],
        }
        found = analysis.findings(body)
        self.assertIn("error.thread_alarm", ids(found))
        alarm = next(item for item in found if item["id"] == "error.thread_alarm")
        self.assertEqual(alarm["kind"], "error")
        self.assertIn("CPU 0", alarm["detail"])

    def test_runtime_zone_below_min_and_low_are_error_and_saturation(self):
        body = snapshot(points=[[]], busy=[[20.0, 20.0]])
        body["runtime"] = {
            "available": True,
            "reason": None,
            "cpus": [],
            "nodes": [{
                "nid": 0,
                "zones": [
                    {"type": "Dma32", "present_frames": 4096, "free_frames": 10,
                     "watermark_min": 64, "watermark_low": 128, "watermark_high": 256,
                     "status": "min"},
                    {"type": "Normal", "present_frames": 32768, "free_frames": 200,
                     "watermark_min": 128, "watermark_low": 256, "watermark_high": 512,
                     "status": "low"},
                ],
            }],
        }
        found = analysis.findings(body)
        self.assertEqual(ids(found), ["error.zone_below_min", "saturation.zone_below_low"])
        self.assertEqual([item["kind"] for item in found], ["error", "saturation"])

    def test_runtime_runqueue_backlog_needs_an_idle_sibling_cpu(self):
        body = snapshot(points=[[]], busy=[[50.0, 50.0]])
        body["runtime"] = {
            "available": True,
            "reason": None,
            "cpus": [
                {"cpu": 0, "online": True, "sched_ok": True, "which_cpu": 0,
                 "queued": 3, "runnable": 4, "curr_mismatch": False, "notes": [],
                 "thread": {"name": "busy", "tid": 9, "idle": False, "alarms": []}},
                {"cpu": 1, "online": True, "sched_ok": True, "which_cpu": 1,
                 "queued": 0, "runnable": 0, "curr_mismatch": False, "notes": [],
                 "thread": {"name": "idle 1", "tid": 2, "idle": True, "alarms": []}},
            ],
            "nodes": [],
        }
        self.assertEqual(ids(analysis.findings(body)), ["saturation.runqueue_backlog"])
        # No idle sibling -> no work-conservation backlog finding.
        body["runtime"]["cpus"][1]["thread"]["idle"] = False
        self.assertEqual(ids(analysis.findings(body)), [])
        # Leaked m_num_queued (T-0005) with runnable=0 must not trigger backlog.
        body["runtime"]["cpus"][0]["runnable"] = 0
        body["runtime"]["cpus"][0]["queued"] = 500
        body["runtime"]["cpus"][1]["thread"]["idle"] = True
        self.assertEqual(ids(analysis.findings(body)), [])

    def test_unavailable_runtime_and_transient_curr_mismatch_raise_no_error(self):
        body = snapshot(points=[[]], busy=[[20.0, 20.0]])
        body["runtime"] = {"available": False, "reason": "no dwarfdump"}
        self.assertEqual(analysis.findings(body), [])
        body["runtime"] = {
            "available": True,
            "reason": None,
            "cpus": [
                {"cpu": 0, "online": True, "sched_ok": True, "which_cpu": 0,
                 "queued": 0, "runnable": 1, "curr_mismatch": True,
                 "notes": ["sched says 0x1000"],
                 "thread": {"name": "shell", "tid": 5, "idle": False, "alarms": []}},
            ],
            "nodes": [],
        }
        self.assertEqual(analysis.findings(body), [])

    def test_runtime_findings_sort_errors_before_utilization_and_saturation(self):
        body = snapshot(points=[[]], busy=[[5.0, 85.0]])
        body["runtime"] = {
            "available": True,
            "reason": None,
            "cpus": [
                {"cpu": 0, "online": True, "sched_ok": True, "which_cpu": 0,
                 "queued": 0, "runnable": 0, "curr_mismatch": False, "notes": [],
                 "thread": {"name": "idle 0", "tid": 1, "idle": True, "alarms": []}},
                {"cpu": 1, "online": True, "sched_ok": True, "which_cpu": 1,
                 "queued": 2, "runnable": 3, "curr_mismatch": False, "notes": [],
                 "thread": {"name": "work", "tid": 8, "idle": False,
                            "alarms": ["Fair 有效权重为 0"]}},
            ],
            "nodes": [],
        }
        found = analysis.findings(body)
        self.assertEqual(ids(found), [
            "error.thread_alarm", "utilization.busy_imbalance", "saturation.runqueue_backlog",
        ])

    def test_high_steal_overhead_is_a_saturation_finding(self):
        # 2 CPUs, each spending 60ms/s (60_000_000 ns/s) stealing -> 6.0% >= 5.0%.
        found = analysis.findings(snapshot(
            cpus=2,
            names=("schedule.steal_ns",),
            points=[[[60_000_000.0, 60_000_000.0]]],
            busy=[[50.0, 50.0]]))
        self.assertEqual(ids(found), ["saturation.steal_overhead_high"])
        self.assertEqual(found[0]["kind"], "saturation")

        # Below 5.0% threshold -> no finding.
        quiet = analysis.findings(snapshot(
            cpus=2,
            names=("schedule.steal_ns",),
            points=[[[40_000_000.0, 40_000_000.0]]],
            busy=[[50.0, 50.0]]))
        self.assertEqual(ids(quiet), [])

    def test_heavy_remote_numa_allocations_is_a_saturation_finding(self):
        # 14 hits + 6 misses = 20 allocs (>= 10) over 2 samples -> 70% < 80%.
        found = analysis.findings(snapshot(
            cpus=2,
            names=("pm.node.local.hit", "pm.node.local.miss"),
            points=[
                [[4.0, 3.0], [2.0, 1.0]],
                [[4.0, 3.0], [2.0, 1.0]],
            ],
            busy=[[30.0, 30.0], [30.0, 30.0]]))
        self.assertEqual(ids(found), ["saturation.numa_remote_heavy"])
        self.assertEqual(found[0]["kind"], "saturation")

        # Fewer than 10 allocations in window -> ignored even if ratio < 80%.
        tiny = analysis.findings(snapshot(
            cpus=2,
            names=("pm.node.local.hit", "pm.node.local.miss"),
            points=[[[1.0, 1.0], [2.0, 2.0]]],
            busy=[[30.0, 30.0]]))
        self.assertEqual(ids(tiny), [])

        # Local hit >= 80% -> no finding.
        healthy = analysis.findings(snapshot(
            cpus=2,
            names=("pm.node.local.hit", "pm.node.local.miss"),
            points=[[[5.0, 4.0], [1.0, 0.0]]],
            busy=[[30.0, 30.0]]))
        self.assertEqual(ids(healthy), [])


RUNTIME_NM = NM + """\
0000000000005000 0000000000000008 d ours::mm::CpuLocal::Current<ours::task::Thread*>::CURRENT_INSTANCE
0000000000005100 0000000000000190 d ours::mm::CpuLocal::Current<ours::task::Scheduler>::CURRENT_INSTANCE
0000000000006000 0000000000000010 b ours::mm::(anonymous namespace)::NODES
0000000000006100 0000000000000050 b ours::mm::PmZone::TABLE
"""

RUNTIME_DWARF = """\
vmours: file format elf64-x86-64

0x00000010: DW_TAG_typedef
              DW_AT_type\t(0x00000011 "ffl::Fixed<long, 16UL>")
              DW_AT_name\t("Weight")
              DW_AT_decl_file\t("./kernel/include/ours/task/scheduler_types.hpp")

0x00000020: DW_TAG_typedef
              DW_AT_type\t(0x00000021 "ffl::Fixed<long, 30UL>")
              DW_AT_name\t("Utilization")
              DW_AT_decl_file\t("./kernel/include/ours/task/scheduler_types.hpp")

0x00000030: DW_TAG_enumeration_type
              DW_AT_name\t("Discipline")
              DW_AT_byte_size\t(0x04)
              DW_AT_decl_file\t("./kernel/include/ours/task/scheduler_profiles.hpp")
0x00000031:   DW_TAG_enumerator
                DW_AT_name\t("Normal")
                DW_AT_const_value\t(0)
0x00000032:   DW_TAG_enumerator
                DW_AT_name\t("Deadline")
                DW_AT_const_value\t(1)

0x00000040: DW_TAG_enumeration_type
              DW_AT_name\t("State")
              DW_AT_byte_size\t(0x02)
              DW_AT_decl_file\t("./kernel/include/ours/task/thread.hpp")
0x00000041:   DW_TAG_enumerator
                DW_AT_name\t("Running")
                DW_AT_const_value\t(1)
0x00000042:   DW_TAG_enumerator
                DW_AT_name\t("Ready")
                DW_AT_const_value\t(2)
0x00000043:   DW_TAG_enumerator
                DW_AT_name\t("Parked")
                DW_AT_const_value\t(32)

0x00000050: DW_TAG_enumeration_type
              DW_AT_name\t("Flags")
              DW_AT_byte_size\t(0x04)
              DW_AT_decl_file\t("./kernel/include/ours/task/thread.hpp")
0x00000051:   DW_TAG_enumerator
                DW_AT_name\t("Interruptible")
                DW_AT_const_value\t(1)
0x00000052:   DW_TAG_enumerator
                DW_AT_name\t("Idle")
                DW_AT_const_value\t(8)

0x00000060: DW_TAG_enumeration_type
              DW_AT_name\t("State")
              DW_AT_byte_size\t(0x01)
              DW_AT_decl_file\t("./kernel/include/ours/task/scheduler_state.hpp")
0x00000061:   DW_TAG_enumerator
                DW_AT_name\t("OffQueue")
                DW_AT_const_value\t(0)
0x00000062:   DW_TAG_enumerator
                DW_AT_name\t("Queued")
                DW_AT_const_value\t(1)
0x00000063:   DW_TAG_enumerator
                DW_AT_name\t("Running")
                DW_AT_const_value\t(2)

0x00000070: DW_TAG_enumeration_type
              DW_AT_name\t("ZoneType")
              DW_AT_byte_size\t(0x04)
              DW_AT_decl_file\t("./kernel/mm/include/ours/mm/types.hpp")
0x00000071:   DW_TAG_enumerator
                DW_AT_name\t("Dma")
                DW_AT_const_value\t(0)
0x00000072:   DW_TAG_enumerator
                DW_AT_name\t("Dma32")
                DW_AT_const_value\t(1)
0x00000073:   DW_TAG_enumerator
                DW_AT_name\t("Normal")
                DW_AT_const_value\t(2)

0x00000100: DW_TAG_class_type
              DW_AT_name\t("Scheduler")
              DW_AT_byte_size\t(0x0190)
              DW_AT_decl_file\t("./kernel/include/ours/task/scheduler.hpp")
0x00000101:   DW_TAG_member
                DW_AT_name\t("m_canary")
                DW_AT_data_member_location\t(0x00)
0x00000102:   DW_TAG_member
                DW_AT_name\t("m_rqlock")
                DW_AT_data_member_location\t(0x08)
0x00000103:   DW_TAG_member
                DW_AT_name\t("m_which_cpu")
                DW_AT_data_member_location\t(0x10)
0x00000104:   DW_TAG_member
                DW_AT_name\t("m_curr_thread")
                DW_AT_data_member_location\t(0x28)
0x00000105:   DW_TAG_member
                DW_AT_name\t("m_fair")
                DW_AT_data_member_location\t(0x30)
0x00000106:   DW_TAG_member
                DW_AT_name\t("m_deadline")
                DW_AT_data_member_location\t(0xc0)
0x00000107:   DW_TAG_member
                DW_AT_name\t("m_num_runnable")
                DW_AT_data_member_location\t(0x0140)
0x00000108:   DW_TAG_member
                DW_AT_name\t("m_idle_thread")
                DW_AT_data_member_location\t(0x0158)

0x00000110: DW_TAG_class_type
              DW_AT_name\t("FairScheduler")
              DW_AT_byte_size\t(0x90)
              DW_AT_decl_file\t("./kernel/include/ours/task/fair.hpp")
0x00000111:   DW_TAG_member
                DW_AT_name\t("m_queue")
                DW_AT_data_member_location\t(0x08)
0x00000112:   DW_TAG_member
                DW_AT_name\t("m_load")
                DW_AT_data_member_location\t(0x70)
0x00000113:   DW_TAG_member
                DW_AT_name\t("m_num_runnable")
                DW_AT_data_member_location\t(0x78)

0x00000120: DW_TAG_class_type
              DW_AT_name\t("FairRunQueue")
              DW_AT_byte_size\t(0x60)
              DW_AT_decl_file\t("./kernel/include/ours/task/fair.hpp")
0x00000121:   DW_TAG_member
                DW_AT_name\t("m_num_queued")
                DW_AT_data_member_location\t(0x58)

0x00000130: DW_TAG_class_type
              DW_AT_name\t("DeadlineScheduler")
              DW_AT_byte_size\t(0x70)
              DW_AT_decl_file\t("./kernel/include/ours/task/deadline.hpp")
0x00000131:   DW_TAG_member
                DW_AT_name\t("m_num_queued")
                DW_AT_data_member_location\t(0x48)
0x00000132:   DW_TAG_member
                DW_AT_name\t("m_utilization")
                DW_AT_data_member_location\t(0x50)
0x00000133:   DW_TAG_member
                DW_AT_name\t("m_num_runnable")
                DW_AT_data_member_location\t(0x58)

0x00000140: DW_TAG_class_type
              DW_AT_name\t("Thread")
              DW_AT_byte_size\t(0x0390)
              DW_AT_decl_file\t("./kernel/include/ours/task/thread.hpp")
0x00000141:   DW_TAG_member
                DW_AT_name\t("m_canary")
                DW_AT_data_member_location\t(0x00)
0x00000142:   DW_TAG_member
                DW_AT_name\t("m_arch_thread")
                DW_AT_data_member_location\t(0x08)
0x00000143:   DW_TAG_member
                DW_AT_name\t("m_name")
                DW_AT_data_member_location\t(0x38)
0x00000144:   DW_TAG_member
                DW_AT_name\t("m_aspace")
                DW_AT_data_member_location\t(0x58)
0x00000144a:   DW_TAG_member
                DW_AT_name\t("m_user_thread")
                DW_AT_data_member_location\t(0x60)
0x00000145:   DW_TAG_member
                DW_AT_name\t("m_stack")
                DW_AT_data_member_location\t(0x70)
0x00000146:   DW_TAG_member
                DW_AT_name\t("m_tid")
                DW_AT_data_member_location\t(0x88)
0x00000147:   DW_TAG_member
                DW_AT_name\t("m_resource_lock")
                DW_AT_data_member_location\t(0x90)
0x00000148:   DW_TAG_member
                DW_AT_name\t("m_flags")
                DW_AT_data_member_location\t(0x98)
0x00000149:   DW_TAG_member
                DW_AT_name\t("m_state")
                DW_AT_data_member_location\t(0x9c)
0x0000014a:   DW_TAG_member
                DW_AT_name\t("m_pi_lock")
                DW_AT_data_member_location\t(0xc0)
0x0000014b:   DW_TAG_member
                DW_AT_name\t("m_scheduler_state")
                DW_AT_data_member_location\t(0xd0)
0x0000014c:   DW_TAG_member
                DW_AT_name\t("m_waiter_state")
                DW_AT_data_member_location\t(0x02b0)

0x00000150: DW_TAG_class_type
              DW_AT_name\t("X86Thread")
              DW_AT_byte_size\t(0x30)
              DW_AT_decl_file\t("./kernel/arch/x86/kernel/include/ours/arch/thread.hpp")
0x00000151:   DW_TAG_member
                DW_AT_name\t("m_sp")
                DW_AT_data_member_location\t(0x10)

0x00000160: DW_TAG_class_type
              DW_AT_name\t("Stack")
              DW_AT_byte_size\t(0x18)
              DW_AT_decl_file\t("./kernel/mm/include/ours/mm/stack.hpp")
0x00000161:   DW_TAG_member
                DW_AT_name\t("m_base")
                DW_AT_data_member_location\t(0x08)
0x00000162:   DW_TAG_member
                DW_AT_name\t("m_size")
                DW_AT_data_member_location\t(0x10)

0x00000170: DW_TAG_class_type
              DW_AT_name\t("ChainSpinLock")
              DW_AT_byte_size\t(0x10)
              DW_AT_decl_file\t("./kernel/include/ours/sync/chain_spin_lock.hpp")
0x00000171:   DW_TAG_member
                DW_AT_name\t("m_holder")
                DW_AT_data_member_location\t(0x08)

0x00000180: DW_TAG_class_type
              DW_AT_name\t("SchedulerState")
              DW_AT_byte_size\t(0x0150)
              DW_AT_decl_file\t("./kernel/include/ours/task/scheduler_state.hpp")
0x00000181:   DW_TAG_member
                DW_AT_name\t("m_profile")
                DW_AT_data_member_location\t(0x58)
0x00000182:   DW_TAG_member
                DW_AT_name\t("m_last_cpu")
                DW_AT_data_member_location\t(0xd0)
0x00000183:   DW_TAG_member
                DW_AT_name\t("m_placement")
                DW_AT_data_member_location\t(0xd8)
0x00000184:   DW_TAG_member
                DW_AT_name\t("m_wake_cpu")
                DW_AT_data_member_location\t(0xe0)

0x00000190: DW_TAG_structure_type
              DW_AT_name\t("Profile")
              DW_AT_byte_size\t(0x78)
              DW_AT_decl_file\t("./kernel/include/ours/task/scheduler_profiles.hpp")
0x00000191:   DW_TAG_member
                DW_AT_name\t("effective")
                DW_AT_data_member_location\t(0x28)

0x000001a0: DW_TAG_structure_type
              DW_AT_name\t("EffectiveProfile")
              DW_AT_byte_size\t(0x38)
              DW_AT_decl_file\t("./kernel/include/ours/task/scheduler_profiles.hpp")
0x000001a1:   DW_TAG_member
                DW_AT_name\t("weight")
                DW_AT_data_member_location\t(0x00)
0x000001a2:   DW_TAG_member
                DW_AT_name\t("deadline")
                DW_AT_data_member_location\t(0x10)
0x000001a3:   DW_TAG_member
                DW_AT_name\t("discipline")
                DW_AT_data_member_location\t(0x30)

0x000001b0: DW_TAG_structure_type
              DW_AT_name\t("DeadlineParams")
              DW_AT_byte_size\t(0x18)
              DW_AT_decl_file\t("./kernel/include/ours/task/scheduler_profiles.hpp")
0x000001b1:   DW_TAG_member
                DW_AT_name\t("capacity")
                DW_AT_data_member_location\t(0x00)
0x000001b2:   DW_TAG_member
                DW_AT_name\t("deadline")
                DW_AT_data_member_location\t(0x08)
0x000001b3:   DW_TAG_member
                DW_AT_name\t("utilization")
                DW_AT_data_member_location\t(0x10)

0x000001c0: DW_TAG_structure_type
              DW_AT_name\t("Value")
              DW_AT_byte_size\t(0x08)
              DW_AT_decl_file\t("./kernel/include/ours/task/scheduler_state.hpp")
0x000001c1:   DW_TAG_member
                DW_AT_name\t("cpu")
                DW_AT_data_member_location\t(0x00)
0x000001c2:   DW_TAG_member
                DW_AT_name\t("state")
                DW_AT_data_member_location\t(0x04)

0x000001d0: DW_TAG_class_type
              DW_AT_name\t("WaiterState")
              DW_AT_byte_size\t(0x78)
              DW_AT_decl_file\t("./kernel/include/ours/task/wait_queue_base.hpp")
0x000001d1:   DW_TAG_member
                DW_AT_name\t("m_waitqueue")
                DW_AT_data_member_location\t(0x08)

0x000001e0: DW_TAG_class_type
              DW_AT_name\t("PmNode")
              DW_AT_byte_size\t(0x1e00)
              DW_AT_decl_file\t("./kernel/mm/include/ours/mm/pm_node.hpp")
0x000001e1:   DW_TAG_member
                DW_AT_name\t("m_canary")
                DW_AT_data_member_location\t(0x00)
0x000001e2:   DW_TAG_member
                DW_AT_name\t("m_id")
                DW_AT_data_member_location\t(0x04)
0x000001e3:   DW_TAG_member
                DW_AT_name\t("m_hard_affinity")
                DW_AT_data_member_location\t(0x10)
0x000001e3a:   DW_TAG_member
                DW_AT_name\t("m_work_cpus")
                DW_AT_data_member_location\t(0x20)
0x000001e4:   DW_TAG_member
                DW_AT_name\t("m_start_pfn")
                DW_AT_data_member_location\t(0x28)
0x000001e5:   DW_TAG_member
                DW_AT_name\t("m_spanned_frames")
                DW_AT_data_member_location\t(0x30)
0x000001e6:   DW_TAG_member
                DW_AT_name\t("m_short_zones")
                DW_AT_data_member_location\t(0x1dc0)

0x000001f0: DW_TAG_class_type
              DW_AT_name\t("PmZone")
              DW_AT_byte_size\t(0x01c8)
              DW_AT_decl_file\t("./kernel/mm/include/ours/mm/pm_zone.hpp")
0x000001f1:   DW_TAG_member
                DW_AT_name\t("m_canary")
                DW_AT_data_member_location\t(0x00)
0x000001f2:   DW_TAG_member
                DW_AT_name\t("m_nid")
                DW_AT_data_member_location\t(0x10)
0x000001f3:   DW_TAG_member
                DW_AT_name\t("m_lock")
                DW_AT_data_member_location\t(0x18)
0x000001f4:   DW_TAG_member
                DW_AT_name\t("m_type")
                DW_AT_data_member_location\t(0x20)
0x000001f5:   DW_TAG_member
                DW_AT_name\t("m_start_pfn")
                DW_AT_data_member_location\t(0x28)
0x000001f6:   DW_TAG_member
                DW_AT_name\t("m_present_frames")
                DW_AT_data_member_location\t(0x30)
0x000001f7:   DW_TAG_member
                DW_AT_name\t("m_free_frames")
                DW_AT_data_member_location\t(0x38)
0x000001f8:   DW_TAG_member
                DW_AT_name\t("m_spanned_frames")
                DW_AT_data_member_location\t(0x40)
0x000001f9:   DW_TAG_member
                DW_AT_name\t("m_reserved_frames")
                DW_AT_data_member_location\t(0x48)
0x000001fa:   DW_TAG_member
                DW_AT_name\t("m_watermarks")
                DW_AT_data_member_location\t(0x50)

0x00000200: DW_TAG_structure_type
              DW_AT_name\t("Watermarks")
              DW_AT_byte_size\t(0x18)
              DW_AT_decl_file\t("./kernel/mm/include/ours/mm/priv/admission.hpp")
0x00000201:   DW_TAG_member
                DW_AT_name\t("min")
                DW_AT_data_member_location\t(0x00)
0x00000202:   DW_TAG_member
                DW_AT_name\t("low")
                DW_AT_data_member_location\t(0x08)
0x00000203:   DW_TAG_member
                DW_AT_name\t("high")
                DW_AT_data_member_location\t(0x10)
"""


def _put_u16(buf: bytearray, offset: int, value: int) -> None:
    struct.pack_into("<H", buf, offset, value)


def _put_u32(buf: bytearray, offset: int, value: int) -> None:
    struct.pack_into("<I", buf, offset, value)


def _put_u64(buf: bytearray, offset: int, value: int) -> None:
    struct.pack_into("<Q", buf, offset, value)


def _put_i64(buf: bytearray, offset: int, value: int) -> None:
    struct.pack_into("<q", buf, offset, value)


class RuntimeMemory(Memory):
    """Extends Memory with Scheduler, Thread, PmNode, and PmZone buffers."""

    def __init__(self):
        super().__init__()
        self.t0_addr = SLIDE + 0x20000
        self.t1_addr = SLIDE + 0x21000
        self.node0_addr = SLIDE + 0x30000
        self.zone0_addr = SLIDE + 0x34000
        self.zone1_addr = SLIDE + 0x35000

        # Per-CPU current thread pointers.
        self.regions[(SLIDE + 0x5000 + self.OFFSETS[0]) & model.MASK] = struct.pack("<Q", self.t0_addr)
        self.regions[(SLIDE + 0x5000 + self.OFFSETS[1]) & model.MASK] = struct.pack("<Q", self.t1_addr)

        # CPU 0 scheduler: idle, 0 queued.
        s0 = bytearray(0x190)
        _put_u32(s0, 0x00, runtime.magic("ours::task::Scheduler"))
        _put_u64(s0, 0x08, 0)  # rqlock free
        _put_u32(s0, 0x10, 0)  # which_cpu
        _put_u64(s0, 0x28, self.t0_addr)
        _put_u64(s0, 0x30 + 0x08 + 0x58, 0)  # fair queued
        _put_i64(s0, 0x30 + 0x70, 0)  # fair load
        _put_u64(s0, 0xc0 + 0x48, 0)  # deadline queued
        _put_u64(s0, 0x140, 0)  # num_runnable
        _put_u64(s0, 0x158, self.t0_addr)  # idle_thread
        self.regions[(SLIDE + 0x5100 + self.OFFSETS[0]) & model.MASK] = bytes(s0)

        # CPU 1 scheduler: busy, 2 fair + 1 deadline queued, rqlock held by cpu1.
        s1 = bytearray(0x190)
        _put_u32(s1, 0x00, runtime.magic("ours::task::Scheduler"))
        _put_u64(s1, 0x08, 2)  # cpu1 + 1
        _put_u32(s1, 0x10, 1)
        _put_u64(s1, 0x28, self.t1_addr)
        _put_u64(s1, 0x30 + 0x08 + 0x58, 2)
        _put_i64(s1, 0x30 + 0x70, 3 << 16)  # 3.0 weight
        _put_u64(s1, 0xc0 + 0x48, 1)
        _put_i64(s1, 0xc0 + 0x50, 1 << 29)  # 0.5 utilization
        _put_u64(s1, 0x140, 4)
        self.regions[(SLIDE + 0x5100 + self.OFFSETS[1]) & model.MASK] = bytes(s1)

        # Thread 0: kernel idle thread.
        t0 = bytearray(0x390)
        _put_u32(t0, 0x00, runtime.magic("ours::task::Thread"))
        t0[0x38:0x38 + 6] = b"idle 0"
        _put_u64(t0, 0x58, 0)  # kernel thread
        _put_u64(t0, 0x70 + 0x08, 0xffff800000100000)
        _put_u64(t0, 0x70 + 0x10, 0x4000)
        _put_u64(t0, 0x08 + 0x10, 0xffff800000103800)  # 0x800 used
        _put_u64(t0, 0x88, 1)  # tid
        _put_u32(t0, 0x98, 8)  # Idle
        _put_u16(t0, 0x9c, 1)  # Running
        _put_u32(t0, 0xd0 + 0xd0, 0)  # last_cpu
        _put_u32(t0, 0xd0 + 0xd8 + 0x00, 0)  # placement.cpu
        t0[0xd0 + 0xd8 + 0x04] = 0  # OffQueue
        _put_u32(t0, 0xd0 + 0xe0, 0)  # wake_cpu
        self.regions[self.t0_addr] = bytes(t0)

        # Thread 1: user deadline thread holding resource_lock on cpu0.
        t1 = bytearray(0x390)
        _put_u32(t1, 0x00, runtime.magic("ours::task::Thread"))
        t1[0x38:0x38 + 5] = b"shell"
        _put_u64(t1, 0x58, 0xffff800000500000)  # user aspace
        _put_u64(t1, 0x60, 0xffff800000600000)  # user thread dispatcher
        _put_u64(t1, 0x70 + 0x08, 0xffff800000200000)
        _put_u64(t1, 0x70 + 0x10, 0x4000)
        _put_u64(t1, 0x08 + 0x10, 0xffff800000203000)
        _put_u64(t1, 0x88, 42)
        _put_u64(t1, 0x90, 1)  # resource_lock held by cpu0
        _put_u32(t1, 0x98, 1)  # Interruptible
        _put_u16(t1, 0x9c, 1)  # Running
        _put_u64(t1, 0xc0 + 0x08, 0)  # pi_lock free
        eff = 0xd0 + 0x58 + 0x28
        _put_i64(t1, eff + 0x10 + 0x00, 2_000_000)  # cap 2ms
        _put_i64(t1, eff + 0x10 + 0x08, 10_000_000)  # period 10ms
        _put_i64(t1, eff + 0x10 + 0x10, 1 << 28)  # 0.25 util
        _put_u32(t1, eff + 0x30, 1)  # Deadline
        _put_u32(t1, 0xd0 + 0xd0, 1)
        _put_u32(t1, 0xd0 + 0xd8 + 0x00, 1)
        t1[0xd0 + 0xd8 + 0x04] = 2  # Running
        _put_u32(t1, 0xd0 + 0xe0, 1)
        self.regions[self.t1_addr] = bytes(t1)

        # NODES (2 slots: node 0 populated, node 1 null) & PmZone::TABLE (2 * 5 slots).
        self.regions[SLIDE + 0x6000] = struct.pack("<2Q", self.node0_addr, 0)
        self.regions[SLIDE + 0x6100] = struct.pack(
            "<10Q", 0, self.zone0_addr, self.zone1_addr, 0, 0, 0, 0, 0, 0, 0)

        # PmNode 0.
        n0 = bytearray(0x1e00)
        _put_u32(n0, 0x00, runtime.magic("ours::mm::PmNode"))
        _put_u32(n0, 0x04, 0)
        _put_u64(n0, 0x10, 0)  # hard affinity empty on non-NUMA
        _put_u64(n0, 0x20, 0b11)  # work CPUs 0, 1
        _put_u64(n0, 0x28, 0)
        _put_u64(n0, 0x30, 131072)
        _put_u32(n0, 0x1dc0, 1)  # 1 short zone
        self.regions[self.node0_addr] = bytes(n0)

        # PmZone 0: Dma32, healthy.
        z0 = bytearray(0x1c8)
        _put_u32(z0, 0x00, runtime.magic("ours::mm::PmZone"))
        _put_u32(z0, 0x10, 0)
        _put_u64(z0, 0x18, 0)
        _put_u32(z0, 0x20, 1)  # Dma32
        _put_u64(z0, 0x28, 16)
        _put_u64(z0, 0x30, 4000)
        _put_u64(z0, 0x38, 3500)
        _put_u64(z0, 0x40, 4096)
        _put_u64(z0, 0x48, 100)
        _put_u64(z0, 0x50 + 0x00, 64)
        _put_u64(z0, 0x50 + 0x08, 128)
        _put_u64(z0, 0x50 + 0x10, 256)
        self.regions[self.zone0_addr] = bytes(z0)

        # PmZone 1: Normal, below low watermark.
        z1 = bytearray(0x1c8)
        _put_u32(z1, 0x00, runtime.magic("ours::mm::PmZone"))
        _put_u32(z1, 0x10, 0)
        _put_u64(z1, 0x18, 1)  # held by cpu0
        _put_u32(z1, 0x20, 2)  # Normal
        _put_u64(z1, 0x28, 4096)
        _put_u64(z1, 0x30, 100000)
        _put_u64(z1, 0x38, 400)  # below low (512), above min (256)
        _put_u64(z1, 0x40, 100000)
        _put_u64(z1, 0x48, 200)
        _put_u64(z1, 0x50 + 0x00, 256)
        _put_u64(z1, 0x50 + 0x08, 512)
        _put_u64(z1, 0x50 + 0x10, 1024)
        self.regions[self.zone1_addr] = bytes(z1)

    def read(self, address: int, size: int) -> bytes:
        if self.broken:
            raise OSError(self.broken)
        for base, data in self.regions.items():
            if base <= address and address + size <= base + len(data):
                start = address - base
                return data[start:start + size]
        raise KeyError(hex(address))


class Runtime(unittest.TestCase):
    def setUp(self):
        self.symbols = runtime.parse_runtime_symbols(RUNTIME_NM)
        self.dwarf = runtime.parse_dwarf(RUNTIME_DWARF)
        self.layout = runtime.RuntimeLayout(self.symbols, self.dwarf)

    def test_magic_matches_gktl_canary_hash(self):
        self.assertEqual(runtime.magic("ours::task::Thread"), runtime.magic("ours::task::Thread"))
        self.assertNotEqual(runtime.magic("ours::task::Thread"), 0)
        self.assertNotEqual(runtime.magic("ours::task::Thread"),
                            runtime.magic("ours::task::Scheduler"))

    def test_parse_runtime_symbols_rejects_missing_symbol(self):
        with self.assertRaisesRegex(model.Mismatch, "PmZone::TABLE"):
            runtime.parse_runtime_symbols(RUNTIME_NM.replace("ours::mm::PmZone::TABLE", "other"))

    def test_parse_dwarf_extracts_offsets_enums_and_fixed_bits(self):
        self.assertEqual(self.dwarf.weight_bits, 16)
        self.assertEqual(self.dwarf.util_bits, 30)
        self.assertEqual(self.dwarf.structs["Scheduler"].members["m_curr_thread"], 0x28)
        self.assertEqual(self.dwarf.structs["PmZone"].members["m_watermarks"], 0x50)
        self.assertEqual(self.dwarf.enums["ZoneType"][2], "Normal")
        self.assertEqual(self.dwarf.enums["ThreadState"][32], "Parked")
        with self.assertRaises(model.Mismatch):
            runtime.parse_dwarf("vmours: file format elf64-x86-64\n")

    def test_reader_decodes_cpus_threads_locks_and_zones(self):
        memory = RuntimeMemory()
        reader = runtime.RuntimeReader(self.layout, cpus=2)
        snap = reader.sample(memory.read)
        self.assertTrue(snap["available"])
        self.assertEqual(len(snap["cpus"]), 2)

        c0, c1 = snap["cpus"]
        self.assertTrue(c0["online"])
        self.assertEqual(c0["queued"], 0)
        self.assertEqual(c0["rqlock"], "free")
        self.assertEqual(c0["thread"]["name"], "idle 0")
        self.assertTrue(c0["thread"]["idle"])
        self.assertTrue(c0["thread"]["kernel"])
        self.assertEqual(c0["thread"]["stack_used"], 0x800)
        self.assertEqual(c0["thread"]["alarms"], [])

        self.assertEqual(c1["fair_queued"], 2)
        self.assertEqual(c1["deadline_queued"], 1)
        self.assertEqual(c1["queued"], 3)
        self.assertAlmostEqual(c1["fair_load"], 3.0)
        self.assertAlmostEqual(c1["deadline_util"], 0.5)
        self.assertEqual(c1["rqlock"], "held by cpu1")
        self.assertEqual(c1["thread"]["name"], "shell")
        self.assertFalse(c1["thread"]["kernel"])
        self.assertEqual(c1["thread"]["discipline"], "Deadline")
        self.assertAlmostEqual(c1["thread"]["deadline_util"], 0.25)
        self.assertEqual(c1["thread"]["resource_lock"], "held by cpu0")
        self.assertEqual(c1["thread"]["pi_lock"], "free")

        self.assertEqual(len(snap["nodes"]), 1)
        node = snap["nodes"][0]
        self.assertEqual(node["cpu_mask"], [0, 1])
        self.assertEqual([z["type"] for z in node["zones"]], ["Dma32", "Normal"])
        self.assertEqual(node["zones"][0]["status"], "ok")
        self.assertEqual(node["zones"][1]["status"], "low")
        self.assertEqual(node["zones"][1]["lock"], "held by cpu0")

    def test_reader_handles_offline_cpu_curr_mismatch_and_alarms(self):
        memory = RuntimeMemory()
        # Make CPU 0 offline: zero scheduler canary and null current thread.
        memory.regions[(SLIDE + 0x5000 + memory.OFFSETS[0]) & model.MASK] = struct.pack("<Q", 0)
        memory.regions[(SLIDE + 0x5100 + memory.OFFSETS[0]) & model.MASK] = bytes(0x190)

        # Corrupt CPU 1 thread into Parked with no waitqueue, SP outside stack, and sched mismatch.
        s1 = bytearray(memory.regions[(SLIDE + 0x5100 + memory.OFFSETS[1]) & model.MASK])
        _put_u64(s1, 0x28, memory.t0_addr)  # disagrees with CpuLocal current thread (t1)
        _put_u32(s1, 0x10, 9)  # wrong which_cpu
        memory.regions[(SLIDE + 0x5100 + memory.OFFSETS[1]) & model.MASK] = bytes(s1)

        t1 = bytearray(memory.regions[memory.t1_addr])
        _put_u16(t1, 0x9c, 32)  # Parked
        _put_u64(t1, 0x02b0 + 0x08, 0)  # waitqueue null
        _put_u64(t1, 0x08 + 0x10, 0x1234)  # sp outside stack
        memory.regions[memory.t1_addr] = bytes(t1)

        snap = runtime.RuntimeReader(self.layout, cpus=2).sample(memory.read)
        c0, c1 = snap["cpus"]
        self.assertFalse(c0["online"])
        self.assertIsNone(c0["thread"])
        self.assertTrue(c1["curr_mismatch"])
        self.assertEqual(c1["which_cpu"], 9)
        self.assertGreaterEqual(len(c1["thread"]["alarms"]), 2)

    def test_reader_rejects_corrupt_canary_without_crashing(self):
        memory = RuntimeMemory()
        bad_t0 = bytearray(memory.regions[memory.t0_addr])
        _put_u32(bad_t0, 0x00, 0xdeadbeef)
        memory.regions[memory.t0_addr] = bytes(bad_t0)
        snap = runtime.RuntimeReader(self.layout, cpus=2).sample(memory.read)
        self.assertIn("canary", snap["cpus"][0]["thread"]["error"])

    def test_monitor_attaches_runtime_and_surfaces_runtime_findings(self):
        memory = RuntimeMemory()
        clock = Clock()

        @contextlib.contextmanager
        def session():
            yield memory.read

        mon = serve.Monitor(model.parse_symbols(NM), 2, session, clock=clock,
                            runtime_layout=self.layout)
        mon.sample()
        clock.now += 1.0
        mon.sample()
        snap = mon.snapshot()
        self.assertTrue(snap["runtime"]["available"])
        self.assertIn("saturation.zone_below_low", ids(snap["findings"]))
        self.assertIn("saturation.runqueue_backlog", ids(snap["findings"]))

        plain = serve.Monitor(model.parse_symbols(NM), 2, session, clock=clock)
        self.assertFalse(plain.snapshot()["runtime"]["available"])


class AnalyticsTests(unittest.TestCase):
    def setUp(self):
        self.symbols = runtime.parse_runtime_symbols(RUNTIME_NM)
        self.dwarf = runtime.parse_dwarf(RUNTIME_DWARF)
        self.layout = runtime.RuntimeLayout(self.symbols, self.dwarf)

    def _make_monitor(self, counter_names, *, with_runtime=False, history=10):
        mem = RuntimeMemory() if with_runtime else Memory()
        descs = b"".join(descriptor(name) for name in counter_names)
        mem.regions[SLIDE + 0x1000] = descs
        clock = Clock()
        base_layout = model.parse_symbols(NM)
        layout = model.Layout(
            descriptors=base_layout.descriptors,
            descriptors_end=base_layout.descriptors + len(descs),
            counts=base_layout.counts,
            offsets=base_layout.offsets,
            offsets_size=base_layout.offsets_size,
            halt_clock=base_layout.halt_clock,
        )

        @contextlib.contextmanager
        def session():
            yield mem.read

        mon = serve.Monitor(
            layout, 2, session, history=history, clock=clock,
            runtime_layout=self.layout if with_runtime else None,
        )
        return mem, clock, mon

    def _set_zone1_free(self, mem: RuntimeMemory, free_frames: int) -> None:
        z1 = bytearray(mem.regions[mem.zone1_addr])
        _put_u64(z1, 0x38, free_frames)
        mem.regions[mem.zone1_addr] = bytes(z1)

    def test_memory_bandwidth_and_zone_metrics_with_runtime_deltas(self):
        names = ("pm.node.local.hit", "pm.node.local.miss", "pm.zone.relief")
        mem, clock, mon = self._make_monitor(names, with_runtime=True)

        # Sample 0: baseline. Zone0 present=4000 free=3500 res=100 (used=400).
        # Zone1 present=100000 free=400 res=200 (used=99400). Total used=99800.
        mem.set(((0, 0, 0), (0, 0, 0)))
        mon.sample()

        # Sample 1 (+2.0s): +16 local hit, +4 local miss, +2 relief across CPUs;
        # zone1 free drops 400 -> 350 (+50 used frames over 2s => +100.0 KiB/s).
        clock.now += 2.0
        mem.set(((12, 2, 1), (4, 2, 1)))
        self._set_zone1_free(mem, 350)
        mon.sample()

        # Sample 2 (+1.0s): +7 local hit, +3 local miss, +0 relief;
        # zone1 free rises 350 -> 375 (-25 used frames over 1s => -100.0 KiB/s reclaim).
        clock.now += 1.0
        mem.set(((17, 4, 1), (6, 3, 1)))
        self._set_zone1_free(mem, 375)
        mon.sample()

        snap = mon.snapshot()
        m = snap["analytics"]["memory"]
        self.assertEqual(len(m["pmm_alloc_bw_kib_s"]), len(snap["times"]))
        # Sample 1: (8 + 2) pages/s * 4 = 40.0 KiB/s, remote: 2 * 4 = 8.0 KiB/s
        # Sample 2: (7 + 3) pages/s * 4 = 40.0 KiB/s, remote: 3 * 4 = 12.0 KiB/s
        self.assertEqual(m["pmm_alloc_bw_kib_s"], [40.0, 40.0])
        self.assertEqual(m["pmm_remote_bw_kib_s"], [8.0, 12.0])
        self.assertEqual(m["pm_net_bw_kib_s"], [100.0, -100.0])
        # Window rate sums: hit = 8 + 7 = 15, miss = 2 + 3 = 5 => 75.0%.
        self.assertAlmostEqual(m["local_hit_pct"], 75.0)
        self.assertAlmostEqual(m["zone_relief_rate"], 0.0)
        # Latest zones: present=104000, free=3875, reserved=300, used=99825.
        self.assertAlmostEqual(m["present_mib"], round(104000 * 4.0 / 1024.0, 2))
        self.assertAlmostEqual(m["free_mib"], round(3875 * 4.0 / 1024.0, 2))
        self.assertAlmostEqual(m["used_mib"], round(99825 * 4.0 / 1024.0, 2))
        self.assertAlmostEqual(m["used_pct"], round(100.0 * 99825 / 104000, 2))

    def test_scheduler_analytics_resched_ipi_steal_busy_and_halt_residency(self):
        names = (
            "schedule.context_switches", "schedule.kept",
            "ipi.resched_sends", "tick.broadcast.ipi_sent",
            "schedule.steal_ns", "schedule.steals", "schedule.steal_looks",
            "idle.halts",
        )
        mem, clock, mon = self._make_monitor(names)
        mem.set(((0,) * len(names), (0,) * len(names)))
        mon.sample()

        # 10 polls: CPU 0 running 2/10 (20%), CPU 1 running 4/10 (40%) => avg_busy_pct = 30.0%.
        for i in range(10):
            mem.halt(0 if i < 2 else 100, 0 if i < 4 else 100)
            mon.poll()

        clock.now += 1.0
        mem.set((
            # CPU 0: switched 80 times and kept its thread 20 times
            # ipi: 12 + 8 = 20; steal_ns=100_000_000, steals=2, looks=10; halts=70
            (80, 20, 12, 8, 100_000_000, 2, 10, 70),
            # CPU 1: 70 and 30 -> total resched=200
            # ipi: 5 + 5 = 10 -> total ipi=30; steal_ns=20_000_000, steals=3, looks=10; halts=70
            (70, 30, 5, 5, 20_000_000, 3, 10, 70),
        ))
        mon.sample()

        s = mon.snapshot()["analytics"]["scheduler"]
        self.assertEqual(s["resched_rate"], [200.0])
        self.assertEqual(s["ipi_rate"], [30.0])
        # (100e6 + 20e6) / (2 * 1e9) * 100 = 6.0%
        self.assertEqual(s["steal_overhead_pct"], [6.0])
        # (2 + 3) / (10 + 10) * 100 = 25.0%
        self.assertAlmostEqual(s["steal_hit_pct"], 25.0)
        # 120_000_000 / 20 = 6_000_000.0 ns
        self.assertAlmostEqual(s["steal_avg_ns"], 6_000_000.0)
        self.assertEqual(s["avg_busy_pct"], [30.0])
        # ((1 - 30/100) * 1000) / 70 = 10.0 ms
        self.assertAlmostEqual(s["avg_halt_residency_ms"], 10.0)

    def test_timer_and_object_analytics_and_live_counts(self):
        names = (
            "timer.queue.runs", "timer.queue.programs", "timer.queue.held_off_ns",
            "dispatcher.process.create", "dispatcher.process.destroy",
            "dispatcher.thread.spawn", "dispatcher.thread.destroy",
            "dispatcher.vmo.create", "dispatcher.vmo.destroy",
            "dispatcher.vma.create", "dispatcher.vma.destroy",
            "dispatcher.channel.create",
            "thread.spawn", "thread.destroy",
        )
        mem, clock, mon = self._make_monitor(names)
        mem.set(((0,) * len(names), (0,) * len(names)))
        mon.sample()

        clock.now += 2.0
        mem.set((
            (10, 30, 40_000_000,   # timers CPU 0
             4, 1,                 # process: +3
             10, 2,                # dispatcher.thread: +8
             12, 4,                # vmo: +8
             6, 2,                 # vma: +4
             4,                    # channel.create: 4
             8, 2),                # thread: 10
            (10, 20, 40_000_000,   # timers CPU 1
             2, 1,                 # process: +1 (total live=4)
             6, 4,                 # dispatcher.thread: +2 (total live=10)
             8, 6,                 # vmo: +2 (total live=10)
             4, 2,                 # vma: +2 (total live=6)
             2,                    # channel.create: 2
             4, 2),                # thread: 6
        ))
        mon.sample()

        snap = mon.snapshot()
        t = snap["analytics"]["timers"]
        # runs: (10+10)/2 = 10/s; programs: (30+20)/2 = 25/s
        self.assertEqual(t["run_rate"], [10.0])
        self.assertEqual(t["program_rate"], [25.0])
        # held_off_ns rate: (40e6+40e6)/2 = 40e6 ns/s; 40e6 / (2 * 1e9) * 100 = 2.0%
        self.assertAlmostEqual(t["hold_overhead_pct"], 2.0)
        self.assertAlmostEqual(t["reprogram_ratio"], 2.5)

        o = snap["analytics"]["objects"]
        # Total create+destroy+spawn across both CPUs over 2s:
        # CPU0: 4+1+10+2+12+4+6+2+4+8+2 = 55; CPU1: 2+1+6+4+8+6+4+2+2+4+2 = 41 => 96 / 2 = 48.0/s
        self.assertEqual(o["churn_rate"], [48.0])
        self.assertEqual(o["live"], {"processes": 4, "threads": 10, "vmos": 10, "vmas": 6})

    def test_analytics_gracefully_handles_empty_missing_and_regressions(self):
        mem, clock, mon = self._make_monitor(("schedule.steals", "schedule.steal_looks"))
        empty = mon.snapshot()["analytics"]
        self.assertEqual(empty["memory"]["pmm_alloc_bw_kib_s"], [])
        self.assertIsNone(empty["memory"]["used_mib"])
        self.assertEqual(empty["scheduler"]["avg_busy_pct"], [])
        self.assertIsNone(empty["scheduler"]["avg_halt_residency_ms"])
        self.assertEqual(empty["objects"]["live"],
                         {"processes": None, "threads": None, "vmos": None, "vmas": None})

        # Take two samples with 0 steal_looks and no runtime.
        mem.set(((5, 10), (5, 10)))
        mon.sample()
        clock.now += 1.0
        mem.set(((5, 10), (5, 10)))
        mon.sample()
        # Regress counter on sample 3.
        clock.now += 1.0
        mem.set(((1, 1), (1, 1)))
        mon.sample()

        snap = mon.snapshot()
        an = snap["analytics"]
        self.assertEqual(an["memory"]["pmm_alloc_bw_kib_s"], [None, None])
        self.assertEqual(an["memory"]["pm_net_bw_kib_s"], [None, None])
        self.assertIsNone(an["memory"]["local_hit_pct"])
        self.assertIsNone(an["scheduler"]["steal_hit_pct"])
        self.assertEqual(an["scheduler"]["resched_rate"], [None, None])
        self.assertEqual(an["timers"]["run_rate"], [None, None])
        self.assertEqual(an["objects"]["churn_rate"], [None, None])
        # Must serialize cleanly without NaN/Inf.
        self.assertTrue(json.dumps(snap, allow_nan=False))

    def test_analytics_respects_rolling_history_cap_and_runtime_gap(self):
        names = ("pm.node.local.hit", "pm.node.local.miss")
        mem, clock, mon = self._make_monitor(names, with_runtime=True, history=3)
        for step in range(6):
            clock.now += 1.0
            mem.set(((step * 4, step), (step * 2, 0)))
            self._set_zone1_free(mem, 400 - step * 10)
            mon.sample()
        snap = mon.snapshot()
        self.assertEqual(len(snap["times"]), 3)
        m = snap["analytics"]["memory"]
        self.assertEqual(len(m["pmm_alloc_bw_kib_s"]), 3)
        self.assertEqual(len(m["pmm_remote_bw_kib_s"]), 3)
        self.assertEqual(len(m["pm_net_bw_kib_s"]), 3)
        # Every step reduced free_frames by 10 -> +10 used frames/s * 4 = +40.0 KiB/s.
        self.assertEqual(m["pm_net_bw_kib_s"], [40.0, 40.0, 40.0])

        # Corrupt node canary so runtime returns no valid zones for one sample.
        saved_node = mem.regions[mem.node0_addr]
        bad_node = bytearray(saved_node)
        _put_u32(bad_node, 0x00, 0xdeadbeef)
        mem.regions[mem.node0_addr] = bytes(bad_node)
        clock.now += 1.0
        mem.set(((28, 7), (14, 0)))
        mon.sample()
        snap_gap = mon.snapshot()
        self.assertEqual(snap_gap["analytics"]["memory"]["pm_net_bw_kib_s"][-1], None)
        self.assertIsNone(snap_gap["analytics"]["memory"]["used_mib"])

        # Restore node; first sample back still has no prior valid mem, so None across gap.
        mem.regions[mem.node0_addr] = saved_node
        clock.now += 1.0
        mem.set(((32, 8), (16, 0)))
        self._set_zone1_free(mem, 340)
        mon.sample()
        self.assertIsNone(mon.snapshot()["analytics"]["memory"]["pm_net_bw_kib_s"][-1])

        # Next sample resumes clean net bandwidth deltas.
        clock.now += 1.0
        mem.set(((36, 9), (18, 0)))
        self._set_zone1_free(mem, 330)
        mon.sample()
        self.assertEqual(mon.snapshot()["analytics"]["memory"]["pm_net_bw_kib_s"][-1], 40.0)


class ProfilerTests(unittest.TestCase):
    def test_parse_folded_and_build_flame_tree_and_top_tables(self):
        folded_text = "\n".join([
            "# comment line",
            "pid 0;tid 3;ours::task::Scheduler::reschedule();ours::task::IdlePowerThread::halt() 6",
            "pid 12;tid 15;syscall_dispatch;ours::mm::VmObject::create() 3",
            "pid 12;tid 15;main;spin_inner [user] 1",
        ])
        folded = profiler.parse_folded(folded_text)
        self.assertEqual(sum(folded.values()), 10)
        data = profiler.build_flame_data(folded)
        self.assertEqual(data["total_samples"], 10)
        self.assertEqual(data["kernel_samples"], 9)
        self.assertEqual(data["user_samples"], 1)
        self.assertEqual(data["tree"]["value"], 10)
        # Top self function is IdlePowerThread::halt() with 6/10 = 60%.
        self.assertEqual(data["top_self"][0]["self"], 6)
        self.assertAlmostEqual(data["top_self"][0]["self_pct"], 60.0)
        self.assertIn("IdlePowerThread::halt", data["top_self"][0]["short"])
        # User leaf classified as user.
        user_entry = next(row for row in data["top_self"] if "spin_inner" in row["name"])
        self.assertEqual(user_entry["group"], "user")

    def test_build_flame_data_computes_subsystem_breakdown_and_active_compute_pct(self):
        folded = profiler.parse_folded("\n".join([
            "pid 0;tid 3;ours::task::Scheduler::reschedule();ours::task::IdlePowerThread::halt() 6",
            "pid 12;tid 15;syscall_dispatch;ours::mm::VmObject::create() 3",
            "pid 12;tid 15;main;spin_inner [user] 1",
        ]))
        data = profiler.build_flame_data(folded)
        self.assertEqual(data["subsystem_breakdown"], [
            {"group": "idle", "samples": 6, "pct": 60.0},
            {"group": "mm", "samples": 3, "pct": 30.0},
            {"group": "user", "samples": 1, "pct": 10.0},
        ])
        self.assertAlmostEqual(data["active_compute_pct"], 40.0)

        empty = profiler.build_flame_data({})
        self.assertEqual(empty["subsystem_breakdown"], [])
        self.assertAlmostEqual(empty["active_compute_pct"], 0.0)

    def test_record_capture_computes_drop_rate_pct_in_meta(self):
        with tempfile.TemporaryDirectory() as tmp:
            log = Path(tmp) / "emu.log"
            log.write_text("PROF_BEGIN\nPROF1 00\nSAMPB AA\nPROF_END\n", encoding="utf-8")

            def fake_fold(_dump: str) -> tuple[str, dict]:
                return ("pid 0;tid 1;ours::mm::pmm_alloc 80\n",
                        {"samples": 80, "dropped": 20, "unmatched": 0})

            prof = profiler.Profiler(console=console.Console(None, log), fold_runner=fake_fold)
            code, body = prof.load_from_log()
            self.assertEqual(code, 200)
            self.assertAlmostEqual(body["active"]["meta"]["drop_rate_pct"], 20.0)
            self.assertAlmostEqual(body["active"]["active_compute_pct"], 100.0)
            self.assertEqual(body["active"]["subsystem_breakdown"],
                             [{"group": "mm", "samples": 80, "pct": 100.0}])

            code2, body2 = prof.import_text("pid 0;tid 1;ours::task::IdlePowerThread::halt() 5\n", "idle")
            self.assertEqual(code2, 200)
            self.assertAlmostEqual(body2["active"]["meta"]["drop_rate_pct"], 0.0)
            self.assertAlmostEqual(body2["active"]["active_compute_pct"], 0.0)

    def test_recursive_frame_is_counted_once_for_total_samples(self):
        folded = profiler.parse_folded("pid 0;tid 1;foo;bar;foo 4\n")
        data = profiler.build_flame_data(folded)
        foo = next(row for row in data["top_total"] if row["name"] == "foo")
        self.assertEqual(foo["total"], 4)
        self.assertAlmostEqual(foo["total_pct"], 100.0)

    def test_validate_capture_request_builds_safe_commands_and_rejects_injection(self):
        self.assertEqual(profiler.validate_capture_request({"mode": "demo"}), "profile")
        self.assertEqual(
            profiler.validate_capture_request(
                {"mode": "watch", "seconds": 5, "targets": "kernel", "period_us": 2000}),
            "profile --seconds 5 --targets kernel --period-us 2000",
        )
        self.assertEqual(
            profiler.validate_capture_request(
                {"mode": "exec", "seconds": 4, "command": "syscall_contract"}),
            "profile --seconds 4 --targets both --period-us 1000 --exec syscall_contract",
        )
        for bad in (
            {"mode": "bogus"},
            {"mode": "watch", "seconds": 99},
            {"mode": "watch", "targets": "all"},
            {"mode": "exec", "command": ""},
            {"mode": "exec", "command": "syscall_contract; crash"},
            {"mode": "exec", "command": "foo\nbar"},
        ):
            with self.subTest(bad=bad), self.assertRaises(ValueError):
                profiler.validate_capture_request(bad)

    def test_extract_latest_dump_handles_marked_and_legacy_console_logs(self):
        legacy = "\n".join([
            "ours> profile",
            "PROFP 12",
            "{{{reset}}}",
            "PROF1 aabbcc",
            "SAMPB AAAA",
            "profile: 1 kernel samples, 0 user samples",
            "profile: 1 processes described, 1 named in the samples",
            "ours> ",
        ])
        chunk = profiler.extract_latest_dump(legacy)
        self.assertIsNotNone(chunk)
        self.assertIn("PROFP 12", chunk)
        self.assertIn("PROF1 aabbcc", chunk)
        self.assertIn("SAMPB AAAA", chunk)

        marked = legacy + "\n" + "\n".join([
            "PROF_BEGIN",
            "PROF1 ddeeff",
            "SAMPB BBBB",
            "PROF_END",
        ])
        chunk2 = profiler.extract_latest_dump(marked)
        self.assertIn("PROF1 ddeeff", chunk2)
        self.assertNotIn("PROF1 aabbcc", chunk2)

    def test_import_folded_and_http_profile_endpoints(self):
        with tempfile.TemporaryDirectory() as tmp:
            log = Path(tmp) / "emu.log"
            log.write_text(
                "PROF_BEGIN\nPROF1 00\nSAMPB AA\nPROF_END\n",
                encoding="utf-8",
            )

            def fake_fold(dump_text: str) -> tuple[str, dict]:
                self.assertIn("PROF1", dump_text)
                return ("pid 0;tid 1;kernel_fn 5\n", {"samples": 5, "dropped": 0, "unmatched": 1})

            prof = profiler.Profiler(console=console.Console(None, log), fold_runner=fake_fold)
            memory = Memory()

            @contextlib.contextmanager
            def session():
                yield memory.read

            mon = serve.Monitor(model.parse_symbols(NM), 2, session, clock=Clock())
            srv = serve.server(mon, port=0, profiler=prof)
            self.addCleanup(srv.server_close)
            threading.Thread(target=srv.serve_forever, daemon=True).start()
            self.addCleanup(srv.shutdown)
            base = f"http://127.0.0.1:{srv.server_address[1]}"

            # Load latest dump from serial log.
            req = urllib.request.Request(base + "/profile/from-log", data=b"{}", method="POST")
            with urllib.request.urlopen(req) as resp:
                self.assertEqual(resp.status, 200)
                body = json.loads(resp.read())
            self.assertEqual(body["state"], "ready")
            self.assertEqual(body["active"]["meta"]["samples"], 5)
            first_id = body["active_id"]

            # Import folded text directly.
            payload = json.dumps({"text": "pid 1;tid 2;user_fn [user] 7\n", "label": "local"}).encode()
            req = urllib.request.Request(
                base + "/profile/import", data=payload,
                headers={"Content-Type": "application/json"}, method="POST",
            )
            with urllib.request.urlopen(req) as resp:
                self.assertEqual(resp.status, 200)
                body = json.loads(resp.read())
            self.assertEqual(body["active"]["label"], "local")
            self.assertEqual(body["active"]["total_samples"], 7)
            self.assertEqual(len(body["history"]), 2)

            # Switch back to earlier capture via /profile/select.
            req = urllib.request.Request(
                base + "/profile/select", data=json.dumps({"id": first_id}).encode(),
                headers={"Content-Type": "application/json"}, method="POST",
            )
            with urllib.request.urlopen(req) as resp:
                self.assertEqual(resp.status, 200)
                selected = json.loads(resp.read())
            self.assertEqual(selected["active_id"], first_id)

            # GET /profile reflects active state.
            with urllib.request.urlopen(base + "/profile") as resp:
                self.assertEqual(resp.status, 200)
                got = json.loads(resp.read())
            self.assertEqual(got["active_id"], first_id)

            # Invalid POST path returns 404.
            req = urllib.request.Request(base + "/profile/unknown", data=b"{}", method="POST")
            with self.assertRaises(urllib.error.HTTPError) as raised:
                urllib.request.urlopen(req)
            self.assertEqual(raised.exception.code, 404)

    def test_on_demand_capture_writes_console_tails_log_and_folds(self):
        with tempfile.TemporaryDirectory() as tmp:
            log = Path(tmp) / "emu.log"
            log.write_text("ours> ", encoding="utf-8")
            sent: list[str] = []

            def fake_sender(cmd: str) -> None:
                sent.append(cmd)
                with log.open("a", encoding="utf-8") as fh:
                    fh.write(f"{cmd}\nPROF_BEGIN\nPROF1 11\nSAMPB BB\nPROF_END\nours> ")

            def fake_fold(dump_text: str) -> tuple[str, dict]:
                self.assertIn("PROF1 11", dump_text)
                return ("pid 0;tid 2;captured_fn 8\n", {"samples": 8, "dropped": 0, "unmatched": 0})

            prof = profiler.Profiler(
                console=console.Console(None, log, send=fake_sender), fold_runner=fake_fold,
                poll_interval=0.01,
            )
            code, body = prof.start_capture({"mode": "watch", "seconds": 2})
            self.assertEqual(code, 202)
            prof.wait_idle(timeout=5.0)
            st = prof.status()
            self.assertEqual(st["state"], "ready")
            self.assertEqual(sent, ["profile --seconds 2 --targets both --period-us 1000"])
            self.assertEqual(st["active"]["total_samples"], 8)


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
