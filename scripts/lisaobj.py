#!/usr/bin/env python3
"""Read, write, and inspect Apple Lisa object files.

Usage:
  lisaobj.py dump <file>
  lisaobj.py install <Intrinsic.Lib> <library> <file-name> <out>
  lisaobj.py segments <file> [--unpack-table SYSTEM.UNPACK] <out-prefix>
  lisaobj.py entries <library> <out>

`dump` prints one line per block and one line per table entry.

`install` does the IUManager step: it copies the segment locations and unit
data sizes of a linked intrinsic library into the Intrinsic.Lib directory entry
named <file-name> (e.g. IOSPASLIB.OBJ) and writes the new directory to <out>.

`segments` writes each code segment of an executable or intrinsic library to
<out-prefix>.<n>; packed segments need the table in SYSTEM.UNPACK.

`entries` writes what a program needs to link against an intrinsic library,
one item per line: `U <unit> <number> <type> <data size>` for each unit the
library defines, `S <segment> <number>` for each of its segments and
`E <name> <address>` (hex) for each entry point (the address of its jump-table slot) and
`R <name> <address>` for the routine that slot jumps to.

An object file is a sequence of blocks. Each starts with a big-endian long:
the top byte is the block type, the low 24 bits the block size including that
long. A type byte of $00 ends the file; whatever follows is kept verbatim.
Records are declared in LISA_OS/OS/source-OBJIO.TEXT; $82, $84, $89, $92 and
$93 are not declared there and were established from Apple's files.
"""
import os
import struct
import sys
from dataclasses import dataclass, field, replace
from typing import ClassVar, NamedTuple

HEADER_SIZE = 4
MAX_BLOCK_SIZE = 0xFFFFFF
NAME_SIZE = 8
FILE_ROUND = 512
EOF_MARK = b"\0\0\0\4"      # Apple's linker writes EOFMark as a 4-byte block of type $00

MODULE_NAME = 0x80
END_BLOCK = 0x81
ENTRY_POINT = 0x82
START_ADDRESS = 0x84
CODE_BLOCK = 0x85
UNIT_BLOCK = 0x92
UNIT_INDEX = 0x93
EXECUTABLE = 0x98
VERSION_CTRL = 0x99
SEGMENT_TABLE = 0x9A
UNIT_TABLE = 0x9B
SEG_LOCATION = 0x9C
UNIT_LOCATION = 0x9D
STRING_BLOCK = 0x9E
PACKED_CODE = 0xA0
PACK_TABLE = 0xA1
OS_DATA = 0xB2

UNIT_REGULAR, UNIT_INTRINSIC, UNIT_SHARED = 0, 1, 2
UNIT_TYPES = {UNIT_REGULAR: "regular", UNIT_INTRINSIC: "intrinsic", UNIT_SHARED: "shared"}

VERSION_CTRL_SIZE = 24
OS_DATA_SIZE = 512
PACK_TABLE_WORDS = 256
PACK_VERSION = 1            # the only version UNPACKCODE accepts (source-UNPACK.TEXT)
JUMP_LONG = 0x4EF9
CODE_HEADER = 8             # block header + Addr: SizeUnpacked counts both
JUMP_SLOT = 4               # one `JMP d16(PC)` per entry in a library segment's jump table
JUMP_TABLE_BASE = 8         # the first slot's distance from the segment's load address
INTRINSIC_MODULE = b"IntrinSg"


class LisaObjError(Exception):
    pass


def obj_name(name) -> bytes:
    """An 8-byte ObjName from text or bytes, padded with spaces."""
    if isinstance(name, str):
        try:
            raw = name.encode("latin-1")
        except UnicodeEncodeError:
            raise LisaObjError(f"name {name!r} has characters outside the 8-bit set") from None
    elif isinstance(name, (bytes, bytearray)):
        raw = bytes(name)
    else:
        raise LisaObjError(f"name must be str or bytes, got {type(name).__name__}")
    if len(raw) > NAME_SIZE:
        raise LisaObjError(f"name {raw!r} is longer than {NAME_SIZE} characters")
    return raw.ljust(NAME_SIZE, b" ")


def name_text(name: bytes) -> str:
    return name.decode("latin-1")


def _pack(what: str, fmt: str, *values) -> bytes:
    try:
        return struct.pack(">" + fmt, *values)
    except struct.error as err:
        raise LisaObjError(f"{what}: field out of range ({err}): {values!r}") from None


def _unpack(what: str, fmt: str, raw: bytes, at: int = 0) -> tuple:
    size = struct.calcsize(">" + fmt)
    if at + size > len(raw):
        raise LisaObjError(f"{what}: needs {size} bytes at offset {at}, the block has {len(raw) - at}")
    return struct.unpack_from(">" + fmt, raw, at)


def _exact(what: str, body: bytes, size: int) -> None:
    if len(body) != size:
        raise LisaObjError(f"{what}: body must be {size} bytes, got {len(body)}")


def _entries(what: str, body: bytes, at: int, count: int, size: int) -> list:
    """Split a counted table that must fill the rest of the block exactly."""
    if count < 0:
        raise LisaObjError(f"{what}: negative entry count {count}")
    if len(body) - at != count * size:
        raise LisaObjError(
            f"{what}: {count} entries of {size} bytes need {count * size} bytes, the block has {len(body) - at}")
    return [body[at + i * size:at + (i + 1) * size] for i in range(count)]


class Block:
    """Base of every block; subclasses set TYPE and LABEL and define body()."""
    TYPE: ClassVar[int] = 0
    LABEL: ClassVar[str] = ""

    @property
    def block_type(self) -> int:
        return self.TYPE

    def body(self) -> bytes:
        raise NotImplementedError

    def emit(self) -> bytes:
        body = self.body()
        size = HEADER_SIZE + len(body)
        if size > MAX_BLOCK_SIZE:
            raise LisaObjError(f"{self.LABEL}: block of {size} bytes exceeds the 24-bit size field")
        return bytes([self.block_type]) + size.to_bytes(3, "big") + body

    @property
    def size(self) -> int:
        return HEADER_SIZE + len(self.body())

    def lines(self, offset: int) -> list:
        """Extra dump lines, one per table entry."""
        return []


@dataclass
class ModuleName(Block):
    TYPE: ClassVar[int] = MODULE_NAME
    LABEL: ClassVar[str] = "ModuleName"
    module_name: bytes
    segment_name: bytes
    csize: int = 0
    comment: bytes = b""

    def __post_init__(self):
        self.module_name = obj_name(self.module_name)
        self.segment_name = obj_name(self.segment_name)
        self.body()

    def body(self) -> bytes:
        return self.module_name + self.segment_name + _pack(self.LABEL, "i", self.csize) + bytes(self.comment)

    @classmethod
    def parse(cls, body: bytes):
        (csize,) = _unpack(cls.LABEL, "i", body, 16)
        return cls(body[0:8], body[8:16], csize, body[20:])

    def summary(self) -> str:
        text = f"module '{name_text(self.module_name)}' segment '{name_text(self.segment_name)}' csize=${self.csize:X}"
        return text + (f" comment={self.comment.hex()}" if self.comment else "")


