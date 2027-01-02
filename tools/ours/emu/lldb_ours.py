#!/usr/bin/env python3
"""LLDB commands for reading ours kernel state that the debugger cannot see
on its own.

Load it once per session -- the VS Code launch configuration does this through
initCommands, so F5 needs no setup:

    command script import tools/ours/emu/lldb_ours.py

Commands:

    cl <var> [cpu]    a CPU_LOCAL variable's type and value
    cl -a <var>       the same, on every CPU that has a unit
    cl -l             list the CPU_LOCAL variables the image defines

Loading it also points the debug info's source paths, which are relative to the
build directory, at this checkout (see __lldb_init_module).

Why a command is needed at all
------------------------------
A CPU_LOCAL variable's symbol address is not where its value lives.  The symbol
names the *linker template* -- one copy, in .init.data -- and each CPU reads its
own copy at `template + offset`, where the offset is that CPU's distance from
the origin (kernel/mm/include/ours/mm/cpu_local.hpp).  So `p X86_PCPU` in lldb
prints the template: usually zeroes, and never the CPU you are looking at.

Two ways to get the offset, and this uses both:

  * the current CPU's is in %gs.  ArchCpuLocal::install() writes
    `base(cpu) - origin()` to IA32_GS_BASE, and every access is `%gs:&var`, so
    `gs_base + &var` is the address -- no target memory read needed, which
    matters because it keeps `cl` working before CpuLocal::init() has populated
    anything.
  * any other CPU's is CpuLocal::CPU_OFFSETS[cpu], the table of every CPU's
    offset.  Read out of target memory.

The addition wraps: the offsets are isize and negative in the physmap layout
(0xffffffffbff6e000 is -0x40092000), so it is done modulo 2**64 exactly as the
hardware does it.

The QEMU gdbstub presents each vCPU as a thread, so "the current CPU" is the
selected thread, and `cl <var>` follows a `thread select`.
"""

from __future__ import annotations

import argparse
import re
import shlex
from pathlib import Path

import lldb

# The checkout this script belongs to, which is the one whose sources the
# debugger should show.
ROOT = Path(__file__).resolve().parents[3]

MASK64 = (1 << 64) - 1
FIXED = re.compile(r"Fixed<[^,<>]+,\s*(\d+)")

# CPU_OFFSETS is std::array<isize, MAX_CPU>; isize is 64-bit on every target
# this kernel builds for.
ENTRY_SIZE = 8

# CpuLocal's offset table, one entry per CPU. Spelled out because nothing in
# the debug info marks it as special.
OFFSETS_SYMBOL = "ours::mm::CpuLocal::CPU_OFFSETS"

# The linker's own bounds on the per-CPU template block (kernel/kernel.ld:175,
# :204). This is the exact test for "is this variable CPU_LOCAL": the section
# name is not, because .init.data.cpu_local* is merged into .init.data, which
# also holds a great deal of ordinary init data.
TEMPLATE_BOUNDS = ("__cpu_local_start", "__cpu_local_end")

# What a CPU_LOCAL_OBJECT's variable is declared as. It holds bytes, in which the
# kernel constructs the one template argument.
OBJECT_TEMPLATE = "ours::mm::CpuLocal::Object<"


def _err(result: lldb.SBCommandReturnObject, message: str, command: str = "cl") -> None:
    result.SetError(f"{command}: {message}")


def _address_of(target: lldb.SBTarget, value: lldb.SBValue) -> int:
    """Where the global |value| was linked, or LLDB_INVALID_ADDRESS.

    lldb gives the address of a variable only if it can read the variable. The
    per-CPU template lies in `.init.data`, which the kernel unmaps at the end of
    the boot, and its address is still what every CPU's copy is found from.
    """
    where = value.GetLoadAddress()
    if where != lldb.LLDB_INVALID_ADDRESS:
        return where
    found = target.FindSymbols(value.GetName())
    addresses = {found.GetContextAtIndex(n).GetSymbol().GetStartAddress().GetLoadAddress(target)
                 for n in range(found.GetSize())}
    return addresses.pop() if len(addresses) == 1 else lldb.LLDB_INVALID_ADDRESS


def _type_of(value: lldb.SBValue) -> lldb.SBType:
    """What one CPU's copy of |value| is: for a CPU_LOCAL_OBJECT, the object."""
    kind = value.GetType()
    if kind.GetName().startswith(OBJECT_TEMPLATE):
        return kind.GetTemplateArgumentType(0)
    return kind


