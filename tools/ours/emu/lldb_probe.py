"""Runs inside lldb (`command script import` of this file): attaches to a kernel
held at its reset vector by QEMU's gdbstub, runs it from stop to stop, runs the
commands asked for at each and writes what they printed. emu/gdb_session.py
starts it; OURS_PROBE_REQUEST names the JSON file that says what to do.

A stop is its breakpoints and its commands, and maybe a line to type into the
kernel shell once the breakpoints are set. With no breakpoints it is the end of
the boot, which the file `booted` announces, or of that line, which `done` does.
A command with `{cpu}` in it runs once for every vCPU.
"""
import json
import os
import threading
import time

import lldb

GRACE = 10.0   # seconds after the end a breakpoint may still be hit
SETTLE = 1.0   # seconds after the end for threads to go to sleep


def __lldb_init_module(debugger, _internal):
    with open(os.environ["OURS_PROBE_REQUEST"], encoding="utf-8") as file:
        request = json.load(file)
    report = {"vcpus": 0, "stops": []}
    try:
        probe(debugger, request, report)
    except Failed as why:
        report["error"] = str(why)
    with open(request["result"], "w", encoding="utf-8") as file:
        json.dump(report, file)


class Failed(Exception):
    pass


def probe(debugger, request, report):
    interpreter = debugger.GetCommandInterpreter()

    def run(command):
        result = lldb.SBCommandReturnObject()
        interpreter.HandleCommand(command, result)
        text = (result.GetOutput() or "") + (result.GetError() or "")
        return command, result.Succeeded(), text

    def must(command):
        _, succeeded, text = run(command)
        if not succeeded:
            raise Failed(f"{command}: {text.strip()}")

    debugger.SetAsync(False)
    must(f"command script import {request['script']}")
    must(f"target create {request['elf']}")
    must(f"target modules load --file {os.path.basename(request['elf'])} --slide {request['slide']}")
    must(f"gdb-remote 127.0.0.1:{request['port']}")
    target = debugger.GetSelectedTarget()
    process = target.GetProcess()
    report["vcpus"] = process.GetNumThreads()

    for stop in request["stops"]:
        target.DeleteAllBreakpoints()
        for place in stop["breaks"]:
            before = target.GetNumBreakpoints()
            run(f"b {place}")
            if (target.GetNumBreakpoints() == before
                    or target.GetBreakpointAtIndex(before).GetNumLocations() == 0):
                raise Failed(f"nothing in the kernel is at `{place}`")
        if "type" in stop:
            # Asked for only now, with the breakpoints in: the line is read
            # once the kernel runs again.
            with open(request["ask"] + ".new", "w", encoding="utf-8") as file:
                file.write(stop["type"])
            os.replace(request["ask"] + ".new", request["ask"])
        reached, why = resume(process, request, stop)
        commands = stop["commands"] if reached else ["thread backtrace all"]
        runs = [run(each) for command in commands for each in
                ([command.replace("{cpu}", str(cpu)) for cpu in range(report["vcpus"])]
                 if "{cpu}" in command else [command])]
        report["stops"].append({"reached": reached, "why": why, "runs": runs})
        if not reached:
            break
    run("process kill")


def resume(process, request, stop):
    """Continues and waits for the stop asked for: (reached, what stopped it).

    The wait is `continue` itself, in synchronous mode: the lldb driver takes
    every event off the debugger's listener, so a script cannot wait for one.
    A thread beside it interrupts a kernel that is not going to stop by itself.
    """
    breaks, typed = stop["breaks"], stop.get("type")
    over = request["done"] if typed else request["booted"]
    stopped, ended, interrupted = threading.Event(), [], []

    def watch():
        started = time.monotonic()
        while not stopped.wait(0.2):
            now = time.monotonic()
            if not ended and os.path.exists(over):
                ended.append(now)
            waited = ended and now - ended[0] >= (GRACE if breaks else SETTLE)
            if waited or now - started >= request["timeout"]:
                interrupted.append(now)
                process.SendAsyncInterrupt()
                return

    watcher = threading.Thread(target=watch, daemon=True)
    watcher.start()
    process.Continue()
    stopped.set()
    watcher.join()
    if process.GetState() != lldb.eStateStopped:
        raise Failed("QEMU went away while the kernel ran")

    if not interrupted:
        for thread in process:
            if thread.GetStopReason() == lldb.eStopReasonBreakpoint:
                process.SetSelectedThread(thread)
                return bool(breaks), thread.GetStopDescription(200)
        return False, process.GetSelectedThread().GetStopDescription(200)
    within = f"within {request['timeout']:.0f}s"
    if breaks:
        return False, "never hit" if ended else f"not hit {within}"
    what = f"`{typed}`" if typed else "the boot"
    if ended:
        return True, f"the end of {what}"
    return False, f"{what} did not {'finish' if typed else 'end'} {within}"
