#!/usr/bin/env python3
"""Tests of what `./ours monitor`'s page is made from: the words for each part of
the kernel, the programs it can run in the guest, and the built files."""
from __future__ import annotations

import contextlib
import hashlib
import json
import re
import sys
import tempfile
import threading
import time
import unittest
import urllib.error
import urllib.request
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[2]))
from ours import ROOT  # noqa: E402
from ours.monitor import analysis, catalogue, console, explain, health, profiler, programs, serve  # noqa: E402

MONITOR = Path(serve.__file__).resolve().parent


def snapshot(counts=None, *, busy=(1.0, 1.0), runtime=None, analytics=None, seconds=6):
    """A machine whose counters have had the same rates for |seconds|: |counts|
    is {name: one rate for each CPU}."""
    counts = counts or {}
    return {
        "cpus": len(busy), "interval": 1.0, "times": [float(i) for i in range(seconds)],
        "counters": [{"name": name, "rate": True, "fold": "sum"} for name in counts],
        "points": [[list(rates) for rates in counts.values()] for _ in range(seconds)],
        "busy": [list(busy) for _ in range(seconds)],
        "runtime": runtime or {"available": False, "reason": "none", "cpus": [], "nodes": []},
        "analytics": analytics or {},
    }


def machine(runnable=(0, 0), idle=(True, True), free=900):
    """What the runtime inspector tells of CPUs with |runnable| threads and one
    zone of 1000 frames."""
    return {
        "available": True, "reason": None,
        "cpus": [{"cpu": cpu, "online": True, "sched_ok": True, "which_cpu": cpu,
                  "runnable": count, "thread": {"name": "t", "idle": rest, "alarms": []}}
                 for cpu, (count, rest) in enumerate(zip(runnable, idle))],
        "nodes": [{"nid": 0, "zones": [{
            "type": "Normal", "present_frames": 1000, "free_frames": free,
            "used_frames": 1000 - free, "watermark_min": 10, "watermark_low": 50,
            "watermark_high": 80}]}],
    }


def ids(body):
    return [item["id"] for item in analysis.findings(body)]


def judged(body):
    body["findings"] = analysis.findings(body)
    return health.health(body)


def area(body, key):
    return next(item for item in judged(body)["areas"] if item["key"] == key)


class FailedCapture(unittest.TestCase):
    def test_the_profilers_own_words_are_the_reason(self):
        self.assertEqual(profiler.complaint(
            "profile\nprofile: starting the worker = BadPath\nshell: profile exited with 1\n"
            "ours> [975 cpu0 info] object: process 'profile' (koid 1) destroyed\n"),
            "profile: starting the worker = BadPath")
        self.assertEqual(profiler.complaint("shell: no such program\nours> "), "shell: no such program")
        self.assertEqual(profiler.complaint(""), "（什么都没说）")