def _find_global(target: lldb.SBTarget, name: str) -> lldb.SBValue | None:
    """The variable's template copy, by the name a human would type.

    Tried unqualified first: CPU_LOCAL variables are declared at namespace or
    file scope with names like X86_PCPU, and making people write
    ours::mm::CpuLocal::CURRENT_CPUNUM when CURRENT_CPUNUM is unambiguous is the
    kind of friction that stops a command being used.
    """
    for candidate in (name, f"ours::mm::{name}", f"ours::{name}"):
        found = target.FindGlobalVariables(candidate, 8)
        if found.GetSize() == 0:
            continue
        # An `inline` variable at namespace scope is described once per
        # translation unit that saw the header, so several matches are usually
        # one variable seen several times -- X86_PCPU comes back twice. They are
        # the same object exactly when they resolve to the same address; only
        # then is picking one of them safe.
        addresses = {_address_of(target, found.GetValueAtIndex(n))
                     for n in range(found.GetSize())}
        if len(addresses) == 1:
            return found.GetValueAtIndex(0)
        return None
    return None


def _offset_for_current(frame: lldb.SBFrame) -> tuple[int | None, str]:
    """This CPU's per-CPU offset, from whichever GS base currently holds it.

    Which one that is depends on the privilege level, and getting it wrong is
    silent: the kernel entry paths `swapgs`, so while the CPU is in ring 3 the
    per-CPU offset is parked in IA32_KERNEL_GS_BASE (the stub calls it
    k_gs_base) and %gs holds whatever userspace put there -- zero, for this
    kernel's userboot. Reading gs_base there yields 0 and every CPU_LOCAL
    variable resolves to its template.
    """
    cs = frame.FindRegister("cs")
    if not cs.IsValid():
        return None, "this target exposes no cs register"
    user_mode = (cs.GetValueAsUnsigned() & 3) == 3

    name = "k_gs_base" if user_mode else "gs_base"
    reg = frame.FindRegister(name)
    if not reg.IsValid():
        return None, (f"this target exposes no {name} register; "
                      f"name a CPU instead: cl <var> <cpu>")

    offset = reg.GetValueAsUnsigned() & MASK64
    if offset == 0:
        where = "in user mode" if user_mode else "in the kernel"
        return None, (f"{name} is 0 with the CPU {where} -- it has no per-CPU "
                      f"unit installed yet (before ArchCpuLocal::install)")
    return offset, ""


def _offsets_table(target: lldb.SBTarget) -> tuple[int, int, str]:
    """(load address, entry count) of CpuLocal::CPU_OFFSETS."""
    found = target.FindGlobalVariables(OFFSETS_SYMBOL, 1)
    if found.GetSize() != 1:
        return 0, 0, f"cannot find {OFFSETS_SYMBOL} in the image"
    table = found.GetValueAtIndex(0)
    address = table.GetLoadAddress()
    if address == lldb.LLDB_INVALID_ADDRESS:
        return 0, 0, f"{OFFSETS_SYMBOL} has no load address (is the image loaded?)"
    # Read it as bytes rather than through children: CPU_OFFSETS is a
    # std::array, whose children in lldb are whatever formatter happens to be
    # loaded -- in a freestanding build, usually the raw _M_elems member rather
    # than the elements. Its storage is a plain isize[] by definition, so
    # indexing the memory is both simpler and independent of that.
    return address, table.GetType().GetByteSize() // ENTRY_SIZE, ""


def _offset_for_cpu(target: lldb.SBTarget, cpu: int) -> tuple[int | None, str]:
    address, count, why = _offsets_table(target)
    if why:
        return None, why
    if not 0 <= cpu < count:
        return None, f"CPU {cpu} is outside {OFFSETS_SYMBOL}[{count}]"
    error = lldb.SBError()
    raw = target.GetProcess().ReadMemory(address + cpu * ENTRY_SIZE,
                                         ENTRY_SIZE, error)
    if error.Fail():
        return None, f"reading {OFFSETS_SYMBOL}[{cpu}]: {error.GetCString()}"
    value = int.from_bytes(raw, "little", signed=True)
    if value == 0:
        # Zero is not a valid unit offset once CpuLocal is up; it is what the
        # table holds for a CPU that never got a unit. Saying so beats printing
        # the template and letting it look like data.
        return None, (f"CPU {cpu} has no per-CPU unit "
                      f"({OFFSETS_SYMBOL}[{cpu}] is 0)")
    return value & MASK64, ""


def _template_bounds(target: lldb.SBTarget) -> tuple[int, int, str]:
    """[start, end) of the per-CPU template block, from the linker's symbols."""
    edges = []
    for name in TEMPLATE_BOUNDS:
        found = target.FindSymbols(name)
        if found.GetSize() < 1:
            return 0, 0, (f"the image defines no {name}; it is PROVIDE_HIDDEN in "
                          f"kernel/kernel.ld, so this is not an ours kernel")
        address = found.GetContextAtIndex(0).GetSymbol().GetStartAddress()
        edges.append(address.GetLoadAddress(target))
    if lldb.LLDB_INVALID_ADDRESS in edges:
        return 0, 0, "the template bounds have no load address (is the image loaded?)"
    return edges[0], edges[1], ""


