"""Pure-Python ELF64 + DWARF v2–v5 fallback reader for kernel struct/enum layouts.

Extracts the same `runtime.DwarfLayout` (`structs`, `enums`, `weight_bits`,
`util_bits`) as `runtime.parse_dwarf` directly from an ELF64 kernel binary
without requiring external `dwarfdump` or `llvm-dwarfdump`.

Performance strategy:
  1. Read only the needed `.debug_*` sections from the ELF64 file.
  2. For each compilation/type unit, decode only its root DIE first and inspect
     its `.debug_line` file table; skip the entire unit without parsing its
     `.debug_abbrev` table or DIEs if none of the still-needed headers appear.
  3. For units that are walked, compile each `.debug_abbrev` entry into a fast
     byte-skip plan (coalescing fixed-size forms into a single addition) and
     stop scanning remaining units once all specs and fixed-point widths are
     resolved.
"""
from __future__ import annotations

import bisect
import struct
import zlib
from dataclasses import dataclass
from pathlib import Path
from typing import Any

from ours.monitor import model, runtime

# ELF64 constants.
_ELF_MAGIC = b"\x7fELF"
_ELFCLASS64 = 2
_ELFDATA2LSB = 1
_ELFDATA2MSB = 2
_SHF_COMPRESSED = 0x800
_ELFCOMPRESS_ZLIB = 1
_SHN_XINDEX = 0xFFFF

_DEBUG_SECTIONS = frozenset((
    ".debug_info",
    ".debug_abbrev",
    ".debug_str",
    ".debug_str_offsets",
    ".debug_line",
    ".debug_line_str",
))

# DWARF unit types (DWARF v5).
_DW_UT_COMPILE = 0x01
_DW_UT_TYPE = 0x02
_DW_UT_PARTIAL = 0x03
_DW_UT_SKELETON = 0x04
_DW_UT_SPLIT_COMPILE = 0x05
_DW_UT_SPLIT_TYPE = 0x06

# DWARF tags.
_DW_TAG_CLASS_TYPE = 0x02
_DW_TAG_ENUMERATION_TYPE = 0x04
_DW_TAG_MEMBER = 0x0D
_DW_TAG_STRUCTURE_TYPE = 0x13
_DW_TAG_TYPEDEF = 0x16
_DW_TAG_ENUMERATOR = 0x28

# DWARF attributes.
_DW_AT_NAME = 0x03
_DW_AT_BYTE_SIZE = 0x0B
_DW_AT_STMT_LIST = 0x10
_DW_AT_COMP_DIR = 0x1B
_DW_AT_CONST_VALUE = 0x1C
_DW_AT_DATA_MEMBER_LOCATION = 0x38
_DW_AT_DECL_FILE = 0x3A
_DW_AT_TYPE = 0x49
_DW_AT_STR_OFFSETS_BASE = 0x72

# DWARF forms.
_DW_FORM_ADDR = 0x01
_DW_FORM_BLOCK2 = 0x03
_DW_FORM_BLOCK4 = 0x04
_DW_FORM_DATA2 = 0x05
_DW_FORM_DATA4 = 0x06
_DW_FORM_DATA8 = 0x07
_DW_FORM_STRING = 0x08
_DW_FORM_BLOCK = 0x09
_DW_FORM_BLOCK1 = 0x0A
_DW_FORM_DATA1 = 0x0B
_DW_FORM_FLAG = 0x0C
_DW_FORM_SDATA = 0x0D
_DW_FORM_STRP = 0x0E
_DW_FORM_UDATA = 0x0F
_DW_FORM_REF_ADDR = 0x10
_DW_FORM_REF1 = 0x11
_DW_FORM_REF2 = 0x12
_DW_FORM_REF4 = 0x13
_DW_FORM_REF8 = 0x14
_DW_FORM_REF_UDATA = 0x15
_DW_FORM_INDIRECT = 0x16
_DW_FORM_SEC_OFFSET = 0x17
_DW_FORM_EXPRLOC = 0x18
_DW_FORM_FLAG_PRESENT = 0x19
_DW_FORM_STRX = 0x1A
_DW_FORM_ADDRX = 0x1B
_DW_FORM_REF_SUP4 = 0x1C
_DW_FORM_STRP_SUP = 0x1D
_DW_FORM_DATA16 = 0x1E
_DW_FORM_LINE_STRP = 0x1F
_DW_FORM_REF_SIG8 = 0x20
_DW_FORM_IMPLICIT_CONST = 0x21
_DW_FORM_LOCLISTX = 0x22
_DW_FORM_RNGLISTX = 0x23
_DW_FORM_REF_SUP8 = 0x24
_DW_FORM_STRX1 = 0x25
_DW_FORM_STRX2 = 0x26
_DW_FORM_STRX3 = 0x27
_DW_FORM_STRX4 = 0x28
_DW_FORM_ADDRX1 = 0x29
_DW_FORM_ADDRX2 = 0x2A
_DW_FORM_ADDRX3 = 0x2B
_DW_FORM_ADDRX4 = 0x2C
_DW_FORM_GNU_ADDR_INDEX = 0x1F01
_DW_FORM_GNU_STR_INDEX = 0x1F02
_DW_FORM_GNU_REF_ALT = 0x1F20
_DW_FORM_GNU_STRP_ALT = 0x1F21

# DWARF line table content types (v5).
_DW_LNCT_PATH = 0x01
_DW_LNCT_DIRECTORY_INDEX = 0x02

# DWARF expression opcodes used in DW_AT_data_member_location.
_DW_OP_CONST1U = 0x08
_DW_OP_CONST2U = 0x0A
_DW_OP_CONST4U = 0x0C
_DW_OP_CONST8U = 0x0E
_DW_OP_CONSTU = 0x10
_DW_OP_PLUS = 0x22
_DW_OP_PLUS_UCONST = 0x23
_DW_OP_LIT0 = 0x30
_DW_OP_LIT31 = 0x4F

# Compiled abbrev kinds.
_KIND_SKIP = 0
_KIND_MEMBER = 1
_KIND_ENUMERATOR = 2
_KIND_STRUCT = 3
_KIND_ENUM = 4
_KIND_TYPEDEF = 5

_TAG_TO_KIND = {
    _DW_TAG_MEMBER: _KIND_MEMBER,
    _DW_TAG_ENUMERATOR: _KIND_ENUMERATOR,
    _DW_TAG_CLASS_TYPE: _KIND_STRUCT,
    _DW_TAG_STRUCTURE_TYPE: _KIND_STRUCT,
    _DW_TAG_ENUMERATION_TYPE: _KIND_ENUM,
    _DW_TAG_TYPEDEF: _KIND_TYPEDEF,
}