@dataclass
class EndBlock(Block):
    TYPE: ClassVar[int] = END_BLOCK
    LABEL: ClassVar[str] = "EndBlock"
    csize: int

    def __post_init__(self):
        self.body()

    def body(self) -> bytes:
        return _pack(self.LABEL, "i", self.csize)

    @classmethod
    def parse(cls, body: bytes):
        _exact(cls.LABEL, body, 4)
        return cls(*_unpack(cls.LABEL, "i", body))

    def summary(self) -> str:
        return f"csize=${self.csize:X}"


@dataclass
class EntryPoint(Block):
    TYPE: ClassVar[int] = ENTRY_POINT
    LABEL: ClassVar[str] = "EntryPoint"
    link_name: bytes
    user_name: bytes
    loc: int
    extra: bytes = b""

    def __post_init__(self):
        self.link_name = obj_name(self.link_name)
        self.user_name = obj_name(self.user_name)
        self.body()

    def body(self) -> bytes:
        return self.link_name + self.user_name + _pack(self.LABEL, "i", self.loc) + bytes(self.extra)

    @classmethod
    def parse(cls, body: bytes):
        (loc,) = _unpack(cls.LABEL, "i", body, 16)
        return cls(body[0:8], body[8:16], loc, body[20:])

    def summary(self) -> str:
        text = f"'{name_text(self.link_name)}' user '{name_text(self.user_name)}' loc=${self.loc:06X}"
        return text + (f" extra={self.extra.hex()}" if self.extra else "")


@dataclass
class StartAddress(Block):
    TYPE: ClassVar[int] = START_ADDRESS
    LABEL: ClassVar[str] = "StartAddress"
    start: int
    gsize: int

    def __post_init__(self):
        self.body()

    def body(self) -> bytes:
        return _pack(self.LABEL, "ii", self.start, self.gsize)

    @classmethod
    def parse(cls, body: bytes):
        _exact(cls.LABEL, body, 8)
        return cls(*_unpack(cls.LABEL, "ii", body))

    def summary(self) -> str:
        return f"start=${self.start:X} gsize=${self.gsize:X}"


@dataclass
class CodeBlock(Block):
    TYPE: ClassVar[int] = CODE_BLOCK
    LABEL: ClassVar[str] = "CodeBlock"
    addr: int
    code: bytes = field(repr=False)

    def __post_init__(self):
        self.code = bytes(self.code)
        _pack(self.LABEL, "i", self.addr)

    def body(self) -> bytes:
        return _pack(self.LABEL, "i", self.addr) + self.code

    @classmethod
    def parse(cls, body: bytes):
        (addr,) = _unpack(cls.LABEL, "i", body)
        return cls(addr, body[4:])

    def summary(self) -> str:
        return f"addr=${self.addr:06X} {len(self.code)} bytes of code"


@dataclass
class UnitBlock(Block):
    TYPE: ClassVar[int] = UNIT_BLOCK
    LABEL: ClassVar[str] = "UnitBlock"
    unit_name: bytes
    code_addr: int
    text_addr: int
    text_size: int
    global_size: int
    unit_type: int
    text: bytes = field(default=b"", repr=False)

    def __post_init__(self):
        self.unit_name = obj_name(self.unit_name)
        self.text = bytes(self.text)
        self._fixed()

    def _fixed(self) -> bytes:
        return self.unit_name + _pack(self.LABEL, "iiiih", self.code_addr, self.text_addr, self.text_size,
                                      self.global_size, self.unit_type)

    def body(self) -> bytes:
        return self._fixed() + self.text

    @classmethod
    def parse(cls, body: bytes):
        fields = _unpack(cls.LABEL, "iiiih", body, 8)
        return cls(body[0:8], *fields, body[26:])

    def summary(self) -> str:
        return (f"unit '{name_text(self.unit_name)}' code=${self.code_addr:X} text=${self.text_addr:X} "
                f"textsize=${self.text_size:X} globalsize=${self.global_size:X} "
                f"type={_unit_type_text(self.unit_type)} {len(self.text)} bytes of interface text")


class UnitIndexEntry(NamedTuple):
    unit_name: bytes
    file_addr: int      # file offset of the unit's $92 block


@dataclass
class UnitIndex(Block):
    """$93: where each unit's $92 block is. The leading word is zero in every Apple library."""
    TYPE: ClassVar[int] = UNIT_INDEX
    LABEL: ClassVar[str] = "UnitIndex"
    entries: list
    reserved: int = 0

    def __post_init__(self):
        self.entries = [UnitIndexEntry(obj_name(n), a) for n, a in self.entries]
        self.body()

    def body(self) -> bytes:
        return _pack(self.LABEL, "h", self.reserved) + b"".join(
            e.unit_name + _pack(self.LABEL, "i", e.file_addr) for e in self.entries)

    @classmethod
    def parse(cls, body: bytes):
        (reserved,) = _unpack(cls.LABEL, "h", body)
        if (len(body) - 2) % 12:
            raise LisaObjError(f"{cls.LABEL}: {len(body) - 2} bytes of entries is not a multiple of 12")
        return cls([(body[at:at + 8], _unpack(cls.LABEL, "i", body, at + 8)[0])
                    for at in range(2, len(body), 12)], reserved)

    def summary(self) -> str:
        return f"{len(self.entries)} units reserved={self.reserved}"

    def lines(self, offset: int) -> list:
        return [f"unit '{name_text(e.unit_name)}' at ${e.file_addr:06X}" for e in self.entries]


class ExecSegment(NamedTuple):
    segment_addr: int   # file offset of the segment's CodeBlock or PackedCode block
    size_packed: int
    size_unpacked: int
    mem_loc: int


class JumpDescriptor(NamedTuple):
    abs_addr: int
    jump_l: int = JUMP_LONG


