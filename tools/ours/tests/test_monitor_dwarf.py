#!/usr/bin/env python3
"""Unit and integration tests for the pure-Python ELF64 + DWARF fallback parser."""
from __future__ import annotations

import struct
import subprocess
import sys
import tempfile
import time
import unittest
import zlib
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[2]))
from ours.monitor import dwarf_fallback, model, runtime  # noqa: E402

REPO_ROOT = Path(__file__).resolve().parents[3]
VMOURS = REPO_ROOT / "out/bringup.x86/kernel_x86.dbg.0/obj/kernel/products/bin/vmours"


def _uleb(val: int) -> bytes:
    assert val >= 0
    out = bytearray()
    while True:
        byte = val & 0x7F
        val >>= 7
        if val:
            out.append(byte | 0x80)
        else:
            out.append(byte)
            return bytes(out)


def _sleb(val: int) -> bytes:
    out = bytearray()
    while True:
        byte = val & 0x7F
        val >>= 7
        done = (val == 0 and (byte & 0x40) == 0) or (val == -1 and (byte & 0x40) != 0)
        if done:
            out.append(byte)
            return bytes(out)
        out.append(byte | 0x80)


def _build_elf64(sections: dict[str, bytes], *, endian: str = "<",
                 compress: set[str] | None = None,
                 compress_type: int = 1,
                 corrupt_zlib: set[str] | None = None) -> bytes:
    """Builds a minimal valid ELF64 file with the given named sections."""
    compress = compress or set()
    corrupt_zlib = corrupt_zlib or set()

    shstrtab = bytearray(b"\0")
    shstr_offsets: dict[str, int] = {}
    ordered_names = list(sections.keys()) + [".shstrtab"]
    for name in ordered_names:
        shstr_offsets[name] = len(shstrtab)
        shstrtab.extend(name.encode("utf-8") + b"\0")

    payloads: list[tuple[str, int, int, bytes]] = []
    for name, raw in sections.items():
        flags = 0
        data = raw
        if name in compress:
            flags = 0x800  # SHF_COMPRESSED
            comp_bytes = b"not-valid-zlib" if name in corrupt_zlib else zlib.compress(raw)
            chdr = struct.pack(endian + "IIQQ", compress_type, 0, len(raw), 1)
            data = chdr + comp_bytes
        payloads.append((name, 1, flags, data))  # SHT_PROGBITS = 1
    payloads.append((".shstrtab", 3, 0, bytes(shstrtab)))  # SHT_STRTAB = 3

    # Layout: 64-byte ELF header, section payloads, section header table.
    body = bytearray(64)
    shdrs = bytearray(64)  # section 0 = SHT_NULL
    for name, sh_type, sh_flags, data in payloads:
        offset = len(body)
        body.extend(data)
        shdrs.extend(struct.pack(
            endian + "IIQQQQIIQQ",
            shstr_offsets[name], sh_type, sh_flags, 0, offset, len(data), 0, 0, 1, 0,
        ))

    e_shoff = len(body)
    e_shnum = len(payloads) + 1
    e_shstrndx = len(payloads)
    ei_data = 1 if endian == "<" else 2
    e_ident = bytes((0x7F, ord("E"), ord("L"), ord("F"), 2, ei_data, 1)) + bytes(9)
    ehdr = e_ident + struct.pack(
        endian + "HHIQQQIHHHHHH",
        2, 62, 1, 0, 0, e_shoff, 0, 64, 0, 0, 64, e_shnum, e_shstrndx,
    )
    body[:64] = ehdr
    body.extend(shdrs)
    return bytes(body)


def _minimal_schema_entries() -> tuple[list[tuple[str, str, int, list[tuple[str, int]]]],
                                       list[tuple[str, str, int, list[tuple[str, int]]]]]:
    """Minimal complete set of structs and enums matching runtime.STRUCT_SPECS/ENUM_SPECS."""
    structs: list[tuple[str, str, int, list[tuple[str, int]]]] = []
    for _key, name, file_sub, required in runtime.STRUCT_SPECS + runtime.OPTIONAL_STRUCT_SPECS:
        members = [(m, i * 8) for i, m in enumerate(required)]
        size = max(8, len(members) * 8)
        structs.append((name, file_sub, size, members))

    enums = [
        ("State", "ours/task/thread.hpp", 2, [("Running", 1), ("Ready", 2), ("Parked", 32)]),
        ("Flags", "ours/task/thread.hpp", 4, [("Interruptible", 1), ("Detached", 4)]),
        ("State", "ours/task/scheduler_state.hpp", 1, [("OffQueue", 0), ("Running", 2)]),
        ("Discipline", "ours/task/scheduler_profiles.hpp", 4, [("Normal", 0), ("Deadline", 1)]),
        ("ZoneType", "ours/mm/types.hpp", 4, [("Dma", 0), ("Normal", 2)]),
    ]
    return structs, enums


class _StrTable:
    def __init__(self) -> None:
        self.buf = bytearray(b"\0")
        self._map: dict[str, int] = {"": 0}

    def add(self, text: str) -> int:
        off = self._map.get(text)
        if off is None:
            off = len(self.buf)
            self.buf.extend(text.encode("utf-8") + b"\0")
            self._map[text] = off
        return off


