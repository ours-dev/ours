"""Live kernel runtime state read from guest memory through QMP + DWARF.

Reads per-CPU Scheduler and current Thread objects plus physical memory PmNode
and PmZone tables using link symbols from `llvm-nm` and struct/enum layouts
extracted once from `vmours` via `dwarfdump`/`llvm-dwarfdump`. No guest code
runs and QEMU is never halted; every object is checked against its gktl::Canary
magic to guard against offline CPUs and torn lockless reads.
"""
from __future__ import annotations

import re
import shutil
import struct
import subprocess
from dataclasses import dataclass
from pathlib import Path
from typing import Callable

from ours.monitor import dwarf_fallback, model, runtime_consistency

PAGE_SIZE = 4096

RUNTIME_SYMBOLS = (
    "ours::mm::CpuLocal::CPU_OFFSETS",
    "ours::mm::CpuLocal::Current<ours::task::Thread*>::CURRENT_INSTANCE",
    "ours::mm::CpuLocal::Current<ours::task::Scheduler>::CURRENT_INSTANCE",
    "ours::mm::(anonymous namespace)::NODES",
    "ours::mm::PmZone::TABLE",
)

# (logical_key, dwarf_name, decl_file_substr, required_members)
STRUCT_SPECS = (
    ("Scheduler", "Scheduler", "ours/task/scheduler.hpp",
     ("m_canary", "m_rqlock", "m_which_cpu", "m_curr_thread", "m_fair", "m_deadline",
      "m_num_runnable", "m_idle_thread")),
    ("FairScheduler", "FairScheduler", "ours/task/fair.hpp",
     ("m_queue", "m_load", "m_num_runnable")),
    ("FairRunQueue", "FairRunQueue", "ours/task/fair.hpp",
     ("m_num_queued",)),
    ("DeadlineScheduler", "DeadlineScheduler", "ours/task/deadline.hpp",
     ("m_num_queued", "m_utilization", "m_num_runnable")),
    ("Thread", "Thread", "ours/task/thread.hpp",
     ("m_canary", "m_arch_thread", "m_name", "m_aspace", "m_user_thread", "m_stack", "m_tid",
      "m_resource_lock", "m_flags", "m_state", "m_pi_lock", "m_scheduler_state",
      "m_waiter_state")),
    ("Stack", "Stack", "ours/mm/stack.hpp", ("m_base", "m_size")),
    ("ChainSpinLock", "ChainSpinLock", "ours/sync/chain_spin_lock.hpp", ("m_holder",)),
    ("SchedulerState", "SchedulerState", "ours/task/scheduler_state.hpp",
     ("m_profile", "m_last_cpu", "m_placement", "m_wake_cpu")),
    ("Profile", "Profile", "ours/task/scheduler_profiles.hpp", ("effective",)),
    ("EffectiveProfile", "EffectiveProfile", "ours/task/scheduler_profiles.hpp",
     ("weight", "deadline", "discipline")),
    ("DeadlineParams", "DeadlineParams", "ours/task/scheduler_profiles.hpp",
     ("capacity", "deadline", "utilization")),
    ("PlacementValue", "Value", "ours/task/scheduler_state.hpp", ("cpu", "state")),
    ("WaiterState", "WaiterState", "ours/task/wait_queue_base.hpp", ("m_waitqueue",)),
    ("PmNode", "PmNode", "ours/mm/pm_node.hpp",
     ("m_canary", "m_id", "m_hard_affinity", "m_work_cpus", "m_start_pfn", "m_spanned_frames",
      "m_short_zones")),
    ("PmZone", "PmZone", "ours/mm/pm_zone.hpp",
     ("m_canary", "m_nid", "m_lock", "m_type", "m_start_pfn", "m_present_frames",
      "m_free_frames", "m_spanned_frames", "m_reserved_frames", "m_watermarks")),
    ("Watermarks", "Watermarks", "ours/mm/priv/admission.hpp", ("min", "low", "high")),
)

OPTIONAL_STRUCT_SPECS = (
    ("X86Thread", "X86Thread", "ours/arch/thread.hpp", ("m_sp",)),
)