class NamedStacks(unittest.TestCase):
    """The flame graph names programs, which a reader knows, not koids."""

    DUMP = ("PROFP 51\n{{{reset}}}\n{{{module:0:unnamed:elf:aa11}}}\n{{{mmap:0x1:0x2:load:0:r:0x0}}}\n"
            "{{{module:1:libc:elf:cc33}}}\n"
            "PROFP 60\n{{{reset}}}\n{{{module:0:unnamed:elf:aa11}}}\n"
            "PROFP 70\n{{{reset}}}\n{{{module:0:unnamed:elf:dd44}}}\nPROF1 00\n")

    def test_a_process_is_the_program_of_its_first_module(self):
        with tempfile.TemporaryDirectory() as tmp:
            build = Path(tmp)
            (build / "syscall_contract.build-id").write_text("aa11")
            listed = build / "kernel.dev.debug.json"
            listed.write_text(json.dumps([
                {"debug": "x/syscall_contract", "elf_build_id": "syscall_contract.build-id"},
                {"debug": "x/gone", "elf_build_id": "gone.build-id"}]))
            self.assertEqual(profiler.process_names(self.DUMP, listed),
                             {51: "syscall_contract", 60: "syscall_contract"})
        self.assertEqual(profiler.process_names(self.DUMP, None), {})

    def test_runs_of_one_program_are_one_frame(self):
        folded = {"pid 51;tid 62;a;b": 3, "pid 60;tid 64;a;b": 2, "pid 70;tid 71;a": 1, "pid 0;tid 3;c": 4}
        self.assertEqual(profiler.by_program(folded, {51: "syscall_contract", 60: "syscall_contract"}),
                         {"程序 syscall_contract;a;b": 5, "进程 70;a": 1, "内核线程;c": 4})

    def test_a_stack_without_a_process_stays_as_it_is(self):
        self.assertEqual(profiler.by_program({"main;work": 2}, {}), {"main;work": 2})

    def test_a_call_through_a_packed_vtable_has_the_name_of_the_method(self):
        name = ("auto auto gktl::VtablePacker<ours::time::ClockSource, &ours::HpetClockSource::m_clksrc>"
                "::pack<&ours::HpetClockSource::read()>()::'lambda'<typename ...$T>(ustl::TypeList<$T...>)")
        self.assertEqual(profiler.short_name(name), "ours::HpetClockSource::read")
        self.assertEqual(profiler.classify_frame(name), "irq")

    def test_a_template_loses_the_type_it_returns(self):
        self.assertEqual(profiler.short_name("bool ours::sync::Mutex::acquire_common<true>(ours::Deadline)"),
                         "ours::sync::Mutex::acquire_common")
        self.assertEqual(profiler.short_name("ours::Foo::operator bool() const"), "ours::Foo::operator bool")

    def test_a_function_inside_another_loses_the_parameters_of_that_one(self):
        name = ("unsigned long app::parallel_for<void sort::(anonymous namespace)::Sorter::run<T>(unsigned long)>"
                "(ours::Uandle, sort::(anonymous namespace)::Sorter::count()::'lambda'(unsigned long) const&)")
        self.assertEqual(profiler.short_name(name + "::Shared::run(unsigned long) [user]"),
                         "app::parallel_for::Shared::run")
        self.assertEqual(profiler.short_name(name + "::'lambda'(unsigned long)::__invoke(unsigned long)"),
                         "app::parallel_for::'lambda'::__invoke")

    def test_an_operator_keeps_its_parentheses(self):
        self.assertEqual(profiler.short_name("sort::Order::operator()(sort::Line const&) const [user]"),
                         "sort::Order::operator()")

    def test_a_name_has_no_abi_tag(self):
        self.assertEqual(profiler.short_name("std::pair<A*, bool> std::__partition[abi:nqn230100]<A*>(A*, A*) [user]"),
                         "std::__partition")
        self.assertEqual(profiler.short_name("operator new[](unsigned long)"), "operator new[]")

    def test_the_callers_of_user_code_are_user_code(self):
        data = profiler.build_flame_data({"程序 profile;_start;spin [user]": 4})
        self.assertEqual([(row["short"], row["group"]) for row in data["top_total"]],
                         [("spin", "user"), ("_start", "user")])

    def test_what_names_a_process_is_no_function(self):
        data = profiler.build_flame_data({"程序 shell;f": 1, "进程 70;f": 1, "内核线程;g": 2})
        self.assertEqual({row["name"] for row in data["top_total"]}, {"f", "g"})
        self.assertEqual({child["group"] for child in data["tree"]["children"]}, {"task"})