@dataclass
class Executable(Block):
    TYPE: ClassVar[int] = EXECUTABLE
    LABEL: ClassVar[str] = "Executable"
    jt_laddr: int
    jt_size: int
    data_size: int
    main_size: int
    jt_seg_delta: int
    stk_seg_delta: int
    dyn_stack: int
    max_stack: int
    min_heap: int
    max_heap: int
    segments: list
    descriptors: list
    extra: bytes = b""

    def __post_init__(self):
        self.segments = [ExecSegment(*s) for s in self.segments]
        self.descriptors = [JumpDescriptor(*d) if isinstance(d, tuple) else JumpDescriptor(d)
                            for d in self.descriptors]
        self.body()

    def body(self) -> bytes:
        out = [_pack(self.LABEL, "10i", self.jt_laddr, self.jt_size, self.data_size, self.main_size,
                     self.jt_seg_delta, self.stk_seg_delta, self.dyn_stack, self.max_stack,
                     self.min_heap, self.max_heap),
               _pack(self.LABEL, "h", len(self.segments))]
        out += [_pack(f"{self.LABEL} segment", "iHHi", *s) for s in self.segments]
        out.append(_pack(self.LABEL, "h", len(self.descriptors)))
        out += [_pack(f"{self.LABEL} descriptor", "Hi", d.jump_l, d.abs_addr) for d in self.descriptors]
        return b"".join(out) + bytes(self.extra)

    @classmethod
    def parse(cls, body: bytes):
        longs = _unpack(cls.LABEL, "10i", body)
        (count,) = _unpack(cls.LABEL, "h", body, 40)
        if count < 0:
            raise LisaObjError(f"{cls.LABEL}: negative segment count {count}")
        at = 42
        segments = []
        for _ in range(count):
            segments.append(ExecSegment(*_unpack(f"{cls.LABEL} segment", "iHHi", body, at)))
            at += 12
        (count,) = _unpack(cls.LABEL, "h", body, at)
        if count < 0:
            raise LisaObjError(f"{cls.LABEL}: negative descriptor count {count}")
        at += 2
        descriptors = []
        for _ in range(count):
            jump_l, abs_addr = _unpack(f"{cls.LABEL} descriptor", "Hi", body, at)
            descriptors.append(JumpDescriptor(abs_addr, jump_l))
            at += 6
        return cls(*longs, segments, descriptors, body[at:])

    def summary(self) -> str:
        return (f"JTLaddr=${self.jt_laddr:X} JTSize=${self.jt_size:X} DataSize=${self.data_size:X} "
                f"MainSize=${self.main_size:X} JTSegDelta=${self.jt_seg_delta:X} "
                f"StkSegDelta=${self.stk_seg_delta:X} DynStack=${self.dyn_stack:X} MaxStack=${self.max_stack:X} "
                f"MinHeap=${self.min_heap:X} MaxHeap=${self.max_heap:X} {len(self.segments)} segments "
                f"{len(self.descriptors)} descriptors" + (f" extra={self.extra.hex()}" if self.extra else ""))

    def lines(self, offset: int) -> list:
        out = [f"segment {i}: file=${s.segment_addr:06X} packed=${s.size_packed:04X} "
               f"unpacked=${s.size_unpacked:04X} memloc=${s.mem_loc:06X}"
               for i, s in enumerate(self.segments, 1)]
        return out + [f"descriptor {i}: ${d.jump_l:04X} ${d.abs_addr:08X}"
                      for i, d in enumerate(self.descriptors, 1)]


@dataclass
class VersionCtrl(Block):
    TYPE: ClassVar[int] = VERSION_CTRL
    LABEL: ClassVar[str] = "VersionCtrl"
    data: bytes = bytes(VERSION_CTRL_SIZE)

    def __post_init__(self):
        self.data = bytes(self.data)
        _exact(self.LABEL, self.data, VERSION_CTRL_SIZE)

    def body(self) -> bytes:
        return self.data

    @classmethod
    def parse(cls, body: bytes):
        return cls(body)

    def summary(self) -> str:
        return self.data.hex()


class SegmentEntry(NamedTuple):
    seg_name: bytes
    seg_number: int
    version1: int = 0
    version2: int = 0


@dataclass
class SegmentTable(Block):
    TYPE: ClassVar[int] = SEGMENT_TABLE
    LABEL: ClassVar[str] = "SegmentTable"
    entries: list

    def __post_init__(self):
        self.entries = [SegmentEntry(*e)._replace(seg_name=obj_name(e[0])) for e in self.entries]
        self.body()

    def body(self) -> bytes:
        return _pack(self.LABEL, "h", len(self.entries)) + b"".join(
            e.seg_name + _pack(self.LABEL, "hii", e.seg_number, e.version1, e.version2) for e in self.entries)

    @classmethod
    def parse(cls, body: bytes):
        (count,) = _unpack(cls.LABEL, "h", body)
        return cls([(raw[:8], *struct.unpack(">hii", raw[8:])) for raw in _entries(cls.LABEL, body, 2, count, 18)])

    def summary(self) -> str:
        return f"{len(self.entries)} segments"

    def lines(self, offset: int) -> list:
        return [f"segment '{name_text(e.seg_name)}' #{e.seg_number} version1=${e.version1 & 0xFFFFFFFF:08X} "
                f"version2=${e.version2 & 0xFFFFFFFF:08X}" for e in self.entries]


class UnitEntry(NamedTuple):
    unit_name: bytes
    unit_number: int
    unit_type: int


@dataclass
class UnitTable(Block):
    TYPE: ClassVar[int] = UNIT_TABLE
    LABEL: ClassVar[str] = "UnitTable"
    max_unit: int
    entries: list

    def __post_init__(self):
        self.entries = [UnitEntry(*e)._replace(unit_name=obj_name(e[0])) for e in self.entries]
        self.body()

    def body(self) -> bytes:
        return _pack(self.LABEL, "hh", len(self.entries), self.max_unit) + b"".join(
            e.unit_name + _pack(self.LABEL, "hh", e.unit_number, e.unit_type) for e in self.entries)

    @classmethod
    def parse(cls, body: bytes):
        count, max_unit = _unpack(cls.LABEL, "hh", body)
        return cls(max_unit, [(raw[:8], *struct.unpack(">hh", raw[8:]))
                              for raw in _entries(cls.LABEL, body, 4, count, 12)])

    def summary(self) -> str:
        return f"{len(self.entries)} units maxunit={self.max_unit}"

    def lines(self, offset: int) -> list:
        return [f"unit '{name_text(e.unit_name)}' #{e.unit_number} type={_unit_type_text(e.unit_type)}"
                for e in self.entries]


class SegLocEntry(NamedTuple):
    seg_name: bytes
    seg_number: int
    use_desc_ptr: int
    use_count: int
    sys_number: int
    file_number: int
    file_location: int  # file offset of the segment's CodeBlock or PackedCode block
    size_packed: int
    size_unpacked: int


@dataclass
class SegLocation(Block):
    TYPE: ClassVar[int] = SEG_LOCATION
    LABEL: ClassVar[str] = "SegLocation"
    entries: list

    def __post_init__(self):
        self.entries = [SegLocEntry(*e)._replace(seg_name=obj_name(e[0])) for e in self.entries]
        self.body()

    def body(self) -> bytes:
        return _pack(self.LABEL, "h", len(self.entries)) + b"".join(
            e.seg_name + _pack(f"{self.LABEL} '{name_text(e.seg_name)}'", "hihhhiHH", *e[1:])
            for e in self.entries)

    @classmethod
    def parse(cls, body: bytes):
        (count,) = _unpack(cls.LABEL, "h", body)
        return cls([(raw[:8], *struct.unpack(">hihhhiHH", raw[8:]))
                    for raw in _entries(cls.LABEL, body, 2, count, 28)])

    def summary(self) -> str:
        return f"{len(self.entries)} segments"

    def lines(self, offset: int) -> list:
        return [f"segment '{name_text(e.seg_name)}' #{e.seg_number} usedesc=${e.use_desc_ptr:X} "
                f"usecount={e.use_count} sys={e.sys_number} file={e.file_number} loc=${e.file_location:06X} "
                f"packed=${e.size_packed:04X} unpacked=${e.size_unpacked:04X}" for e in self.entries]