def _build_dwarf5_elf(*, endian: str = "<", dwarf64: bool = False,
                      include_optional: bool = True,
                      weight_bits: int | None = 20,
                      util_bits: int | None = 28,
                      drop_struct: str | None = None,
                      drop_member: tuple[str, str] | None = None,
                      drop_enum: str | None = None,
                      compress: set[str] | None = None,
                      extra_negative_enum: bool = False,
                      nested_noise: bool = True,
                      include_decoy_struct: bool = False) -> bytes:
    """Builds a synthetic ELF64 with DWARF v5 (`.debug_str_offsets`, `strx1`/`strx2`,
    `line_strp`, `implicit_const`, `flag_present`, forward declarations, nesting)."""
    off_fmt = endian + ("Q" if dwarf64 else "I")
    off_size = 8 if dwarf64 else 4

    structs_raw, enums_raw = _minimal_schema_entries()
    if not include_optional:
        opt_names = {(s[1], s[2]) for s in runtime.OPTIONAL_STRUCT_SPECS}
        structs_raw = [s for s in structs_raw if (s[0], s[1]) not in opt_names]
    if drop_struct is not None:
        structs_raw = [s for s in structs_raw if s[0] != drop_struct]
    if drop_member is not None:
        s_name, m_name = drop_member
        structs_raw = [
            (n, f, sz, [(mn, mo) for mn, mo in ms if not (n == s_name and mn == m_name)])
            for n, f, sz, ms in structs_raw
        ]
    if drop_enum is not None:
        enums_raw = [e for e in enums_raw if not (e[0] == drop_enum or drop_enum in e[1])]

    strtab = _StrTable()
    linestr = _StrTable()
    str_offsets_list: list[int] = []
    strx_map: dict[str, int] = {}

    def strx(text: str) -> int:
        idx = strx_map.get(text)
        if idx is None:
            idx = len(str_offsets_list)
            str_offsets_list.append(strtab.add(text))
            strx_map[text] = idx
        return idx

    # Build .debug_line v5 table: file 0 is primary .cpp, files 1..N are headers.
    headers = sorted({f for _, f, _, _ in structs_raw} | {f for _, f, _, _ in enums_raw}
                     | {"ours/task/scheduler_types.hpp"})
    file_index = {h: idx + 1 for idx, h in enumerate(headers)}

    def pack_line_v5(file_list: list[tuple[str, int]], dir_list: list[str]) -> bytes:
        hdr = bytearray()
        hdr.extend(struct.pack(endian + "HBB", 5, 8, 0))  # ver=5, addr=8, seg=0
        hdr_len_pos = len(hdr)
        hdr.extend(bytes(off_size))  # placeholder for header_length
        hdr_body_start = len(hdr)
        hdr.extend(bytes((1, 1, 1, 0xFB, 14, 1)))  # opcode_base=1 -> 0 std opcodes
        # Directories: 1 format entry (DW_LNCT_path, DW_FORM_line_strp).
        hdr.append(1)
        hdr.extend(_uleb(1) + _uleb(0x1F))
        hdr.extend(_uleb(len(dir_list)))
        for d in dir_list:
            hdr.extend(struct.pack(off_fmt, linestr.add(d)))
        # Files: 2 format entries (path=line_strp, dir_index=udata).
        hdr.append(2)
        hdr.extend(_uleb(1) + _uleb(0x1F) + _uleb(2) + _uleb(0x0F))
        hdr.extend(_uleb(len(file_list)))
        for fname, didx in file_list:
            hdr.extend(struct.pack(off_fmt, linestr.add(fname)) + _uleb(didx))
        hdr_len = len(hdr) - hdr_body_start
        struct.pack_into(off_fmt, hdr, hdr_len_pos, hdr_len)
        if dwarf64:
            return struct.pack(endian + "IQ", 0xFFFFFFFF, len(hdr)) + bytes(hdr)
        return struct.pack(endian + "I", len(hdr)) + bytes(hdr)

    # Line table 0: unrelated CU (should be skipped without parsing abbrevs).
    line_cu0 = pack_line_v5([("unrelated.cpp", 0)], ["."])
    # Line table 1: main CU with all headers.
    line1_files = [("kernel/main.cpp", 0)] + [(h, 1) for h in headers]
    line_cu1_off = len(line_cu0)
    line_cu1 = pack_line_v5(line1_files, [".", "kernel/include"])
    debug_line = line_cu0 + line_cu1

    # Build .debug_abbrev:
    # Abbrev table 0 (for CU 0): code 1 = DW_TAG_compile_unit (stmt_list, comp_dir).
    def abbrev_entry(code: int, tag: int, has_children: int,
                     attrs: list[tuple[int, int] | tuple[int, int, int]]) -> bytes:
        out = bytearray(_uleb(code) + _uleb(tag) + bytes((has_children,)))
        for item in attrs:
            out.extend(_uleb(item[0]) + _uleb(item[1]))
            if item[1] == 0x21:  # DW_FORM_implicit_const
                out.extend(_sleb(item[2]))
        out.extend(b"\0\0")
        return bytes(out)

    abbrev0 = abbrev_entry(1, 0x11, 1, [(0x10, 0x17), (0x1B, 0x08)]) + b"\0"
    abbrev1_off = len(abbrev0)
    abbrev1 = b"".join([
        # 1: DW_TAG_compile_unit (str_offsets_base, stmt_list, comp_dir via strx1)
        abbrev_entry(1, 0x11, 1, [(0x72, 0x17), (0x10, 0x17), (0x1B, 0x25)]),
        # 2: DW_TAG_class_type (complete: name strx2, byte_size udata, decl_file data1)
        abbrev_entry(2, 0x02, 1, [(0x03, 0x26), (0x0B, 0x0F), (0x3A, 0x0B)]),
        # 3: DW_TAG_class_type forward decl (no byte_size, DW_AT_declaration flag_present)
        abbrev_entry(3, 0x02, 0, [(0x03, 0x26), (0x3C, 0x19), (0x3A, 0x0B)]),
        # 4: DW_TAG_member (name strx2, data_member_location data2)
        abbrev_entry(4, 0x0D, 0, [(0x03, 0x26), (0x38, 0x05)]),
        # 5: DW_TAG_member static (name strx2, declaration flag_present, NO location)
        abbrev_entry(5, 0x0D, 0, [(0x03, 0x26), (0x3C, 0x19)]),
        # 6: DW_TAG_enumeration_type (name strx2, byte_size data1, decl_file data1)
        abbrev_entry(6, 0x04, 1, [(0x03, 0x26), (0x0B, 0x0B), (0x3A, 0x0B)]),
        # 7: DW_TAG_enumerator (name strx2, const_value sdata)
        abbrev_entry(7, 0x28, 0, [(0x03, 0x26), (0x1C, 0x0D)]),
        # 8: DW_TAG_enumerator with DW_FORM_implicit_const (-42)
        abbrev_entry(8, 0x28, 0, [(0x03, 0x26), (0x1C, 0x21, -42)]),
        # 9: DW_TAG_typedef (name strx2, decl_file data1, type ref4)
        abbrev_entry(9, 0x16, 0, [(0x03, 0x26), (0x3A, 0x0B), (0x49, 0x13)]),
        # 10: DW_TAG_class_type Fixed<...> (childless, name strx2, byte_size data1)
        abbrev_entry(10, 0x02, 0, [(0x03, 0x26), (0x0B, 0x0B)]),
        # 11: DW_TAG_structure_type (name strx2, byte_size udata, decl_file indirect)
        abbrev_entry(11, 0x13, 1, [(0x03, 0x26), (0x0B, 0x0F), (0x3A, 0x16)]),
        # 12: DW_TAG_subprogram noise (name strx2, low_pc addr, exprloc)
        abbrev_entry(12, 0x2E, 0, [(0x03, 0x26), (0x11, 0x01), (0x40, 0x18)]),
        b"\0",
    ])
    debug_abbrev = abbrev0 + abbrev1

    # Helper to wrap a DWARF v5 CU header around DIE body bytes.
    def pack_cu5(abbrev_off: int, body: bytes) -> bytes:
        hdr = struct.pack(endian + "HBB", 5, 1, 8) + struct.pack(off_fmt, abbrev_off)
        content = hdr + body
        if dwarf64:
            return struct.pack(endian + "IQ", 0xFFFFFFFF, len(content)) + content
        return struct.pack(endian + "I", len(content)) + content

    # CU 0: unrelated CU (never walked past root DIE; put junk byte after root to prove skipped!).
    cu0_body = _uleb(1) + struct.pack(off_fmt, 0) + b".\0" + b"\x00"
    cu0 = pack_cu5(0, cu0_body)

    # CU 1: real CU containing structs, nested enums/structs, forward decls, and typedefs.
    str_offsets_base = 16 if dwarf64 else 8
    cu1_hdr_len = (12 if dwarf64 else 4) + 4 + off_size
    body1 = bytearray()
    # Root DIE (abbrev 1)
    body1.extend(_uleb(1))
    body1.extend(struct.pack(off_fmt, str_offsets_base))
    body1.extend(struct.pack(off_fmt, line_cu1_off))
    body1.append(strx("."))

    # Add subprogram noise with exprloc (abbrev 12)
    body1.extend(_uleb(12) + struct.pack(endian + "H", strx("noise_fn"))
                 + struct.pack(endian + "Q", 0x1000) + _uleb(2) + b"\x50\x00")

    # Add forward declaration of Thread BEFORE real definition (abbrev 3)
    body1.extend(_uleb(3) + struct.pack(endian + "H", strx("Thread"))
                 + bytes((file_index["ours/task/thread.hpp"],)))

    # Optional decoy struct with same name & file as PlacementValue but missing 'state'.
    if include_decoy_struct:
        body1.extend(_uleb(2) + struct.pack(endian + "H", strx("Value"))
                     + _uleb(4) + bytes((file_index["ours/task/scheduler_state.hpp"],)))
        body1.extend(_uleb(4) + struct.pack(endian + "H", strx("cpu"))
                     + struct.pack(endian + "H", 99))
        body1.append(0)

    # Emit typedefs with placeholder ref4 offsets (forward references to Fixed<...> at end of CU1!)
    weight_ref_patch: int | None = None
    util_ref_patch: int | None = None
    if weight_bits is not None:
        body1.extend(_uleb(9) + struct.pack(endian + "H", strx("Weight"))
                     + bytes((file_index["ours/task/scheduler_types.hpp"],)))
        weight_ref_patch = len(body1)
        body1.extend(bytes(4))
    if util_bits is not None:
        body1.extend(_uleb(9) + struct.pack(endian + "H", strx("Utilization"))
                     + bytes((file_index["ours/task/scheduler_types.hpp"],)))
        util_ref_patch = len(body1)
        body1.extend(bytes(4))

    # Separate nested items to place inside Thread / SchedulerState.
    nested_in_thread = [e for e in enums_raw if e[1] == "ours/task/thread.hpp"]
    nested_in_sched_state_enums = [e for e in enums_raw if e[1] == "ours/task/scheduler_state.hpp"]
    nested_in_sched_state_structs = [
        s for s in structs_raw if s[0] == "Value" and s[1] == "ours/task/scheduler_state.hpp"
    ]
    top_enums = [
        e for e in enums_raw
        if e[1] not in ("ours/task/thread.hpp", "ours/task/scheduler_state.hpp")
    ]
    top_structs = [
        s for s in structs_raw
        if not (s[0] == "Value" and s[1] == "ours/task/scheduler_state.hpp")
    ]

    def emit_enum(name: str, fsub: str, size: int, vals: list[tuple[str, int]]) -> None:
        body1.extend(_uleb(6) + struct.pack(endian + "H", strx(name))
                     + bytes((size, file_index[fsub])))
        for ename, eval_ in vals:
            body1.extend(_uleb(7) + struct.pack(endian + "H", strx(ename)) + _sleb(eval_))
        if extra_negative_enum and name == "ZoneType":
            body1.extend(_uleb(8) + struct.pack(endian + "H", strx("NegativeImplicit")))
        body1.append(0)

    for idx_s, (sname, fsub, size, members) in enumerate(top_structs):
        if idx_s == 0:
            # Exercise DW_FORM_indirect for decl_file (abbrev 11).
            body1.extend(_uleb(11) + struct.pack(endian + "H", strx(sname))
                         + _uleb(size) + _uleb(0x0B) + bytes((file_index[fsub],)))
        else:
            body1.extend(_uleb(2) + struct.pack(endian + "H", strx(sname))
                         + _uleb(size) + bytes((file_index[fsub],)))
        for mname, moff in members:
            body1.extend(_uleb(4) + struct.pack(endian + "H", strx(mname))
                         + struct.pack(endian + "H", moff))
        if sname == "Thread":
            # Static member without location (must be ignored).
            body1.extend(_uleb(5) + struct.pack(endian + "H", strx("STATIC_CONST")))
            # Nested unrelated struct whose member MUST NOT leak into Thread!
            if nested_noise:
                body1.extend(_uleb(2) + struct.pack(endian + "H", strx("InnerNoise"))
                             + _uleb(8) + bytes((file_index[fsub],)))
                body1.extend(_uleb(4) + struct.pack(endian + "H", strx("leaked_field"))
                             + struct.pack(endian + "H", 4))
                body1.append(0)
            for en in nested_in_thread:
                emit_enum(*en)
        elif sname == "SchedulerState":
            # Nest Value and PlacementState inside an intermediate unmatched Placement class.
            body1.extend(_uleb(2) + struct.pack(endian + "H", strx("Placement"))
                         + _uleb(8) + bytes((file_index[fsub],)))
            for ns_name, ns_fsub, ns_size, ns_members in nested_in_sched_state_structs:
                body1.extend(_uleb(2) + struct.pack(endian + "H", strx(ns_name))
                             + _uleb(ns_size) + bytes((file_index[ns_fsub],)))
                for mname, moff in ns_members:
                    body1.extend(_uleb(4) + struct.pack(endian + "H", strx(mname))
                                 + struct.pack(endian + "H", moff))
                body1.append(0)
            for en in nested_in_sched_state_enums:
                emit_enum(*en)
            body1.append(0)  # end Placement
        body1.append(0)  # end struct

    for en in top_enums:
        emit_enum(*en)

    # Emit Fixed<long, ...> targets AFTER typedefs (tests forward DIE references!).
    if weight_ref_patch is not None:
        target_cu_off = cu1_hdr_len + len(body1)
        struct.pack_into(endian + "I", body1, weight_ref_patch, target_cu_off)
        body1.extend(_uleb(10) + struct.pack(endian + "H", strx(f"Fixed<long, {weight_bits}UL>"))
                     + bytes((8,)))
    if util_ref_patch is not None:
        target_cu_off = cu1_hdr_len + len(body1)
        struct.pack_into(endian + "I", body1, util_ref_patch, target_cu_off)
        body1.extend(_uleb(10) + struct.pack(endian + "H", strx(f"Fixed<long, {util_bits}UL>"))
                     + bytes((8,)))

    body1.append(0)  # terminate CU 1 children
    cu1 = pack_cu5(abbrev1_off, bytes(body1))
    debug_info = cu0 + cu1

    # Build .debug_str_offsets with DWARF v5 header.
    offsets_bytes = b"".join(struct.pack(off_fmt, o) for o in str_offsets_list)
    if dwarf64:
        dso = struct.pack(endian + "IQHH", 0xFFFFFFFF, 4 + len(offsets_bytes), 5, 0) + offsets_bytes
    else:
        dso = struct.pack(endian + "IHH", 4 + len(offsets_bytes), 5, 0) + offsets_bytes

    return _build_elf64(
        {
            ".debug_info": debug_info,
            ".debug_abbrev": debug_abbrev,
            ".debug_str": bytes(strtab.buf),
            ".debug_str_offsets": dso,
            ".debug_line": debug_line,
            ".debug_line_str": bytes(linestr.buf),
        },
        endian=endian,
        compress=compress,
    )