class Findings(unittest.TestCase):
    def test_threads_waiting_long_for_locks_are_a_finding(self):
        self.assertIn("saturation.lock_wait", ids(snapshot(
            {"sync.mutex.wait_ns": (40e6, 0), "sync.rwlock.wait_ns": (0, 20e6)})))
        self.assertNotIn("saturation.lock_wait", ids(snapshot(
            {"sync.mutex.wait_ns": (20e6, 0), "sync.rwlock.wait_ns": (0, 20e6)})))

    def test_an_object_cache_that_mostly_misses_its_fast_path_is_a_finding(self):
        def rates(fast, slow):
            return snapshot({"mem.object_cache.allocate.fast_path": (fast, 0),
                             "mem.object_cache.allocate.slow_path": (slow, 0)})
        self.assertIn("saturation.object_cache_slow", ids(rates(40, 160)))
        self.assertNotIn("saturation.object_cache_slow", ids(rates(160, 40)))

    def test_too_few_allocations_say_nothing_of_the_object_cache(self):
        self.assertNotIn("saturation.object_cache_slow", ids(snapshot(
            {"mem.object_cache.allocate.fast_path": (0, 0),
             "mem.object_cache.allocate.slow_path": (30, 0)})))

    def test_shootdowns_that_take_a_hundredth_of_the_machine_are_a_finding(self):
        self.assertIn("saturation.tlb_shootdown",
                      ids(snapshot({"mem.tlb.shootdown_ns": (25e6, 0)})))
        self.assertNotIn("saturation.tlb_shootdown",
                         ids(snapshot({"mem.tlb.shootdown_ns": (15e6, 0)})))

    def test_an_idle_cpu_looking_for_work_matters_only_while_another_has_threads_waiting(self):
        looks = {"schedule.steal_looks": (300.0, 0.0)}
        self.assertNotIn("saturation.idle_steal", ids(snapshot(
            looks, busy=(0.0, 80.0), runtime=machine((0, 1), (True, False)))))
        self.assertIn("saturation.idle_steal", ids(snapshot(
            looks, busy=(0.0, 80.0), runtime=machine((0, 3), (True, False)))))

    def test_a_cost_uneven_across_cpus_matters_only_when_it_takes_time(self):
        cheap = {"schedule.steal_ns": (2000.0, 8000.0), "schedule.steal_looks": (1.0, 1.0)}
        dear = {"schedule.steal_ns": (4e6, 16e6), "schedule.steal_looks": (1.0, 1.0)}
        self.assertNotIn("saturation.steal_cost_skew", ids(snapshot(cheap)))
        self.assertIn("saturation.steal_cost_skew", ids(snapshot(dear)))

    def test_every_finding_belongs_to_an_area_the_page_shows(self):
        named = set(re.findall(r'"((?:error|utilization|saturation)\.\w+)"',
                               Path(analysis.__file__).read_text("utf-8")))
        self.assertEqual(named, set(analysis.AREA_OF))
        self.assertLessEqual(set(analysis.AREA_OF.values()), {a.key for a in health.AREAS})