def _in_template(target: lldb.SBTarget, value: lldb.SBValue) -> bool:
    start, end, why = _template_bounds(target)
    if why:
        return False
    where = _address_of(target, value)
    return where != lldb.LLDB_INVALID_ADDRESS and start <= where < end


def _render(target: lldb.SBTarget, value: lldb.SBValue, offset: int,
            label: str) -> str:
    template = _address_of(target, value)
    if template == lldb.LLDB_INVALID_ADDRESS:
        return f"{label}: the template has no load address (is the image loaded?)"

    resolved = (template + offset) & MASK64
    kind = _type_of(value)
    here = target.CreateValueFromAddress(
        value.GetName(), lldb.SBAddress(resolved, target), kind)

    head = f"{label}  ({kind.GetName()}) {value.GetName()}"
    where = (f"        template {template:#x}  offset {offset:#x} "
             f"-> {resolved:#x}")

    scalar = here.GetValue()
    if scalar is not None:
        summary = here.GetSummary()
        return f"{head} = {scalar}{' ' + summary if summary else ''}\n{where}"

    # An aggregate has no scalar spelling, so the children are the answer. str()
    # of an SBValue already opens with "(type) name = ", which the head line
    # just said -- dropping that prefix keeps it from being printed twice.
    dump = str(here)
    marker = " = "
    if dump.startswith("(") and marker in dump.split("\n", 1)[0]:
        dump = dump.split(marker, 1)[1]
    return f"{head} = {dump}\n{where}"


def _list_cpu_locals(target: lldb.SBTarget, result: lldb.SBCommandReturnObject) -> None:
    start, end, why = _template_bounds(target)
    if why:
        _err(result, why)
        return
    names = set()
    for module in target.module_iter():
        for symbol in module:
            address = symbol.GetStartAddress().GetLoadAddress(target)
            if address == lldb.LLDB_INVALID_ADDRESS or not start <= address < end:
                continue
            name = symbol.GetName()
            # The bounds themselves, and the counter block's own marker, sit in
            # the range without being per-CPU variables.
            if name and not name.startswith("__"):
                names.add(name)
    if not names:
        _err(result, f"no symbols in [{start:#x}, {end:#x})")
        return
    result.AppendMessage(f"{len(names)} CPU_LOCAL variables in "
                         f"[{start:#x}, {end:#x}):\n" + "\n".join(sorted(names)))


def cl(debugger: lldb.SBDebugger, command: str, exe_ctx: lldb.SBExecutionContext,
       result: lldb.SBCommandReturnObject, _internal) -> None:
    parser = argparse.ArgumentParser(prog="cl", add_help=False)
    parser.add_argument("name", nargs="?")
    parser.add_argument("cpu", nargs="?", type=int)
    parser.add_argument("-a", "--all", action="store_true")
    parser.add_argument("-l", "--list", action="store_true")
    try:
        args = parser.parse_args(shlex.split(command))
    except SystemExit:
        _err(result, "usage: cl <var> [cpu] | cl -a <var> | cl -l")
        return

    target = exe_ctx.GetTarget()
    if not target.IsValid():
        _err(result, "no target")
        return

    if args.list:
        _list_cpu_locals(target, result)
        return

    if not args.name:
        _err(result, "usage: cl <var> [cpu] | cl -a <var> | cl -l")
        return

    value = _find_global(target, args.name)
    if value is None:
        _err(result, f"no single global variable named '{args.name}' "
                     f"(try the qualified name, or `cl -l`)")
        return

    # A plain global read through `cl` would silently apply an offset to
    # something that has no per-CPU copies, and print garbage that looks
    # plausible. Refuse instead, and say what to use.
    if not _in_template(target, value):
        _err(result, f"'{value.GetName()}' is not CPU_LOCAL "
                     f"(outside __cpu_local_start..__cpu_local_end) -- use `p`")
        return

    lines = []

    if args.all:
        _, count, why = _offsets_table(target)
        if why:
            _err(result, why)
            return
        for cpu in range(count):
            offset, why = _offset_for_cpu(target, cpu)
            if offset is None:
                continue          # CPUs without a unit are noise here, not news
            lines.append(_render(target, value, offset, f"cpu{cpu}"))
        if not lines:
            _err(result, "no CPU has a per-CPU unit yet")
            return
    elif args.cpu is not None:
        offset, why = _offset_for_cpu(target, args.cpu)
        if offset is None:
            _err(result, why)
            return
        lines.append(_render(target, value, offset, f"cpu{args.cpu}"))
    else:
        frame = exe_ctx.GetFrame()
        if not frame.IsValid():
            _err(result, "no frame; select a thread, or name a CPU: cl <var> <cpu>")
            return
        offset, why = _offset_for_current(frame)
        if offset is None:
            _err(result, why)
            return
        lines.append(_render(target, value, offset, "current"))

    result.AppendMessage("\n".join(lines))


