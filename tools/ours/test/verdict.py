"""What a command printed, judged.

A command fails if it prints a FAILED line or an error-level line, or if the
prompt is not back in time. A name no command has is an error-level line of the
shell's, so it fails at once. Debug and trace lines are left out of what is
printed unless all of it is asked for.

A `ktest` command (the kernel test runner, //kernel/lib/ktest) is judged by
its own grammar. A run -- `ktest`, `ktest sel=all`, or `ktest sel=<filter>` --
is done at its "ktest: SUMMARY" line, which must appear exactly once, must say
failed=0, and must say at least one test ran. A registry-level failure (no
tests linked in, a duplicate test name, a usage error) ends at its
"ktest: ERROR" line without a summary, and is judged as a failure straight
away rather than after the command timeout. For `ktest` and `ktest sel=all` the
client first types `ktest sel=list` and the summary's ran= must equal the
number of "ktest: TEST" lines: a test that stops being linked in fails the run
instead of silently disappearing from it. A run that carries repeat= or
shard= skips that list and the count check, because running the selection
more than once, or a part of it, is what the option asked for; shuffle only
reorders, so it keeps the check. `ktest sel=list` itself passes when the
prompt comes back with at least one test listed.

A `ktest sel=death` test passes by panicking: the panic report that follows the
runner's "ktest: DEATH" line, judged as crash's is, with no shell prompt
between the marker and the banner. It fails when the command ends at a
"ktest: SUMMARY" or "ktest: ERROR" line, which means the body returned and the
death test did not die, or when the console hangs.

A `crash` command (//kernel/commands/crash.cpp) panics the kernel on purpose,
and is judged by the panic report it leads to rather than by a prompt that
never comes back. It passes if the line after the panic banner is the panic
message, an error-level line, and if the CPU that panicked printed nothing
between the command and the banner: the reason comes first, before any context
(other CPUs saying they have stopped may come before it). The banner must come
out exactly once: one panic report, however many CPUs panicked. In it, the
ring's replay must stand between its two marker lines, and a replay the first
marker calls a tail of N lines must be no longer than that.

The lockup commands (//kernel/commands/lockup.cpp) that end in the lockup
detector's report end the machine too: `lockup verb=nmi`, and `lockup
verb=spin` without a length, `lockup verb=spin cpu=<N>` or `lockup verb=spin
cpu=all`. Each is judged by its report and the panic after it, which must say
what the command asked for: one report, one block per CPU and none that did
not answer, then the panic's message and one banner, as for crash. `lockup
verb=nmi` is a dump asked for by an NMI. `lockup verb=spin cpu=<N>` is found
by the detector's own check, with that CPU's block last and its interrupts
off. `lockup verb=spin cpu=all` leaves no CPU to check the others, so it is
reported only through the `nmi` sent after a silence, and every block has
interrupts off. `lockup verb=spin cpu=<N> ms=<N>` returns, and is done at its
"lockup: cpu<N> has interrupts on again" line; `lockup verb=status` returns
too, and is done at its last line, the closest any CPU has come to the
threshold.
"""

# macOS still ships Python 3.9 as python3; this keeps the annotations lazy.
from __future__ import annotations

import re
import time

from ours.test.console import Console, RECENT_START
from ours.test.serial_log import (ERROR_LINE, FAILED_LINE, KTEST_END, KTEST_SUMMARY, LEVEL, NOISE,
                                  PANIC_BANNER, PROMPT, RECENT_END, REPORT_GRACE)

# The CPU an error line was printed on, as its prefix gives it.
ERROR_CPU = re.compile(r"\[(?:\d+ )?(cpu\d+) error\]")

KTEST_TEST = "ktest: TEST "

# The death registry's heading in a `ktest list`, and a death run's own end:
# the panic report it leads to -- the banner and the line after it, as for a
# crash command -- or the runner's end when a body returned and the machine
# lived, which is the death test's failure.
KTEST_DEATH_TEST = "ktest: DEATH "