class Health(unittest.TestCase):
    def test_before_the_first_point_nothing_is_known(self):
        body = snapshot(seconds=0)
        judged_body = judged(body)
        self.assertEqual(judged_body["state"], "unknown")
        self.assertEqual({item["state"] for item in judged_body["areas"]}, {"unknown"})

    def test_an_idle_machine_is_well_in_one_sentence(self):
        found = judged(snapshot({"schedule.context_switches": (5, 5)}, runtime=machine()))
        self.assertEqual(found["state"], "ok")
        self.assertEqual(found["headline"], "系统很空闲；内存充足，没有线程在排队")

    def test_the_busy_cpus_are_named(self):
        found = judged(snapshot(busy=(2.0, 3.0, 85.0, 1.0), runtime=machine((0,) * 4, (True,) * 4)))
        self.assertTrue(found["headline"].startswith("CPU 2 很忙，其余空闲"), found["headline"])

    def test_a_machine_with_no_cpu_to_spare_says_so(self):
        found = judged(snapshot(busy=(95.0, 99.0)))
        self.assertTrue(found["headline"].startswith("所有 CPU 都很忙"), found["headline"])

    def test_threads_that_wait_are_counted_without_the_ones_that_run(self):
        body = snapshot(busy=(90.0, 90.0), runtime=machine((3, 1), (False, False)))
        self.assertIn("2 个线程在等 CPU", judged(body)["headline"])
        self.assertIn("2 个线程在等 CPU", area(body, "schedule")["line"])

    def test_short_memory_is_bad_and_named_in_the_headline(self):
        body = snapshot(runtime=machine(free=5))
        self.assertEqual(area(body, "memory")["state"], "bad")
        self.assertEqual(judged(body)["state"], "bad")
        self.assertIn("内存不足", judged(body)["headline"])

    def test_an_area_is_watched_when_a_finding_of_it_is_open(self):
        body = snapshot({"sync.mutex.wait_ns": (90e6, 0), "sync.rwlock.wait_ns": (0, 0)})
        locks = area(body, "locks")
        self.assertEqual(locks["state"], "watch")
        self.assertEqual(locks["findings"], ["saturation.lock_wait"])
        self.assertEqual(judged(body)["state"], "watch")

    def test_being_uneven_is_told_but_is_no_fault(self):
        body = snapshot(busy=(0.0, 80.0))
        self.assertEqual(area(body, "cpu")["findings"], ["utilization.busy_imbalance"])
        self.assertEqual(area(body, "cpu")["state"], "ok")

    def test_an_area_whose_counters_the_kernel_lacks_is_unknown(self):
        self.assertEqual(area(snapshot(), "locks")["state"], "unknown")

    def test_every_area_says_what_it_is(self):
        for item in judged(snapshot())["areas"]:
            with self.subTest(item["key"]):
                self.assertTrue(item["title"] and item["line"] and item["meaning"])


def declared_counters():
    """(name, how often its source names it again) of each counter of the kernel."""
    for source in (ROOT / "kernel").rglob("*.cpp"):
        if "tests" not in source.parts:
            code = re.sub(r"//[^\n]*", "", source.read_text("utf-8"))
            for symbol, name in re.findall(
                    r'^\s*GKTL_COUNTER\w*\(\s*(\w+),\s*"([^"]+)"', code, re.M):
                yield name, len(re.findall(rf"\b{symbol}\b", code)) - 1


class Explained(unittest.TestCase):
    def test_every_counter_of_the_kernel_has_a_name_and_a_meaning(self):
        declared = {name for name, _ in declared_counters()}
        self.assertGreater(len(declared), 50)
        self.assertEqual(declared - set(explain.COUNTERS), set())

    def test_no_counter_of_the_kernel_is_declared_and_left_at_zero(self):
        self.assertEqual([name for name, uses in declared_counters() if uses == 0], [])

    def test_every_metric_and_total_has_a_meaning(self):
        self.assertEqual({metric.title for metric in catalogue.METRICS}, set(explain.METRICS))
        self.assertEqual({title for title, _ in catalogue.TOTALS}, set(explain.TOTALS))


class Guest:
    """A console whose shell answers each line with |says| of it, after |takes|.
    With |hangs|, a line gets no prompt until answer()."""

    def __init__(self, directory: Path, says=lambda line: "x: passed", takes=0.0, hangs=False):
        self.log = directory / "log"
        self.log.write_text("--- end ---\nours> ")
        self.typed: list[str] = []
        self.says, self.takes, self.hangs = says, takes, hangs

    def console(self) -> console.Console:
        return console.Console(None, self.log, send=self.send, poll=0.001)

    def send(self, line: str) -> None:
        self.typed.append(line)
        time.sleep(self.takes)
        self.write(f"{line}\r\n")
        if not self.hangs:
            self.answer(line)

    def answer(self, line: str) -> None:
        self.write(f"{self.says(line)}\r\nours> [12 cpu1 info] object: process 'x' destroyed\r\n")

    def write(self, text: str) -> None:
        with self.log.open("a") as log:
            log.write(text)


class Case(unittest.TestCase):
    def setUp(self):
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        self.directory = Path(directory.name)