def _cpu_of(target: lldb.SBTarget, frame: lldb.SBFrame) -> int | None:
    """The CPU whose per-CPU unit |frame|'s registers name, or None."""
    offset, _ = _offset_for_current(frame)
    _, count, why = _offsets_table(target)
    if offset is None or why:
        return None
    return next((n for n in range(count) if _offset_for_cpu(target, n)[0] == offset), None)


def cpu(debugger: lldb.SBDebugger, command: str, exe_ctx: lldb.SBExecutionContext,
        result: lldb.SBCommandReturnObject, _internal) -> None:
    """cpu [n]: select CPU n's thread, so that $current, $sched and $cpu (see
    lldb_prefix.h), `bt` and the registers are that CPU's; says what it runs."""
    target = exe_ctx.GetTarget()
    words = command.split()
    if len(words) > 1 or not all(word.isdigit() for word in words):
        _err(result, "usage: cpu [n]", "cpu")
        return
    frame = exe_ctx.GetFrame()
    number = int(words[0]) if words else _cpu_of(target, frame)
    if number is None:
        _err(result, "the selected thread has no per-CPU unit yet; name a CPU: cpu <n>", "cpu")
        return
    offset, why = _offset_for_cpu(target, number)
    if offset is None:
        _err(result, why, "cpu")
        return
    process = target.GetProcess()
    for thread in process:
        if _cpu_of(target, thread.GetFrameAtIndex(0)) == number:
            process.SetSelectedThread(thread)
            break
    else:
        _err(result, f"no thread of the debugger runs on CPU {number}", "cpu")
        return
    running = _percpu(target, CURRENT_THREAD, offset)
    address = running.GetValueAsUnsigned() if running is not None else 0
    result.AppendMessage(f"cpu {number}: {_thread_summary(target, address)}")


def __lldb_init_module(debugger: lldb.SBDebugger, _internal) -> None:
    # Objects record "." as their compilation directory and name every source
    # relative to the checkout root (//build/config:relative_paths):
    # kernel/top/panic.cpp. lldb tries such a path against its own working
    # directory first, so started in a checkout's root it reads that
    # checkout's files without help. Started anywhere else it finds nothing
    # there, and this mapping sends it to the checkout this script belongs
    # to. It is a setting of every target created after it, so it goes in
    # before the launch configuration's target create.
    debugger.HandleCommand(f'settings append target.source-map . "{ROOT}"')
    for name in ("cl", "cpus", "cpu", "nodes", "kthread"):
        debugger.HandleCommand(f"command script add -o -f {__name__}.{name} {name}")
    prefix = Path(__file__).with_name("lldb_prefix.h")
    debugger.HandleCommand(f'settings set target.expr-prefix "{prefix}"')
    print("ours: cl <var> [cpu] | cpus | cpu [n] | nodes | kthread [cpu|0xaddr] | "
          "in expressions: $current $sched $cpu")


# --------------------------------------------------------------------------
# Guarded objects.
#
# Most long-lived kernel objects open with a gktl::Canary seeded from their own
# type name (kernel/lib/gktl/include/gktl/canary.hpp).  The magic is a
# consteval hash of the fully-qualified name, so it can be recomputed here and
# used to answer "is this pointer really a Thread" -- which is the difference
# between a command that says "not a Thread" and one that prints noise from a
# stale pointer.
# --------------------------------------------------------------------------


def _magic(type_name: str) -> int:
    """gktl::magic(), reproduced. Must stay in step with canary.hpp."""
    def encode(c: str) -> int:
        if "A" <= c <= "Z":
            return ord(c) - ord("A")
        if "a" <= c <= "z":
            return ord(c) - ord("a") + 26
        if "0" <= c <= "9":
            return ord(c) - ord("0") + 52
        if c == "_":
            return 62
        return 63

    h = 0
    for char in type_name:
        h = (h * 63 + encode(char)) & 0xFFFFFFFF
    return h


def _canary(value: lldb.SBValue, type_name: str) -> str:
    """"" if the canary agrees, else why it does not.

    Zero and wrong are different answers and must not be merged. Canary's
    default constructor seeds zero (canary.hpp), so a zero magic means the
    object was never constructed -- a CPU that never came online, say -- while
    a non-zero mismatch means the bytes are somebody else's.
    """
    canary = value.GetChildMemberWithName("m_canary")
    if not canary.IsValid():
        return ""              # not a guarded type; nothing to disagree with
    magic = canary.GetChildMemberWithName("m_magic")
    if not magic.IsValid():
        return ""
    got = magic.GetValueAsUnsigned()
    if got == _magic(type_name):
        return ""
    return "unconstructed" if got == 0 else f"canary {got:#x}"