KTEST_DEATH_DONE = re.compile(re.escape(PANIC_BANNER) + r"[^\n]*\n[^\n]*\n|" + KTEST_END.pattern)

# The lockup detector's report (//kernel/lib/lockup_detector): every line of
# its own is an error-level "lockup: " line; a CPU's registers follow its
# first line without the prefix. The header says why the report was made,
# each block's first line whose state it is, and the last two lines are for a
# CPU that left no state.
REPORT_LINE = re.compile(LEVEL.format("error") + r" lockup: ")

REPORT_HEADER = re.compile(r"lockup: (?:cpu(\d+) had no heartbeat for \d+ s, found by cpu\d+"
                           r"|dump asked for by an NMI on cpu(\d+)); each CPU's state follows")

REPORT_BLOCK = re.compile(r"lockup: cpu(\d+)(?: \([^)]*\))? thread .*? "
                          r"(?:at \+|in user space at )0x[0-9a-f]+, interrupts (on|off)")

REPORT_MISSING = re.compile(r"lockup: cpu(\d+) (?:did not answer its NMI|was sent no NMI)")

# What the panic's message says of the crash commands that raise an exception.
CRASH_EXCEPTIONS = {
    "how=exception": "#UD Invalid opcode",
    "how=stack-overflow": "Kernel stack overflow",
}

# Seconds a crash command's console is read after its first lines, for a
# second panic report. A CPU that panics while another's report is under way
# would, without the guard in vpanic(), first wait out suspend_others()'s
# bound, which is several seconds under QEMU.
PANIC_SETTLE = 10.0


def show(command: str, output: str, show_all: bool) -> list[str]:
    """Prints what |command| printed, debug and trace lines left out unless
    |show_all|, and returns all of it as lines."""
    lines = [l.rstrip("\r") for l in output.splitlines()]
    # The shell echoes what was typed before it runs it.
    if lines and lines[0].strip() == command:
        lines = lines[1:]
    print(f"== {command}")
    for line in lines:
        if line.strip() and (show_all or not NOISE.search(line)):
            print(f"   {line[:220]}")
    return lines


def judge(command: str, lines: list[str]) -> bool:
    """Says whether |command|, which printed |lines|, passed."""
    failed = [l for l in lines if FAILED_LINE.search(l) or ERROR_LINE.search(l)]
    if failed:
        print(f"{command}: FAIL, {len(failed)} FAILED or error line(s)")
        return False
    print(f"{command}: ok")
    return True


def is_ktest(command: str) -> bool:
    """Whether |command| invokes the kernel test runner."""
    words = command.split()
    return bool(words) and words[0] == "ktest"


def ktest_lists(command: str) -> bool:
    """Whether |command| only lists the test registry. `ktest sel=list`
    takes no options, so the words after the selection do not matter here."""
    words = command.split()
    return len(words) >= 2 and words[0] == "ktest" and words[1] in ("sel=list", "sel=?")


def ktest_runs_all(command: str) -> bool:
    """Whether |command| runs every registered test, so that a preceding
    `ktest list` gives the count its summary must match. Options after the
    selection (`rounds=256`, `big`) do not change that."""
    words = command.split()
    return bool(words) and words[0] == "ktest" and (len(words) == 1 or words[1] == "sel=all")


def ktest_count_varies(command: str) -> bool:
    """Whether a `ktest sel=all` run's summary ran= may differ from the number of
    listed tests: repeat= runs the selection more than once and shard= runs
    part of it, so the list-count equality says nothing there. shuffle only
    reorders, so a run without repeat or shard still checks the count."""
    words = command.split()
    if words[:2] != ["ktest", "sel=all"] or len(words) == 2:
        return False
    return any(word == "repeat" or word.startswith("repeat=")
               or word == "shard" or word.startswith("shard=") for word in words[2:])


def ktest_deaths(command: str) -> bool:
    """Whether |command| invokes the death selection: `ktest sel=death
    [filter=<glob>]`. Its first test panics the machine, so the host gives
    each one a fresh boot, which is a flow of its own in main()."""
    words = command.split()
    return len(words) >= 2 and words[0] == "ktest" and words[1] == "sel=death"