class Line(Case):
    """One line at the shell, from typing it to the next prompt."""

    def test_it_returns_what_was_said_before_the_next_prompt(self):
        said = Guest(self.directory).console().run("x", 5)
        self.assertEqual(said, "x\r\nx: passed\r")

    def test_the_prompts_words_inside_a_line_are_no_prompt(self):
        guest = Guest(self.directory, says=lambda line: "a script says ours> here\nx: over")
        self.assertIn("x: over", guest.console().run("x", 5))

    def test_a_line_that_outlasts_the_patience_keeps_the_next_one_waiting(self):
        guest = Guest(self.directory, hangs=True)
        line = guest.console()
        with self.assertRaises(console.Overdue):
            line.run("slow", 0.02)
        with self.assertRaises(console.Busy):
            line.run("next", 0.02)
        self.assertEqual(guest.typed, ["slow"])
        # Its prompt answers it, and not the line typed after it.
        guest.answer("slow")
        guest.hangs, guest.says = False, lambda line: "from next"
        self.assertIn("from next", line.run("next", 5))

    def test_a_line_the_shell_would_not_take_is_refused(self):
        for bad in ("", "x; y", "x > y", "x &", "x\ny", "x" * 128, " ".join("x" * 17)):
            with self.subTest(bad), self.assertRaises(ValueError):
                console.fitting(bad)
        self.assertEqual(console.fitting("grep  -c a+b /x_y/1.z,2 bs=1M "), "grep -c a+b /x_y/1.z,2 bs=1M")


DATA = programs.INPUT