def _at(target: lldb.SBTarget, address: int, type_name: str) -> lldb.SBValue | None:
    kind = target.FindFirstType(type_name)
    if not kind.IsValid():
        return None
    return target.CreateValueFromAddress(
        type_name.rsplit("::", 1)[-1], lldb.SBAddress(address, target), kind)


def _word(value: lldb.SBValue) -> int | None:
    """The integer in |value|'s bytes. For std::atomic and the one-field wrappers
    around integers, which have no value of their own in a freestanding build."""
    if not value.IsValid():
        return None
    # A pointer's load address is what it points at, not where it is kept.
    if value.GetType().GetCanonicalType().IsPointerType():
        return None if value.GetValue() is None else value.GetValueAsUnsigned()
    address, size = value.GetLoadAddress(), value.GetByteSize()
    if address == lldb.LLDB_INVALID_ADDRESS or not 0 < size <= 8:
        return None
    error = lldb.SBError()
    raw = value.GetTarget().GetProcess().ReadMemory(address, size, error)
    return None if error.Fail() else int.from_bytes(raw, "little")


def _fixed(value: lldb.SBValue) -> float | None:
    """An ffl::Fixed, such as task::Weight: an integer counting 2**-bits, with
    bits its type's second argument."""
    raw = _word(value)
    bits = FIXED.search(value.GetType().GetCanonicalType().GetName() or "")
    return None if raw is None or bits is None else raw / (1 << int(bits.group(1)))


def _shown(number: int | None) -> str:
    """A field that could not be read says so; it is never shown as zero."""
    return "?" if number is None else str(number)


def _hex(number: int | None) -> str:
    return "?" if number is None else f"{number:#x}"


def _percpu(target: lldb.SBTarget, symbol: str, offset: int) -> lldb.SBValue | None:
    """A CPU_LOCAL variable's copy for the CPU whose offset this is."""
    template = _find_global(target, symbol)
    if template is None:
        return None
    where = _address_of(target, template)
    if where == lldb.LLDB_INVALID_ADDRESS:
        return None
    return target.CreateValueFromAddress(
        template.GetName(), lldb.SBAddress((where + offset) & MASK64, target),
        _type_of(template))


CURRENT_THREAD = "ours::mm::CpuLocal::Current<ours::task::Thread*>::CURRENT_INSTANCE"
CURRENT_SCHED = "ours::task::Scheduler::PER_CPU"


def _thread_summary(target: lldb.SBTarget, address: int) -> str:
    if address == 0:
        return "(none)"
    thread = _at(target, address, "ours::task::Thread")
    if thread is None:
        return f"{address:#x} (no ours::task::Thread type in the image)"
    bad = _canary(thread, "ours::task::Thread")
    if bad:
        return f"{address:#x} <{bad} -- not a Thread>"

    name = thread.GetChildMemberWithName("m_name").GetChildMemberWithName("name_")
    label = (name.GetSummary() or "?").strip('"') if name.IsValid() else "?"
    tid = thread.GetChildMemberWithName("m_tid")
    state = thread.GetChildMemberWithName("m_state")
    flags = thread.GetChildMemberWithName("m_flags")
    return (f"{label!r} tid={tid.GetValueAsUnsigned() if tid.IsValid() else '?'} "
            f"{state.GetValue() or '?'} [{flags.GetValue() or '?'}]")


CPU_MASKS = "ours::Cpu::STATES"
CPU_STATE = "ours::Cpu::State"


def _possible_cpus(target: lldb.SBTarget) -> int | None:
    """The kernel's mask of the CPUs this machine can have, or None if it cannot
    be read."""
    masks = _find_global(target, CPU_MASKS)
    states = target.FindFirstType(CPU_STATE)
    if masks is None or not states.IsValid():
        return None
    at = {state.GetName(): state.GetValueAsUnsigned() for state in states.GetEnumMembers()}
    size = masks.GetByteSize() // at["Count"]
    error = lldb.SBError()
    mask = target.GetProcess().ReadUnsignedFromMemory(
        masks.GetLoadAddress() + at["Possible"] * size, size, error)
    return None if error.Fail() else mask