def _build_dwarf4_elf(*, endian: str = "<", include_typedefs: bool = True) -> bytes:
    """Builds a synthetic ELF64 with DWARF v4 across 2 CUs:
    - CU 0 holds Fixed<...> types referenced cross-CU via DW_FORM_ref_addr.
    - CU 1 holds structs/enums with 1-indexed `.debug_line` v4, inline DW_FORM_string,
      DW_FORM_strp, and expression-encoded DW_AT_data_member_location (`DW_OP_plus_uconst`
      in DW_FORM_block1 and `DW_OP_const2u + DW_OP_plus` in DW_FORM_exprloc).
    """
    structs_raw, enums_raw = _minimal_schema_entries()
    strtab = _StrTable()
    headers = sorted({f for _, f, _, _ in structs_raw} | {f for _, f, _, _ in enums_raw}
                     | {"ours/task/scheduler_types.hpp"})
    # DWARF v4 file indices are 1-based!
    file_index = {h: idx + 1 for idx, h in enumerate(headers)}

    # Build .debug_line v4 header.
    line_body = bytearray()
    line_body.extend(struct.pack(endian + "H", 4))  # version 4
    hdr_len_pos = len(line_body)
    line_body.extend(bytes(4))  # header_length
    hdr_start = len(line_body)
    line_body.extend(bytes((1, 1, 1, 0xFB, 14, 1)))  # opcode_base=1
    line_body.extend(b"kernel/include\0\0")  # include_directories[1] + NUL
    for h in headers:
        line_body.extend(h.encode("utf-8") + b"\0" + _uleb(1) + _uleb(0) + _uleb(0))
    line_body.append(0)  # end file_names
    struct.pack_into(endian + "I", line_body, hdr_len_pos, len(line_body) - hdr_start)
    debug_line = struct.pack(endian + "I", len(line_body)) + bytes(line_body)

    def abbrev_entry(code: int, tag: int, has_children: int, attrs: list[tuple[int, int]]) -> bytes:
        out = bytearray(_uleb(code) + _uleb(tag) + bytes((has_children,)))
        for attr, form in attrs:
            out.extend(_uleb(attr) + _uleb(form))
        out.extend(b"\0\0")
        return bytes(out)

    debug_abbrev = b"".join([
        # 1: DW_TAG_compile_unit (stmt_list sec_offset, comp_dir strp)
        abbrev_entry(1, 0x11, 1, [(0x10, 0x17), (0x1B, 0x0E)]),
        # 2: DW_TAG_class_type (name strp, byte_size data4, decl_file data1)
        abbrev_entry(2, 0x02, 1, [(0x03, 0x0E), (0x0B, 0x06), (0x3A, 0x0B)]),
        # 3: DW_TAG_member with block1 DW_OP_plus_uconst (name inline string, loc block1)
        abbrev_entry(3, 0x0D, 0, [(0x03, 0x08), (0x38, 0x0A)]),
        # 4: DW_TAG_member with exprloc DW_OP_const2u+DW_OP_plus (name strp, loc exprloc)
        abbrev_entry(4, 0x0D, 0, [(0x03, 0x0E), (0x38, 0x18)]),
        # 5: DW_TAG_enumeration_type (name strp, byte_size data1, decl_file data1)
        abbrev_entry(5, 0x04, 1, [(0x03, 0x0E), (0x0B, 0x0B), (0x3A, 0x0B)]),
        # 6: DW_TAG_enumerator (name inline string, const_value data4)
        abbrev_entry(6, 0x28, 0, [(0x03, 0x08), (0x1C, 0x06)]),
        # 7: DW_TAG_typedef (name strp, decl_file data1, type ref_addr)
        abbrev_entry(7, 0x16, 0, [(0x03, 0x0E), (0x3A, 0x0B), (0x49, 0x10)]),
        # 8: DW_TAG_const_type (type ref4) — tests chained DW_AT_type hopping!
        abbrev_entry(8, 0x26, 0, [(0x49, 0x13)]),
        # 9: DW_TAG_class_type Fixed<...> (childless, name strp, byte_size data1)
        abbrev_entry(9, 0x02, 0, [(0x03, 0x0E), (0x0B, 0x0B)]),
        # 10: DW_TAG_compile_unit without stmt_list (CU 0 holds shared type targets)
        abbrev_entry(10, 0x11, 1, [(0x1B, 0x0E)]),
        b"\0",
    ])

    def pack_cu4(body: bytes) -> bytes:
        hdr = struct.pack(endian + "HIB", 4, 0, 8)
        return struct.pack(endian + "I", len(hdr) + len(body)) + hdr + body

    # CU 0: holds Fixed<long, 22UL>, const wrapper -> Fixed<long, 26UL>.
    cu0_hdr_len = 4 + 7  # len(4) + ver(2) + abbrev(4) + addr(1)
    b0 = bytearray()
    b0.extend(_uleb(10) + struct.pack(endian + "I", strtab.add(".")))
    weight_abs_off = cu0_hdr_len + len(b0)
    b0.extend(_uleb(9) + struct.pack(endian + "I", strtab.add("Fixed<long, 22UL>")) + bytes((8,)))
    util_inner_cu_off = cu0_hdr_len + len(b0)
    b0.extend(_uleb(9) + struct.pack(endian + "I", strtab.add("Fixed<long, 26UL>")) + bytes((8,)))
    util_const_abs_off = cu0_hdr_len + len(b0)
    b0.extend(_uleb(8) + struct.pack(endian + "I", util_inner_cu_off))
    b0.append(0)
    cu0 = pack_cu4(bytes(b0))

    # CU 1: holds all structs, enums, and cross-CU typedefs.
    b1 = bytearray()
    b1.extend(_uleb(1) + struct.pack(endian + "II", 0, strtab.add(".")))
    if include_typedefs:
        b1.extend(_uleb(7) + struct.pack(endian + "I", strtab.add("Weight"))
                  + bytes((file_index["ours/task/scheduler_types.hpp"],))
                  + struct.pack(endian + "I", weight_abs_off))
        b1.extend(_uleb(7) + struct.pack(endian + "I", strtab.add("Utilization"))
                  + bytes((file_index["ours/task/scheduler_types.hpp"],))
                  + struct.pack(endian + "I", util_const_abs_off))

    for sname, fsub, size, members in structs_raw:
        b1.extend(_uleb(2) + struct.pack(endian + "II", strtab.add(sname), size)
                  + bytes((file_index[fsub],)))
        for idx_m, (mname, moff) in enumerate(members):
            if idx_m % 2 == 0:
                expr = b"\x23" + _uleb(moff)  # DW_OP_plus_uconst
                b1.extend(_uleb(3) + mname.encode("utf-8") + b"\0" + bytes((len(expr),)) + expr)
            else:
                expr = b"\x0a" + struct.pack(endian + "H", moff) + b"\x22"  # const2u + plus
                b1.extend(_uleb(4) + struct.pack(endian + "I", strtab.add(mname))
                          + _uleb(len(expr)) + expr)
        b1.append(0)

    for ename, fsub, size, vals in enums_raw:
        b1.extend(_uleb(5) + struct.pack(endian + "I", strtab.add(ename))
                  + bytes((size, file_index[fsub])))
        for vname, vval in vals:
            b1.extend(_uleb(6) + vname.encode("utf-8") + b"\0" + struct.pack(endian + "I", vval))
        b1.append(0)

    b1.append(0)
    cu1 = pack_cu4(bytes(b1))

    return _build_elf64(
        {
            ".debug_info": cu0 + cu1,
            ".debug_abbrev": debug_abbrev,
            ".debug_str": bytes(strtab.buf),
            ".debug_line": debug_line,
        },
        endian=endian,
    )