_WANTED_ATTRS = {
    _KIND_MEMBER: frozenset((_DW_AT_NAME, _DW_AT_DATA_MEMBER_LOCATION)),
    _KIND_ENUMERATOR: frozenset((_DW_AT_NAME, _DW_AT_CONST_VALUE)),
    _KIND_STRUCT: frozenset((_DW_AT_NAME, _DW_AT_DECL_FILE, _DW_AT_BYTE_SIZE)),
    _KIND_ENUM: frozenset((_DW_AT_NAME, _DW_AT_DECL_FILE, _DW_AT_BYTE_SIZE)),
    _KIND_TYPEDEF: frozenset((_DW_AT_NAME, _DW_AT_DECL_FILE, _DW_AT_TYPE)),
}

_ROOT_ATTRS = frozenset((_DW_AT_STMT_LIST, _DW_AT_COMP_DIR, _DW_AT_STR_OFFSETS_BASE))
_TYPE_HOP_ATTRS = frozenset((_DW_AT_NAME, _DW_AT_TYPE))

_LEB_SKIP_FORMS = frozenset((
    _DW_FORM_SDATA,
    _DW_FORM_UDATA,
    _DW_FORM_REF_UDATA,
    _DW_FORM_STRX,
    _DW_FORM_ADDRX,
    _DW_FORM_LOCLISTX,
    _DW_FORM_RNGLISTX,
    _DW_FORM_GNU_ADDR_INDEX,
    _DW_FORM_GNU_STR_INDEX,
))

_CU_REF_FORMS = frozenset((
    _DW_FORM_REF1,
    _DW_FORM_REF2,
    _DW_FORM_REF4,
    _DW_FORM_REF8,
    _DW_FORM_REF_UDATA,
))

_STRX_FORMS = frozenset((
    _DW_FORM_STRX,
    _DW_FORM_STRX1,
    _DW_FORM_STRX2,
    _DW_FORM_STRX3,
    _DW_FORM_STRX4,
    _DW_FORM_GNU_STR_INDEX,
))


def _read_uleb(buf: bytes, pos: int) -> tuple[int, int]:
    b = buf[pos]
    if b < 0x80:
        return b, pos + 1
    result = b & 0x7F
    shift = 7
    pos += 1
    while True:
        b = buf[pos]
        pos += 1
        result |= (b & 0x7F) << shift
        if b < 0x80:
            return result, pos
        shift += 7
        if shift > 70:
            raise model.Mismatch("malformed ULEB128 in DWARF data")


def _read_sleb(buf: bytes, pos: int) -> tuple[int, int]:
    result = 0
    shift = 0
    while True:
        b = buf[pos]
        pos += 1
        result |= (b & 0x7F) << shift
        shift += 7
        if b < 0x80:
            if b & 0x40:
                result |= -(1 << shift)
            return result, pos
        if shift > 70:
            raise model.Mismatch("malformed SLEB128 in DWARF data")


def _skip_leb(buf: bytes, pos: int) -> int:
    start = pos
    while buf[pos] & 0x80:
        pos += 1
        if pos - start > 10:
            raise model.Mismatch("malformed LEB128 in DWARF data")
    return pos + 1


def _read_cstr(buf: bytes, off: int) -> str:
    if off < 0 or off >= len(buf):
        raise model.Mismatch(f"DWARF string offset 0x{off:x} out of bounds")
    end = buf.find(b"\0", off)
    if end < 0:
        raise model.Mismatch(f"unterminated DWARF string at 0x{off:x}")
    return buf[off:end].decode("utf-8", errors="replace")


def _fixed_form_size(form: int, addr_size: int, offset_size: int, version: int) -> int | None:
    """Returns the constant byte size of |form|, or None if variable-length."""
    if form in (_DW_FORM_FLAG_PRESENT, _DW_FORM_IMPLICIT_CONST):
        return 0
    if form in (_DW_FORM_DATA1, _DW_FORM_FLAG, _DW_FORM_REF1,
                _DW_FORM_STRX1, _DW_FORM_ADDRX1):
        return 1
    if form in (_DW_FORM_DATA2, _DW_FORM_REF2, _DW_FORM_STRX2, _DW_FORM_ADDRX2):
        return 2
    if form in (_DW_FORM_STRX3, _DW_FORM_ADDRX3):
        return 3
    if form in (_DW_FORM_DATA4, _DW_FORM_REF4, _DW_FORM_REF_SUP4,
                _DW_FORM_STRX4, _DW_FORM_ADDRX4):
        return 4
    if form in (_DW_FORM_DATA8, _DW_FORM_REF8, _DW_FORM_REF_SIG8, _DW_FORM_REF_SUP8):
        return 8
    if form == _DW_FORM_DATA16:
        return 16
    if form == _DW_FORM_ADDR:
        return addr_size
    if form in (_DW_FORM_STRP, _DW_FORM_SEC_OFFSET, _DW_FORM_STRP_SUP,
                _DW_FORM_LINE_STRP, _DW_FORM_GNU_REF_ALT, _DW_FORM_GNU_STRP_ALT):
        return offset_size
    if form == _DW_FORM_REF_ADDR:
        return addr_size if version == 2 else offset_size
    return None


def _skip_form(buf: bytes, pos: int, form: int, endian: str,
               addr_size: int, offset_size: int, version: int) -> int:
    fixed = _fixed_form_size(form, addr_size, offset_size, version)
    if fixed is not None:
        return pos + fixed
    if form in _LEB_SKIP_FORMS:
        return _skip_leb(buf, pos)
    if form == _DW_FORM_STRING:
        end = buf.find(b"\0", pos)
        if end < 0:
            raise model.Mismatch("unterminated inline DW_FORM_string")
        return end + 1
    if form == _DW_FORM_BLOCK1:
        return pos + 1 + buf[pos]
    if form == _DW_FORM_BLOCK2:
        length, = struct.unpack_from(endian + "H", buf, pos)
        return pos + 2 + length
    if form == _DW_FORM_BLOCK4:
        length, = struct.unpack_from(endian + "I", buf, pos)
        return pos + 4 + length
    if form in (_DW_FORM_BLOCK, _DW_FORM_EXPRLOC):
        length, pos = _read_uleb(buf, pos)
        return pos + length
    if form == _DW_FORM_INDIRECT:
        actual_form, pos = _read_uleb(buf, pos)
        if actual_form == _DW_FORM_IMPLICIT_CONST:
            raise model.Mismatch("invalid DW_FORM_implicit_const inside DW_FORM_indirect")
        return _skip_form(buf, pos, actual_form, endian, addr_size, offset_size, version)
    raise model.Mismatch(f"unsupported DWARF form 0x{form:x}")


