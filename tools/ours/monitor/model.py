"""The kernel's counters as they lie in its memory, read from outside it.

gktl::Counter keeps one 8-byte slot a counter in each CPU's unit, in the order of
the descriptors, and CpuLocal::CPU_OFFSETS says how far each CPU's unit is from
the linked template (as tools/ours/emu/lldb_ours.py reads any CPU_LOCAL). A
count is read while its CPU writes it: each is a value it really had, and a
reading of all of them is no snapshot.
"""
from __future__ import annotations

import json
import re
import struct
from dataclasses import dataclass
from pathlib import Path
from typing import Callable

from ours.emu.gdb_session import SLIDE as SLIDE_TEXT

# Where the kernel is loaded, KASLR off.
SLIDE = int(SLIDE_TEXT, 16)
MASK = (1 << 64) - 1

# gktl::Counter::Type, and how each folds the CPUs' counts into one.
FOLDS = ("sum", "min", "max")
SUM = FOLDS.index("sum")

# gktl::Counter::Descriptor: name, type, unit, flags.
DESCRIPTOR = struct.Struct("<61sBBB")
# IdlePowerThread's HaltClock: sequence, halted_ns, since_ns.
HALT_CLOCK = struct.Struct("<I4xqq")
NAME = re.compile(rb"[a-z0-9_]+(\.[a-z0-9_]+)+")

SYMBOLS = ("__gktl_counter_desc_start", "__gktl_counter_desc_end", "__gktl_counter_start",
           "ours::mm::CpuLocal::CPU_OFFSETS",
           "ours::task::(anonymous namespace)::HALT_CLOCK")

# (address, size) to that much of the guest's memory.
Read = Callable[[int, int], bytes]


class Mismatch(Exception):
    """The files of the build do not describe the machine being read."""


class NotReady(Exception):
    """The kernel has not set up what is being read yet."""


@dataclass(frozen=True)
class Layout:
    """Link addresses of what a reading starts from."""
    descriptors: int
    descriptors_end: int
    counts: int
    offsets: int
    offsets_size: int
    halt_clock: int


@dataclass(frozen=True)
class Counter:
    name: str
    kind: int
    monotonic: bool

    @property
    def is_rate(self) -> bool:
        """Whether its change over time says something its value does not."""
        return self.monotonic and self.kind == SUM


def parse_symbols(listing: str) -> Layout:
    """The layout in |listing|, the output of `llvm-nm -C --print-size`."""
    found = {}
    for line in listing.splitlines():
        fields = line.split()
        # "address [size] type name", and a demangled name may hold spaces.
        sized = len(fields) > 3 and len(fields[1]) > 1
        name = " ".join(fields[3 if sized else 2:])
        if name in SYMBOLS:
            found[name] = (int(fields[0], 16), int(fields[1], 16) if sized else 0)
    if missing := [name for name in SYMBOLS if name not in found]:
        raise Mismatch(f"the kernel ELF has no {', '.join(missing)}")
    descriptors, end, counts, offsets, halt_clock = (found[name] for name in SYMBOLS)
    if halt_clock[1] != HALT_CLOCK.size:
        raise Mismatch(f"the kernel's HALT_CLOCK is {halt_clock[1]} bytes, not "
                       f"{HALT_CLOCK.size}: HaltClock changed, and this reader has not")
    return Layout(descriptors[0], end[0], counts[0], offsets[0], offsets[1], halt_clock[0])


def decode_descriptors(raw: bytes) -> list[Counter]:
    counters = []
    if raw and len(raw) % DESCRIPTOR.size == 0:
        for field, kind, _unit, flags in DESCRIPTOR.iter_unpack(raw):
            name = field.split(b"\0", 1)[0]
            if kind >= len(FOLDS) or not NAME.fullmatch(name):
                break
            counters.append(Counter(name.decode(), kind, bool(flags & 1)))
        else:
            return counters
    raise Mismatch("what is read as the counters' descriptors is none: was the image rebuilt "
                   "since this machine booted, or is KASLR on?")


class Reader:
    """Where one booted machine keeps its counts."""

    def __init__(self, layout: Layout, read: Read, cpus: int):
        self.counters = decode_descriptors(
            read(SLIDE + layout.descriptors, layout.descriptors_end - layout.descriptors))
        offsets = read(SLIDE + layout.offsets, layout.offsets_size)
        if cpus * 8 > len(offsets):
            raise Mismatch(f"the kernel has room for fewer than {cpus} CPUs")
        self._units = []
        self._halt_clocks = []
        for cpu, (offset,) in enumerate(struct.iter_unpack("<q", offsets[:cpus * 8])):
            if offset == 0:
                raise NotReady(f"cpu {cpu} has no per-CPU unit yet")
            self._units.append((SLIDE + layout.counts + offset) & MASK)
            self._halt_clocks.append((SLIDE + layout.halt_clock + offset) & MASK)

    def sample(self, read: Read) -> list[list[int]]:
        """[cpu][counter]."""
        row = struct.Struct(f"<{len(self.counters)}q")
        return [list(row.unpack(read(unit, row.size))) for unit in self._units]

    def halted(self, read: Read) -> list[bool]:
        """Whether each CPU is halted in its idle loop now."""
        # since_ns is one aligned word and 0 outside a halt, so it is read
        # without the sequence that guards it together with halted_ns.
        return [HALT_CLOCK.unpack(read(clock, HALT_CLOCK.size))[2] != 0
                for clock in self._halt_clocks]


def points(counters: list[Counter], before: list[list[int]], after: list[list[int]],
           seconds: float) -> list[list[float | None]]:
    """[counter][cpu] for two samples |seconds| apart: a rate a second for a
    count that only grows, else the count itself. None for a growing count that
    fell, which has no rate."""
    result: list[list[float | None]] = []
    for index, counter in enumerate(counters):
        if not counter.is_rate:
            result.append([row[index] for row in after])
            continue
        result.append([(now[index] - was[index]) / seconds if now[index] >= was[index] else None
                       for was, now in zip(before, after)])
    return result


def kernel_elf(image: Path) -> Path:
    """The kernel |image| packages, as the manifest the build writes beside it
    says."""
    manifest = image.with_suffix(".debug.json")
    try:
        records = json.loads(manifest.read_text())
    except OSError as error:
        raise Mismatch(f"no manifest {manifest.name} beside {image}: {error.strerror}") from None
    kernels = [r for r in records if r.get("environment") == "kernel"]
    if len(kernels) != 1:
        raise Mismatch(f"{manifest.name} names {len(kernels)} kernels, not one")
    return image.parent / kernels[0]["debug"]