class Programs(Case):
    def runner(self, guest, carried=("syscall_contract", "sort", "dd")):
        return programs.Runner(guest.console(), set(carried))

    def ran(self, runner, **payload):
        payload = {"program": "syscall_contract", **payload}
        code, body = runner.start(payload)
        self.assertEqual(code, 202, body)
        runner.wait(10)
        return runner.status()["runs"][payload["program"]]

    def test_only_programs_the_image_carries_are_offered(self):
        offered = self.runner(Guest(self.directory), {"syscall_contract"}).status()["programs"]
        self.assertEqual([item["name"] for item in offered], ["syscall_contract"])
        self.assertTrue(offered[0]["about"])

    def test_every_default_line_is_one_the_shell_takes_even_when_sampled(self):
        for program in programs.PROGRAMS:
            with self.subTest(program.name):
                line = console.fitting(f"{program.name} {program.arguments}")
                profiler.validate_capture_request({"mode": "exec", "seconds": 30, "command": line,
                                                   "period_us": program.period_us})

    def test_every_program_is_one_that_is_built(self):
        named = "\n".join(path.read_text("utf-8") for folder in ("system", "examples")
                          for path in (ROOT / folder).rglob("BUILD.gn"))
        for program in programs.PROGRAMS:
            with self.subTest(program.name):
                self.assertIn(f'"{program.name}"', named)

    def test_a_run_says_how_it_went_and_what_was_printed(self):
        guest = Guest(self.directory, says=lambda line: "[7 cpu0 info] object: x\r\nsort: 8 lines")
        run = self.ran(self.runner(guest), program="sort", arguments="-n  /boot/a")
        self.assertEqual(guest.typed, ["sort -n /boot/a"])
        self.assertEqual((run["state"], run["line"], run["output"], run["error"]),
                         ("passed", "sort -n /boot/a", ["sort: 8 lines"], None))
        self.assertGreaterEqual(run["ended"], run["began"])

    def test_only_the_last_lines_are_kept(self):
        guest = Guest(self.directory, says=lambda line: "\n".join(map(str, range(50))))
        output = self.ran(self.runner(guest))["output"]
        self.assertEqual((len(output), output[-1]), (programs.LINES_KEPT, "49"))

    def test_a_program_that_fails_says_what_the_shell_said(self):
        for said in ("shell: syscall_contract exited with 1", "shell: launch failed: NotFound"):
            with self.subTest(said):
                run = self.ran(self.runner(Guest(self.directory, says=lambda line: f"why\n{said}")))
                self.assertEqual((run["state"], run["error"], run["output"]),
                                 ("failed", said.removeprefix("shell: "), ["why"]))

    def test_one_line_runs_at_a_time(self):
        guest = Guest(self.directory, takes=0.2)
        runner = self.runner(guest)
        runner.start({"program": "syscall_contract"})
        self.assertEqual(runner.status()["runs"]["syscall_contract"]["state"], "running")
        self.assertEqual(runner.start({"program": "sort"})[0], 409)
        runner.wait(10)
        self.assertEqual(runner.start({"program": "syscall_contract"})[0], 202)
        runner.wait(10)

    def test_what_is_not_offered_or_no_plain_words_is_refused(self):
        guest = Guest(self.directory)
        for payload in ({"program": "nosuch"}, {"program": "x; rm"}, {}, {"program": ["sort"]},
                        {"program": "sort", "arguments": "/a; rm /b"},
                        {"program": "sort", "arguments": "/a &"},
                        {"program": "sort", "arguments": 3},
                        {"program": "sort", "arguments": "x" * 200}):
            with self.subTest(payload):
                self.assertEqual(self.runner(guest).start(payload)[0], 400)
        self.assertEqual(guest.typed, [])

    def test_a_file_to_read_is_made_when_the_guest_has_none(self):
        def says(line):
            return "dd: reading in= failed: NotFound\nshell: dd exited with 1" \
                if line == programs.PROBE else "over"
        guest = Guest(self.directory, says=says)
        run = self.ran(self.runner(guest), program="sort", arguments=f"-j 4 {DATA} /vfs/tmp/b")
        self.assertEqual(guest.typed, [programs.PROBE, programs.MAKE, f"sort -j 4 {DATA} /vfs/tmp/b"])
        self.assertEqual((run["state"], run["output"]), ("passed", ["over"]))

    def test_a_file_that_is_there_is_left_as_it_is(self):
        guest = Guest(self.directory)
        self.ran(self.runner(guest), program="dd", arguments=f"in={DATA} out=null")
        self.assertEqual(guest.typed, [programs.PROBE, f"dd in={DATA} out=null"])

    def test_a_line_that_reads_no_such_file_makes_none(self):
        guest = Guest(self.directory)
        self.ran(self.runner(guest), program="dd", arguments=f"in=lines out={DATA}")
        self.ran(self.runner(guest), program="sort", arguments="/boot/a")
        self.assertEqual(guest.typed, [f"dd in=lines out={DATA}", "sort /boot/a"])

    def test_a_file_that_cannot_be_made_fails_the_run(self):
        def says(line):
            return "failed: NotFound" if line == programs.PROBE \
                else "dd: writing out= failed: NoSpace\nshell: dd exited with 1"
        guest = Guest(self.directory, says=says)
        run = self.ran(self.runner(guest), program="sort", arguments=DATA)
        self.assertEqual(run["state"], "failed")
        self.assertIn("dd exited with 1", run["error"])
        self.assertEqual(guest.typed, [programs.PROBE, programs.MAKE])

    def test_a_console_someone_else_types_at_is_left_alone(self):
        pipe = self.directory / "console"
        pipe.touch()
        log = self.directory / "log"
        log.write_text("ours> ")
        runner = programs.Runner(console.Console(pipe, log), {"syscall_contract"})
        with console.Console(pipe, log).held():
            run = self.ran(runner)
        self.assertEqual(run["state"], "failed")
        self.assertIn("占用", run["error"])
        self.assertEqual(pipe.read_bytes(), b"")

    def test_an_image_without_a_console_offers_nothing_to_run(self):
        runner = programs.Runner(console.Console(None, None), {"syscall_contract"})
        self.assertFalse(runner.status()["can_run"])
        self.assertEqual(runner.start({"program": "syscall_contract"})[0], 400)

    def test_the_programs_of_an_image_are_those_its_debug_list_names(self):
        listed = self.directory / "kernel.debug.json"
        listed.write_text(json.dumps([{"debug": "user-x86/obj/a/syscall_contract", "environment": "user"},
                                      {"debug": "kernel/vmours", "environment": "kernel"}, {}]))
        self.assertEqual(programs.carried_by(listed), {"syscall_contract"})
        self.assertEqual(programs.carried_by(self.directory / "none"), set())