class UnitLocEntry(NamedTuple):
    unit_name: bytes
    unit_number: int
    file_number: int
    unit_type: int
    data_size: int


@dataclass
class UnitLocation(Block):
    TYPE: ClassVar[int] = UNIT_LOCATION
    LABEL: ClassVar[str] = "UnitLocation"
    entries: list

    def __post_init__(self):
        self.entries = [UnitLocEntry(*e)._replace(unit_name=obj_name(e[0])) for e in self.entries]
        self.body()

    def body(self) -> bytes:
        return _pack(self.LABEL, "h", len(self.entries)) + b"".join(
            e.unit_name + _pack(f"{self.LABEL} '{name_text(e.unit_name)}'", "hbbi", *e[1:])
            for e in self.entries)

    @classmethod
    def parse(cls, body: bytes):
        (count,) = _unpack(cls.LABEL, "h", body)
        return cls([(raw[:8], *struct.unpack(">hbbi", raw[8:]))
                    for raw in _entries(cls.LABEL, body, 2, count, 16)])

    def summary(self) -> str:
        return f"{len(self.entries)} units"

    def lines(self, offset: int) -> list:
        return [f"unit '{name_text(e.unit_name)}' #{e.unit_number} file={e.file_number} "
                f"type={_unit_type_text(e.unit_type)} datasize=${e.data_size:X}" for e in self.entries]


class StringEntry(NamedTuple):
    object_number: int
    name_addr: int      # absolute file address of a Pascal string in this block's table


@dataclass
class StringBlock(Block):
    TYPE: ClassVar[int] = STRING_BLOCK
    LABEL: ClassVar[str] = "StringBlock"
    entries: list
    table: bytes = b""

    def __post_init__(self):
        self.entries = [StringEntry(*e) for e in self.entries]
        self.table = bytes(self.table)
        self.body()

    def body(self) -> bytes:
        return _pack(self.LABEL, "h", len(self.entries)) + b"".join(
            _pack(self.LABEL, "hi", *e) for e in self.entries) + self.table

    @classmethod
    def parse(cls, body: bytes):
        (count,) = _unpack(cls.LABEL, "h", body)
        if count < 0 or 2 + count * 6 > len(body):
            raise LisaObjError(f"{cls.LABEL}: {count} entries do not fit in a {len(body)}-byte block")
        return cls([struct.unpack_from(">hi", body, 2 + i * 6) for i in range(count)], body[2 + count * 6:])

    @classmethod
    def build(cls, names: list, offset: int):
        """From (object number, text) pairs, for a block that will sit at file offset `offset`."""
        base = offset + HEADER_SIZE + 2 + 6 * len(names)
        entries, table = [], b""
        for number, text in names:
            raw = text.encode("latin-1") if isinstance(text, str) else bytes(text)
            if len(raw) > 255:
                raise LisaObjError(f"{cls.LABEL}: string {text!r} is longer than 255 characters")
            entries.append(StringEntry(number, base + len(table)))
            table += bytes([len(raw)]) + raw
            # Apple's table keeps every string on an even address, padding with a space.
            if len(table) % 2:
                table += b" "
        return cls(entries, table)

    def strings(self, offset: int) -> list:
        """(object number, text) pairs; `offset` is this block's file offset."""
        base = offset + HEADER_SIZE + 2 + 6 * len(self.entries)
        out = []
        for e in self.entries:
            at = e.name_addr - base
            if not 0 <= at < len(self.table) or at + 1 + self.table[at] > len(self.table):
                raise LisaObjError(
                    f"{self.LABEL}: string for object {e.object_number} at ${e.name_addr:X} lies outside "
                    f"the string table (${base:X}..${base + len(self.table):X})")
            out.append((e.object_number, self.table[at + 1:at + 1 + self.table[at]].decode("latin-1")))
        return out

    def summary(self) -> str:
        return f"{len(self.entries)} strings, {len(self.table)}-byte table"

    def lines(self, offset: int) -> list:
        return [f"object #{e.object_number} at ${e.name_addr:06X} '{text}'"
                for e, (_, text) in zip(self.entries, self.strings(offset))]


@dataclass
class PackedCode(Block):
    TYPE: ClassVar[int] = PACKED_CODE
    LABEL: ClassVar[str] = "PackedCode"
    addr: int
    csize: int          # unpacked size in bytes
    packed: bytes = field(repr=False)

    def __post_init__(self):
        self.packed = bytes(self.packed)
        _pack(self.LABEL, "ii", self.addr, self.csize)

    def body(self) -> bytes:
        return _pack(self.LABEL, "ii", self.addr, self.csize) + self.packed

    @classmethod
    def parse(cls, body: bytes):
        addr, csize = _unpack(cls.LABEL, "ii", body)
        return cls(addr, csize, body[8:])

    def summary(self) -> str:
        return f"addr=${self.addr:06X} csize=${self.csize:X} {len(self.packed)} packed bytes"


@dataclass
class PackTable(Block):
    TYPE: ClassVar[int] = PACK_TABLE
    LABEL: ClassVar[str] = "PackTable"
    pack_version: int
    table: list = field(repr=False)

    def __post_init__(self):
        self.table = list(self.table)
        if len(self.table) != PACK_TABLE_WORDS:
            raise LisaObjError(f"{self.LABEL}: needs {PACK_TABLE_WORDS} words, got {len(self.table)}")
        self.body()

    def body(self) -> bytes:
        return _pack(self.LABEL, "i", self.pack_version) + _pack(self.LABEL, f"{PACK_TABLE_WORDS}H", *self.table)

    @classmethod
    def parse(cls, body: bytes):
        _exact(cls.LABEL, body, 4 + 2 * PACK_TABLE_WORDS)
        (version,) = _unpack(cls.LABEL, "i", body)
        return cls(version, struct.unpack_from(f">{PACK_TABLE_WORDS}H", body, 4))

    def summary(self) -> str:
        return f"packversion={self.pack_version} {len(self.table)} words"


@dataclass
class OSData(Block):
    TYPE: ClassVar[int] = OS_DATA
    LABEL: ClassVar[str] = "OSData"
    reserved: int = 0
    data: bytes = field(default=bytes(OS_DATA_SIZE), repr=False)

    def __post_init__(self):
        self.data = bytes(self.data)
        _exact(self.LABEL, self.data, OS_DATA_SIZE)
        self.body()

    def body(self) -> bytes:
        return _pack(self.LABEL, "h", self.reserved) + self.data

    @classmethod
    def parse(cls, body: bytes):
        _exact(cls.LABEL, body, 2 + OS_DATA_SIZE)
        (reserved,) = _unpack(cls.LABEL, "h", body)
        return cls(reserved, body[2:])

    def summary(self) -> str:
        return f"reserved={self.reserved} {len(self.data)} bytes"