def _read_form_raw(buf: bytes, pos: int, form: int, implicit_const: int,
                   endian: str, addr_size: int, offset_size: int,
                   version: int) -> tuple[int, Any, int]:
    """Reads one attribute value, returning `(concrete_form, raw_value, next_pos)`."""
    if form == _DW_FORM_INDIRECT:
        actual_form, pos = _read_uleb(buf, pos)
        if actual_form == _DW_FORM_IMPLICIT_CONST:
            raise model.Mismatch("invalid DW_FORM_implicit_const inside DW_FORM_indirect")
        return _read_form_raw(buf, pos, actual_form, 0, endian, addr_size, offset_size, version)
    if form == _DW_FORM_IMPLICIT_CONST:
        return form, implicit_const, pos
    if form == _DW_FORM_FLAG_PRESENT:
        return form, True, pos
    if form in (_DW_FORM_DATA1, _DW_FORM_FLAG, _DW_FORM_REF1,
                _DW_FORM_STRX1, _DW_FORM_ADDRX1):
        return form, buf[pos], pos + 1
    if form in (_DW_FORM_DATA2, _DW_FORM_REF2, _DW_FORM_STRX2, _DW_FORM_ADDRX2):
        val, = struct.unpack_from(endian + "H", buf, pos)
        return form, val, pos + 2
    if form in (_DW_FORM_STRX3, _DW_FORM_ADDRX3):
        byteorder = "little" if endian == "<" else "big"
        val = int.from_bytes(buf[pos:pos + 3], byteorder)
        return form, val, pos + 3
    if form in (_DW_FORM_DATA4, _DW_FORM_REF4, _DW_FORM_REF_SUP4,
                _DW_FORM_STRX4, _DW_FORM_ADDRX4):
        val, = struct.unpack_from(endian + "I", buf, pos)
        return form, val, pos + 4
    if form in (_DW_FORM_DATA8, _DW_FORM_REF8, _DW_FORM_REF_SIG8, _DW_FORM_REF_SUP8):
        val, = struct.unpack_from(endian + "Q", buf, pos)
        return form, val, pos + 8
    if form == _DW_FORM_DATA16:
        return form, buf[pos:pos + 16], pos + 16
    if form == _DW_FORM_ADDR:
        fmt = "Q" if addr_size == 8 else "I"
        val, = struct.unpack_from(endian + fmt, buf, pos)
        return form, val, pos + addr_size
    if form in (_DW_FORM_STRP, _DW_FORM_SEC_OFFSET, _DW_FORM_STRP_SUP,
                _DW_FORM_LINE_STRP, _DW_FORM_GNU_REF_ALT, _DW_FORM_GNU_STRP_ALT):
        fmt = "Q" if offset_size == 8 else "I"
        val, = struct.unpack_from(endian + fmt, buf, pos)
        return form, val, pos + offset_size
    if form == _DW_FORM_REF_ADDR:
        size = addr_size if version == 2 else offset_size
        fmt = "Q" if size == 8 else "I"
        val, = struct.unpack_from(endian + fmt, buf, pos)
        return form, val, pos + size
    if form in (_DW_FORM_UDATA, _DW_FORM_REF_UDATA, _DW_FORM_STRX, _DW_FORM_ADDRX,
                _DW_FORM_LOCLISTX, _DW_FORM_RNGLISTX,
                _DW_FORM_GNU_ADDR_INDEX, _DW_FORM_GNU_STR_INDEX):
        val, pos = _read_uleb(buf, pos)
        return form, val, pos
    if form == _DW_FORM_SDATA:
        val, pos = _read_sleb(buf, pos)
        return form, val, pos
    if form == _DW_FORM_STRING:
        end = buf.find(b"\0", pos)
        if end < 0:
            raise model.Mismatch("unterminated inline DW_FORM_string")
        return form, buf[pos:end].decode("utf-8", errors="replace"), end + 1
    if form == _DW_FORM_BLOCK1:
        length = buf[pos]
        return form, buf[pos + 1:pos + 1 + length], pos + 1 + length
    if form == _DW_FORM_BLOCK2:
        length, = struct.unpack_from(endian + "H", buf, pos)
        return form, buf[pos + 2:pos + 2 + length], pos + 2 + length
    if form == _DW_FORM_BLOCK4:
        length, = struct.unpack_from(endian + "I", buf, pos)
        return form, buf[pos + 4:pos + 4 + length], pos + 4 + length
    if form in (_DW_FORM_BLOCK, _DW_FORM_EXPRLOC):
        length, pos = _read_uleb(buf, pos)
        return form, buf[pos:pos + length], pos + length
    raise model.Mismatch(f"unsupported DWARF form 0x{form:x}")


def _is_int(value: Any) -> bool:
    return isinstance(value, int) and not isinstance(value, bool)


def _decode_member_location(raw_val: Any, endian: str) -> int | None:
    """Decodes DW_AT_data_member_location from an integer or DWARF expression."""
    if _is_int(raw_val):
        return raw_val
    if not isinstance(raw_val, (bytes, bytearray)) or not raw_val:
        return None
    op = raw_val[0]
    if op == _DW_OP_PLUS_UCONST and len(raw_val) >= 2:
        val, end = _read_uleb(raw_val, 1)
        return val if end == len(raw_val) else None
    if _DW_OP_LIT0 <= op <= _DW_OP_LIT31:
        val, pos = op - _DW_OP_LIT0, 1
    elif op == _DW_OP_CONST1U and len(raw_val) >= 2:
        val, pos = raw_val[1], 2
    elif op == _DW_OP_CONST2U and len(raw_val) >= 3:
        val, = struct.unpack_from(endian + "H", raw_val, 1)
        pos = 3
    elif op == _DW_OP_CONST4U and len(raw_val) >= 5:
        val, = struct.unpack_from(endian + "I", raw_val, 1)
        pos = 5
    elif op == _DW_OP_CONST8U and len(raw_val) >= 9:
        val, = struct.unpack_from(endian + "Q", raw_val, 1)
        pos = 9
    elif op == _DW_OP_CONSTU and len(raw_val) >= 2:
        val, pos = _read_uleb(raw_val, 1)
    else:
        return None
    if pos == len(raw_val) - 1 and raw_val[pos] == _DW_OP_PLUS:
        return val
    return None