# (logical_key, dwarf_name, decl_file_substr)
ENUM_SPECS = (
    ("ThreadState", "State", "ours/task/thread.hpp"),
    ("ThreadFlags", "Flags", "ours/task/thread.hpp"),
    ("PlacementState", "State", "ours/task/scheduler_state.hpp"),
    ("Discipline", "Discipline", "ours/task/scheduler_profiles.hpp"),
    ("ZoneType", "ZoneType", "ours/mm/types.hpp"),
)

FIXED_BITS_RE = re.compile(r"Fixed<[^,<>]+,\s*(\d+)")
DIE_HEADER_RE = re.compile(r"^0x[0-9a-f]+: (DW_TAG_\w+)")
CHILD_HEADER_RE = re.compile(r"^0x[0-9a-f]+:   (DW_TAG_\w+)")
TOP_ATTR_NAME_RE = re.compile(r"^              DW_AT_name\t\(\"([^\"]+)\"\)", re.M)
TOP_ATTR_SIZE_RE = re.compile(r"^              DW_AT_byte_size\t\(([^)]+)\)", re.M)
TOP_ATTR_FILE_RE = re.compile(r"^              DW_AT_decl_file\t\(\"([^\"]+)\"\)", re.M)
TOP_ATTR_TYPE_RE = re.compile(r"^              DW_AT_type\t\([^)]*\"([^\"]+)\"\)", re.M)
ANY_NAME_RE = re.compile(r"DW_AT_name\t\(\"([^\"]+)\"\)")
ANY_LOC_RE = re.compile(r"DW_AT_data_member_location\t\(([^)]+)\)")
ANY_CONST_RE = re.compile(r"DW_AT_const_value\t\(([^)]+)\)")


def magic(type_name: str) -> int:
    """Reproduces gktl::magic() from kernel/lib/gktl/include/gktl/canary.hpp."""
    def encode(char: str) -> int:
        if "A" <= char <= "Z":
            return ord(char) - ord("A")
        if "a" <= char <= "z":
            return ord(char) - ord("a") + 26
        if "0" <= char <= "9":
            return ord(char) - ord("0") + 52
        if char == "_":
            return 62
        return 63

    hashed = 0
    for char in type_name:
        hashed = (hashed * 63 + encode(char)) & 0xFFFFFFFF
    return hashed


MAGIC_SCHEDULER = magic("ours::task::Scheduler")
MAGIC_THREAD = magic("ours::task::Thread")
MAGIC_PM_NODE = magic("ours::mm::PmNode")
MAGIC_PM_ZONE = magic("ours::mm::PmZone")


@dataclass(frozen=True)
class RuntimeSymbols:
    offsets: int
    offsets_size: int
    current_thread: int
    current_scheduler: int
    nodes: int
    nodes_size: int
    zones: int
    zones_size: int


@dataclass(frozen=True)
class StructInfo:
    size: int
    members: dict[str, int]


@dataclass(frozen=True)
class DwarfLayout:
    structs: dict[str, StructInfo]
    enums: dict[str, dict[int, str]]
    weight_bits: int = 16
    util_bits: int = 30


@dataclass(frozen=True)
class RuntimeLayout:
    symbols: RuntimeSymbols
    dwarf: DwarfLayout


def parse_runtime_symbols(listing: str) -> RuntimeSymbols:
    """Extracts the runtime structure symbols from `llvm-nm -C --print-size`."""
    found: dict[str, tuple[int, int]] = {}
    for line in listing.splitlines():
        fields = line.split()
        if len(fields) < 3:
            continue
        sized = len(fields) > 3 and len(fields[1]) > 1
        name = " ".join(fields[3 if sized else 2:])
        if name in RUNTIME_SYMBOLS:
            found[name] = (int(fields[0], 16), int(fields[1], 16) if sized else 0)
    missing = [name for name in RUNTIME_SYMBOLS if name not in found]
    if missing:
        raise model.Mismatch(f"the kernel ELF has no {', '.join(missing)}")
    offsets, thread_sym, sched_sym, nodes, zones = (found[name] for name in RUNTIME_SYMBOLS)
    return RuntimeSymbols(
        offsets=offsets[0], offsets_size=offsets[1],
        current_thread=thread_sym[0], current_scheduler=sched_sym[0],
        nodes=nodes[0], nodes_size=nodes[1],
        zones=zones[0], zones_size=zones[1],
    )


def _int_value(token: str) -> int:
    return int(token.strip().split()[0], 0)


