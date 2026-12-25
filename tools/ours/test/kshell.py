"""`./ours ktest`: boot one dev image under QEMU, type kernel-shell commands
into it, and report what each one printed.

    ./ours ktest --out out/mine 'ktest sel=PmNode.*' 'log verb=show'

Only the dbg image (the default) has a kernel shell on COM1. The rel image's
belongs to the user shell (kernel.shell=false since the interactive user
shell), so --image rel reaches no kernel command. Nothing runs console commands
at boot, which is what this is for. The commands are typed once the boot is
over -- the user shell's closing "--- end ---" line -- one at a time, or
--delay seconds after it, for a command such as `lockup verb=status` whose
answer means more the longer the machine has run. The prompt is written a byte
at a time, outside the log's lock, so on the dbg image, whose other CPUs may
log meanwhile, its bytes can land between theirs: there a `ktest` summary is
the surer end, and a command that prints none may need a longer
--command-timeout.

How the console is driven is in test/console.py, and what each kind of command
must print in test/verdict.py. Environment variables such as SMP=1 pass
straight through to `./ours qemu`, as they do for `./ours test`.

A `ktest sel=death` command is the host's half of the death tests
(//kernel/lib/ktest's KTEST_DEATH): a death test's body is expected to panic
the kernel, so no boot can serve two of them. The command first reads the
death list off this boot's `ktest sel=list` -- its "ktest: DEATH Suite.Name"
lines -- and then starts a fresh image for each death test the filter
selects, one boot per test: it types that test's `ktest sel=death
filter=<name>` and judges the boot. An image with no death tests passes without
a reboot; a filter that selects none of the listed tests fails. Each boot's log
lands beside the first.

A command that ends the machine -- `crash`, or a lockup command that does --
has to be the last one.

Until the boot's end marker, and while a `ktest` or `lockup verb=spin cpu=all`
command runs, a console silent for --silence seconds (15 by default) is a hang,
and QEMU is sent `nmi` for a lockup report; after the marker a quiet console is
otherwise an idle machine. A hunt for an intermittent hang is a capped loop of
this command over the commands the hang was seen in, stopping at the first run
that fails: a run that hangs reports itself.

With --reboot, QEMU runs with REBOOT=1, so a guest reset reboots it instead
of ending it. A crash command, or a lockup command that ends the machine, on
an image with kernel.panic.reboot then resets the machine after its report,
and it passes only if the next boot logs the crash record the panic left,
with the panic's message as its first line ("crashlog: | <message>"), and
userboot reports the VMO it was handed ("userboot: the previous boot's crash
record: <message>"), within --boot-timeout.

--icount runs the guest's clock on the instructions it executes, one
nanosecond each, not on the host's time. A time the kernel measures is then a
count of instructions: the same on every run of one image and free of the
host's load, which a change of a few instructions needs to be seen. It counts
what every CPU executes, the idle ones included, so two images compare, and
one count is not the path's own (`./ours perf step-count` gives that). SMP=1
does not boot under it (the APIC timer calibration never ends).
"""

# macOS still ships Python 3.9 as python3; this keeps the annotations lazy.
from __future__ import annotations

import argparse
import os
import re
import time

from ours import ROOT
from ours.emu.logdir import log_directory
from ours.test.console import AFTER_VERDICT, Console, SETTLE, refusal
from ours.test.serial_log import END_MARKER, IMAGES, KTEST_END, PANIC_BANNER, PROMPT, SILENCE
from ours.test.verdict import (KTEST_DEATH_DONE, PANIC_SETTLE, ends_machine, is_ktest, judge,
                               judge_crash, judge_ktest_death, judge_ktest_list, judge_ktest_run,
                               judge_lockup, judge_recovery, judge_silence, ktest_count_varies,
                               ktest_death_filter, ktest_death_names, ktest_deaths,
                               ktest_filter_matches, ktest_listed, ktest_lists, ktest_runs_all,
                               ktest_summaries, lockup_end, show, stops_every_cpu)

ICOUNT = ("-icount", "shift=0,sleep=off")