def ktest_death_filter(command: str) -> str:
    """The filter= words a `ktest sel=death` command carries, joined the way
    the kernel's filter grammar joins them. Empty for a bare `ktest
    sel=death`, which selects every death test."""
    words = command.split()
    return ":".join(word.removeprefix("filter=") for word in words[2:])


def ktest_summaries(lines: list[str]) -> list[dict[str, int]]:
    """Every "ktest: SUMMARY" line among |lines|, as parsed counts."""
    summaries = []
    for line in lines:
        found = KTEST_SUMMARY.search(line)
        if found is not None:
            counts = (int(group) for group in found.groups())
            summaries.append(dict(zip(("ran", "passed", "failed", "skipped"), counts)))
    return summaries


def ktest_listed(lines: list[str]) -> int:
    """How many tests a `ktest list` printed."""
    return sum(1 for line in lines if KTEST_TEST in line)


def judge_ktest_list(command: str, lines: list[str]) -> bool:
    """Says whether a `ktest list` passed: no error line, and at least one
    test listed."""
    failed = [l for l in lines if FAILED_LINE.search(l) or ERROR_LINE.search(l)]
    if failed:
        print(f"{command}: FAIL, {len(failed)} FAILED or error line(s)")
        return False
    count = ktest_listed(lines)
    if count == 0:
        print(f'{command}: FAIL, no "{KTEST_TEST}" line -- are any tests linked in?')
        return False
    print(f"{command}: ok, {count} test(s)")
    return True


def judge_ktest_run(command: str, lines: list[str], expected: int | None) -> bool:
    """Says whether a `ktest` run passed. |expected| is the count a preceding
    `ktest list` gave, or None when the run's count is not the list's: a
    filter selects part of it, and repeat= or shard= changes how many
    executions the summary counts."""
    summaries = ktest_summaries(lines)
    if len(summaries) != 1:
        errors = [l for l in lines if ERROR_LINE.search(l)]
        if errors:
            print(f'{command}: FAIL, no "ktest: SUMMARY" line; the run reported: {errors[0].strip()[:180]}')
        else:
            print(f'{command}: FAIL, expected one "ktest: SUMMARY" line, found {len(summaries)}')
        return False
    summary = summaries[0]
    if summary["passed"] + summary["failed"] + summary["skipped"] != summary["ran"]:
        print(f"{command}: FAIL, SUMMARY counts do not add up: {summary}")
        return False
    if summary["failed"] != 0:
        print(f"{command}: FAIL, SUMMARY says {summary['failed']} test(s) failed")
        return False
    if expected is not None and summary["ran"] != expected:
        print(f"{command}: FAIL, SUMMARY says {summary['ran']} ran, but {expected} test(s) were listed")
        return False
    if summary["ran"] == 0:
        print(f"{command}: FAIL, SUMMARY says no test ran")
        return False
    failed = [l for l in lines if FAILED_LINE.search(l) or ERROR_LINE.search(l)]
    if failed:
        print(f"{command}: FAIL, {len(failed)} FAILED or error line(s) beside the SUMMARY")
        return False
    print(f"{command}: ok, {summary['ran']} ran, {summary['passed']} passed, "
          f"{summary['skipped']} skipped")
    return True


def ktest_filter_pattern(pattern: str) -> re.Pattern[str]:
    """One ktest glob -- `*` matches any run of characters, `?` exactly one,
    every other byte itself (kernel/lib/ktest/filter.hpp) -- as a regex over a
    full test name."""
    return re.compile("".join(".*" if c == "*" else "." if c == "?" else re.escape(c)
                              for c in pattern))


