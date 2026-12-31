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


class Explained(unittest.TestCase):
    def test_every_counter_of_the_kernel_has_a_name_and_a_meaning(self):
        declared = set()
        for source in (ROOT / "kernel").rglob("*.cpp"):
            if "tests" not in source.parts:
                declared.update(re.findall(
                    r'^\s*GKTL_COUNTER\w*\(\s*\w+,\s*"([^"]+)"', source.read_text("utf-8"), re.M))
        self.assertGreater(len(declared), 50)
        self.assertEqual(declared - set(explain.COUNTERS), set())

    def test_every_metric_and_total_has_a_meaning(self):
        self.assertEqual({metric.title for metric in catalogue.METRICS}, set(explain.METRICS))
        self.assertEqual({title for title, _ in catalogue.TOTALS}, set(explain.TOTALS))


class Guest:
    """A console whose shell answers each line with |says|, after |takes|."""

    def __init__(self, directory: Path, says="x: passed", takes=0.0):
        self.log = directory / "log"
        self.log.write_text("--- end ---\nours> ")
        self.typed: list[str] = []
        self.says, self.takes = says, takes

    def console(self) -> console.Console:
        return console.Console(None, self.log, send=self.send)

    def send(self, line: str) -> None:
        self.typed.append(line)
        time.sleep(self.takes)
        with self.log.open("a") as log:
            log.write(f"{line}\r\n{self.says}\r\nours> ")


class Programs(unittest.TestCase):
    def setUp(self):
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        self.directory = Path(directory.name)

    def runner(self, guest, carried=("syscall_contract",), clock=time.monotonic):
        return programs.Runner(guest.console(), set(carried), clock=clock, poll=0.001)

    def ran(self, runner, seconds=1, name="syscall_contract"):
        code, body = runner.start({"program": name, "seconds": seconds})
        self.assertEqual(code, 202, body)
        runner.wait(10)
        return runner.status()["runs"][-1]

    def test_only_programs_the_image_carries_are_offered(self):
        offered = self.runner(Guest(self.directory)).status()["programs"]
        self.assertEqual([item["name"] for item in offered], ["syscall_contract"])
        self.assertTrue(offered[0]["about"])

    def test_a_program_is_run_again_until_its_seconds_are_over(self):
        guest = Guest(self.directory, takes=0.05)
        before = time.monotonic()
        run = self.ran(self.runner(guest))
        self.assertGreater(run["times"], 2)
        self.assertEqual(guest.typed, ["syscall_contract"] * run["times"])
        self.assertGreaterEqual(run["began"], before)
        self.assertGreaterEqual(run["ended"] - run["began"], 1.0)
        self.assertIsNone(run["error"])

    def test_a_program_that_fails_ends_the_run_with_what_the_shell_said(self):
        guest = Guest(self.directory, says="shell: syscall_contract exited with 1")
        run = self.ran(self.runner(guest))
        self.assertEqual(run["times"], 1)
        self.assertIn("exited with 1", run["error"])

    def test_the_run_in_progress_has_no_end(self):
        guest = Guest(self.directory, takes=0.2)
        runner = self.runner(guest)
        runner.start({"program": "syscall_contract", "seconds": 1})
        self.assertIsNone(runner.status()["runs"][-1]["ended"])
        self.assertEqual(runner.start({"program": "syscall_contract", "seconds": 1})[0], 409)
        runner.wait(10)

    def test_what_is_no_offered_program_or_no_time_is_refused(self):
        guest = Guest(self.directory)
        for payload in ({"program": "nosuch", "seconds": 1}, {"program": "x; rm", "seconds": 1},
                        {"program": "syscall_contract", "seconds": 0},
                        {"program": "syscall_contract", "seconds": 61},
                        {"program": "syscall_contract", "seconds": True}, {}):
            with self.subTest(payload):
                self.assertEqual(self.runner(guest).start(payload)[0], 400)
        self.assertEqual(guest.typed, [])

    def test_a_console_someone_else_types_at_is_left_alone(self):
        pipe = self.directory / "console"
        pipe.touch()
        log = self.directory / "log"
        log.write_text("ours> ")
        runner = programs.Runner(console.Console(pipe, log), {"syscall_contract"}, poll=0.001)
        with console.Console(pipe, log).held():
            run = self.ran(runner)
        self.assertIn("占用", run["error"])
        self.assertEqual(pipe.read_bytes(), b"")

    def test_an_image_without_a_console_offers_nothing_to_run(self):
        runner = programs.Runner(console.Console(None, None), {"syscall_contract"})
        self.assertFalse(runner.status()["can_run"])
        self.assertEqual(runner.start({"program": "syscall_contract", "seconds": 1})[0], 400)

    def test_the_programs_of_an_image_are_those_its_debug_list_names(self):
        listed = self.directory / "kernel.debug.json"
        listed.write_text(json.dumps([{"debug": "user-x86/obj/a/syscall_contract", "environment": "user"},
                                      {"debug": "kernel/vmours", "environment": "kernel"}, {}]))
        self.assertEqual(programs.carried_by(listed), {"syscall_contract"})
        self.assertEqual(programs.carried_by(self.directory / "none"), set())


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