class Sampled(Case):
    """A program run under the guest's profiler."""

    DUMP = "PROF_BEGIN\nPROF1 11\nSAMPB BB\nPROF_END"

    def sampled(self, guest, folded="pid 0;tid 2;idle 60\npid 7;tid 8;a [user] 30\npid 7;tid 8;b [user] 10\n",
                **payload):
        prof = profiler.Profiler(console=guest.console(), fold_runner=lambda dump: (folded, {}))
        code, body = prof.start_capture({"mode": "exec", "seconds": 5, "command": f"sort {DATA}", **payload})
        self.assertEqual(code, 202, body)
        prof.wait_idle(5)
        return prof.status()

    def test_it_has_a_file_to_read_before_the_sampling_begins(self):
        guest = Guest(self.directory, says=lambda line: "failed: NotFound" if line == programs.PROBE
                      else self.DUMP if line.startswith("profile ") else "over")
        self.assertEqual(self.sampled(guest)["state"], "ready")
        self.assertEqual(guest.typed[:2], [programs.PROBE, programs.MAKE])
        self.assertTrue(guest.typed[2].endswith(f"--exec sort {DATA}"))

    def test_the_history_names_the_program_and_its_hottest_functions(self):
        one, = self.sampled(Guest(self.directory, says=lambda line: self.DUMP))["history"]
        self.assertEqual(one["program"], "sort")
        # Of the samples that found something running, not of all.
        self.assertEqual([(hot["short"], hot["pct"]) for hot in one["hot"]], [("a", 75.0), ("b", 25.0)])
        self.assertEqual(one["busy_samples"], 40)

    def test_the_history_has_what_the_program_itself_printed(self):
        # The profiler prints its samples after it, and does not say how it ended.
        says = "a: reading /none failed: NotFound\n[12 cpu0 info] gone\n" + self.DUMP + "\nprofile: 1 samples"
        before = time.time()
        one, = self.sampled(Guest(self.directory, says=lambda line: says))["history"]
        self.assertEqual(one["line"], f"sort {DATA}")
        self.assertEqual(one["output"], ["a: reading /none failed: NotFound"])
        self.assertGreaterEqual(one["ended"], before)

    def test_sampling_the_machine_names_no_program(self):
        one, = self.sampled(Guest(self.directory, says=lambda line: self.DUMP), mode="watch")["history"]
        self.assertIsNone(one["program"])

    def captured(self, metas, **payload):
        """The lines typed when the captures come with |metas|, one after another."""
        guest = Guest(self.directory, says=lambda line: self.DUMP)
        left = iter(metas)
        prof = profiler.Profiler(console=guest.console(),
                                 fold_runner=lambda dump: ("pid 7;tid 8;a [user] 1\n", next(left)))
        prof.start_capture({"mode": "exec", "seconds": 5, "command": "sort /boot/a",
                            "period_us": 1000, **payload})
        prof.wait_idle(5)
        return prof.status(), [int(line.split()[6]) for line in guest.typed]

    def test_samples_lost_at_the_end_of_a_program_are_taken_again_further_apart(self):
        # The guest keeps the first ones and drops the rest, so they show its start alone.
        status, periods = self.captured([{"samples": 2048, "dropped": 2048}, {"samples": 1700, "dropped": 0}])
        self.assertEqual(status["state"], "ready")
        self.assertEqual(periods[0], 1000)
        self.assertGreater(periods[1], 2000)
        self.assertLess(periods[1], 3000)
        self.assertEqual([one["dropped"] for one in status["history"]], [0])

    def test_a_few_lost_samples_are_let_go(self):
        self.assertEqual(self.captured([{"samples": 2000, "dropped": 40}])[1], [1000])

    def test_a_program_is_not_run_a_third_time(self):
        status, periods = self.captured([{"samples": 2048, "dropped": 2048}] * 2)
        self.assertEqual(len(periods), 2)
        self.assertEqual(status["history"][0]["drop_rate_pct"], 50.0)

    def test_a_look_at_the_machine_is_taken_once(self):
        self.assertEqual(self.captured([{"samples": 2048, "dropped": 2048}], mode="watch")[1], [1000])

    def test_a_line_too_long_for_the_shell_is_refused(self):
        prof = profiler.Profiler(console=Guest(self.directory).console(), fold_runner=lambda dump: ("", {}))
        code, _ = prof.start_capture({"mode": "exec", "command": "sort " + "x" * 100})
        self.assertEqual(code, 400)