def run_death_tests(console: Console, command: str, args, out, logdir) -> bool:
    """`ktest death`: the host's half. Reads the death list off this boot's
    `ktest list`, then starts a fresh image for each death test the filter
    selects -- the first panic ends the machine, so no boot can serve two --
    types that test's name and judges the boot. True when every death test
    ran and died; a body that returns, a hang, or a boot that never gets to
    the shell fails its test."""
    filter_text = ktest_death_filter(command)
    console.keep()
    console.type("ktest sel=list")
    listed = console.wait_for(re.compile(re.escape(PROMPT)),
                              time.monotonic() + args.command_timeout)
    list_lines = show("ktest list (death setup)", console.kept(), args.all)
    if not listed:
        print(f"{command}: FAIL, its setup `ktest list` did not return to the prompt "
              f"within {args.command_timeout:.0f}s")
        return False
    deaths = ktest_death_names(list_lines)
    # This boot only ever reads the list; the boots that follow are new.
    console.close()
    print(f"log: {console.log_path}")
    if not deaths:
        print(f"{command}: ok, no death tests are linked into this image")
        return True
    selection = [name for name in deaths if ktest_filter_matches(filter_text, name)]
    if not selection:
        print(f'{command}: FAIL, no death test matches "{filter_text}" among the {len(deaths)} '
              "listed")
        return False

    verdicts: list[bool] = []
    for name in selection:
        typed = f"ktest sel=death filter={name}"
        boot = Console(out, args.image, logdir, args.silence, args.qemu_args)
        try:
            if not boot.wait_for(re.compile(re.escape(END_MARKER)),
                                 time.monotonic() + args.boot_timeout):
                if boot.nmi_at is not None:
                    show(f"boot for {name}, after the nmi", boot.nmi_text(), args.all)
                    judge_silence("boot", boot)
                else:
                    print(f'boot: no "{END_MARKER}" within {args.boot_timeout:.0f}s '
                          "(or QEMU exited)")
                verdicts.append(False)
                continue
            # From here a quiet console is an idle machine; while the death
            # run answers, silence is a hang, as for any ktest command.
            boot.silence = 0
            boot.drain(SETTLE + args.delay)
            boot.silence = args.silence
            boot.keep()
            boot.type(typed)
            ended = boot.wait_for(KTEST_DEATH_DONE, time.monotonic() + args.command_timeout,
                                  through=True)
            lines = show(typed, boot.kept(), args.all)
            if not ended:
                if boot.nmi_at is not None:
                    judge_silence(typed, boot)
                else:
                    print(f"{typed}: FAIL, no death within {args.command_timeout:.0f}s -- "
                          'neither a panic report nor a "ktest: SUMMARY" line')
                verdicts.append(False)
                continue
            if any(PANIC_BANNER in l for l in lines):
                after = boot.take(PANIC_SETTLE)
                verdicts.append(judge_ktest_death(typed, lines, after, name))
            else:
                summaries = ktest_summaries(lines)
                detail = f", {summaries[-1]}" if summaries else ""
                print(f"{typed}: FAIL, the boot is alive -- the death test did not panic"
                      f"{detail}")
                verdicts.append(False)
        finally:
            boot.close()
            print(f"log: {boot.log_path}")
    if all(verdicts):
        print(f"{command}: ok, {len(verdicts)} death test(s) panicked as expected, one boot each")
        return True
    failed = verdicts.count(False)
    print(f"{command}: FAIL, {failed} of {len(verdicts)} death test(s) did not die as expected")
    return False