def ktest_filter_matches(filter_text: str, name: str) -> bool:
    """The kernel's selection grammar over a death list: `:`-separated globs,
    a token beginning with `-` excludes, and with no including token at all
    everything not excluded matches. The host needs this to decide which of
    the listed death tests gets a boot of its own; the runner's copy cannot be
    borrowed, so this is the same rule in the host's language."""
    if not filter_text:
        return True
    has_inclusion = False
    included = False
    for token in filter_text.split(":"):
        if not token:
            continue
        if token.startswith("-"):
            if ktest_filter_pattern(token[1:]).fullmatch(name):
                return False
            continue
        has_inclusion = True
        if ktest_filter_pattern(token).fullmatch(name):
            included = True
    return included or not has_inclusion


def ktest_death_names(lines: list[str]) -> list[str]:
    """The death tests a `ktest list` named, from its `ktest: DEATH` lines."""
    names = []
    for line in lines:
        found = line.find(KTEST_DEATH_TEST)
        if found < 0:
            continue
        rest = line[found + len(KTEST_DEATH_TEST):].strip()
        if rest:
            names.append(rest.split()[0])
    return names


def judge_ktest_death(command: str, lines: list[str], after: str, name: str) -> bool:
    """Says whether the death test |name| died the way a death test should:
    the runner's "ktest: DEATH <name>" line first -- the body was reached --
    then one panic report, judged as a crash's is, with no shell prompt in
    between the two, which is what rules out a body that returned and some
    unrelated panic after it. |lines| ends with the line after the banner and
    |after| is what came in the PANIC_SETTLE seconds after that. The
    runner's own lines before the banner (the DEATH line itself) are not the
    "nothing before the panic" a crash demands: the runner prints them from
    the same CPU on purpose."""
    markers = [i for i, l in enumerate(lines) if f"{KTEST_DEATH_TEST}{name}" in l]
    banners = [i for i, l in enumerate(lines) if PANIC_BANNER in l]
    if not markers:
        print(f'{command}: FAIL, no "{KTEST_DEATH_TEST}{name}" line before the panic; '
              "the report is not the body's")
        return False
    if not banners:
        print(f"{command}: FAIL, a panic was matched but no banner is in the run's lines")
        return False
    if markers[0] > banners[0]:
        print(f"{command}: FAIL, the panic came before the runner's DEATH line")
        return False
    between = [l for l in lines[markers[0]:banners[0]] if PROMPT in l]
    if between:
        print(f"{command}: FAIL, the shell prompt came back between the DEATH line and the "
              f"panic; the body returned first")
        return False
    message = panic_message(lines)
    if not ERROR_CPU.search(message):
        print(f"{command}: FAIL, the line after the panic banner is not an error-level message")
        return False
    return judge_one_panic(command, lines, after)


def ends_machine(command: str) -> bool:
    """Whether |command| ends the machine, and so has to be the last: `crash`,
    which panics, `ktest death`, whose first death test panics, and the
    lockup commands whose report ends in a panic -- `lockup nmi`, and
    `lockup spin` without a length."""
    words = command.split()
    if ktest_deaths(command):
        return True
    if words[0] == "crash":
        return True
    return words[0] == "lockup" and (words[1:] == ["verb=nmi"]
                                     or (words[1:2] == ["verb=spin"] and len(words) == 3))


def stops_every_cpu(command: str) -> bool:
    """Whether |command| leaves no CPU running, so that only an NMI after the
    console's silence reaches it: `lockup spin all`."""
    return command.split() == ["lockup", "spin", "all"]


def lockup_end(command: str) -> re.Pattern[str] | None:
    """The line that ends a lockup command that returns: for
    `lockup spin <cpu> <ms>`, its CPU has interrupts on again; for
    `lockup status`, its last line, the closest any CPU has come to the
    threshold. None for any other command. On dbg the prompt after either
    seldom arrives whole."""
    words = command.split()
    if words == ["lockup", "status"]:
        return re.compile(r"lockup status: closest to the threshold: [^\n]*\n")
    if words[:2] != ["lockup", "spin"] or len(words) != 4 or not words[2].isdigit():
        return None
    return re.compile(rf"lockup: cpu{int(words[2])} has interrupts on again[^\n]*\n")


