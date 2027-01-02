#!/usr/bin/env python3
"""The emulators, in the manner of Fuchsia's `ffx emu`.

    ./ours emu start [--name N] [--image dbg|rel] [--out DIR] [-s SECONDS] [--gui]
        boots in the background and returns once the shell has finished
    ./ours emu start --console    the serial line on this terminal
    ./ours emu console [NAME]     type at one that runs in the background;
                                  Ctrl-] detaches and leaves it running
    ./ours emu start --debug [product arch switchset]
        halted at the first instruction with the gdbstub open (`./ours debug`)
    ./ours emu list               every worktree's, running and queued
    ./ours emu show NAME
    ./ours emu stop [NAME] [--all]
    ./ours emu add-disk ...       hot-plug a disk (emu/device.py)

`start` gives the machine a QMP socket, which `show` names and `./ours monitor`
reads it through.

What follows `--` after `start` goes to QEMU. The variables of `./ours qemu`
(IMAGE, SMP, MEM, DISK and the others) pass through. An emulator holds one of
the machine's QEMU slots until it ends, and the kernel never exits by itself:
stop what you start.
"""
from __future__ import annotations

from ours.emu import device as qemu_device
from ours.emu import debug as qemu_debug
from ours import ROOT, command
from ours.emu import attach
import argparse
import os
import re
import signal
import subprocess
import sys
import time
import uuid
from pathlib import Path

from ours.emu import instances as emu_instances
from ours.common import host_gate
from ours.test import profiles
from ours.emu.logdir import log_directory
from ours.test.serial_log import END_MARKER, IMAGES

LAUNCHER = command("run", "qemu")
NAME = re.compile(r"[A-Za-z0-9][A-Za-z0-9._-]*")


def boot_env(args: argparse.Namespace) -> tuple[dict, Path]:
    env = dict(os.environ)
    out = Path(args.out or env.get("OUT") or ROOT / "out/bringup.x86")
    out = (ROOT / out).resolve()
    if args.profile:
        declared = profiles.load(ROOT)
        profile = declared.get(args.profile)
        env.update((name.upper(), str(value)) for name, value in profile.machine.items())
        out = declared.build_dir(out, profile.gn_args)
    if args.out or args.image or args.profile:
        env["OUT"] = str(out)
        env["IMAGE"] = str(out / IMAGES[args.image or "rel"])
    if args.gui:
        env["GUI"] = "1"
    if args.name:
        env["OURS_EMU_NAME"] = args.name
    return env, out


def serve_qmp(env: dict) -> None:
    """Gives the machine of |env| a QMP socket, for `./ours monitor` to read it
    through, unless the caller named one."""
    if env.get("QMP"):
        return
    path = host_gate.directory() / "qmp" / f"{uuid.uuid4().hex[:12]}.sock"
    # A Unix socket's address holds 103 bytes, and QEMU does not boot on a
    # longer one.
    if len(os.fsencode(path)) > 103:
        print(f"emu: no QMP socket, the path is too long: {path}", file=sys.stderr)
        return
    path.parent.mkdir(parents=True, exist_ok=True)
    env["QMP"] = str(path)


def console(args: argparse.Namespace, qemu_args: list[str]) -> int:
    env, _ = boot_env(args)
    env["OURS_EMU_WHAT"] = "emu start --console"
    serve_qmp(env)
    sys.stdout.flush()
    os.execve(LAUNCHER[0], [*LAUNCHER, *qemu_args], env)


def start(args: argparse.Namespace, qemu_args: list[str]) -> int:
    name = args.name or ROOT.name
    if not NAME.fullmatch(name):
        print(f"emu: a name is letters, digits, '.', '_' and '-', not {name!r}", file=sys.stderr)
        return 2
    if any(i["name"] == name for i in emu_instances.instances()):
        print(f"emu: {name} is already there; stop it, or give another --name", file=sys.stderr)
        return 1
    args.name = name
    env, out = boot_env(args)
    logdir = log_directory("ours-emu", out)
    logdir.mkdir(parents=True, exist_ok=True)
    log = logdir / f"{name}.log"

    # The slot is taken here, so that the wait for it is not part of the
    # startup timeout.
    slots = emu_instances.acquire()
    env = emu_instances.child_env(env, slots, log=log)
    env["OURS_EMU_WHAT"] = f"emu start --name {name}"
    env["WORK"] = str(logdir / f"esp-{name}")
    # What `emu console` types into; QEMU reads it as its input (emu/attach.py).
    pipe = logdir / f"{name}.console"
    pipe.unlink(missing_ok=True)
    os.mkfifo(pipe, 0o600)
    env["OURS_EMU_CONSOLE"] = str(pipe)
    serve_qmp(env)
    with open(log, "wb") as serial:
        proc = subprocess.Popen([*LAUNCHER, *qemu_args], cwd=ROOT, env=env,
                                stdin=subprocess.DEVNULL, stdout=serial, stderr=subprocess.STDOUT,
                                start_new_session=True,
                                pass_fds=[slot.fileno() for slot in slots])
    for slot in slots:
        slot.close()

    deadline = time.monotonic() + args.startup_timeout
    while args.startup_timeout > 0:
        ended = proc.poll() is not None
        if END_MARKER in log.read_text(errors="replace"):
            break
        if ended:
            tail = log.read_text(errors="replace").splitlines()[-15:]
            print("\n".join(tail))
            print(f"emu: {name} exited with {proc.returncode} while booting; log {log}",
                  file=sys.stderr)
            return 1
        if time.monotonic() >= deadline:
            print(f"emu: {name} has not finished booting in {args.startup_timeout:.0f}s and is "
                  f"still running; `./ours emu console {name}` attaches and "
                  f"`./ours emu stop {name}` ends it. log {log}", file=sys.stderr)
            return 1
        time.sleep(0.1)
    print(f"{name}: started, pid {proc.pid}, log {log}")
    print(f"`./ours emu console {name}` types at it")
    return 0