@dataclass
class UnknownBlock(Block):
    """A block type this module does not decode; kept verbatim."""
    LABEL: ClassVar[str] = "Unknown"
    type: int
    data: bytes = field(repr=False)

    def __post_init__(self):
        self.data = bytes(self.data)
        if not 1 <= self.type <= 0xFF:
            raise LisaObjError(f"block type must be $01..$FF, got {self.type}")
        if self.type in BLOCK_CLASSES:
            raise LisaObjError(f"block type ${self.type:02X} is a known type; use {BLOCK_CLASSES[self.type].__name__}")

    @property
    def block_type(self) -> int:
        return self.type

    def body(self) -> bytes:
        return self.data

    def summary(self) -> str:
        return f"type ${self.type:02X} {len(self.data)} bytes {self.data[:32].hex()}"


BLOCK_CLASSES = {cls.TYPE: cls for cls in (
    ModuleName, EndBlock, EntryPoint, StartAddress, CodeBlock, UnitBlock, UnitIndex, Executable, VersionCtrl,
    SegmentTable, UnitTable, SegLocation, UnitLocation, StringBlock, PackedCode, PackTable, OSData)}


def _unit_type_text(unit_type: int) -> str:
    return UNIT_TYPES.get(unit_type, f"?{unit_type}")


def eof_trailer(length: int) -> bytes:
    """EOFMark plus the zero fill that rounds a file of `length` bytes up to whole 512-byte blocks."""
    total = length + len(EOF_MARK)
    return EOF_MARK + bytes(-total % FILE_ROUND)


@dataclass
class ObjFile:
    blocks: list
    trailer: bytes = None   # everything from the EOFMark on; None means "build a standard one"

    def __post_init__(self):
        if self.trailer is None:
            self.trailer = eof_trailer(sum(b.size for b in self.blocks))
        if len(self.trailer) < 1 or self.trailer[0] != 0:
            raise LisaObjError("the trailer must start with an EOFMark (a $00 type byte)")

    def emit(self) -> bytes:
        return b"".join(b.emit() for b in self.blocks) + self.trailer

    def offsets(self) -> list:
        out, at = [], 0
        for b in self.blocks:
            out.append(at)
            at += b.size
        return out

    def located(self) -> list:
        """(file offset, block) pairs."""
        return list(zip(self.offsets(), self.blocks))

    def block_at(self, offset: int) -> Block:
        for at, block in self.located():
            if at == offset:
                return block
        raise LisaObjError(f"no block starts at file offset ${offset:X}")

    def of_type(self, cls) -> list:
        return [b for b in self.blocks if isinstance(b, cls)]

    def only(self, cls) -> Block:
        found = self.of_type(cls)
        if len(found) != 1:
            raise LisaObjError(f"expected exactly one {cls.LABEL} block, found {len(found)}")
        return found[0]

    @property
    def unknown_types(self) -> list:
        return sorted({b.type for b in self.blocks if isinstance(b, UnknownBlock)})


def parse(data: bytes) -> ObjFile:
    data = bytes(data)
    blocks, at = [], 0
    while True:
        if at == len(data):
            raise LisaObjError(f"no EOFMark: the file ends after the block that stops at ${at:X}")
        if data[at] == 0:
            return ObjFile(blocks, data[at:])
        if at + HEADER_SIZE > len(data):
            raise LisaObjError(f"truncated block header at ${at:X}")
        kind = data[at]
        size = int.from_bytes(data[at + 1:at + HEADER_SIZE], "big")
        if size < HEADER_SIZE:
            raise LisaObjError(f"block ${kind:02X} at ${at:X}: size {size} is smaller than its own header")
        if at + size > len(data):
            raise LisaObjError(
                f"block ${kind:02X} at ${at:X}: size {size} runs past the end of the file ({len(data)} bytes)")
        body = data[at + HEADER_SIZE:at + size]
        cls = BLOCK_CLASSES.get(kind)
        try:
            blocks.append(cls.parse(body) if cls else UnknownBlock(kind, body))
        except LisaObjError as err:
            raise LisaObjError(f"at ${at:X}: {err}") from None
        at += size


def load_pack_table(data: bytes) -> list:
    """The 256-word translation table from a SYSTEM.UNPACK file."""
    obj = parse(data)
    block = obj.only(PackTable)
    if block.pack_version != PACK_VERSION:
        raise LisaObjError(f"pack table version is {block.pack_version}, only version {PACK_VERSION} is known")
    return list(block.table)


def unpack_code(packed: bytes, unpacked_size: int, table: list) -> bytes:
    """UNPACKCODE (source-UNPACK.TEXT): expand from the end of both buffers toward the start.

    The last packed byte holds a slack flag in bit 0 (clear: one filler byte
    precedes it) and the first flag bit number in bits 1-3. Flag bytes are read
    from bit N down to bit 0; a set bit takes one byte as an index into the
    word table, a clear bit takes two literal bytes.
    """
    if len(table) != PACK_TABLE_WORDS:
        raise LisaObjError(f"pack table needs {PACK_TABLE_WORDS} words, got {len(table)}")
    if unpacked_size < 0 or unpacked_size % 2:
        raise LisaObjError(f"unpacked size must be even and non-negative, got {unpacked_size}")
    if not packed:
        raise LisaObjError("packed code is empty")
    pos = len(packed) - 1
    bit = (packed[pos] >> 1) & 7
    if not packed[pos] & 1:
        pos -= 1
    remaining = pos                 # bytes below `pos` still to consume
    out = bytearray(unpacked_size)
    fill = unpacked_size

    def put(high: int, low: int):
        nonlocal fill
        if fill < 2:
            raise LisaObjError(f"packed code expands past the unpacked size of {unpacked_size} bytes")
        fill -= 2
        out[fill] = high
        out[fill + 1] = low

    while True:
        if remaining < 2:
            raise LisaObjError("packed code ends in a flag byte with no data after it")
        pos -= 1
        remaining -= 1
        flags = packed[pos]
        while True:
            if flags >> bit & 1:
                pos -= 1
                remaining -= 1
                word = table[packed[pos]]
                put(word >> 8, word & 0xFF)
            else:
                if remaining < 2:
                    raise LisaObjError("packed code ends in the middle of a literal word")
                pos -= 2
                remaining -= 2
                put(packed[pos], packed[pos + 1])
            if remaining == 0:
                if fill:
                    raise LisaObjError(
                        f"packed code expands to {unpacked_size - fill} bytes, expected {unpacked_size}")
                return bytes(out)
            bit -= 1
            if bit < 0:
                bit = 7
                break


class CodeSegment(NamedTuple):
    index: int      # 1-based position in an executable; the segment number in a library
    name: str       # empty for an executable's codeless slot
    address: int    # MemLoc for an executable; the code block's Addr for a library
    code: bytes