def cpus(debugger: lldb.SBDebugger, command: str, exe_ctx: lldb.SBExecutionContext,
         result: lldb.SBCommandReturnObject, _internal) -> None:
    """What each CPU is running, from two independent places."""
    target = exe_ctx.GetTarget()
    if not target.IsValid():
        result.SetError("cpus: no target")
        return

    _, count, why = _offsets_table(target)
    if why:
        result.SetError(f"cpus: {why}")
        return

    # rqweight is the run queue's total, not any one thread's -- `kthread`
    # prints the per-thread weight, and two columns both called "weight" that
    # disagree is a trap.
    lines = [f"{'cpu':>3}  {'running':<44} {'queued':>6} {'rqweight':>9}  note"]
    seen = 0
    possible = _possible_cpus(target)
    if possible is None:
        result.SetError(f"cpus: {CPU_MASKS} cannot be read")
        return
    for cpu in range(count):
        if not possible >> cpu & 1:
            continue
        offset, _ = _offset_for_cpu(target, cpu)
        if offset is None:
            continue
        seen += 1

        pointer = _percpu(target, CURRENT_THREAD, offset)
        via_cpulocal = pointer.GetValueAsUnsigned() if pointer is not None else 0

        sched = _percpu(target, CURRENT_SCHED, offset)
        queued = weight = "?"
        via_sched = 0
        notes = []
        if sched is None:
            notes.append("no scheduler")
        else:
            bad = _canary(sched, "ours::task::Scheduler")
            if bad:
                notes.append(f"scheduler {bad}")
            fair_q = _word(_child(sched, "m_fair", "m_queue", "m_num_queued"))
            dl_q = _word(_child(sched, "m_deadline", "m_num_queued"))
            queued = "?" if fair_q is None or dl_q is None else str(fair_q + dl_q)
            total = _fixed(_child(sched, "m_fair", "m_load"))
            weight = "?" if total is None else f"{total:.4f}"
            current = _word(sched.GetChildMemberWithName("m_curr_thread"))
            if current is None:
                notes.append("curr_thread ?")
            via_sched = current or 0
            # The scheduler records the CPU it belongs to. If that disagrees with
            # the offset we used to reach it, the per-CPU offset table and the
            # scheduler disagree about who this is -- worth more than anything
            # else on the line.
            which = _word(sched.GetChildMemberWithName("m_which_cpu"))
            if which != cpu:
                notes.append(f"which_cpu={_shown(which)}")

        # Two independent answers to "what is running": the per-CPU Thread*
        # and the scheduler's own curr_thread. They are updated separately, so
        # a mismatch is either a context switch caught in the middle or a bug,
        # and either way it is the thing to look at.
        if via_cpulocal and via_sched and via_cpulocal != via_sched:
            notes.append(f"sched says {via_sched:#x}")

        lines.append(f"{cpu:>3}  {_thread_summary(target, via_cpulocal):<44} "
                     f"{queued:>6} {weight:>9}  {', '.join(notes)}")

    if seen == 0:
        result.SetError("cpus: no CPU has a per-CPU unit yet")
        return
    result.AppendMessage("\n".join(lines))


NODE_TABLE = "ours::mm::(anonymous namespace)::NODES"
ZONE_TABLE = "ours::mm::PmZone::TABLE"
PAGE_KIB = 4  # PAGE_SIZE; frames are counted in pages


def _pointers(table: lldb.SBValue) -> list[int] | None:
    """The pointers a (nested) std::array of them holds, read as memory."""
    error = lldb.SBError()
    raw = table.GetTarget().GetProcess().ReadMemory(table.GetLoadAddress(),
                                                    table.GetByteSize(), error)
    if error.Fail():
        return None
    return [int.from_bytes(raw[at:at + 8], "little") for at in range(0, len(raw), 8)]


def _frames(owner: lldb.SBValue, name: str) -> str:
    frames = _word(owner.GetChildMemberWithName(name))
    return "?" if frames is None else f"{frames} ({frames * PAGE_KIB // 1024} MiB)"


def nodes(debugger: lldb.SBDebugger, command: str, exe_ctx: lldb.SBExecutionContext,
          result: lldb.SBCommandReturnObject, _internal) -> None:
    """Physical memory nodes and their zones."""
    target = exe_ctx.GetTarget()
    if not target.IsValid():
        result.SetError("nodes: no target")
        return

    node_table = target.FindFirstGlobalVariable(NODE_TABLE)
    zone_table = target.FindFirstGlobalVariable(ZONE_TABLE)
    missing = [name for name, table in ((NODE_TABLE, node_table), (ZONE_TABLE, zone_table))
               if not table.IsValid()]
    if missing:
        result.SetError(f"nodes: cannot find {', '.join(missing)}")
        return
    registered, zones = _pointers(node_table), _pointers(zone_table)
    if registered is None or zones is None:
        result.SetError("nodes: the node or zone table is unreadable")
        return
    if not any(registered):
        result.SetError("nodes: no node is registered -- mm has not come up yet")
        return
    per_node = len(zones) // len(registered)

    lines = []
    for nid, pointer in enumerate(registered):
        if pointer == 0:
            continue
        node = _at(target, pointer, "ours::mm::PmNode")
        if node is None:
            lines.append(f"node {nid}: {pointer:#x} (no ours::mm::PmNode type)")
            continue
        bad = _canary(node, "ours::mm::PmNode")
        if bad:
            lines.append(f"node {nid}: {pointer:#x} <{bad} -- not a PmNode>")
            continue
        lines.append(f"node {nid} @ {pointer:#x}  "
                     f"start_pfn={_shown(_word(node.GetChildMemberWithName('m_start_pfn')))}"
                     f"  spanned={_frames(node, 'm_spanned_frames')}")
        for address in zones[nid * per_node:(nid + 1) * per_node]:
            if address == 0:
                continue
            zone = _at(target, address, "ours::mm::PmZone")
            if zone is None:
                lines.append(f"    zone @ {address:#x} (no ours::mm::PmZone type)")
                continue
            kind = zone.GetChildMemberWithName("m_type").GetValue() or "?"
            lines.append(f"    zone {kind:<8} @ {address:#x}"
                         f"  present={_frames(zone, 'm_present_frames')}"
                         f"  free={_frames(zone, 'm_free_frames')}"
                         f"  reserved={_frames(zone, 'm_reserved_frames')}")

    result.AppendMessage("\n".join(lines))