def parse_dwarf(text: str) -> DwarfLayout:
    """Parses `dwarfdump --show-children --recurse-depth=1` output into offsets and enums."""
    structs: dict[str, StructInfo] = {}
    enums: dict[str, dict[int, str]] = {}
    weight_bits: int | None = None
    util_bits: int | None = None

    all_struct_specs = STRUCT_SPECS + OPTIONAL_STRUCT_SPECS
    blocks = re.split(r"\n(?=0x[0-9a-f]+: DW_TAG_)", text)
    for block in blocks:
        header = DIE_HEADER_RE.match(block)
        if not header:
            continue
        tag = header.group(1)
        m_name = TOP_ATTR_NAME_RE.search(block)
        m_file = TOP_ATTR_FILE_RE.search(block)
        if not m_name or not m_file:
            continue
        name = m_name.group(1)
        decl_file = m_file.group(1)

        if tag == "DW_TAG_typedef":
            m_type = TOP_ATTR_TYPE_RE.search(block)
            if not m_type:
                continue
            m_bits = FIXED_BITS_RE.search(m_type.group(1))
            if not m_bits:
                continue
            if name == "Weight" and weight_bits is None and "ours/task/" in decl_file:
                weight_bits = int(m_bits.group(1))
            elif name == "Utilization" and util_bits is None and "ours/task/" in decl_file:
                util_bits = int(m_bits.group(1))
            continue

        m_size = TOP_ATTR_SIZE_RE.search(block)
        if not m_size:
            continue

        if tag in ("DW_TAG_class_type", "DW_TAG_structure_type"):
            matched_keys = [
                key for key, spec_name, file_sub, _ in all_struct_specs
                if spec_name == name and file_sub in decl_file and key not in structs
            ]
            if not matched_keys:
                continue
            members: dict[str, int] = {}
            for child in re.split(r"\n(?=0x[0-9a-f]+:   DW_TAG_)", block)[1:]:
                ch = CHILD_HEADER_RE.match(child)
                if not ch or ch.group(1) != "DW_TAG_member":
                    continue
                cn = ANY_NAME_RE.search(child)
                cl = ANY_LOC_RE.search(child)
                if cn and cl:
                    members[cn.group(1)] = _int_value(cl.group(1))
            if members:
                size = _int_value(m_size.group(1))
                for key in matched_keys:
                    structs[key] = StructInfo(size=size, members=members)

        elif tag == "DW_TAG_enumeration_type":
            matched_enums = [
                key for key, spec_name, file_sub in ENUM_SPECS
                if spec_name == name and file_sub in decl_file and key not in enums
            ]
            if not matched_enums:
                continue
            values: dict[int, str] = {}
            for child in re.split(r"\n(?=0x[0-9a-f]+:   DW_TAG_)", block)[1:]:
                ch = CHILD_HEADER_RE.match(child)
                if not ch or ch.group(1) != "DW_TAG_enumerator":
                    continue
                cn = ANY_NAME_RE.search(child)
                cv = ANY_CONST_RE.search(child)
                if cn and cv:
                    values[_int_value(cv.group(1))] = cn.group(1)
            if values:
                for key in matched_enums:
                    enums[key] = values

    missing: list[str] = []
    for key, _, _, required in STRUCT_SPECS:
        info = structs.get(key)
        if info is None:
            missing.append(key)
            continue
        absent = [field for field in required if field not in info.members]
        if absent:
            missing.append(f"{key}.{','.join(absent)}")
    for key, _, _ in ENUM_SPECS:
        if key not in enums:
            missing.append(f"enum {key}")
    if missing:
        raise model.Mismatch(f"DWARF layout incomplete: {', '.join(missing)}")

    return DwarfLayout(
        structs=structs,
        enums=enums,
        weight_bits=weight_bits if weight_bits is not None else 16,
        util_bits=util_bits if util_bits is not None else 30,
    )


def find_dwarfdump() -> str | None:
    for tool in ("dwarfdump", "llvm-dwarfdump"):
        found = shutil.which(tool)
        if found:
            return found
    return None