def _segment_code(obj: ObjFile, what: str, file_addr: int, size_packed: int, size_unpacked: int, table):
    block = obj.block_at(file_addr)
    if isinstance(block, CodeBlock):
        addr, code = block.addr, block.code
    elif isinstance(block, PackedCode):
        if table is None:
            raise LisaObjError(f"{what} is packed: an unpack table (SYSTEM.UNPACK) is required")
        if size_packed != block.size:
            raise LisaObjError(f"{what}: PackedCode block is {block.size} bytes, the table says {size_packed}")
        addr, code = block.addr, unpack_code(block.packed, block.csize, table)
    else:
        raise LisaObjError(f"{what}: the block at ${file_addr:X} is {block.LABEL}, not code")
    if size_unpacked != len(code) + CODE_HEADER:
        raise LisaObjError(
            f"{what}: {len(code)} bytes of code, the table says {size_unpacked} (code + {CODE_HEADER})")
    return addr, code


def _segment_names(obj: ObjFile) -> dict:
    """File offset of each code block -> the segment name of the ModuleName block before it."""
    names, current = {}, None
    for at, block in obj.located():
        if isinstance(block, ModuleName):
            current = name_text(block.segment_name)
        elif isinstance(block, (CodeBlock, PackedCode)):
            names[at] = current
    return names


def code_segments(obj: ObjFile, table: list = None) -> list:
    """Each code segment of an executable or an intrinsic library, unpacked."""
    executables = obj.of_type(Executable)
    if executables:
        names = _segment_names(obj)
        out = []
        for i, seg in enumerate(obj.only(Executable).segments, 1):
            # Apple's linker leaves a slot with no code for a segment number the program skips.
            if seg.segment_addr == 0:
                if (seg.size_packed, seg.size_unpacked) != (0, CODE_HEADER):
                    raise LisaObjError(f"segment {i}: no file address but sizes "
                                       f"${seg.size_packed:X}/${seg.size_unpacked:X}")
                out.append(CodeSegment(i, "", seg.mem_loc, b""))
                continue
            _, code = _segment_code(obj, f"segment {i}", seg.segment_addr, seg.size_packed, seg.size_unpacked, table)
            name = names[seg.segment_addr]
            if name is None:
                raise LisaObjError(f"segment {i}: no ModuleName block precedes its code")
            out.append(CodeSegment(i, name, seg.mem_loc, code))
        return out
    if obj.of_type(UnitLocation):
        raise LisaObjError("this is an intrinsic-unit directory: its segments live in the library files")
    if obj.of_type(SegLocation):
        out = []
        for e in obj.only(SegLocation).entries:
            name = name_text(e.seg_name)
            addr, code = _segment_code(obj, f"segment '{name}'", e.file_location, e.size_packed,
                                       e.size_unpacked, table)
            out.append(CodeSegment(e.seg_number, name, addr, code))
        return out
    raise LisaObjError("not an executable or an intrinsic library (no Executable or SegLocation block)")


def _library_file_number(directory: ObjFile, file_name: str) -> int:
    offset, strings = next(((at, b) for at, b in directory.located() if isinstance(b, StringBlock)), (None, None))
    if strings is None or len(directory.of_type(StringBlock)) != 1:
        raise LisaObjError("the directory must have exactly one StringBlock")
    matches = [number for number, text in strings.strings(offset)
               if text.rsplit("-", 1)[-1].upper() == file_name.upper()]
    if not matches:
        raise LisaObjError(f"file name '{file_name}' is not in the directory")
    if len(matches) > 1:
        raise LisaObjError(f"file name '{file_name}' is in the directory {len(matches)} times")
    return matches[0]


def _unique(what: str, items: list) -> dict:
    out = {}
    for key, value in items:
        if key in out:
            raise LisaObjError(f"{what} '{name_text(key)}' appears twice")
        out[key] = value
    return out


def install_library(directory: bytes, library: bytes, file_name: str) -> bytes:
    """Record a linked intrinsic library in an Intrinsic.Lib directory, as IUManager's install does."""
    dir_obj = parse(directory)
    lib_obj = parse(library)
    file_number = _library_file_number(dir_obj, file_name)
    dir_segs = dir_obj.only(SegLocation)
    dir_units = dir_obj.only(UnitLocation)

    lib_segs = _unique("library segment", [(e.seg_name, e) for e in lib_obj.only(SegLocation).entries])
    lib_units = _unique("library unit", [(b.unit_name, b) for b in lib_obj.of_type(UnitBlock)])
    # A packed library (Apple's LCORBGLIB.OBJ) carries no UnitTable, so there is no number to check.
    tables = lib_obj.of_type(UnitTable)
    if len(tables) > 1:
        raise LisaObjError(f"the library has {len(tables)} UnitTable blocks")
    lib_numbers = _unique("library UnitTable unit", [(e.unit_name, e) for e in tables[0].entries]) if tables else None
    # The UnitTable also lists units the library only uses, so it may hold more than the UnitBlocks.
    if lib_numbers is not None:
        for name in lib_units.keys() - lib_numbers.keys():
            raise LisaObjError(f"library unit '{name_text(name)}' has a UnitBlock but no UnitTable entry")

    seen = set()
    new_segs = []
    for e in dir_segs.entries:
        if e.file_number == file_number:
            name = name_text(e.seg_name)
            if e.seg_name not in lib_segs:
                raise LisaObjError(f"segment '{name}' is in the directory for {file_name} but not in the library")
            lib = lib_segs[e.seg_name]
            if lib.seg_number != e.seg_number:
                raise LisaObjError(
                    f"segment '{name}' is number {lib.seg_number} in the library, {e.seg_number} in the directory")
            seen.add(e.seg_name)
            e = e._replace(file_location=lib.file_location, size_packed=lib.size_packed,
                           size_unpacked=lib.size_unpacked)
        new_segs.append(e)
    for name in lib_segs:
        if name not in seen:
            raise LisaObjError(f"segment '{name_text(name)}' is in the library but not in the directory "
                               f"for {file_name}")

    seen = set()
    new_units = []
    for e in dir_units.entries:
        if e.file_number == file_number:
            name = name_text(e.unit_name)
            if e.unit_name not in lib_units:
                raise LisaObjError(f"unit '{name}' is in the directory for {file_name} but not in the library")
            lib = lib_units[e.unit_name]
            if lib_numbers is not None:
                entry = lib_numbers[e.unit_name]
                if entry.unit_number != e.unit_number:
                    raise LisaObjError(f"unit '{name}' is number {entry.unit_number} in the library, "
                                       f"{e.unit_number} in the directory")
                if entry.unit_type != lib.unit_type:
                    raise LisaObjError(f"unit '{name}' is type {entry.unit_type} in the library's UnitTable, "
                                       f"{lib.unit_type} in its UnitBlock")
            seen.add(e.unit_name)
            e = e._replace(unit_type=lib.unit_type, data_size=lib.global_size)
        new_units.append(e)
    for name in lib_units:
        if name not in seen:
            raise LisaObjError(f"unit '{name_text(name)}' is in the library but not in the directory "
                               f"for {file_name}")

    blocks = [replace(b, entries=new_segs) if b is dir_segs else
              replace(b, entries=new_units) if b is dir_units else b for b in dir_obj.blocks]
    return ObjFile(blocks, dir_obj.trailer).emit()