class SyntheticDwarfFallbackTests(unittest.TestCase):
    def _write_temp(self, blob: bytes) -> Path:
        td = tempfile.TemporaryDirectory()
        self.addCleanup(td.cleanup)
        elf = Path(td.name) / "vmours"
        elf.write_bytes(blob)
        return elf

    def test_dwarf5_full_layout_nesting_forward_decls_and_fixed_bits(self):
        elf = self._write_temp(_build_dwarf5_elf(extra_negative_enum=True,
                                                 include_decoy_struct=True))
        layout = dwarf_fallback.load_dwarf_fallback(elf)

        self.assertEqual(layout.weight_bits, 20)
        self.assertEqual(layout.util_bits, 28)
        self.assertIn("X86Thread", layout.structs)
        # Nested InnerNoise member must not leak into Thread; static member ignored.
        self.assertNotIn("leaked_field", layout.structs["Thread"].members)
        self.assertNotIn("STATIC_CONST", layout.structs["Thread"].members)
        # Decoy PlacementValue (missing 'state', wrong cpu=99) skipped for real one.
        self.assertEqual(layout.structs["PlacementValue"].members, {"cpu": 0, "state": 8})
        # Nested enums inside Thread and SchedulerState::Placement resolved.
        self.assertEqual(layout.enums["ThreadState"][32], "Parked")
        self.assertEqual(layout.enums["ThreadFlags"][4], "Detached")
        self.assertEqual(layout.enums["PlacementState"][2], "Running")
        # Signed implicit_const enumerator decoded accurately.
        self.assertEqual(layout.enums["ZoneType"][-42], "NegativeImplicit")

    def test_dwarf5_without_optional_struct_still_succeeds(self):
        elf = self._write_temp(_build_dwarf5_elf(include_optional=False))
        layout = dwarf_fallback.load_dwarf_fallback(elf)
        self.assertNotIn("X86Thread", layout.structs)
        self.assertIn("Scheduler", layout.structs)

    def test_dwarf5_file_index_zero_default_str_offsets_base_and_type_unit_sig8(self):
        # Verify: (a) DW_AT_decl_file == 0 resolves file_names[0] in DWARF v5,
        # (b) omitted DW_AT_str_offsets_base defaults to 8 after the DWARF32 header,
        # (c) DW_FORM_ref_sig8 on a typedef jumps into a DW_UT_type unit.
        structs_raw, enums_raw = _minimal_schema_entries()
        strtab = _StrTable()
        linestr = _StrTable()
        str_offsets: list[int] = []
        strx_map: dict[str, int] = {}

        def strx(text: str) -> int:
            idx = strx_map.get(text)
            if idx is None:
                idx = len(str_offsets)
                str_offsets.append(strtab.add(text))
                strx_map[text] = idx
            return idx

        headers = sorted({f for _, f, _, _ in structs_raw} | {f for _, f, _, _ in enums_raw}
                         | {"ours/task/scheduler_types.hpp"})
        # Put the first header at file index 0 (tests 0-indexed DWARF v5 decl_file!).
        file_index = {h: idx for idx, h in enumerate(headers)}

        line_hdr = bytearray(struct.pack("<HBB", 5, 8, 0))
        hdr_len_pos = len(line_hdr)
        line_hdr.extend(bytes(4))
        hdr_start = len(line_hdr)
        line_hdr.extend(bytes((1, 1, 1, 0xFB, 14, 1)))
        line_hdr.extend(bytes((1,)) + _uleb(1) + _uleb(0x1F) + _uleb(1)
                        + struct.pack("<I", linestr.add("kernel/include")))
        line_hdr.extend(bytes((2,)) + _uleb(1) + _uleb(0x1F) + _uleb(2) + _uleb(0x0F)
                        + _uleb(len(headers)))
        for h in headers:
            line_hdr.extend(struct.pack("<I", linestr.add(h)) + _uleb(0))
        struct.pack_into("<I", line_hdr, hdr_len_pos, len(line_hdr) - hdr_start)
        debug_line = struct.pack("<I", len(line_hdr)) + bytes(line_hdr)

        def abbrev_entry(code: int, tag: int, has_children: int,
                         attrs: list[tuple[int, int]]) -> bytes:
            out = bytearray(_uleb(code) + _uleb(tag) + bytes((has_children,)))
            for a, f in attrs:
                out.extend(_uleb(a) + _uleb(f))
            out.extend(b"\0\0")
            return bytes(out)

        debug_abbrev = b"".join([
            # 1: DW_TAG_compile_unit WITHOUT DW_AT_str_offsets_base (tests default base=8)
            abbrev_entry(1, 0x11, 1, [(0x10, 0x17)]),
            # 2: DW_TAG_class_type (name strx3, byte_size data2, decl_file data1)
            abbrev_entry(2, 0x02, 1, [(0x03, 0x27), (0x0B, 0x05), (0x3A, 0x0B)]),
            # 3: DW_TAG_member (name strx3, loc data2)
            abbrev_entry(3, 0x0D, 0, [(0x03, 0x27), (0x38, 0x05)]),
            # 4: DW_TAG_enumeration_type
            abbrev_entry(4, 0x04, 1, [(0x03, 0x27), (0x0B, 0x0B), (0x3A, 0x0B)]),
            # 5: DW_TAG_enumerator
            abbrev_entry(5, 0x28, 0, [(0x03, 0x27), (0x1C, 0x0F)]),
            # 6: DW_TAG_typedef with DW_FORM_ref_sig8
            abbrev_entry(6, 0x16, 0, [(0x03, 0x27), (0x3A, 0x0B), (0x49, 0x20)]),
            # 7: DW_TAG_type_unit (no attrs)
            abbrev_entry(7, 0x41, 1, []),
            # 8: DW_TAG_class_type childless Fixed<...>
            abbrev_entry(8, 0x02, 0, [(0x03, 0x27), (0x0B, 0x0B)]),
            b"\0",
        ])

        def strx3(text: str) -> bytes:
            return strx(text).to_bytes(3, "little")

        # Type unit (DW_UT_type = 2) defining Fixed<long, 19UL> with signature 0x1122334455667788.
        sig = 0x1122334455667788
        tu_hdr_len = 4 + 2 + 1 + 1 + 4 + 8 + 4  # 24 bytes
        tu_body = bytearray(_uleb(7))
        type_die_off = tu_hdr_len + len(tu_body)
        tu_body.extend(_uleb(8) + strx3("Fixed<long, 19UL>") + bytes((8,)) + b"\0")
        tu_hdr = struct.pack("<HBBIQI", 5, 2, 8, 0, sig, type_die_off)
        tu = struct.pack("<I", len(tu_hdr) + len(tu_body)) + tu_hdr + bytes(tu_body)

        # Compile unit referencing the type unit via ref_sig8 and using file index 0.
        cu_body = bytearray(_uleb(1) + struct.pack("<I", 0))
        cu_body.extend(_uleb(6) + strx3("Weight")
                       + bytes((file_index["ours/task/scheduler_types.hpp"],))
                       + struct.pack("<Q", sig))
        for sname, fsub, size, members in structs_raw:
            cu_body.extend(_uleb(2) + strx3(sname) + struct.pack("<H", size)
                           + bytes((file_index[fsub],)))
            for mname, moff in members:
                cu_body.extend(_uleb(3) + strx3(mname) + struct.pack("<H", moff))
            cu_body.append(0)
        for ename, fsub, size, vals in enums_raw:
            cu_body.extend(_uleb(4) + strx3(ename) + bytes((size, file_index[fsub])))
            for vname, vval in vals:
                cu_body.extend(_uleb(5) + strx3(vname) + _uleb(vval))
            cu_body.append(0)
        cu_body.append(0)
        cu_hdr = struct.pack("<HBBI", 5, 1, 8, 0)
        cu = struct.pack("<I", len(cu_hdr) + len(cu_body)) + cu_hdr + bytes(cu_body)

        offsets_bytes = b"".join(struct.pack("<I", o) for o in str_offsets)
        dso = struct.pack("<IHH", 4 + len(offsets_bytes), 5, 0) + offsets_bytes

        # Also exercise ELF extended section numbering (e_shnum=0, e_shstrndx=0xFFFF).
        raw_elf = bytearray(_build_elf64({
            ".debug_info": tu + cu,
            ".debug_abbrev": debug_abbrev,
            ".debug_str": bytes(strtab.buf),
            ".debug_str_offsets": dso,
            ".debug_line": debug_line,
            ".debug_line_str": bytes(linestr.buf),
        }))
        e_shoff, = struct.unpack_from("<Q", raw_elf, 40)
        e_shnum, e_shstrndx = struct.unpack_from("<HH", raw_elf, 60)
        struct.pack_into("<HH", raw_elf, 60, 0, 0xFFFF)  # SHN_XINDEX
        struct.pack_into("<QI", raw_elf, e_shoff + 32, e_shnum, e_shstrndx)

        elf = self._write_temp(bytes(raw_elf))
        layout = dwarf_fallback.load_dwarf_fallback(elf)
        self.assertEqual(layout.weight_bits, 19)
        self.assertEqual(layout.util_bits, 30)  # omitted -> default
        self.assertIn("Scheduler", layout.structs)
        self.assertEqual(layout.enums["ZoneType"][2], "Normal")

    def test_dwarf5_64bit_dwarf_format(self):
        elf = self._write_temp(_build_dwarf5_elf(dwarf64=True, weight_bits=18, util_bits=24))
        layout = dwarf_fallback.load_dwarf_fallback(elf)
        self.assertEqual(layout.weight_bits, 18)
        self.assertEqual(layout.util_bits, 24)
        self.assertEqual(layout.structs["Scheduler"].members["m_canary"], 0)
        self.assertEqual(layout.enums["Discipline"][1], "Deadline")

    def test_dwarf5_zlib_compressed_sections(self):
        elf = self._write_temp(_build_dwarf5_elf(
            compress={".debug_info", ".debug_abbrev", ".debug_str", ".debug_line"}))
        layout = dwarf_fallback.load_dwarf_fallback(elf)
        self.assertEqual(layout.weight_bits, 20)
        self.assertEqual(layout.structs["PmZone"].members["m_watermarks"], 72)

    def test_dwarf4_expressions_cross_cu_ref_addr_and_chained_typedef(self):
        elf = self._write_temp(_build_dwarf4_elf(endian="<", include_typedefs=True))
        layout = dwarf_fallback.load_dwarf_fallback(elf)
        self.assertEqual(layout.weight_bits, 22)
        self.assertEqual(layout.util_bits, 26)
        self.assertEqual(layout.structs["Scheduler"].members["m_rqlock"], 8)
        self.assertEqual(layout.structs["Scheduler"].members["m_which_cpu"], 16)
        self.assertEqual(layout.enums["ZoneType"][2], "Normal")

    def test_dwarf4_defaults_fixed_bits_when_typedefs_absent(self):
        elf = self._write_temp(_build_dwarf4_elf(include_typedefs=False))
        layout = dwarf_fallback.load_dwarf_fallback(elf)
        self.assertEqual(layout.weight_bits, 16)
        self.assertEqual(layout.util_bits, 30)

    def test_big_endian_elf64_and_dwarf(self):
        elf = self._write_temp(_build_dwarf4_elf(endian=">", include_typedefs=True))
        layout = dwarf_fallback.load_dwarf_fallback(elf)
        self.assertEqual(layout.weight_bits, 22)
        self.assertEqual(layout.util_bits, 26)
        self.assertEqual(layout.structs["PmNode"].members["m_short_zones"], 48)

    def test_incomplete_layout_raises_mismatch_naming_missing_items(self):
        elf_no_sched = self._write_temp(_build_dwarf5_elf(drop_struct="Scheduler"))
        with self.assertRaisesRegex(model.Mismatch, "Scheduler"):
            dwarf_fallback.load_dwarf_fallback(elf_no_sched)

        elf_no_field = self._write_temp(
            _build_dwarf5_elf(drop_member=("PmZone", "m_watermarks")))
        with self.assertRaisesRegex(model.Mismatch, r"PmZone\.m_watermarks"):
            dwarf_fallback.load_dwarf_fallback(elf_no_field)

        elf_no_enum = self._write_temp(_build_dwarf5_elf(drop_enum="ZoneType"))
        with self.assertRaisesRegex(model.Mismatch, "enum ZoneType"):
            dwarf_fallback.load_dwarf_fallback(elf_no_enum)

    def test_malformed_and_missing_elfs_raise_mismatch(self):
        with self.assertRaises(model.Mismatch):
            dwarf_fallback.load_dwarf_fallback(Path("/nonexistent/path/vmours"))

        for label, blob in (
            ("empty", b""),
            ("not_elf", b"not an elf binary at all" * 4),
            ("elf32", b"\x7fELF\x01\x01\x01" + bytes(57)),
            ("bad_endian", b"\x7fELF\x02\x09\x01" + bytes(57)),
            ("no_debug_sections", _build_elf64({".text": b"\x90" * 16})),
            ("bad_compression_type", _build_elf64(
                {".debug_info": b"\x00" * 16, ".debug_abbrev": b"\x00"},
                compress={".debug_info"}, compress_type=2)),
            ("corrupt_zlib", _build_elf64(
                {".debug_info": b"\x00" * 16, ".debug_abbrev": b"\x00"},
                compress={".debug_info"}, corrupt_zlib={".debug_info"})),
            ("truncated_debug_info", _build_elf64(
                {".debug_info": struct.pack("<I", 9999) + b"\x05\x00",
                 ".debug_abbrev": b"\x00"})),
            ("unsupported_dwarf_version", _build_elf64(
                {".debug_info": struct.pack("<IHBB", 8, 99, 1, 8) + bytes(4),
                 ".debug_abbrev": b"\x00"})),
        ):
            with self.subTest(case=label):
                elf = self._write_temp(blob)
                with self.assertRaises(model.Mismatch):
                    dwarf_fallback.load_dwarf_fallback(elf)


