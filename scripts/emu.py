#!/usr/bin/env python3
"""The emulators, in the manner of Fuchsia's `ffx emu`.

    ./ours emu start [--name N] [--image dbg|rel] [--out DIR] [-s SECONDS] [--gui]
        boots in the background and returns once the shell has finished
    ./ours emu start --console    the serial line on this terminal
    ./ours emu start --debug [product arch switchset]
        halted at the first instruction with the gdbstub open (qemu_debug.py)
    ./ours emu list               every worktree's, running and queued
    ./ours emu show NAME
    ./ours emu stop [NAME] [--all]
    ./ours emu add-disk ...       hot-plug a disk (qemu_device.py)

What follows `--` after `start` goes to QEMU. The variables of qemu_boot.py
(IMAGE, SMP, MEM, DISK and the others) pass through. An emulator holds one of
the machine's QEMU slots until it ends, and the kernel never exits by itself:
stop what you start.
"""
from __future__ import annotations

import argparse
import os
import re
import signal
import subprocess
import sys
import time
from pathlib import Path

import emu_instances
import profiles
from boot_logdir import log_directory
from kshell_run import END_MARKER, IMAGES

ROOT = Path(__file__).resolve().parent.parent
LAUNCHER = [sys.executable, str(ROOT / "scripts/qemu_boot.py")]
NAME = re.compile(r"[A-Za-z0-9][A-Za-z0-9._-]*")


def run_script(script: str, argv: list[str]) -> int:
    sys.stdout.flush()
    os.execv(sys.executable, [sys.executable, str(ROOT / "scripts" / script), *argv])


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


def console(args: argparse.Namespace, qemu_args: list[str]) -> int:
    env, _ = boot_env(args)
    env["OURS_EMU_WHAT"] = "emu start --console"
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
                  f"still running; `./ours emu stop {name}` ends it. log {log}", file=sys.stderr)
            return 1
        time.sleep(0.1)
    print(f"{name}: started, pid {proc.pid}, log {log}")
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
    for instance in emu_instances.instances():
        if instance["name"] == name:
            for key, value in instance.items():
                if value is not None:
                    print(f"{key:<8} {age(time.time() - value) + ' ago' if key == 'started' else value}")
            return 0
    print(f"emu: no emulator called {name}", file=sys.stderr)
    return 1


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


def stop(name: str | None, everything: bool) -> int:
    found = emu_instances.instances()
    if name:
        targets = [i for i in found if i["name"] == name]
        if not targets:
            print(f"emu: no emulator called {name}", file=sys.stderr)
            return 1
    elif everything:
        targets = found
    else:
        # Only this tree's: the others are other sessions' runs.
        targets = [i for i in found if i["tree"] == str(ROOT)]
        if len(targets) != 1:
            print(f"emu: {len(targets)} emulators of this tree; name one", file=sys.stderr)
            for instance in targets:
                print(line(instance), file=sys.stderr)
            return 1
    for instance in targets:
        end(instance)
    return 0


def main(argv: list[str]) -> int:
    if argv[:1] == ["add-disk"]:
        return run_script("qemu_device.py", argv[1:])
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
        return run_script("qemu_debug.py", extra)
    if extra:
        parser.error(f"unrecognized arguments: {' '.join(extra)}")
    if args.command == "start":
        return (console if args.console else start)(args, qemu_args)
    if args.command == "list":
        return listing()
    if args.command == "show":
        return show(args.name)
    return stop(args.name, args.all)


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