def _segment_groups(obj: ObjFile) -> dict:
    """Segment name -> (index of its CodeBlock in obj.blocks, {user name: address} of its entries)."""
    groups, current, entries = {}, None, {}
    for i, block in enumerate(obj.blocks):
        if isinstance(block, ModuleName):
            current, entries = name_text(block.segment_name).rstrip(), {}
        elif isinstance(block, EntryPoint):
            entries[block.user_name] = block.loc
        elif isinstance(block, CodeBlock):
            if current is None:
                raise LisaObjError("a CodeBlock has no ModuleName block before it")
            if current in groups:
                raise LisaObjError(f"segment '{current}' has two CodeBlocks")
            if i + 1 >= len(obj.blocks) or not isinstance(obj.blocks[i + 1], EndBlock):
                raise LisaObjError(f"segment '{current}': no EndBlock after its code")
            groups[current] = (i, entries)
    return groups


INTRINSIC_CALLS = (0xA0, 0xA4, 0xAC)    # IUJSR, IUJMP, IUPEA; $A8-$AF load the address into An


def calls_past_jump_table(code: bytes, slots: int, base: int, size: int, table_bytes: int) -> list:
    """(offset in `code`, address) of each intrinsic call word that names an address in
    [base+8, base+8+size) other than a jump-table slot (the first `table_bytes` bytes of the
    target segment). `slots` is the length of this code's own jump table, which is skipped."""
    found = []
    for at in range(slots, len(code) - 3, 2):
        word = int.from_bytes(code[at:at + 4], "big")
        top = word >> 24
        if top in INTRINSIC_CALLS:
            target = word & 0xFFFFFF
        elif 0xA8 <= top <= 0xAF:
            target = (word & 0x7FFFFF) << 1
        else:
            continue
        offset = target - base - CODE_HEADER
        if 0 <= offset < size and not (offset < table_bytes and offset % 4 == 0):
            found.append((at, target))
    return found


def _retarget(code: bytearray, at: int, address: int) -> None:
    """Point the intrinsic call word at code[at] to `address`, keeping its kind."""
    word = int.from_bytes(code[at:at + 4], "big")
    if word >> 24 in INTRINSIC_CALLS:
        word = (word & 0xFF000000) | address
    else:
        if address & 1:
            raise LisaObjError(f"the load-address word at +${at:X} cannot name the odd address ${address:X}")
        word = (word & 0xFF800000) | (address >> 1)
    code[at:at + 4] = word.to_bytes(4, "big")


def parse_relink_table(text: str) -> dict:
    """Apple's address -> ours, from the toolchain's table of the routines it moved: lines
    `<Apple's address> <our address> <name>` in hex, for routines that are not entries."""
    moved = {}
    for number, line in enumerate(text.splitlines(), 1):
        parts = line.split()
        if not parts:
            continue
        try:
            old, new = int(parts[0], 16), int(parts[1], 16)
        except (ValueError, IndexError):
            raise LisaObjError(f"relink table line {number}: not `<address> <address> <name>`: {line!r}") from None
        if moved.get(old, new) != new:
            raise LisaObjError(f"relink table line {number}: ${old:X} is given two new addresses")
        moved[old] = new
    return moved


def merge_library(apple: bytes, ours: bytes, moved: dict = None) -> tuple:
    """Apple's intrinsic library with the code of every segment `ours` has put in its place.

    Returns (the new file, the names of the segments replaced, the number of calls relinked).
    The result is Apple's file in every other respect (unit blocks, entry lists, the segments
    not in `ours`), so it is only valid if our segments are interchangeable with Apple's:
      - each has exactly Apple's entry points, at Apple's addresses;
      - each unit of ours has the data size of Apple's unit (the same variables at the same
        offsets, as far as a size can show), since both sides' code uses them;
      - where a segment that stays Apple's calls into a replaced one past its jump table (at
        the address of a routine inside Apple's code), the call is relinked: `moved` maps
        Apple's address of each such routine to ours. A call to an address not in `moved`
        cannot be relinked.
    Anything else raises LisaObjError.
    """
    moved = {} if moved is None else moved
    apple_obj, our_obj = parse(apple), parse(ours)
    apple_groups, our_groups = _segment_groups(apple_obj), _segment_groups(our_obj)
    for name in our_groups:
        if name not in apple_groups:
            raise LisaObjError(f"segment '{name}' is not in Apple's library")
    apple_units = _unique("unit", [(b.unit_name, b) for b in apple_obj.of_type(UnitBlock)])
    for unit in our_obj.of_type(UnitBlock):
        theirs = apple_units.get(unit.unit_name)
        if theirs is None:
            raise LisaObjError(f"unit '{name_text(unit.unit_name)}' is not in Apple's library")
        if (theirs.global_size, theirs.unit_type) != (unit.global_size, unit.unit_type):
            raise LisaObjError(f"unit '{name_text(unit.unit_name)}': {unit.global_size} bytes of data, type "
                               f"{unit.unit_type}; Apple's has {theirs.global_size}, type {theirs.unit_type}")

    blocks = list(apple_obj.blocks)
    for name, (ours_at, our_entries) in our_groups.items():
        apple_at, apple_entries = apple_groups[name]
        if our_entries != apple_entries:
            differ = sorted(name_text(n).rstrip() for n in set(our_entries) | set(apple_entries)
                            if our_entries.get(n) != apple_entries.get(n))
            raise LisaObjError(f"segment '{name}': {len(differ)} entry points differ from Apple's "
                               f"(missing, extra or at another address): {' '.join(differ[:8])}")
        code = our_obj.blocks[ours_at]
        if code.addr != blocks[apple_at].addr:
            raise LisaObjError(f"segment '{name}' is at ${code.addr:X}, Apple's at ${blocks[apple_at].addr:X}")
        blocks[apple_at] = code
        blocks[apple_at + 1] = EndBlock(len(code.code))

    relinked = 0
    for name, (apple_at, entries) in apple_groups.items():
        if name in our_groups:
            continue
        kept = bytearray(apple_obj.blocks[apple_at].code)
        for target_name in our_groups:
            target_at, target_entries = apple_groups[target_name]
            target = apple_obj.blocks[target_at]
            for at, address in calls_past_jump_table(bytes(kept), 4 * len(entries), target.addr,
                                                     len(target.code), 4 * len(target_entries)):
                if address not in moved:
                    raise LisaObjError(f"Apple's segment '{name}' calls into segment '{target_name}' at "
                                       f"${address:X}, not through its jump table, and that routine is not "
                                       f"in the relink table: the two cannot be separated")
                _retarget(kept, at, moved[address])
                relinked += 1
        if bytes(kept) != apple_obj.blocks[apple_at].code:
            blocks[apple_at] = CodeBlock(apple_obj.blocks[apple_at].addr, bytes(kept))

    merged = ObjFile(blocks)
    offsets = merged.offsets()
    locations = {name: offsets[at] for name, (at, _) in apple_groups.items()}
    seg_loc = apple_obj.only(SegLocation)
    new_entries = []
    for e in seg_loc.entries:
        name = name_text(e.seg_name).rstrip()
        if name not in locations:
            raise LisaObjError(f"segment '{name}' is in Apple's SegLocation table but has no code")
        if name in our_groups:
            size = len(blocks[apple_groups[name][0]].code) + CODE_HEADER
            e = e._replace(file_location=locations[name], size_packed=0, size_unpacked=size)
        else:
            e = e._replace(file_location=locations[name])
        new_entries.append(e)
    blocks = [replace(b, entries=new_entries) if b is seg_loc else b for b in blocks]
    return ObjFile(blocks).emit(), sorted(our_groups), relinked