class RealVmoursIntegrationTests(unittest.TestCase):
    def test_vmours_matches_dwarfdump_exactly_and_is_fast(self):
        if not VMOURS.is_file():
            self.skipTest(f"built kernel ELF not found at {VMOURS}")

        t0 = time.monotonic()
        fb = dwarf_fallback.load_dwarf_fallback(VMOURS)
        elapsed = time.monotonic() - t0
        self.assertLess(elapsed, 2.0, f"dwarf_fallback took {elapsed:.3f}s (target < 2.0s)")

        # Verify all required structs/members, optional X86Thread, and enums exist.
        for key, _, _, required in runtime.STRUCT_SPECS:
            self.assertIn(key, fb.structs)
            self.assertGreater(fb.structs[key].size, 0)
            for field in required:
                self.assertIn(field, fb.structs[key].members)
        self.assertIn("X86Thread", fb.structs)
        for key, _, _ in runtime.ENUM_SPECS:
            self.assertIn(key, fb.enums)
            self.assertTrue(fb.enums[key])

        tool = runtime.find_dwarfdump()
        if not tool:
            return

        names = sorted(
            {spec[1] for spec in runtime.STRUCT_SPECS + runtime.OPTIONAL_STRUCT_SPECS}
            | {spec[1] for spec in runtime.ENUM_SPECS}
            | {"Weight", "Utilization"}
        )
        cmd = [tool, "--show-children", "--recurse-depth=1"]
        for name in names:
            cmd.append(f"--name={name}")
        cmd.append(str(VMOURS))
        proc = subprocess.run(cmd, capture_output=True, text=True, errors="replace", timeout=30)
        self.assertEqual(proc.returncode, 0, proc.stderr)
        ref = runtime.parse_dwarf(proc.stdout)

        self.assertEqual(fb.weight_bits, ref.weight_bits)
        self.assertEqual(fb.util_bits, ref.util_bits)
        self.assertEqual(set(fb.structs.keys()), set(ref.structs.keys()))
        for key in ref.structs:
            self.assertEqual(fb.structs[key].size, ref.structs[key].size, f"{key} size")
            self.assertEqual(fb.structs[key].members, ref.structs[key].members, f"{key} members")
        self.assertEqual(fb.enums, ref.enums)
        self.assertEqual(fb, ref)


if __name__ == "__main__":
    unittest.main()