def _load_elf64_debug_sections(elf: Path) -> tuple[str, dict[str, bytes]]:
    """Reads only the `.debug_*` sections we need from ELF64 |elf|."""
    try:
        fp = elf.open("rb")
    except OSError as error:
        raise model.Mismatch(f"cannot open ELF {elf}: {error}") from None

    with fp:
        fp.seek(0, 2)
        file_size = fp.tell()
        fp.seek(0)
        ehdr = fp.read(64)
        if len(ehdr) < 64 or ehdr[:4] != _ELF_MAGIC:
            raise model.Mismatch(f"{elf} is not an ELF file")
        if ehdr[4] != _ELFCLASS64:
            raise model.Mismatch(f"{elf} is not an ELF64 file")
        if ehdr[5] == _ELFDATA2LSB:
            endian = "<"
        elif ehdr[5] == _ELFDATA2MSB:
            endian = ">"
        else:
            raise model.Mismatch(f"{elf} has invalid ELF endianness {ehdr[5]}")

        e_shoff, = struct.unpack_from(endian + "Q", ehdr, 40)
        e_shentsize, e_shnum, e_shstrndx = struct.unpack_from(endian + "HHH", ehdr, 58)
        if e_shoff == 0 or e_shentsize < 64 or e_shoff >= file_size:
            raise model.Mismatch(f"{elf} has no valid section header table")

        if e_shnum == 0 or e_shstrndx == _SHN_XINDEX:
            if e_shoff + e_shentsize > file_size:
                raise model.Mismatch(f"{elf} has a truncated section header 0")
            fp.seek(e_shoff)
            sh0 = fp.read(e_shentsize)
            sh0_size, sh0_link = struct.unpack_from(endian + "QI", sh0, 32)
            if e_shnum == 0:
                e_shnum = sh0_size
            if e_shstrndx == _SHN_XINDEX:
                e_shstrndx = sh0_link

        sh_table_size = e_shnum * e_shentsize
        if e_shnum == 0 or e_shstrndx >= e_shnum or e_shoff + sh_table_size > file_size:
            raise model.Mismatch(f"{elf} has invalid or truncated section header table")

        fp.seek(e_shoff)
        sh_table = fp.read(sh_table_size)
        if len(sh_table) != sh_table_size:
            raise model.Mismatch(f"{elf} has a truncated section header table")

        shstr_base = e_shstrndx * e_shentsize
        shstr_off, shstr_size = struct.unpack_from(endian + "QQ", sh_table, shstr_base + 24)
        if shstr_off + shstr_size > file_size:
            raise model.Mismatch(f"{elf} has a truncated section string table")
        fp.seek(shstr_off)
        shstrtab = fp.read(shstr_size)

        sections: dict[str, bytes] = {}
        sh_fmt = endian + "IIQQQQ"
        for idx in range(e_shnum):
            base = idx * e_shentsize
            sh_name, sh_type, sh_flags, _sh_addr, sh_offset, sh_size = struct.unpack_from(
                sh_fmt, sh_table, base)
            if sh_type == 8 or sh_name >= len(shstrtab):  # skip SHT_NOBITS
                continue
            name_end = shstrtab.find(b"\0", sh_name)
            if name_end < 0:
                continue
            name = shstrtab[sh_name:name_end].decode("utf-8", errors="replace")
            if name not in _DEBUG_SECTIONS:
                continue
            if sh_offset + sh_size > file_size:
                raise model.Mismatch(f"{elf} section {name} is truncated")
            fp.seek(sh_offset)
            payload = fp.read(sh_size)
            if sh_flags & _SHF_COMPRESSED:
                if len(payload) < 24:
                    raise model.Mismatch(f"{elf} compressed section {name} is truncated")
                ch_type, _ch_res, ch_size, _ch_align = struct.unpack_from(
                    endian + "IIQQ", payload, 0)
                if ch_type != _ELFCOMPRESS_ZLIB:
                    raise model.Mismatch(
                        f"{elf} section {name} uses unsupported compression type {ch_type}")
                try:
                    payload = zlib.decompress(payload[24:])
                except zlib.error as error:
                    raise model.Mismatch(
                        f"{elf} section {name} failed zlib decompression: {error}") from None
                if len(payload) != ch_size:
                    raise model.Mismatch(
                        f"{elf} section {name} decompressed size mismatch")
            sections[name] = payload

    if not sections.get(".debug_info") or not sections.get(".debug_abbrev"):
        raise model.Mismatch(f"{elf} has no DWARF .debug_info/.debug_abbrev sections")
    return endian, sections


@dataclass
class _Unit:
    start: int
    end: int
    body_start: int
    version: int
    unit_type: int
    addr_size: int
    offset_size: int
    abbrev_offset: int
    type_signature: int | None = None
    type_offset: int | None = None
    root_loaded: bool = False
    stmt_list: int | None = None
    comp_dir: str = ""
    str_offsets_base: int = 0


def _scan_units(debug_info: bytes, endian: str) -> list[_Unit]:
    """Scans all DWARF unit headers in `.debug_info`."""
    units: list[_Unit] = []
    pos = 0
    total = len(debug_info)
    while pos < total:
        unit_start = pos
        if pos + 4 > total:
            raise model.Mismatch("truncated DWARF unit length in .debug_info")
        length, = struct.unpack_from(endian + "I", debug_info, pos)
        if length == 0xFFFFFFFF:
            if pos + 12 > total:
                raise model.Mismatch("truncated DWARF64 unit length in .debug_info")
            length, = struct.unpack_from(endian + "Q", debug_info, pos + 4)
            header_start = pos + 12
            offset_size = 8
        elif length >= 0xFFFFFFF0:
            raise model.Mismatch(f"reserved DWARF initial length 0x{length:x}")
        else:
            header_start = pos + 4
            offset_size = 4

        unit_end = header_start + length
        if length == 0 or unit_end > total:
            raise model.Mismatch(f"invalid DWARF unit length at 0x{unit_start:x}")

        version, = struct.unpack_from(endian + "H", debug_info, header_start)
        off_fmt = endian + ("Q" if offset_size == 8 else "I")
        type_sig: int | None = None
        type_off: int | None = None
        if version == 5:
            unit_type = debug_info[header_start + 2]
            addr_size = debug_info[header_start + 3]
            abbrev_offset, = struct.unpack_from(off_fmt, debug_info, header_start + 4)
            body_start = header_start + 4 + offset_size
            if unit_type in (_DW_UT_TYPE, _DW_UT_SPLIT_TYPE):
                type_sig, = struct.unpack_from(endian + "Q", debug_info, body_start)
                type_off, = struct.unpack_from(off_fmt, debug_info, body_start + 8)
                body_start += 8 + offset_size
            elif unit_type in (_DW_UT_SKELETON, _DW_UT_SPLIT_COMPILE):
                body_start += 8
        elif version in (2, 3, 4):
            unit_type = _DW_UT_COMPILE
            abbrev_offset, = struct.unpack_from(off_fmt, debug_info, header_start + 2)
            addr_size = debug_info[header_start + 2 + offset_size]
            body_start = header_start + 2 + offset_size + 1
        else:
            raise model.Mismatch(f"unsupported DWARF version {version}")

        if addr_size not in (4, 8) or body_start > unit_end:
            raise model.Mismatch(f"invalid DWARF unit header at 0x{unit_start:x}")

        units.append(_Unit(
            start=unit_start,
            end=unit_end,
            body_start=body_start,
            version=version,
            unit_type=unit_type,
            addr_size=addr_size,
            offset_size=offset_size,
            abbrev_offset=abbrev_offset,
            type_signature=type_sig,
            type_offset=type_off,
        ))
        pos = unit_end
    return units