# Rank of each character in a library segment's jump table, from 2,127 adjacent
# pairs in Apple's libraries: ASCII order, except '%' sorts after digits,
# letters and '_', and a space after all of those. No pair compares ' ' with
# '%', and '$' never occurs; putting ' ' last is a choice the data allows.
ENTRY_ORDER = list(range(256))
ENTRY_ORDER[ord("%")] = 256
ENTRY_ORDER[ord(" ")] = 257


def entry_sort_key(name8: bytes) -> tuple:
    """Sort key giving the order of entry points in a library segment's jump table."""
    return tuple(ENTRY_ORDER[c] for c in obj_name(name8))


def _load(path: str) -> ObjFile:
    with open(path, "rb") as f:
        data = f.read()
    try:
        return parse(data)
    except LisaObjError as err:
        raise LisaObjError(f"{path}: {err}") from None


def cmd_dump(path: str) -> None:
    obj = _load(path)
    for at, block in obj.located():
        print(f"{at:06X} ${block.block_type:02X} {block.LABEL:12s} {block.summary()}")
        for line in block.lines(at):
            print(f"         {line}")
    end = sum(b.size for b in obj.blocks)
    print(f"{end:06X} $00 EOFMark      {len(obj.trailer)} trailing bytes "
          f"({'zero fill after the mark' if not any(obj.trailer[HEADER_SIZE:]) else 'not all zero'})")
    if obj.unknown_types:
        print("unknown block types: " + " ".join(f"${t:02X}" for t in obj.unknown_types), file=sys.stderr)


def cmd_install(directory_path: str, library_path: str, file_name: str, out_path: str) -> None:
    for source in (directory_path, library_path):
        if os.path.exists(out_path) and os.path.samefile(source, out_path):
            raise LisaObjError("refusing to overwrite an input file; give a different output path")
    with open(directory_path, "rb") as f:
        directory = f.read()
    with open(library_path, "rb") as f:
        library = f.read()
    result = install_library(directory, library, file_name)
    with open(out_path, "wb") as f:
        f.write(result)
    changed = sum(a != b for a, b in zip(directory, result))
    print(f"installed {file_name}: {changed} directory bytes changed; wrote {out_path}", file=sys.stderr)


def cmd_segments(*args: str) -> None:
    args = list(args)
    table = None
    if "--unpack-table" in args:
        at = args.index("--unpack-table")
        if at + 1 >= len(args):
            raise LisaObjError("--unpack-table needs a file")
        with open(args[at + 1], "rb") as f:
            table = load_pack_table(f.read())
        del args[at:at + 2]
    if len(args) != 2:
        raise LisaObjError("usage: segments <file> [--unpack-table SYSTEM.UNPACK] <out-prefix>")
    path, prefix = args
    for seg in code_segments(_load(path), table):
        out_path = f"{prefix}.{seg.index}"
        with open(out_path, "wb") as f:
            f.write(seg.code)
        print(f"{seg.index:4d} '{seg.name}' at ${seg.address:06X}: {len(seg.code)} bytes -> {out_path}")


def link_table(obj: ObjFile) -> str:
    """The units, segments and entry points of an intrinsic library, as text lines."""
    units = obj.of_type(UnitBlock)
    tables = obj.of_type(UnitTable)
    locations = obj.of_type(SegLocation)
    entries = obj.of_type(EntryPoint)
    if not units or len(tables) != 1 or len(locations) != 1 or not entries:
        raise LisaObjError("not a linked intrinsic library with a unit table and entry points")
    numbers = {e.unit_name: e.unit_number for e in tables[0].entries}
    lines = []
    for unit in units:
        if unit.unit_name not in numbers:
            raise LisaObjError(f"unit {name_text(unit.unit_name)} is not in the library's unit table")
        lines.append(f"U {name_text(unit.unit_name).rstrip()} {numbers[unit.unit_name]} "
                     f"{unit.unit_type} {unit.global_size}")
    for seg in locations[0].entries:
        lines.append(f"S {name_text(seg.seg_name).rstrip()} {seg.seg_number}")
    seen = {}
    for entry in entries:
        name = name_text(entry.user_name).rstrip()
        if " " in name or not name:
            raise LisaObjError(f"entry name {name!r} contains a space")
        if seen.setdefault(name, entry.loc) != entry.loc:
            raise LisaObjError(f"entry {name} has two addresses")
        lines.append(f"E {name} {entry.loc:06X}")
    # Where each entry's routine is: its jump-table slot is `JMP d16(PC)`.
    blocks = [b for b in obj.of_type(CodeBlock)]
    for entry in entries:
        for code in blocks:
            at = entry.loc - code.addr - CODE_HEADER
            if 0 <= at and at + 4 <= len(code.code) and code.code[at:at + 2] == b"\x4e\xfa":
                target = entry.loc + 2 + int.from_bytes(code.code[at + 2:at + 4], "big", signed=True)
                lines.append(f"R {name_text(entry.user_name).rstrip()} {target:06X}")
    return "\n".join(lines) + "\n"


def cmd_entries(path: str, out_path: str) -> None:
    text = link_table(_load(path))
    with open(out_path, "w") as f:
        f.write(text)
    print(f"wrote {out_path}: {text.count(chr(10))} lines")


def main(argv: list) -> int:
    commands = {"dump": (cmd_dump, (1,)), "install": (cmd_install, (4,)), "segments": (cmd_segments, (2, 4)),
                "entries": (cmd_entries, (2,))}
    if len(argv) < 2 or argv[1] not in commands or len(argv) - 2 not in commands[argv[1]][1]:
        print(__doc__, file=sys.stderr)
        return 2
    try:
        commands[argv[1]][0](*argv[2:])
    except (LisaObjError, OSError) as err:
        print(f"lisaobj: error: {err}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