def main(argv: list[str]) -> int:
    parser = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    parser.add_argument("commands", nargs="+", metavar="command", help="a kernel-shell command line")
    parser.add_argument("--out", default="out/bringup.x86", help="GN build directory (default: out/bringup.x86)")
    parser.add_argument("--image", choices=sorted(IMAGES), default="dbg", help="the image to boot (default: dbg)")
    parser.add_argument("--boot-timeout", type=float, default=60, help="seconds for the boot to end (default: 60)")
    parser.add_argument("--command-timeout", type=float, default=120, help="seconds per command (default: 120)")
    parser.add_argument("--delay", type=float, default=0,
                        help="seconds to let the image run after the boot's end before the first command "
                             "(default: 0)")
    parser.add_argument("--all", action="store_true", help="print debug and trace lines too")
    parser.add_argument("--silence", type=float, default=SILENCE,
                        help="seconds of console silence, once the kernel has spoken, after which "
                             f"QEMU is sent `nmi` for a lockup report (default: {SILENCE:.0f}; 0: never)")
    parser.add_argument("--reboot", action="store_true",
                        help="let a guest reset reboot QEMU, and check the crash record a crash leaves")
    parser.add_argument("--icount", action="store_true",
                        help="run the guest's clock on its instruction count (see above)")
    args = parser.parse_args(argv)
    args.qemu_args = ICOUNT if args.icount else ()

    enders = [i for i, c in enumerate(args.commands) if ends_machine(c)]
    if enders and enders[0] != len(args.commands) - 1:
        print(f"`{args.commands[enders[0]]}` ends the machine, so it can only be the last command")
        return 1

    refused = [why for why in map(refusal, args.commands) if why]
    if refused:
        print("\n".join(refused))
        return 1

    out = (ROOT / args.out).resolve()
    image = out / IMAGES[args.image]
    if not image.is_file():
        print(f"missing image {image}; build it first (`./ours test`, or ninja -C {args.out})")
        return 1
    logdir = log_directory("ours-kshell", out)
    logdir.mkdir(parents=True, exist_ok=True)

    if args.reboot:
        os.environ["REBOOT"] = "1"
    console = Console(out, args.image, logdir, args.silence, args.qemu_args)
    results: list[bool] = []
    try:
        if not console.wait_for(re.compile(re.escape(END_MARKER)),
                                time.monotonic() + args.boot_timeout):
            if console.nmi_at is not None:
                show("boot, after the nmi", console.nmi_text(), args.all)
                judge_silence("boot", console)
            else:
                print(f'boot: no "{END_MARKER}" within {args.boot_timeout:.0f}s (or QEMU exited)')
            return 1
        # From here a quiet console is an idle machine, or the user shell
        # waiting for a line, not a hang: silence counts again only for the
        # one command that stops every CPU.
        console.silence = 0
        console.drain(SETTLE + args.delay)
        for command in args.commands:
            if ktest_deaths(command):
                # Its own flow: the death list off this boot's `ktest list`,
                # then one fresh boot per selected test. ends_machine() has
                # already made it the last command, and each of its boots
                # ends the machine, so nothing can follow.
                results.append(run_death_tests(console, command, args, out, logdir))
                break
            name = command.split()[0]
            ktest = is_ktest(command)
            ktest_list = ktest and ktest_lists(command)
            ktest_run = ktest and not ktest_list
            ends = ends_machine(command)
            returns = lockup_end(command)
            # A `ktest` command that stops answering has left the console
            # silent with the machine still running, which is what the
            # NMI-and-report diagnosis is for.
            console.silence = args.silence if (stops_every_cpu(command) or ktest) else 0
            if ends:
                done = re.compile(re.escape(PANIC_BANNER) + r"[^\n]*\n[^\n]*\n")
                awaited = f'"{PANIC_BANNER}" and the line after it'
            elif ktest_run:
                done = KTEST_END
                awaited = '"ktest: SUMMARY" or "ktest: ERROR" line'
            elif returns is not None:
                done = returns
                awaited = f"line matching /{returns.pattern}/"
            else:
                done = re.compile(re.escape(PROMPT))
                awaited = "prompt"

            # A run of everything is listed first, so the summary has a count
            # to check itself against: a test that is no longer linked in
            # then fails the run instead of silently disappearing from it. A
            # run with repeat= or shard= skips the list: its summary counts
            # executions, not listed tests.
            expected = None
            if ktest_run and ktest_runs_all(command) and not ktest_count_varies(command):
                console.keep()
                console.type("ktest sel=list")
                listed = console.wait_for(re.compile(re.escape(PROMPT)),
                                          time.monotonic() + args.command_timeout)
                list_lines = show("ktest list (setup)", console.kept(), args.all)
                if not listed:
                    print(f"{command}: FAIL, its setup `ktest list` did not return to the prompt "
                          f"within {args.command_timeout:.0f}s")
                    results.append(False)
                    break
                if not judge_ktest_list("ktest list (setup)", list_lines):
                    results.append(False)
                    break
                expected = ktest_listed(list_lines)
                console.drain(AFTER_VERDICT)

            console.keep()
            console.type(command)
            ended = console.wait_for(
                done, time.monotonic() + args.command_timeout,
                through=ktest_run or ends or returns is not None)
            lines = show(command, console.kept(), args.all)
            if not ended:
                if console.nmi_at is not None:
                    judge_silence(command, console)
                else:
                    print(f"{command}: FAIL, no {awaited} within {args.command_timeout:.0f}s")
                results.append(False)
                break
            if ends:
                after = console.take(PANIC_SETTLE)
                if name == "crash":
                    passed = judge_crash(command, lines, after)
                else:
                    passed = judge_lockup(command, lines, after, console)
                if passed and args.reboot:
                    passed = judge_recovery(console, command, lines, after, args.boot_timeout)
                results.append(passed)
                break
            if ktest_run:
                passed = judge_ktest_run(command, lines, expected)
            elif ktest_list:
                passed = judge_ktest_list(command, lines)
            else:
                passed = judge(command, lines)
            results.append(passed)
            if ktest:
                console.drain(AFTER_VERDICT)
    finally:
        console.close()
        print(f"log: {console.log_path}")
    return 0 if len(results) == len(args.commands) and all(results) else 1