def age(seconds: float) -> str:
    minutes, seconds = divmod(int(seconds), 60)
    return f"{minutes}m{seconds:02d}s" if minutes else f"{seconds}s"


def line(instance: dict) -> str:
    state = f"[{instance['state'].capitalize()}]"
    return (f"{state:<10} {instance['name']:<20} {Path(instance['tree']).name:<28} "
            f"{age(time.time() - instance['started']):>7}  {instance['what']}")


def listing() -> int:
    found = emu_instances.instances()
    if not found:
        print("no emulators")
        return 0
    for instance in sorted(found, key=lambda i: (i["state"], i["started"])):
        print(line(instance))
    return 0


def show(name: str) -> int:
    instance = one_of(name)
    if instance is None:
        return 1
    for key, value in instance.items():
        if value is not None:
            print(f"{key:<8} {age(time.time() - value) + ' ago' if key == 'started' else value}")
    return 0


def end(instance: dict) -> None:
    for signum, grace in ((signal.SIGTERM, 5.0), (signal.SIGKILL, 5.0)):
        try:
            os.kill(instance["pid"], signum)
        except ProcessLookupError:
            pass
        deadline = time.monotonic() + grace
        while time.monotonic() < deadline:
            if all(i["pid"] != instance["pid"] for i in emu_instances.instances()):
                print(f"stopped {instance['name']}")
                return
            time.sleep(0.05)
    print(f"emu: {instance['name']} (pid {instance['pid']}) did not end", file=sys.stderr)


def one_of(name: str | None) -> dict | None:
    """The emulator called |name|, or without a name the only one of this tree.
    None, having said why, when there is no such one."""
    found = emu_instances.instances()
    if name:
        for instance in found:
            if instance["name"] == name:
                return instance
        print(f"emu: no emulator called {name}", file=sys.stderr)
        return None
    # Only this tree's: the others are other sessions' runs.
    own = [i for i in found if i["tree"] == str(ROOT)]
    if len(own) == 1:
        return own[0]
    print(f"emu: {len(own)} emulators of this tree; name one", file=sys.stderr)
    for instance in own:
        print(line(instance), file=sys.stderr)
    return None


def stop(name: str | None, everything: bool) -> int:
    if everything and not name:
        targets = emu_instances.instances()
    else:
        instance = one_of(name)
        if instance is None:
            return 1
        targets = [instance]
    for instance in targets:
        end(instance)
    return 0


def main(argv: list[str]) -> int:
    if argv[:1] == ["add-disk"]:
        return qemu_device.main(argv[1:])
    qemu_args: list[str] = []
    if "--" in argv:
        at = argv.index("--")
        argv, qemu_args = argv[:at], argv[at + 1:]

    parser = argparse.ArgumentParser(prog="ours emu", description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    commands = parser.add_subparsers(dest="command", required=True)
    starting = commands.add_parser("start", help="boot an emulator")
    how = starting.add_mutually_exclusive_group()
    how.add_argument("--console", action="store_true", help="the serial line on this terminal")
    how.add_argument("--debug", action="store_true", help="halted, with the gdbstub open")
    starting.add_argument("--name", help="default: the worktree's directory name")
    starting.add_argument("--image", choices=sorted(IMAGES))
    starting.add_argument("--profile", metavar="NAME",
                          help="the machine and the build of a profile of build/profiles.json")
    starting.add_argument("--out", help="build directory (default: out/bringup.x86)")
    starting.add_argument("--gui", action="store_true", help="open a window")
    starting.add_argument("-s", "--startup-timeout", type=float, default=60,
                          help="seconds to wait for the boot to finish; 0: do not wait")
    commands.add_parser("list", help="the emulators running and queued")
    commands.add_parser("add-disk", help="hot-plug a disk")  # handled above, listed here
    typing = commands.add_parser("console", help="type at one running in the background")
    typing.add_argument("name", nargs="?")
    showing = commands.add_parser("show", help="one emulator's details")
    showing.add_argument("name")
    stopping = commands.add_parser("stop", help="end an emulator")
    stopping.add_argument("name", nargs="?")
    stopping.add_argument("--all", action="store_true", help="every worktree's")

    args, extra = parser.parse_known_args(argv)
    if args.command == "start" and args.profile:
        if args.debug:
            parser.error("--debug takes no --profile")
        try:
            profile = profiles.load(ROOT).get(args.profile)
        except profiles.ProfileError as error:
            parser.error(str(error))
        if not profile.boots:
            parser.error(f"profile {profile.name} boots nothing")
        out = boot_env(args)[1]
        if not (out / IMAGES[args.image or "rel"]).is_file():
            parser.error(f"{out} is not built; ./ours test --profile {profile.name} builds it")
    if args.command == "start" and args.debug:
        return qemu_debug.main(extra)
    if extra:
        parser.error(f"unrecognized arguments: {' '.join(extra)}")
    if args.command == "start":
        return (console if args.console else start)(args, qemu_args)
    if args.command == "list":
        return listing()
    if args.command == "show":
        return show(args.name)
    if args.command == "console":
        instance = one_of(args.name)
        return 1 if instance is None else attach.attach(instance)
    return stop(args.name, args.all)