def load_layout(elf: Path, nm_listing: str,
                dwarfdump_bin: str | None = None) -> tuple[RuntimeLayout | None, str | None]:
    """Loads symbols and DWARF struct layouts from |elf|, degrading gracefully."""
    try:
        symbols = parse_runtime_symbols(nm_listing)
    except model.Mismatch as error:
        return None, str(error)

    tool = dwarfdump_bin or find_dwarfdump()
    if not tool:
        try:
            return RuntimeLayout(symbols=symbols, dwarf=dwarf_fallback.load_dwarf_fallback(elf)), None
        except model.Mismatch as error:
            return None, str(error)

    names = sorted(
        {spec[1] for spec in STRUCT_SPECS + OPTIONAL_STRUCT_SPECS}
        | {spec[1] for spec in ENUM_SPECS}
        | {"Weight", "Utilization"}
    )
    cmd = [tool, "--show-children", "--recurse-depth=1"]
    for name in names:
        cmd.append(f"--name={name}")
    cmd.append(str(elf))
    try:
        proc = subprocess.run(cmd, capture_output=True, text=True, errors="replace", timeout=30)
        if proc.returncode == 0:
            return RuntimeLayout(symbols=symbols, dwarf=parse_dwarf(proc.stdout)), None
        tool_error = proc.stderr.strip() or f"{tool} exited with {proc.returncode}"
    except (OSError, subprocess.SubprocessError, model.Mismatch) as error:
        tool_error = str(error)
    try:
        return RuntimeLayout(symbols=symbols, dwarf=dwarf_fallback.load_dwarf_fallback(elf)), None
    except model.Mismatch as fallback_error:
        return None, f"{tool_error}; fallback failed: {fallback_error}"


def _u8(buf: bytes, off: int) -> int:
    return buf[off]


def _u16(buf: bytes, off: int) -> int:
    return struct.unpack_from("<H", buf, off)[0]


def _u32(buf: bytes, off: int) -> int:
    return struct.unpack_from("<I", buf, off)[0]


def _u64(buf: bytes, off: int) -> int:
    return struct.unpack_from("<Q", buf, off)[0]


def _i64(buf: bytes, off: int) -> int:
    return struct.unpack_from("<q", buf, off)[0]


def _lock_holder(word: int) -> str:
    return "free" if word == 0 else f"held by cpu{word - 1}"


def _cstr(buf: bytes, off: int, length: int = 32) -> str:
    raw = buf[off:off + length].split(b"\0", 1)[0]
    return raw.decode("utf-8", errors="replace")


def _bitmask_cpus(mask: int) -> list[int]:
    cpus = []
    bit = 0
    while mask:
        if mask & 1:
            cpus.append(bit)
        mask >>= 1
        bit += 1
    return cpus


def _decode_flags(raw: int, table: dict[int, str]) -> list[str]:
    names = []
    for bit, name in sorted(table.items()):
        if bit > 0 and (raw & bit) == bit:
            names.append(name)
    return names