def panic_message(lines: list[str]) -> str:
    """The line after the panic banner in |lines|, which holds the banner:
    the panic's message, when the report opens as it should."""
    banner = next(i for i, l in enumerate(lines) if PANIC_BANNER in l)
    return lines[banner + 1] if banner + 1 < len(lines) else ""


def judge_one_panic(command: str, lines: list[str], after: str) -> bool:
    """Says whether the panic |command| led to is the only one, and replays
    the ring between its markers, within the tail its first marker gives.
    |lines| ends with the line after the banner, and |after| is what came in
    the PANIC_SETTLE seconds after that."""
    banners = sum(PANIC_BANNER in l for l in lines) + after.count(PANIC_BANNER)
    if banners != 1:
        print(f"{command}: FAIL, {banners} panic banners within {PANIC_SETTLE:.0f}s; want one report")
        return False
    start = RECENT_START.search(after)
    end = after.find(RECENT_END, start.end()) if start else -1
    if end < 0:
        print(f"{command}: FAIL, no ring replay between its markers within {PANIC_SETTLE:.0f}s")
        return False
    replayed = [l for l in after[start.end():end].splitlines() if l.strip()]
    if start.group(1) and len(replayed) > int(start.group(1)):
        print(f"{command}: FAIL, a replay of {len(replayed)} lines under a {start.group(1)}-line marker")
        return False
    print(f"{command}: ok")
    return True


def judge_crash(command: str, lines: list[str], after: str) -> bool:
    """Says whether the panic report |command| led to opens as it should:
    the banner, then the message, and nothing from the panicking CPU before
    them; and whether it is the only report. |lines| ends with the line after
    the banner, and |after| is what came in the PANIC_SETTLE seconds after
    that."""
    banner = next(i for i, l in enumerate(lines) if PANIC_BANNER in l)
    message = panic_message(lines)
    found = ERROR_CPU.search(message)
    if not found:
        print(f"{command}: FAIL, the line after the panic banner is not an error-level message")
        return False
    # Lines the panicking CPU logged above debug level, by their intact tag.
    # Not "every line naming the CPU that is not noise": on dbg the shell's
    # echo lands a byte at a time inside other lines' prefixes, and a debug
    # line whose tag it broke no longer reads as noise.
    own = re.compile(r"\[(?:\d+ )?" + re.escape(found.group(1)) + r" (?:info|warn|error)\]")
    early = [l for l in lines[:banner] if own.search(l)]
    named = next((text for how, text in CRASH_EXCEPTIONS.items() if how in command.split()), None)
    if named is not None:
        # An exception's registers are logged before the panic, as the lockup
        # detector's report is, so what must hold is that the panic names it.
        if named not in message:
            print(f'{command}: FAIL, the panic\'s message does not say "{named}"')
            return False
    elif early:
        print(f"{command}: FAIL, {found.group(1)} printed {len(early)} line(s) before its panic banner")
        return False
    return judge_one_panic(command, lines, after)


def report_lines(text: str) -> list[str]:
    """The lockup report's own lines in |text|, up to the panic banner: the
    panic's replay of the ring after it repeats them."""
    before = text.split(PANIC_BANNER, 1)[0]
    return [l.strip() for l in before.splitlines() if REPORT_LINE.search(l)]