def _compile_skip_plan(attrs: list[tuple[int, int, int]],
                       addr_size: int, offset_size: int,
                       version: int) -> tuple[int, tuple[int, ...] | None]:
    """Compiles an attribute list into `(fixed_size, var_ops)`.

    When all attributes have constant byte size, `var_ops` is None and skipping
    the DIE is a single `pos += fixed_size`. Otherwise `var_ops` is a tuple of
    negative ints (skip `-op` fixed bytes) and positive ints (`DW_FORM_*` to
    skip via `_skip_form`).
    """
    ops: list[int] = []
    acc = 0
    has_var = False
    for _attr, form, _impl in attrs:
        fixed = _fixed_form_size(form, addr_size, offset_size, version)
        if fixed is not None:
            acc += fixed
        else:
            if acc:
                ops.append(-acc)
                acc = 0
            ops.append(form)
            has_var = True
    if not has_var:
        return acc, None
    if acc:
        ops.append(-acc)
    return 0, tuple(ops)


def _compile_read_ops(attrs: list[tuple[int, int, int]],
                      wanted: frozenset[int],
                      addr_size: int, offset_size: int,
                      version: int) -> tuple[tuple[int, int, int], ...]:
    """Compiles an attribute list keeping only |wanted| attributes and
    coalescing skipped fixed-size attributes into `(0, -n, 0)`."""
    ops: list[tuple[int, int, int]] = []
    acc = 0
    for attr, form, impl in attrs:
        if attr in wanted:
            if acc:
                ops.append((0, -acc, 0))
                acc = 0
            ops.append((attr, form, impl))
        else:
            fixed = _fixed_form_size(form, addr_size, offset_size, version)
            if fixed is not None:
                acc += fixed
            else:
                if acc:
                    ops.append((0, -acc, 0))
                    acc = 0
                ops.append((0, form, 0))
    if acc:
        ops.append((0, -acc, 0))
    return tuple(ops)


def _read_single_abbrev(debug_abbrev: bytes, abbrev_offset: int,
                        target_code: int) -> tuple[int, int, list[tuple[int, int, int]]]:
    """Scans `.debug_abbrev` from |abbrev_offset| only until |target_code|."""
    total = len(debug_abbrev)
    if abbrev_offset < 0 or abbrev_offset >= total:
        raise model.Mismatch(f"DWARF abbrev offset 0x{abbrev_offset:x} out of bounds")
    pos = abbrev_offset
    while pos < total:
        code, pos = _read_uleb(debug_abbrev, pos)
        if code == 0:
            break
        tag, pos = _read_uleb(debug_abbrev, pos)
        has_children = debug_abbrev[pos]
        pos += 1
        if code == target_code:
            attrs: list[tuple[int, int, int]] = []
            while True:
                attr, pos = _read_uleb(debug_abbrev, pos)
                form, pos = _read_uleb(debug_abbrev, pos)
                if attr == 0 and form == 0:
                    break
                impl = 0
                if form == _DW_FORM_IMPLICIT_CONST:
                    impl, pos = _read_sleb(debug_abbrev, pos)
                attrs.append((attr, form, impl))
            return tag, has_children, attrs
        while True:
            attr, pos = _read_uleb(debug_abbrev, pos)
            form, pos = _read_uleb(debug_abbrev, pos)
            if attr == 0 and form == 0:
                break
            if form == _DW_FORM_IMPLICIT_CONST:
                pos = _skip_leb(debug_abbrev, pos)
    raise model.Mismatch(
        f"DWARF abbrev code {target_code} not found at offset 0x{abbrev_offset:x}")


def _parse_abbrev_table(debug_abbrev: bytes, abbrev_offset: int,
                        addr_size: int, offset_size: int,
                        version: int) -> dict[int, tuple]:
    """Parses and compiles a full `.debug_abbrev` table starting at |abbrev_offset|."""
    total = len(debug_abbrev)
    if abbrev_offset < 0 or abbrev_offset >= total:
        raise model.Mismatch(f"DWARF abbrev offset 0x{abbrev_offset:x} out of bounds")
    table: dict[int, tuple] = {}
    pos = abbrev_offset
    while pos < total:
        code, pos = _read_uleb(debug_abbrev, pos)
        if code == 0:
            break
        tag, pos = _read_uleb(debug_abbrev, pos)
        has_children = debug_abbrev[pos]
        pos += 1
        attrs: list[tuple[int, int, int]] = []
        while True:
            attr, pos = _read_uleb(debug_abbrev, pos)
            form, pos = _read_uleb(debug_abbrev, pos)
            if attr == 0 and form == 0:
                break
            impl = 0
            if form == _DW_FORM_IMPLICIT_CONST:
                impl, pos = _read_sleb(debug_abbrev, pos)
            attrs.append((attr, form, impl))

        fixed_skip, var_skip = _compile_skip_plan(attrs, addr_size, offset_size, version)
        kind = _TAG_TO_KIND.get(tag, _KIND_SKIP)
        if kind == _KIND_SKIP:
            table[code] = (_KIND_SKIP, has_children, fixed_skip, var_skip, None)
        else:
            read_ops = _compile_read_ops(attrs, _WANTED_ATTRS[kind],
                                         addr_size, offset_size, version)
            table[code] = (kind, has_children, fixed_skip, var_skip, read_ops)
    return table


def _join_line_path(dirs: list[str], dir_idx: int, filename: str) -> str:
    if filename.startswith("/"):
        return filename
    dir_path = dirs[dir_idx] if 0 <= dir_idx < len(dirs) else ""
    if not dir_path:
        return filename
    if dir_path.startswith("/") or dir_idx == 0 or not dirs or not dirs[0]:
        return f"{dir_path.rstrip('/')}/{filename}"
    base = dirs[0].rstrip("/")
    return f"{base}/{dir_path.rstrip('/')}/{filename}"