class RuntimeReader:
    """Reads live Scheduler, Thread, PmNode, and PmZone state through QMP."""

    def __init__(self, layout: RuntimeLayout, cpus: int):
        self._layout = layout
        self._cpus = cpus

    def _s(self, name: str) -> StructInfo:
        return self._layout.dwarf.structs[name]

    def _enum(self, name: str, value: int) -> str:
        return self._layout.dwarf.enums[name].get(value, f"0x{value:x}")

    def sample(self, read: model.Read) -> dict:
        syms = self._layout.symbols
        raw_offsets = read(model.SLIDE + syms.offsets, syms.offsets_size)
        if self._cpus * 8 > len(raw_offsets):
            raise model.Mismatch(f"CPU_OFFSETS has room for fewer than {self._cpus} CPUs")
        offsets = [row[0] for row in struct.iter_unpack("<q", raw_offsets[:self._cpus * 8])]

        cpus_out = [
            runtime_consistency.sample_stable_cpu(self, read, cpu, offset)
            for cpu, offset in enumerate(offsets)
        ]
        nodes_out = self._read_nodes(read)
        return {
            "available": True,
            "reason": None,
            "cpus": cpus_out,
            "nodes": nodes_out,
        }

    def _read_cpu(self, read: model.Read, cpu: int, offset: int,
                  thread_cache: dict[int, dict]) -> dict:
        syms = self._layout.symbols
        if offset == 0:
            return {
                "cpu": cpu, "online": False, "sched_ok": False, "which_cpu": None,
                "fair_queued": 0, "deadline_queued": 0, "queued": 0,
                "fair_runnable": 0, "deadline_runnable": 0, "runnable": 0,
                "fair_load": 0.0, "deadline_util": 0.0, "rqlock": "free",
                "curr_mismatch": False, "notes": ["no per-CPU unit"], "thread": None,
            }

        ptr_addr = (model.SLIDE + syms.current_thread + offset) & model.MASK
        via_cpulocal = _u64(read(ptr_addr, 8), 0)

        sched_info = self._s("Scheduler")
        sched_addr = (model.SLIDE + syms.current_scheduler + offset) & model.MASK
        sbuf = read(sched_addr, sched_info.size)
        sm = sched_info.members

        canary = _u32(sbuf, sm["m_canary"])
        if canary == 0 and via_cpulocal == 0:
            return {
                "cpu": cpu, "online": False, "sched_ok": False, "which_cpu": None,
                "fair_queued": 0, "deadline_queued": 0, "queued": 0,
                "fair_runnable": 0, "deadline_runnable": 0, "runnable": 0,
                "fair_load": 0.0, "deadline_util": 0.0, "rqlock": "free",
                "curr_mismatch": False, "notes": ["offline"], "thread": None,
            }

        notes: list[str] = []
        sched_ok = canary == MAGIC_SCHEDULER
        if not sched_ok:
            notes.append(f"scheduler canary 0x{canary:x}")

        which_cpu = _u32(sbuf, sm["m_which_cpu"])
        if sched_ok and which_cpu != cpu:
            notes.append(f"which_cpu={which_cpu}")

        rqlock = _lock_holder(_u64(sbuf, sm["m_rqlock"]))
        via_sched = _u64(sbuf, sm["m_curr_thread"])
        runnable = _u64(sbuf, sm["m_num_runnable"])

        fair_off = sm["m_fair"]
        fm = self._s("FairScheduler").members
        fqm = self._s("FairRunQueue").members
        fair_queued = _u64(sbuf, fair_off + fm["m_queue"] + fqm["m_num_queued"])
        fair_runnable = _u64(sbuf, fair_off + fm["m_num_runnable"])
        raw_load = _i64(sbuf, fair_off + fm["m_load"])
        fair_load = round(raw_load / (1 << self._layout.dwarf.weight_bits), 4)

        dl_off = sm["m_deadline"]
        dm = self._s("DeadlineScheduler").members
        dl_queued = _u64(sbuf, dl_off + dm["m_num_queued"])
        dl_runnable = _u64(sbuf, dl_off + dm["m_num_runnable"])
        raw_dl_util = _i64(sbuf, dl_off + dm["m_utilization"])
        deadline_util = round(raw_dl_util / (1 << self._layout.dwarf.util_bits), 4)

        curr_mismatch = bool(via_cpulocal and via_sched and via_cpulocal != via_sched)
        if curr_mismatch:
            notes.append(f"sched says 0x{via_sched:x}")

        thread_addr = via_cpulocal or via_sched
        thread_info = self._read_thread(read, thread_addr, cpu, thread_cache) if thread_addr else None

        return {
            "cpu": cpu,
            "online": True,
            "sched_ok": sched_ok,
            "which_cpu": which_cpu,
            "fair_queued": fair_queued,
            "deadline_queued": dl_queued,
            "queued": fair_queued + dl_queued,
            "fair_runnable": fair_runnable,
            "deadline_runnable": dl_runnable,
            "runnable": runnable,
            "fair_load": fair_load,
            "deadline_util": deadline_util,
            "rqlock": rqlock,
            "curr_mismatch": curr_mismatch,
            "notes": notes,
            "thread": thread_info,
        }

    def _read_thread(self, read: model.Read, addr: int, on_cpu: int,
                     cache: dict[int, dict]) -> dict:
        if addr in cache:
            return dict(cache[addr])
        t_info = self._s("Thread")
        tbuf = read(addr, t_info.size)
        tm = t_info.members
        canary = _u32(tbuf, tm["m_canary"])
        if canary != MAGIC_THREAD:
            label = "unconstructed" if canary == 0 else f"canary 0x{canary:x}"
            return {"addr": f"0x{addr:x}", "error": label, "alarms": []}

        name = _cstr(tbuf, tm["m_name"], 32)
        tid = _u64(tbuf, tm["m_tid"])
        aspace = _u64(tbuf, tm["m_aspace"])
        user_thread = _u64(tbuf, tm["m_user_thread"])
        raw_state = _u16(tbuf, tm["m_state"])
        state = self._enum("ThreadState", raw_state)
        raw_flags = _u32(tbuf, tm["m_flags"])
        flags = _decode_flags(raw_flags, self._layout.dwarf.enums["ThreadFlags"])
        idle = "Idle" in flags

        resource_lock = _lock_holder(_u64(tbuf, tm["m_resource_lock"]))
        pi_off = tm["m_pi_lock"] + self._s("ChainSpinLock").members["m_holder"]
        pi_lock = _lock_holder(_u64(tbuf, pi_off))

        stack_off = tm["m_stack"]
        stack_m = self._s("Stack").members
        stack_base = _u64(tbuf, stack_off + stack_m["m_base"])
        stack_size = _u64(tbuf, stack_off + stack_m["m_size"])
        stack_sp: int | None = None
        stack_used: int | None = None
        if "X86Thread" in self._layout.dwarf.structs:
            sp_off = tm["m_arch_thread"] + self._s("X86Thread").members["m_sp"]
            stack_sp = _u64(tbuf, sp_off)
            if stack_base and stack_size and stack_base <= stack_sp <= stack_base + stack_size:
                stack_used = (stack_base + stack_size) - stack_sp

        ss_off = tm["m_scheduler_state"]
        ssm = self._s("SchedulerState").members
        last_cpu = _u32(tbuf, ss_off + ssm["m_last_cpu"])
        wake_cpu = _u32(tbuf, ss_off + ssm["m_wake_cpu"])

        place_off = ss_off + ssm["m_placement"]
        pvm = self._s("PlacementValue").members
        placement_cpu = _u32(tbuf, place_off + pvm["cpu"])
        placement_state = self._enum("PlacementState", _u8(tbuf, place_off + pvm["state"]))

        eff_off = (ss_off + ssm["m_profile"]
                   + self._s("Profile").members["effective"])
        effm = self._s("EffectiveProfile").members
        discipline = self._enum("Discipline", _u32(tbuf, eff_off + effm["discipline"]))
        raw_weight = _i64(tbuf, eff_off + effm["weight"])
        weight = round(raw_weight / (1 << self._layout.dwarf.weight_bits), 4)

        dl_off = eff_off + effm["deadline"]
        dlm = self._s("DeadlineParams").members
        dl_cap = _i64(tbuf, dl_off + dlm["capacity"])
        dl_period = _i64(tbuf, dl_off + dlm["deadline"])
        raw_util = _i64(tbuf, dl_off + dlm["utilization"])
        dl_util = round(raw_util / (1 << self._layout.dwarf.util_bits), 4)

        wq_off = tm["m_waiter_state"] + self._s("WaiterState").members["m_waitqueue"]
        waitqueue = _u64(tbuf, wq_off)

        alarms: list[str] = []
        if state == "Parked" and waitqueue == 0:
            alarms.append("Parked 状态但没有等待队列")
        is_deadline = "Deadline" in discipline
        if is_deadline:
            if raw_util == 0 and not idle and state in ("Running", "Ready"):
                alarms.append("Deadline 有效利用率为 0")
        elif raw_weight == 0 and not idle and state in ("Running", "Ready"):
            alarms.append("Fair 有效权重为 0")
        if (not idle and placement_state == "Running"
                and placement_cpu != on_cpu and state == "Running"):
            alarms.append(f"运行核 CPU {on_cpu} 与放置核 CPU {placement_cpu} 不一致")
        if (stack_sp and stack_base and stack_size
                and not (stack_base <= stack_sp <= stack_base + stack_size)
                and state != "Running"):
            alarms.append(f"内核栈指针 SP 0x{stack_sp:x} 越界")

        result = {
            "addr": f"0x{addr:x}",
            "name": name or "(unnamed)",
            "tid": tid,
            "state": state,
            "flags": flags,
            "idle": idle,
            "kernel": user_thread == 0,
            "aspace": f"0x{aspace:x}" if aspace else None,
            "discipline": discipline,
            "weight": weight,
            "raw_weight": raw_weight,
            "deadline_util": dl_util,
            "deadline_cap_ns": dl_cap,
            "deadline_period_ns": dl_period,
            "placement_cpu": placement_cpu,
            "placement_state": placement_state,
            "last_cpu": last_cpu,
            "wake_cpu": wake_cpu,
            "waitqueue": f"0x{waitqueue:x}" if waitqueue else None,
            "resource_lock": resource_lock,
            "pi_lock": pi_lock,
            "stack_base": f"0x{stack_base:x}" if stack_base else None,
            "stack_size": stack_size,
            "stack_sp": f"0x{stack_sp:x}" if stack_sp is not None else None,
            "stack_used": stack_used,
            "alarms": alarms,
        }
        cache[addr] = result
        return result

    def _read_zone(self, read: model.Read, zone_ptr: int) -> dict | None:
        zone_info = self._s("PmZone")
        zm = zone_info.members
        wm = self._s("Watermarks").members
        zbuf = read(zone_ptr, zone_info.size)
        if _u32(zbuf, zm["m_canary"]) != MAGIC_PM_ZONE:
            return None
        present = _u64(zbuf, zm["m_present_frames"])
        free = _u64(zbuf, zm["m_free_frames"])
        spanned = _u64(zbuf, zm["m_spanned_frames"])
        reserved = _u64(zbuf, zm["m_reserved_frames"])
        w_off = zm["m_watermarks"]
        w_min = _u64(zbuf, w_off + wm["min"])
        w_low = _u64(zbuf, w_off + wm["low"])
        w_high = _u64(zbuf, w_off + wm["high"])
        if present > 0 and free < w_min:
            status = "min"
        elif present > 0 and free < w_low:
            status = "low"
        else:
            status = "ok"
        return {
            "type": self._enum("ZoneType", _u32(zbuf, zm["m_type"])),
            "addr": f"0x{zone_ptr:x}",
            "start_pfn": _u64(zbuf, zm["m_start_pfn"]),
            "present_frames": present,
            "free_frames": free,
            "reserved_frames": reserved,
            "used_frames": max(0, present - free - reserved),
            "spanned_frames": spanned,
            "watermark_min": w_min,
            "watermark_low": w_low,
            "watermark_high": w_high,
            "lock": _lock_holder(_u64(zbuf, zm["m_lock"])),
            "status": status,
        }

    def _read_nodes(self, read: model.Read) -> list[dict]:
        syms = self._layout.symbols
        if syms.nodes_size == 0 or syms.zones_size == 0:
            return []
        raw_nodes = read(model.SLIDE + syms.nodes, syms.nodes_size)
        raw_zones = read(model.SLIDE + syms.zones, syms.zones_size)
        node_ptrs = [row[0] for row in struct.iter_unpack("<Q", raw_nodes)]
        zone_ptrs = [row[0] for row in struct.iter_unpack("<Q", raw_zones)]
        if not node_ptrs or len(zone_ptrs) % len(node_ptrs) != 0:
            return []
        per_node = len(zone_ptrs) // len(node_ptrs)

        node_info = self._s("PmNode")
        nm = node_info.members

        nodes_out = []
        for nid, node_ptr in enumerate(node_ptrs):
            if node_ptr == 0:
                continue
            nbuf = read(node_ptr, node_info.size)
            canary = _u32(nbuf, nm["m_canary"])
            if canary != MAGIC_PM_NODE:
                continue
            zones_out = []
            for zone_ptr in zone_ptrs[nid * per_node:(nid + 1) * per_node]:
                if zone_ptr == 0:
                    continue
                zone = runtime_consistency.stabilize_zone_read(
                    lambda zp=zone_ptr: self._read_zone(read, zp)
                )
                if zone is not None:
                    zones_out.append(zone)
            work_mask = _u64(nbuf, nm["m_work_cpus"])
            hard_mask = _u64(nbuf, nm["m_hard_affinity"])
            nodes_out.append({
                "nid": _u32(nbuf, nm["m_id"]),
                "addr": f"0x{node_ptr:x}",
                "cpu_mask": _bitmask_cpus(work_mask or hard_mask),
                "start_pfn": _u64(nbuf, nm["m_start_pfn"]),
                "spanned_frames": _u64(nbuf, nm["m_spanned_frames"]),
                "short_zones": _u32(nbuf, nm["m_short_zones"]),
                "zones": zones_out,
            })
        return nodes_out