def judge_lockup(command: str, lines: list[str], after: str, console: Console) -> bool:
    """Says whether the lockup report a lockup command that ends the machine
    led to says what the command asked for, and whether the panic after it
    is whole and alone. |lines| ends with the line after the banner, and
    |after| is what came in the PANIC_SETTLE seconds after that."""
    words = command.split()
    report = report_lines("\n".join(lines))
    headers = [m for m in map(REPORT_HEADER.search, report) if m]
    if len(headers) != 1:
        print(f"{command}: FAIL, {len(headers)} lockup report headers before the panic; want one")
        return False
    stuck, asked_by_nmi = headers[0].group(1), headers[0].group(2)
    blocks = [m for m in map(REPORT_BLOCK.search, report) if m]
    cpus = [b.group(1) for b in blocks]
    if not blocks or len(set(cpus)) != len(cpus):
        print(f"{command}: FAIL, the report's CPU blocks are cpu{' cpu'.join(cpus)}; want each CPU once")
        return False
    missing = [l for l in report if REPORT_MISSING.search(l)]
    if missing:
        print(f"{command}: FAIL, {len(missing)} CPU(s) left no state: {missing[0]}")
        return False
    sent = console.nmi_at is not None
    if words[1] == "verb=nmi":
        if asked_by_nmi is None or sent:
            print(f"{command}: FAIL, want the dump its own NMI asks for, not {headers[0].group(0)}")
            return False
    elif words[2] == "cpu=all":
        # No CPU ticks, so no CPU is left to check the others: the only way
        # in is the NMI this script sends after the silence.
        if asked_by_nmi is None or not sent:
            print(f"{command}: FAIL, want a report only through the script's `nmi`, "
                  f"not {headers[0].group(0)}")
            return False
        on = [b.group(1) for b in blocks if b.group(2) == "on"]
        if on:
            print(f"{command}: FAIL, cpu{' cpu'.join(on)} had interrupts on; want every CPU off")
            return False
    else:
        # The stuck CPU is found by another's check, before any silence, and
        # its block is printed last, so that the crash record's tail keeps it.
        cpu_word = words[2].removeprefix("cpu=")
        if stuck is None or int(stuck) != int(cpu_word) or sent:
            print(f"{command}: FAIL, want the detector to find cpu{int(cpu_word)}, "
                  f"not {headers[0].group(0)}")
            return False
        if blocks[-1].group(1) != stuck or blocks[-1].group(2) != "off":
            print(f"{command}: FAIL, the last block is not cpu{stuck}'s with interrupts off")
            return False
    message = panic_message(lines)
    if not ERROR_CPU.search(message) or "lockup: " not in message:
        print(f"{command}: FAIL, the line after the panic banner is not the lockup's panic message")
        return False
    print(f"{command}: {headers[0].group(0)}; {len(blocks)} CPU blocks")
    return judge_one_panic(command, lines, after)


def judge_silence(what: str, console: Console) -> None:
    """Says that |what| failed because the console went silent, so the
    script sent `nmi`, and what the report that came of it says."""
    report = report_lines(console.nmi_text())
    headers = [m for m in map(REPORT_HEADER.search, report) if m]
    blocks = [m for m in map(REPORT_BLOCK.search, report) if m]
    if headers:
        outcome = f"the lockup report is shown above and kept in the log: {headers[0].group(0)}, " \
                  f"{len(blocks)} CPU blocks"
    else:
        outcome = f"no lockup report came within {REPORT_GRACE:.0f}s"
    print(f"{what}: FAIL, the console was silent for {console.nmi_quiet:.0f}s, so the script "
          f"sent QEMU's monitor `nmi`; {outcome}")


def judge_recovery(console: Console, command: str, lines: list[str], after: str,
                   timeout: float) -> bool:
    """With --reboot: says whether the boot after the panic logged the crash
    record the panic left. Its first line is the panic message, which the line
    after the banner in |lines| carries behind its prefix. The next boot may
    already have said so in |after|; otherwise it is waited for."""
    banner = next(i for i, l in enumerate(lines) if PANIC_BANNER in l)
    message = re.sub(r"^\[[^\]]*\] ", "", lines[banner + 1]).strip()
    deadline = time.monotonic() + timeout
    # The kernel logs the record, then userboot reports the VMO it was handed.
    for who, needle in (("the kernel", r"crashlog: \| "),
                        ("userboot", r"userboot: the previous boot's crash record: ")):
        recovered = re.compile(needle + re.escape(message))
        if not recovered.search(after) and not console.wait_for(recovered, deadline):
            print(f"{command}: FAIL, {who} on the next boot did not report the crash record")
            return False
    print(f"{command}: the next boot reported the crash record, kernel and userboot")
    return True