# --------------------------------------------------------------------------
# One thread, in the detail that answers "why is this not running".
# --------------------------------------------------------------------------


def _child(value: lldb.SBValue, *path: str) -> lldb.SBValue:
    """Walk a member path, tolerating a missing link rather than raising."""
    for name in path:
        if not value.IsValid():
            return value
        value = value.GetChildMemberWithName(name)
    return value


def _u(value: lldb.SBValue, default: int = 0) -> int:
    return value.GetValueAsUnsigned() if value.IsValid() else default


def _enum(value: lldb.SBValue) -> str:
    return (value.GetValue() or "?") if value.IsValid() else "?"


def _lock_holder(lock: lldb.SBValue) -> str:
    """A lock's holder word is 0 when free, else the holder's CPU number + 1:
    SpinLock's m_lockval (spin_lock.hpp), ChainLock's m_holder
    (chain_lock.cpp). Both sit inside a lockdep::Lock.

    That is the whole reason this is worth printing: a chain of threads stuck
    behind each other names the CPU to go and look at, which no other field does.
    """
    inner = _child(lock, "m_lock")
    word = _child(inner, "m_lockval")
    if not word.IsValid():
        word = _child(inner, "m_holder")
    raw = _word(word)
    if raw is None:
        return "?"
    return "free" if raw == 0 else f"held by cpu{raw - 1}"


def _placement(target: lldb.SBTarget, state: lldb.SBValue) -> tuple[str, str]:
    """(cpu, state) of SchedulerState::m_placement, an atomic pair."""
    value = _child(state, "m_placement", "m_value")
    kind = target.FindFirstType("ours::task::Placement::Value")
    if not value.IsValid() or not kind.IsValid():
        return "?", "?"
    pair = target.CreateValueFromAddress(
        "placement", lldb.SBAddress(value.GetLoadAddress(), target), kind)
    return _shown(_word(_child(pair, "cpu"))), _enum(_child(pair, "state"))


def _flag(value: lldb.SBValue, bit: int) -> str:
    """Whether |bit| is set in a flags word, or ? if it cannot be read."""
    word = _word(value)
    return "?" if word is None else "yes" if word & bit else "no"