class _DwarfReader:
    def __init__(self, endian: str, sections: dict[str, bytes]):
        self.endian = endian
        self.debug_info = sections[".debug_info"]
        self.debug_abbrev = sections[".debug_abbrev"]
        self.debug_str = sections.get(".debug_str", b"")
        self.debug_str_offsets = sections.get(".debug_str_offsets", b"")
        self.debug_line = sections.get(".debug_line", b"")
        self.debug_line_str = sections.get(".debug_line_str", b"")

        self.units = _scan_units(self.debug_info, endian)
        self.unit_starts = [u.start for u in self.units]
        self.type_units_by_sig: dict[int, int] = {
            u.type_signature: u.start + u.type_offset
            for u in self.units
            if u.type_signature is not None and u.type_offset is not None
        }
        self._abbrev_cache: dict[tuple[int, int, int, int], dict[int, tuple]] = {}
        self._line_cache: dict[tuple[int, str, int, int], list[str]] = {}

    def _default_str_offsets_base(self, offset_size: int) -> int:
        dso = self.debug_str_offsets
        if offset_size == 4 and len(dso) >= 8:
            ver, = struct.unpack_from(self.endian + "H", dso, 4)
            if ver == 5:
                return 8
        elif offset_size == 8 and len(dso) >= 16:
            ver, = struct.unpack_from(self.endian + "H", dso, 12)
            if ver == 5:
                return 16
        return 0

    def _resolve_str(self, form: int, raw: Any, str_offsets_base: int,
                     offset_size: int) -> str:
        if form == _DW_FORM_STRING:
            return raw if isinstance(raw, str) else ""
        if form == _DW_FORM_STRP:
            return _read_cstr(self.debug_str, raw)
        if form == _DW_FORM_LINE_STRP:
            return _read_cstr(self.debug_line_str, raw)
        if form in _STRX_FORMS:
            entry_off = str_offsets_base + raw * offset_size
            if entry_off < 0 or entry_off + offset_size > len(self.debug_str_offsets):
                raise model.Mismatch(
                    f"DWARF str_offsets index {raw} out of bounds at base 0x{str_offsets_base:x}")
            fmt = self.endian + ("Q" if offset_size == 8 else "I")
            str_off, = struct.unpack_from(fmt, self.debug_str_offsets, entry_off)
            return _read_cstr(self.debug_str, str_off)
        return ""

    def _load_unit_root(self, unit: _Unit) -> tuple[int, int]:
        """Reads only the unit's root DIE, returning `(has_children, body_after_root)`."""
        pos = unit.body_start
        if pos >= unit.end:
            unit.root_loaded = True
            return 0, pos
        code, pos = _read_uleb(self.debug_info, pos)
        if code == 0:
            unit.root_loaded = True
            return 0, pos
        _tag, has_children, attrs = _read_single_abbrev(
            self.debug_abbrev, unit.abbrev_offset, code)
        stmt_list: int | None = None
        comp_dir_raw: tuple[int, Any] | None = None
        str_offsets_base: int | None = None
        for attr, form, impl in attrs:
            if attr in _ROOT_ATTRS:
                cform, raw, pos = _read_form_raw(
                    self.debug_info, pos, form, impl,
                    self.endian, unit.addr_size, unit.offset_size, unit.version)
                if attr == _DW_AT_STMT_LIST and _is_int(raw):
                    stmt_list = raw
                elif attr == _DW_AT_STR_OFFSETS_BASE and _is_int(raw):
                    str_offsets_base = raw
                elif attr == _DW_AT_COMP_DIR:
                    comp_dir_raw = (cform, raw)
            else:
                pos = _skip_form(
                    self.debug_info, pos, form,
                    self.endian, unit.addr_size, unit.offset_size, unit.version)

        if str_offsets_base is None:
            str_offsets_base = (
                self._default_str_offsets_base(unit.offset_size)
                if unit.version == 5 else 0
            )
        unit.stmt_list = stmt_list
        unit.str_offsets_base = str_offsets_base
        if comp_dir_raw is not None:
            unit.comp_dir = self._resolve_str(
                comp_dir_raw[0], comp_dir_raw[1], str_offsets_base, unit.offset_size)
        unit.root_loaded = True
        return has_children, pos

    def _parse_line_files(self, unit: _Unit) -> list[str]:
        """Parses the `.debug_line` file table for |unit| so `DW_AT_decl_file`
        indexes directly into the returned list."""
        if unit.stmt_list is None or not self.debug_line:
            return []
        cache_key = (unit.stmt_list, unit.comp_dir, unit.str_offsets_base, unit.offset_size)
        cached = self._line_cache.get(cache_key)
        if cached is not None:
            return cached

        dl = self.debug_line
        off = unit.stmt_list
        if off < 0 or off + 4 > len(dl):
            raise model.Mismatch(f"DWARF stmt_list offset 0x{off:x} out of bounds")

        length, = struct.unpack_from(self.endian + "I", dl, off)
        if length == 0xFFFFFFFF:
            length, = struct.unpack_from(self.endian + "Q", dl, off + 4)
            pos = off + 12
            line_off_size = 8
        else:
            pos = off + 4
            line_off_size = 4
        if pos + length > len(dl):
            raise model.Mismatch(f"truncated DWARF .debug_line program at 0x{off:x}")

        version, = struct.unpack_from(self.endian + "H", dl, pos)
        pos += 2

        if version == 5:
            line_addr_size = dl[pos]
            pos += 2  # address_size + segment_selector_size
            pos += line_off_size  # header_length
            pos += 5  # min_inst, max_ops, default_is_stmt, line_base, line_range
            opcode_base = dl[pos]
            pos += 1
            if opcode_base > 0:
                pos += opcode_base - 1

            dir_fmt_cnt = dl[pos]
            pos += 1
            dir_fmts: list[tuple[int, int]] = []
            for _ in range(dir_fmt_cnt):
                ct, pos = _read_uleb(dl, pos)
                fm, pos = _read_uleb(dl, pos)
                dir_fmts.append((ct, fm))
            dir_cnt, pos = _read_uleb(dl, pos)
            dirs: list[str] = []
            for _ in range(dir_cnt):
                dp = ""
                for ct, fm in dir_fmts:
                    cform, raw, pos = _read_form_raw(
                        dl, pos, fm, 0, self.endian, line_addr_size, line_off_size, 5)
                    if ct == _DW_LNCT_PATH:
                        dp = self._resolve_str(cform, raw, unit.str_offsets_base, unit.offset_size)
                dirs.append(dp)

            file_fmt_cnt = dl[pos]
            pos += 1
            file_fmts: list[tuple[int, int]] = []
            for _ in range(file_fmt_cnt):
                ct, pos = _read_uleb(dl, pos)
                fm, pos = _read_uleb(dl, pos)
                file_fmts.append((ct, fm))
            file_cnt, pos = _read_uleb(dl, pos)
            files: list[str] = []
            for _ in range(file_cnt):
                fp = ""
                didx = 0
                for ct, fm in file_fmts:
                    cform, raw, pos = _read_form_raw(
                        dl, pos, fm, 0, self.endian, line_addr_size, line_off_size, 5)
                    if ct == _DW_LNCT_PATH:
                        fp = self._resolve_str(cform, raw, unit.str_offsets_base, unit.offset_size)
                    elif ct == _DW_LNCT_DIRECTORY_INDEX and _is_int(raw):
                        didx = raw
                files.append(_join_line_path(dirs, didx, fp))
        elif version in (2, 3, 4):
            pos += line_off_size  # header_length
            pos += 1  # minimum_instruction_length
            if version >= 4:
                pos += 1  # maximum_operations_per_instruction
            pos += 3  # default_is_stmt, line_base, line_range
            opcode_base = dl[pos]
            pos += 1
            if opcode_base > 0:
                pos += opcode_base - 1

            dirs = [unit.comp_dir]
            while dl[pos] != 0:
                end = dl.find(b"\0", pos)
                if end < 0:
                    raise model.Mismatch("unterminated directory entry in .debug_line")
                dirs.append(dl[pos:end].decode("utf-8", errors="replace"))
                pos = end + 1
            pos += 1  # terminating NUL

            files = [""]  # 1-indexed in DWARF v2–v4
            while dl[pos] != 0:
                end = dl.find(b"\0", pos)
                if end < 0:
                    raise model.Mismatch("unterminated file entry in .debug_line")
                fp = dl[pos:end].decode("utf-8", errors="replace")
                pos = end + 1
                didx, pos = _read_uleb(dl, pos)
                pos = _skip_leb(dl, pos)  # mtime
                pos = _skip_leb(dl, pos)  # file size
                files.append(_join_line_path(dirs, didx, fp))
        else:
            raise model.Mismatch(f"unsupported DWARF .debug_line version {version}")

        self._line_cache[cache_key] = files
        return files

    def _get_abbrev_table(self, unit: _Unit) -> dict[int, tuple]:
        key = (unit.abbrev_offset, unit.addr_size, unit.offset_size, unit.version)
        table = self._abbrev_cache.get(key)
        if table is None:
            table = _parse_abbrev_table(
                self.debug_abbrev, unit.abbrev_offset,
                unit.addr_size, unit.offset_size, unit.version)
            self._abbrev_cache[key] = table
        return table

    def _unit_for_offset(self, off: int, hint: _Unit) -> _Unit | None:
        if hint.body_start <= off < hint.end:
            return hint
        idx = bisect.bisect_right(self.unit_starts, off) - 1
        if 0 <= idx < len(self.units):
            candidate = self.units[idx]
            if candidate.body_start <= off < candidate.end:
                return candidate
        return None

    def _resolve_fixed_bits(self, origin_unit: _Unit,
                            type_ref: tuple[int, Any]) -> int | None:
        """Follows a `DW_AT_type` DIE reference chain to extract `Fixed<T, N>` bits."""
        cur_unit = origin_unit
        cform, raw = type_ref
        seen: set[int] = set()
        for _ in range(8):
            if cform in _CU_REF_FORMS and _is_int(raw):
                target_off = cur_unit.start + raw
            elif cform == _DW_FORM_REF_ADDR and _is_int(raw):
                target_off = raw
            elif cform == _DW_FORM_REF_SIG8 and _is_int(raw):
                found = self.type_units_by_sig.get(raw)
                if found is None:
                    return None
                target_off = found
            else:
                return None

            if target_off in seen:
                return None
            seen.add(target_off)

            target_unit = self._unit_for_offset(target_off, cur_unit)
            if target_unit is None:
                return None
            if not target_unit.root_loaded:
                self._load_unit_root(target_unit)
            cur_unit = target_unit

            code, pos = _read_uleb(self.debug_info, target_off)
            if code == 0:
                return None
            _tag, _has_children, attrs = _read_single_abbrev(
                self.debug_abbrev, cur_unit.abbrev_offset, code)
            name_raw: tuple[int, Any] | None = None
            next_ref: tuple[int, Any] | None = None
            for attr, form, impl in attrs:
                if attr in _TYPE_HOP_ATTRS:
                    af, av, pos = _read_form_raw(
                        self.debug_info, pos, form, impl,
                        self.endian, cur_unit.addr_size, cur_unit.offset_size, cur_unit.version)
                    if attr == _DW_AT_NAME:
                        name_raw = (af, av)
                    elif attr == _DW_AT_TYPE:
                        next_ref = (af, av)
                else:
                    pos = _skip_form(
                        self.debug_info, pos, form,
                        self.endian, cur_unit.addr_size, cur_unit.offset_size, cur_unit.version)

            if name_raw is not None:
                type_name = self._resolve_str(
                    name_raw[0], name_raw[1], cur_unit.str_offsets_base, cur_unit.offset_size)
                match = runtime.FIXED_BITS_RE.search(type_name)
                if match:
                    return int(match.group(1))
            if next_ref is None:
                return None
            cform, raw = next_ref
        return None

    def extract_layout(self) -> runtime.DwarfLayout:
        all_struct_specs = runtime.STRUCT_SPECS + runtime.OPTIONAL_STRUCT_SPECS
        enum_specs = runtime.ENUM_SPECS
        required_by_key = {key: req for key, _, _, req in all_struct_specs}

        structs: dict[str, runtime.StructInfo] = {}
        partial_structs: dict[str, runtime.StructInfo] = {}
        enums: dict[str, dict[int, str]] = {}
        weight_bits: int | None = None
        util_bits: int | None = None

        def remaining_file_subs() -> set[str]:
            subs = {
                file_sub for key, _, file_sub, _ in all_struct_specs
                if key not in structs
            }
            subs.update(
                file_sub for key, _, file_sub in enum_specs
                if key not in enums
            )
            if weight_bits is None or util_bits is None:
                subs.add("ours/task/")
            return subs

        di = self.debug_info
        endian = self.endian

        for unit in self.units:
            needed_subs = remaining_file_subs()
            if not needed_subs:
                break
            if unit.unit_type not in (_DW_UT_COMPILE, _DW_UT_PARTIAL, _DW_UT_TYPE):
                continue

            has_children, pos = self._load_unit_root(unit)
            if not has_children:
                continue

            files = self._parse_line_files(unit)
            if not files:
                continue

            matching_files: dict[int, str] = {}
            for idx, fpath in enumerate(files):
                if fpath and any(sub in fpath for sub in needed_subs):
                    matching_files[idx] = fpath
            if not matching_files:
                continue

            abbrev = self._get_abbrev_table(unit)
            addr_size = unit.addr_size
            offset_size = unit.offset_size
            version = unit.version
            str_base = unit.str_offsets_base
            unit_end = unit.end

            # Stack of open matched struct/enum collectors:
            # (parent_depth, is_struct, matched_keys, byte_size, collected_dict)
            active: list[tuple[int, bool, list[str], int, dict]] = []
            depth = 1

            while pos < unit_end and depth > 0:
                code = di[pos]
                if code < 0x80:
                    pos += 1
                else:
                    code, pos = _read_uleb(di, pos)

                if code == 0:
                    depth -= 1
                    if active and active[-1][0] == depth:
                        _, is_struct, keys, size, collected = active.pop()
                        if collected:
                            if is_struct:
                                info = runtime.StructInfo(size=size, members=collected)
                                for key in keys:
                                    if key in structs:
                                        continue
                                    req = required_by_key[key]
                                    if all(field in collected for field in req):
                                        structs[key] = info
                                    elif key not in partial_structs:
                                        partial_structs[key] = info
                            else:
                                for key in keys:
                                    if key not in enums:
                                        enums[key] = collected
                    continue

                entry = abbrev.get(code)
                if entry is None:
                    raise model.Mismatch(
                        f"unknown DWARF abbrev code {code} at 0x{pos:x}")
                kind, child_flag, fixed_skip, var_skip, read_ops = entry

                # Fast skip path for non-interesting tags, members/enumerators
                # outside a matched parent, and typedefs once fixed bits are known.
                need_read = False
                if kind == _KIND_STRUCT or kind == _KIND_ENUM:
                    need_read = bool(child_flag)
                elif kind == _KIND_TYPEDEF:
                    need_read = weight_bits is None or util_bits is None
                elif kind == _KIND_MEMBER:
                    need_read = bool(active and active[-1][1] and active[-1][0] == depth - 1)
                elif kind == _KIND_ENUMERATOR:
                    need_read = bool(active and not active[-1][1] and active[-1][0] == depth - 1)

                if not need_read:
                    if var_skip is None:
                        pos += fixed_skip
                    else:
                        for op in var_skip:
                            if op < 0:
                                pos -= op
                            else:
                                pos = _skip_form(di, pos, op, endian, addr_size, offset_size, version)
                    if child_flag:
                        depth += 1
                    continue

                name_raw: tuple[int, Any] | None = None
                decl_file_idx: int | None = None
                byte_size: int | None = None
                type_ref: tuple[int, Any] | None = None
                member_loc: Any = None
                const_val: Any = None

                for attr, form, impl in read_ops:
                    if attr == 0:
                        if form < 0:
                            pos -= form
                        else:
                            pos = _skip_form(di, pos, form, endian, addr_size, offset_size, version)
                        continue
                    cform, raw, pos = _read_form_raw(
                        di, pos, form, impl, endian, addr_size, offset_size, version)
                    if attr == _DW_AT_NAME:
                        name_raw = (cform, raw)
                    elif attr == _DW_AT_DECL_FILE:
                        decl_file_idx = raw
                    elif attr == _DW_AT_BYTE_SIZE:
                        byte_size = raw
                    elif attr == _DW_AT_TYPE:
                        type_ref = (cform, raw)
                    elif attr == _DW_AT_DATA_MEMBER_LOCATION:
                        member_loc = raw
                    elif attr == _DW_AT_CONST_VALUE:
                        const_val = raw

                if kind == _KIND_MEMBER:
                    if name_raw is not None and member_loc is not None:
                        loc = _decode_member_location(member_loc, endian)
                        if loc is not None:
                            mname = self._resolve_str(name_raw[0], name_raw[1], str_base, offset_size)
                            if mname:
                                active[-1][4][mname] = loc
                elif kind == _KIND_ENUMERATOR:
                    if name_raw is not None and _is_int(const_val):
                        ename = self._resolve_str(name_raw[0], name_raw[1], str_base, offset_size)
                        if ename:
                            active[-1][4][const_val] = ename
                elif kind == _KIND_STRUCT:
                    if (_is_int(byte_size) and name_raw is not None
                            and _is_int(decl_file_idx) and decl_file_idx in matching_files):
                        decl_file = matching_files[decl_file_idx]
                        sname = self._resolve_str(name_raw[0], name_raw[1], str_base, offset_size)
                        matched_keys = [
                            key for key, spec_name, file_sub, _ in all_struct_specs
                            if spec_name == sname and file_sub in decl_file and key not in structs
                        ]
                        if matched_keys:
                            active.append((depth, True, matched_keys, byte_size, {}))
                elif kind == _KIND_ENUM:
                    if (_is_int(byte_size) and name_raw is not None
                            and _is_int(decl_file_idx) and decl_file_idx in matching_files):
                        decl_file = matching_files[decl_file_idx]
                        ename = self._resolve_str(name_raw[0], name_raw[1], str_base, offset_size)
                        matched_enums = [
                            key for key, spec_name, file_sub in enum_specs
                            if spec_name == ename and file_sub in decl_file and key not in enums
                        ]
                        if matched_enums:
                            active.append((depth, False, matched_enums, byte_size, {}))
                elif kind == _KIND_TYPEDEF:
                    if (type_ref is not None and name_raw is not None
                            and _is_int(decl_file_idx) and decl_file_idx in matching_files):
                        decl_file = matching_files[decl_file_idx]
                        if "ours/task/" in decl_file:
                            tname = self._resolve_str(
                                name_raw[0], name_raw[1], str_base, offset_size)
                            if tname == "Weight" and weight_bits is None:
                                bits = self._resolve_fixed_bits(unit, type_ref)
                                if bits is not None:
                                    weight_bits = bits
                            elif tname == "Utilization" and util_bits is None:
                                bits = self._resolve_fixed_bits(unit, type_ref)
                                if bits is not None:
                                    util_bits = bits

                if child_flag:
                    depth += 1

        for key, info in partial_structs.items():
            if key not in structs:
                structs[key] = info

        missing: list[str] = []
        for key, _, _, required in runtime.STRUCT_SPECS:
            info = structs.get(key)
            if info is None:
                missing.append(key)
                continue
            absent = [field for field in required if field not in info.members]
            if absent:
                missing.append(f"{key}.{','.join(absent)}")
        for key, _, _ in runtime.ENUM_SPECS:
            if key not in enums:
                missing.append(f"enum {key}")
        if missing:
            raise model.Mismatch(f"DWARF layout incomplete: {', '.join(missing)}")

        return runtime.DwarfLayout(
            structs=structs,
            enums=enums,
            weight_bits=weight_bits if weight_bits is not None else 16,
            util_bits=util_bits if util_bits is not None else 30,
        )


def load_dwarf_fallback(elf: Path) -> runtime.DwarfLayout:
    """Parses DWARF struct/enum layouts directly from ELF64 |elf| without external tools."""
    try:
        endian, sections = _load_elf64_debug_sections(elf)
        return _DwarfReader(endian, sections).extract_layout()
    except model.Mismatch:
        raise
    except (struct.error, IndexError, ValueError) as error:
        raise model.Mismatch(f"malformed ELF/DWARF in {elf}: {error}") from None