class Page(unittest.TestCase):
    def setUp(self):
        class Still:
            @staticmethod
            def snapshot():
                return {"schema": 1}

        self.server = serve.server(Still(), port=0)
        self.addCleanup(self.server.server_close)
        threading.Thread(target=self.server.serve_forever, daemon=True).start()
        self.addCleanup(self.server.shutdown)
        self.base = f"http://127.0.0.1:{self.server.server_address[1]}"

    def test_the_built_page_and_nothing_beside_it_is_served(self):
        for path, kind in (("/", "text/html"), ("/app.js", "text/javascript"),
                           ("/app.css", "text/css")):
            with self.subTest(path), urllib.request.urlopen(self.base + path) as answer:
                self.assertTrue(answer.headers["Content-Type"].startswith(kind))
                self.assertEqual(answer.headers["Cache-Control"], "no-store")
                self.assertTrue(answer.read())
        for path in ("/SOURCES.json", "/../serve.py", "/index.html", "/web/package.json"):
            with self.subTest(path), self.assertRaises(urllib.error.HTTPError) as refused:
                urllib.request.urlopen(self.base + path)
            self.assertEqual(refused.exception.code, 404)

    def test_the_page_asks_for_no_file_the_server_lacks(self):
        page = (MONITOR / "dist/index.html").read_text("utf-8")
        asked = set(re.findall(r'(?:src|href)="(/[^"]*)"', page))
        self.assertEqual(asked, {"/app.js", "/app.css"})

    def test_another_sites_page_cannot_type_at_the_guest(self):
        def post(origin):
            request = urllib.request.Request(self.base + "/run", data=b"{}", method="POST",
                                             headers={"Origin": origin} if origin else {})
            with self.assertRaises(urllib.error.HTTPError) as refused:
                urllib.request.urlopen(request)
            return refused.exception.code
        self.assertEqual(post("http://evil.example"), 403)
        self.assertEqual(post(self.base), 400)
        self.assertEqual(post(None), 400)

    def test_the_built_page_is_that_of_the_sources(self):
        web = MONITOR / "web"
        built = json.loads((MONITOR / "dist/SOURCES.json").read_text("utf-8"))
        files = [web / name for name in ("index.html", "package.json", "package-lock.json",
                                         "tsconfig.json", "vite.config.ts")]
        files += [path for path in (web / "src").rglob("*")
                  if re.search(r"\.(html|json|tsx?|css)$", path.name)
                  and not path.name.endswith(".test.ts")]
        now = {path.relative_to(web).as_posix(): hashlib.sha256(path.read_bytes()).hexdigest()
               for path in files}
        self.assertEqual(now, built, "run `npm ci && npm run build` in tools/ours/monitor/web")


if __name__ == "__main__":
    with contextlib.suppress(KeyboardInterrupt):
        unittest.main()