def _thread_report(target: lldb.SBTarget, address: int, found_on: int | None) -> str:
    thread = _at(target, address, "ours::task::Thread")
    if thread is None:
        return f"{address:#x}: no ours::task::Thread type in the image"
    bad = _canary(thread, "ours::task::Thread")
    if bad:
        return f"{address:#x}: <{bad} -- not a Thread>"

    name = _child(thread, "m_name", "name_")
    label = (name.GetSummary() or "?").strip('"') if name.IsValid() else "?"
    state = _enum(_child(thread, "m_state"))

    context = _child(thread, "m_scheduler_state")
    waiter = _child(thread, "m_waiter_state")
    stack = _child(thread, "m_stack")

    on_cpu, placed = _placement(target, context)
    effective = _child(context, "m_profile", "effective")
    discipline = _enum(_child(effective, "discipline"))
    is_deadline = "Deadline" in discipline
    raw_weight = _word(_child(effective, "weight"))
    weight = _fixed(_child(effective, "weight"))
    dl_params = _child(effective, "deadline")
    raw_util = _word(_child(dl_params, "utilization"))
    util = _fixed(_child(dl_params, "utilization"))
    dl_cap = _word(_child(dl_params, "capacity"))
    dl_period = _word(_child(dl_params, "deadline"))
    idle = _word(_child(thread, "m_is_idle")) == 1
    queue = _child(waiter, "m_waitqueue")
    queue_at = _word(queue)

    base, size = _word(_child(stack, "m_base")), _word(_child(stack, "m_size"))
    sp = _word(_child(thread, "m_arch_thread", "m_sp"))
    aspace = _word(_child(thread, "m_aspace"))
    stacked = base is not None and size is not None

    sched_detail = (
        f"  sched    util={'?' if util is None else f'{util:.4f}'}"
        f"  cap={_shown(dl_cap)}ns/{_shown(dl_period)}ns"
        if is_deadline else
        f"  sched    weight={'?' if weight is None else f'{weight:.4f} (raw {raw_weight})'}"
    )

    out = [
        f"{label!r} tid={_shown(_word(_child(thread, 'm_tid')))} @ {address:#x}",
        f"  state    {state}   signals {_enum(_child(thread, 'm_signals'))}"
        f"   flags {_enum(_child(thread, 'm_flags'))}{'  (idle thread)' if idle else ''}",
        f"  cpu      on={on_cpu} ({placed})"
        f" last={_shown(_word(_child(context, 'm_last_cpu')))}"
        f" wake={_shown(_word(_child(context, 'm_wake_cpu')))}",
        f"{sched_detail}"
        f"  discipline={discipline}"
        f"  active={_flag(_child(context, 'm_runqueue_state', 'm_flags'), 1)}",
        f"  blocked  waitqueue={_hex(queue_at)}"
        f"  status={_enum(_child(waiter, 'm_blocked_status'))}"
        f"  interruptible={_enum(_child(waiter, 'm_interruptible'))}",
        f"  locks    resource={_lock_holder(_child(thread, 'm_resource_lock'))}"
        f"  pi={_lock_holder(_child(thread, 'm_pi_lock'))}",
        f"  stack    [{_hex(base)}, {_hex(base + size if stacked else None)})"
        f" {_shown(size)} bytes  sp={_hex(sp)}",
        f"  aspace   {_hex(aspace)}{'  (kernel thread)' if aspace == 0 else ''}",
    ]

    # Only things that are actually wrong. The transient run-queue state is
    # deliberately NOT checked: kernel/include/ours/task/scheduler_state.hpp
    # records that Rescheduling is never cleared and DequeueDelayed is never
    # written, so a thread sitting in either is the known defect, not news --
    # and a command that cries wolf about it stops being read.
    alarms = []
    if state == "Parked" and queue_at == 0:
        alarms.append("Parked with no wait queue -- nothing will wake this")
    # An idle thread is never queued, so it weighs nothing and nothing divides by it.
    if is_deadline:
        if raw_util == 0 and not idle and state in ("Running", "Ready"):
            alarms.append("effective deadline utilization is 0")
    elif raw_weight == 0 and not idle and state in ("Running", "Ready"):
        alarms.append("effective weight is 0 -- avg_vruntime() divides by this")
    if found_on is not None and on_cpu != str(found_on):
        alarms.append(f"running on cpu{found_on} but placed on cpu{on_cpu}")
    if sp and stacked and size and not base <= sp <= base + size and state != "Running":
        alarms.append(f"sp {sp:#x} is outside its own kernel stack")
    for alarm in alarms:
        out.append(f"  !!       {alarm}")
    return "\n".join(out)


# Named kthread, not thread: lldb already has a `thread` command and will not
# let a script shadow it.
def kthread(debugger: lldb.SBDebugger, command: str, exe_ctx: lldb.SBExecutionContext,
           result: lldb.SBCommandReturnObject, _internal) -> None:
    """kthread            the thread on the selected CPU
       kthread <cpu>      the thread running on that CPU
       kthread 0x<addr>   that Thread, wherever it came from
    """
    target = exe_ctx.GetTarget()
    if not target.IsValid():
        result.SetError("kthread: no target")
        return

    argument = command.strip()

    # 0x means an address, anything else a CPU number. Distinguishing by
    # magnitude would be cleverer and would misread cpu 0x10 one day.
    if argument.startswith("0x"):
        try:
            result.AppendMessage(_thread_report(target, int(argument, 16), None))
        except ValueError:
            result.SetError(f"kthread: {argument} is not an address")
        return

    if argument:
        try:
            cpu = int(argument)
        except ValueError:
            result.SetError("kthread: usage: kthread [cpu | 0xaddress]")
            return
        offset, why = _offset_for_cpu(target, cpu)
        if offset is None:
            result.SetError(f"kthread: {why}")
            return
    else:
        frame = exe_ctx.GetFrame()
        if not frame.IsValid():
            result.SetError("kthread: no frame; name a CPU: kthread <cpu>")
            return
        offset, why = _offset_for_current(frame)
        if offset is None:
            result.SetError(f"kthread: {why}")
            return
        cpu = _u(_percpu(target, "ours::mm::CpuLocal::CURRENT_CPUNUM", offset))

    pointer = _percpu(target, CURRENT_THREAD, offset)
    if pointer is None or _u(pointer) == 0:
        result.SetError(f"kthread: cpu{cpu} has no current thread")
        return
    result.AppendMessage(_thread_report(target, _u(pointer), cpu))
