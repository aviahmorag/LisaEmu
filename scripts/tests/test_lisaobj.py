import io
import os
import struct
import sys
import tempfile
import unittest
from contextlib import redirect_stderr, redirect_stdout

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), ".."))

import lisafs  # noqa: E402
import lisaobj  # noqa: E402
from lisaobj import LisaObjError  # noqa: E402

ROOT = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "..")
SCRATCH = os.path.join(ROOT, ".claude-tmp")
REFERENCE_IMAGE = os.path.join(ROOT, "prebuilt", "los_compilation_base.image")

# Desktop catalog files: their first byte happens to be $99 but they are not object files.
NOT_OBJECT_FILES = {"{!CATALOG}", "{!CATALOG}$R"}
# $89 is an external-reference block of unlinked compiler output (two names, then 16-bit offsets).
EXPECTED_UNKNOWN = {"OEMSyscall.Obj": [0x89]}
# Listed in Intrinsic.Lib but not shipped on the reference disk.
EXPECTED_MISSING_LIBRARIES = {"*IUPASLIB.OBJ"}
# The disk's LCORBGLIB.OBJ is a later build than the one its Intrinsic.Lib describes.
STALE_LIBRARIES = {"LCORBGLIB.OBJ"}

TABLE = [(i * 0x0101) ^ 0x4E00 for i in range(256)]


def block(kind, body):
    return bytes([kind]) + (len(body) + 4).to_bytes(3, "big") + body


def pack_stream(items, first_group=None, slack=False):
    """Inverse of UNPACKCODE for tests: items are ('lit', hi, lo) or ('tab', index), in output order."""
    pending = list(reversed(items))
    size = first_group if first_group is not None else min(8, len(pending))
    backwards = [((size - 1) << 1) | (0 if slack else 1)]
    if slack:
        backwards.append(0xEE)
    bit = size - 1
    while pending:
        group, pending = pending[:bit + 1], pending[bit + 1:]
        flags = 0
        data = []
        for n, item in enumerate(group):
            if item[0] == "tab":
                flags |= 1 << (bit - n)
                data.append(item[1])
            else:
                data += [item[2], item[1]]
        backwards += [flags] + data
        bit = 7
    return bytes(reversed(backwards))


def expand(items):
    out = b""
    for item in items:
        out += struct.pack(">H", TABLE[item[1]]) if item[0] == "tab" else bytes(item[1:])
    return out


def sample_blocks():
    return [
        lisaobj.VersionCtrl(bytes(range(24))),
        lisaobj.ModuleName("IntrinSg", "PASLIB1", 0x1234, b"note"),
        lisaobj.EntryPoint("%_INIT", "INIT", 0x00C00008, b"\x01\x02"),
        lisaobj.StartAddress(0x10, 0x78A2),
        lisaobj.CodeBlock(0x00C00000, b"\x4e\x75" * 5),
        lisaobj.EndBlock(10),
        lisaobj.UnitBlock("PASLIB", 0, 0, 0, 0x4E, lisaobj.UNIT_INTRINSIC, b"intrinsic;\r"),
        lisaobj.UnitIndex([("PASLIB", 0x138), ("BLOCKIO", 0xE42)]),
        lisaobj.Executable(0x20000, 0x30, 0x100, 0x200, 1, 2, 0x2000, 0x8000, 0x400, 0x10000,
                           [(0x100, 0, 0x108, 0x20000), (0x300, 0x90, 0x208, 0x40000)],
                           [0x20010, (0x40020, 0x4EF8)], b"\x22\x58\x2f\x08\x4e\xd1"),
        lisaobj.SegmentTable([("PASLIB1", 17, 1, -1), ("PASIOLIB", 96)]),
        lisaobj.UnitTable(104, [("PASLIB", 1, 1), ("BLOCKIO", 103, 2)]),
        lisaobj.SegLocation([("PASLIB1", 17, 0, 0, 1, 3, 0x9096, 0, 0x154C),
                             ("LCdebug", 44, 0, 0, 1, 8, 0xF320, 0x716, 0xFFFF)]),
        lisaobj.UnitLocation([("PASLIB", 1, 3, 1, 0), ("BLOCKIO", 103, 3, 2, 0x5C4)]),
        lisaobj.StringBlock.build([(1, "-#BOOT-A.OBJ"), (2, "-#BOOT-BB.OBJ")], 0x40),
        lisaobj.PackedCode(0x640000, 4, b"\x12\x34\x05\x02\x03"),
        lisaobj.PackTable(1, TABLE),
        lisaobj.OSData(0, bytes(range(256)) * 2),
    ]


class BlockTests(unittest.TestCase):
    def test_every_block_round_trips(self):
        blocks = sample_blocks()
        self.assertEqual({b.block_type for b in blocks}, set(lisaobj.BLOCK_CLASSES))
        for b in blocks:
            raw = b.emit()
            self.assertEqual(raw[0], b.block_type)
            self.assertEqual(int.from_bytes(raw[1:4], "big"), len(raw))
            obj = lisaobj.parse(raw + lisaobj.EOF_MARK)
            self.assertEqual(obj.blocks, [b])
            self.assertEqual(type(obj.blocks[0]), type(b))
            self.assertEqual(obj.emit(), raw + lisaobj.EOF_MARK)
            self.assertEqual(obj.unknown_types, [])

    def test_exact_layouts(self):
        self.assertEqual(lisaobj.ModuleName("MOD", "SEG", 0x10203, b"c").emit(),
                         block(0x80, b"MOD     SEG     \x00\x01\x02\x03c"))
        self.assertEqual(lisaobj.EndBlock(0x4FF4).emit(), block(0x81, b"\x00\x00\x4f\xf4"))
        self.assertEqual(lisaobj.EntryPoint("%_GOTOXY", "GOTOXY", 0xC00058).emit(),
                         block(0x82, b"%_GOTOXYGOTOXY  \x00\xc0\x00\x58"))
        self.assertEqual(lisaobj.StartAddress(1, 2).emit(), block(0x84, struct.pack(">ii", 1, 2)))
        self.assertEqual(lisaobj.CodeBlock(0x220000, b"\x4e\x75").emit(), block(0x85, b"\x00\x22\x00\x00\x4e\x75"))
        self.assertEqual(lisaobj.UnitBlock("U", 1, 2, 3, 4, 2, b"x").emit(),
                         block(0x92, b"U       " + struct.pack(">iiiih", 1, 2, 3, 4, 2) + b"x"))
        self.assertEqual(lisaobj.UnitIndex([("U", 0x138)]).emit(), block(0x93, b"\0\0U       \x00\x00\x01\x38"))
        self.assertEqual(
            lisaobj.Executable(1, 2, 3, 4, 5, 6, 7, 8, 9, 10, [(0x100, 0x20, 0x30, 0x40000)], [0x40008]).emit(),
            block(0x98, struct.pack(">10i", *range(1, 11)) + b"\0\1" + struct.pack(">iHHi", 0x100, 0x20, 0x30, 0x40000)
                  + b"\0\1\x4e\xf9\x00\x04\x00\x08"))
        self.assertEqual(lisaobj.SegmentTable([("S", 5, 6, 7)]).emit(),
                         block(0x9A, b"\0\1S       " + struct.pack(">hii", 5, 6, 7)))
        self.assertEqual(lisaobj.UnitTable(9, [("U", 4, 1)]).emit(),
                         block(0x9B, b"\0\1\0\x09U       \0\4\0\1"))
        self.assertEqual(lisaobj.SegLocation([("S", 1, 2, 3, 4, 5, 6, 7, 8)]).emit(),
                         block(0x9C, b"\0\1S       " + struct.pack(">hihhhiHH", 1, 2, 3, 4, 5, 6, 7, 8)))
        self.assertEqual(lisaobj.UnitLocation([("U", 1, 2, 3, 4)]).emit(),
                         block(0x9D, b"\0\1U       " + struct.pack(">hbbi", 1, 2, 3, 4)))
        self.assertEqual(lisaobj.PackedCode(1, 2, b"zz").emit(), block(0xA0, struct.pack(">ii", 1, 2) + b"zz"))
        self.assertEqual(lisaobj.PackTable(1, TABLE).emit(),
                         block(0xA1, b"\0\0\0\1" + struct.pack(">256H", *TABLE)))
        self.assertEqual(lisaobj.OSData(3, bytes(512)).emit(), block(0xB2, b"\0\3" + bytes(512)))

    def test_string_block_addresses_and_even_padding(self):
        sb = lisaobj.StringBlock.build([(1, "AB"), (2, "CDE"), (7, "F")], 0x100)
        base = 0x100 + 4 + 2 + 18
        self.assertEqual(sb.entries, [(1, base), (2, base + 4), (7, base + 8)])
        self.assertEqual(sb.table, b"\x02AB \x03CDE\x01F")
        self.assertEqual(sb.strings(0x100), [(1, "AB"), (2, "CDE"), (7, "F")])
        self.assertEqual(sb.lines(0x100)[1], f"object #2 at ${base + 4:06X} 'CDE'")

    def test_string_outside_table_raises(self):
        sb = lisaobj.StringBlock.build([(1, "AB")], 0x100)
        with self.assertRaisesRegex(LisaObjError, "outside the string table"):
            sb.strings(0x200)
        with self.assertRaisesRegex(LisaObjError, "outside the string table"):
            lisaobj.StringBlock([(1, 0x10C)], b"\x09AB").strings(0x100)
        with self.assertRaisesRegex(LisaObjError, "longer than 255"):
            lisaobj.StringBlock.build([(1, "x" * 256)], 0)

    def test_names_are_padded_and_limited(self):
        self.assertEqual(lisaobj.obj_name("ab"), b"ab      ")
        self.assertEqual(lisaobj.obj_name(b"12345678"), b"12345678")
        self.assertEqual(lisaobj.ModuleName("m", b"s").segment_name, b"s       ")
        with self.assertRaisesRegex(LisaObjError, "longer than 8"):
            lisaobj.EntryPoint("NINECHARS", "X", 0)
        with self.assertRaisesRegex(LisaObjError, "longer than 8"):
            lisaobj.SegLocation([("NINECHARS", 1, 0, 0, 1, 1, 0, 0, 0)])
        with self.assertRaisesRegex(LisaObjError, "8-bit"):
            lisaobj.obj_name("€")
        with self.assertRaisesRegex(LisaObjError, "str or bytes"):
            lisaobj.obj_name(5)

    def test_out_of_range_fields_raise(self):
        with self.assertRaisesRegex(LisaObjError, "out of range"):
            lisaobj.SegLocation([("S", 1, 0, 0, 1, 1, 0, 0, 0x10000)])
        with self.assertRaisesRegex(LisaObjError, "out of range"):
            lisaobj.UnitLocation([("U", 1, 200, 1, 0)])
        with self.assertRaisesRegex(LisaObjError, "out of range"):
            lisaobj.EndBlock(1 << 31)
        with self.assertRaisesRegex(LisaObjError, "out of range"):
            lisaobj.CodeBlock(-(1 << 31) - 1, b"")
        with self.assertRaisesRegex(LisaObjError, "out of range"):
            lisaobj.Executable(0, 0, 0, 0, 0, 0, 0, 0, 0, 0, [(0, -1, 0, 0)], [])
        with self.assertRaisesRegex(LisaObjError, "must be 24 bytes"):
            lisaobj.VersionCtrl(bytes(23))
        with self.assertRaisesRegex(LisaObjError, "must be 512 bytes"):
            lisaobj.OSData(0, bytes(511))
        with self.assertRaisesRegex(LisaObjError, "needs 256 words"):
            lisaobj.PackTable(1, TABLE[:255])
        with self.assertRaisesRegex(LisaObjError, "24-bit"):
            lisaobj.CodeBlock(0, bytes(0xFFFFFF)).emit()

    def test_mutation_is_validated_on_emit(self):
        b = lisaobj.EndBlock(4)
        b.csize = 1 << 40
        with self.assertRaisesRegex(LisaObjError, "out of range"):
            b.emit()


class ParseTests(unittest.TestCase):
    def test_file_round_trip_keeps_trailer_and_unknown_blocks(self):
        trailer = lisaobj.EOF_MARK + b"interface text after the mark" + bytes(7)
        raw = b"".join(b.emit() for b in sample_blocks()) + block(0x89, b"LINKNAMEUSERNAME\x00\x50") + trailer
        obj = lisaobj.parse(raw)
        self.assertEqual(obj.emit(), raw)
        self.assertEqual(obj.trailer, trailer)
        self.assertEqual(obj.unknown_types, [0x89])
        unknown = obj.blocks[-1]
        self.assertIsInstance(unknown, lisaobj.UnknownBlock)
        self.assertEqual((unknown.type, unknown.data), (0x89, b"LINKNAMEUSERNAME\x00\x50"))
        self.assertEqual(obj.block_at(obj.offsets()[3]), obj.blocks[3])
        with self.assertRaisesRegex(LisaObjError, "no block starts"):
            obj.block_at(2)

    def test_unknown_block_cannot_shadow_a_known_type(self):
        with self.assertRaisesRegex(LisaObjError, "known type"):
            lisaobj.UnknownBlock(0x85, b"")
        with self.assertRaisesRegex(LisaObjError, r"\$01\.\.\$FF"):
            lisaobj.UnknownBlock(0, b"")

    def test_default_trailer_rounds_to_512(self):
        obj = lisaobj.ObjFile([lisaobj.EndBlock(1)])
        raw = obj.emit()
        self.assertEqual(len(raw), 512)
        self.assertEqual(raw[8:12], b"\0\0\0\4")
        self.assertFalse(any(raw[12:]))
        self.assertEqual(lisaobj.parse(raw).blocks, obj.blocks)
        self.assertEqual(len(lisaobj.eof_trailer(508)), 4)
        self.assertEqual(len(lisaobj.eof_trailer(509)), 515)
        with self.assertRaisesRegex(LisaObjError, "EOFMark"):
            lisaobj.ObjFile([], b"\x85")

    def test_only_and_of_type(self):
        obj = lisaobj.ObjFile([lisaobj.EndBlock(1), lisaobj.EndBlock(2), lisaobj.StartAddress(0, 0)])
        self.assertEqual(obj.only(lisaobj.StartAddress).gsize, 0)
        self.assertEqual(len(obj.of_type(lisaobj.EndBlock)), 2)
        with self.assertRaisesRegex(LisaObjError, "exactly one EndBlock"):
            obj.only(lisaobj.EndBlock)
        with self.assertRaisesRegex(LisaObjError, "exactly one CodeBlock"):
            obj.only(lisaobj.CodeBlock)

    def assert_bad(self, raw, message):
        with self.assertRaisesRegex(LisaObjError, message):
            lisaobj.parse(raw)

    def test_malformed_files_raise(self):
        end = lisaobj.EOF_MARK
        self.assert_bad(b"", "no EOFMark")
        self.assert_bad(lisaobj.EndBlock(1).emit(), "no EOFMark")
        self.assert_bad(b"\x81\x00", "truncated block header")
        self.assert_bad(b"\x81\x00\x00\x03" + end, "smaller than its own header")
        self.assert_bad(b"\x85\x00\x00\x40\x00\x00" + end, "runs past the end")
        self.assert_bad(block(0x81, b"\0\0\0") + end, r"at \$0: EndBlock: body must be 4 bytes")
        self.assert_bad(block(0x81, b"\0\0\0\0\0") + end, "body must be 4 bytes")
        self.assert_bad(block(0x84, bytes(7)) + end, "StartAddress: body must be 8 bytes")
        self.assert_bad(block(0x80, bytes(19)) + end, "ModuleName: needs 4 bytes at offset 16")
        self.assert_bad(block(0x82, bytes(16)) + end, "EntryPoint: needs 4 bytes")
        self.assert_bad(block(0x85, bytes(3)) + end, "CodeBlock: needs 4 bytes")
        self.assert_bad(block(0x92, bytes(25)) + end, "UnitBlock: needs 18 bytes")
        self.assert_bad(block(0x93, bytes(2 + 11)) + end, "not a multiple of 12")
        self.assert_bad(block(0x93, b"") + end, "UnitIndex: needs 2 bytes")
        self.assert_bad(block(0x99, bytes(25)) + end, "VersionCtrl: body must be 24 bytes")
        self.assert_bad(block(0x9A, b"\0\2" + bytes(18)) + end, "SegmentTable: 2 entries of 18 bytes")
        self.assert_bad(block(0x9B, b"\0\1\0\0" + bytes(13)) + end, "UnitTable: 1 entries of 12 bytes")
        self.assert_bad(block(0x9C, b"\0\1" + bytes(27)) + end, "SegLocation: 1 entries of 28 bytes")
        self.assert_bad(block(0x9C, b"\xff\xff") + end, "negative entry count")
        self.assert_bad(block(0x9D, b"\0\3" + bytes(32)) + end, "UnitLocation: 3 entries of 16 bytes")
        self.assert_bad(block(0x9E, b"\0\2" + bytes(11)) + end, "StringBlock: 2 entries do not fit")
        self.assert_bad(block(0xA0, bytes(7)) + end, "PackedCode: needs 8 bytes")
        self.assert_bad(block(0xA1, bytes(4 + 510)) + end, "PackTable: body must be 516 bytes")
        self.assert_bad(block(0xB2, bytes(2 + 513)) + end, "OSData: body must be 514 bytes")

    def test_malformed_executable_raises(self):
        end = lisaobj.EOF_MARK
        head = bytes(40)
        self.assert_bad(block(0x98, bytes(39)) + end, "Executable: needs 40 bytes")
        self.assert_bad(block(0x98, head) + end, "Executable: needs 2 bytes at offset 40")
        self.assert_bad(block(0x98, head + b"\0\2" + bytes(12)) + end, "Executable segment: needs 12 bytes")
        self.assert_bad(block(0x98, head + b"\0\1" + bytes(12)) + end, "Executable: needs 2 bytes at offset 54")
        self.assert_bad(block(0x98, head + b"\0\0\0\2" + bytes(6)) + end, "Executable descriptor: needs 6 bytes")
        self.assert_bad(block(0x98, head + b"\xff\xff") + end, "negative segment count")
        self.assert_bad(block(0x98, head + b"\0\0\x80\x00") + end, "negative descriptor count")


class UnpackTests(unittest.TestCase):
    def test_hand_built_stream(self):
        # Read backwards: $03 = no slack, first flag bit 1; flags $02 = table word then literal.
        table = [0] * 256
        table[5] = 0xABCD
        self.assertEqual(lisaobj.unpack_code(b"\x12\x34\x05\x02\x03", 4, table), b"\x12\x34\xab\xcd")

    def test_slack_byte_is_discarded(self):
        # $00 = slack byte present, first flag bit 0; flags $00 = one literal word.
        self.assertEqual(lisaobj.unpack_code(b"\xbe\xef\x00\x77\x00", 2, TABLE), b"\xbe\xef")

    def test_flag_bytes_run_from_bit_seven_after_the_first(self):
        items = [("lit", i, 255 - i) if i % 3 else ("tab", i) for i in range(21)]
        for first, slack in ((8, False), (5, True), (1, False), (3, True)):
            stream = pack_stream(items, first, slack)
            self.assertEqual(lisaobj.unpack_code(stream, 42, TABLE), expand(items), (first, slack))

    def test_bad_streams_raise(self):
        items = [("lit", 1, 2), ("tab", 3), ("lit", 4, 5)]
        stream = pack_stream(items)
        self.assertEqual(lisaobj.unpack_code(stream, 6, TABLE), expand(items))
        with self.assertRaisesRegex(LisaObjError, "expands past the unpacked size"):
            lisaobj.unpack_code(stream, 4, TABLE)
        with self.assertRaisesRegex(LisaObjError, "expands to 6 bytes, expected 8"):
            lisaobj.unpack_code(stream, 8, TABLE)
        with self.assertRaisesRegex(LisaObjError, "middle of a literal word"):
            lisaobj.unpack_code(stream[1:], 6, TABLE)
        with self.assertRaisesRegex(LisaObjError, "flag byte with no data"):
            lisaobj.unpack_code(b"\x00\x01", 2, TABLE)
        with self.assertRaisesRegex(LisaObjError, "flag byte with no data"):
            lisaobj.unpack_code(b"\x01", 0, TABLE)
        with self.assertRaisesRegex(LisaObjError, "empty"):
            lisaobj.unpack_code(b"", 0, TABLE)
        with self.assertRaisesRegex(LisaObjError, "even"):
            lisaobj.unpack_code(stream, 5, TABLE)
        with self.assertRaisesRegex(LisaObjError, "256 words"):
            lisaobj.unpack_code(stream, 6, TABLE[:10])

    def test_load_pack_table(self):
        raw = lisaobj.ObjFile([lisaobj.PackTable(1, TABLE)]).emit()
        self.assertEqual(lisaobj.load_pack_table(raw), TABLE)
        with self.assertRaisesRegex(LisaObjError, "version is 2"):
            lisaobj.load_pack_table(lisaobj.ObjFile([lisaobj.PackTable(2, TABLE)]).emit())
        with self.assertRaisesRegex(LisaObjError, "exactly one PackTable"):
            lisaobj.load_pack_table(lisaobj.ObjFile([lisaobj.EndBlock(0)]).emit())


def layout(make_blocks):
    """Build blocks twice so file addresses inside them can refer to the final offsets."""
    offsets = [0] * 64
    for _ in range(2):
        blocks = make_blocks(offsets)
        obj = lisaobj.ObjFile(blocks)
        offsets = obj.offsets() + [0] * 64
    return obj


PLAIN_CODE = b"\x4e\x71" * 6
PACKED_ITEMS = [("lit", 0x4E, 0x56), ("tab", 9), ("lit", 0x4E, 0x75)]


def make_executable(size_unpacked_delta=0):
    packed = pack_stream(PACKED_ITEMS)

    def blocks(at):
        return [
            lisaobj.VersionCtrl(),
            lisaobj.Executable(0x20000, 12, 0, 0, 0, 0, 0x2000, 0x8000, 0, 0,
                               [(at[3], 0, len(PLAIN_CODE) + 8 + size_unpacked_delta, 0x20000),
                                (0, 0, 8, 0x40000),
                                (at[6], len(packed) + 12, 6 + 8, 0x60000)],
                               [0x20000]),
            lisaobj.ModuleName("", "", 0),
            lisaobj.CodeBlock(0, PLAIN_CODE),
            lisaobj.EndBlock(len(PLAIN_CODE)),
            lisaobj.ModuleName("", "SEGTWO", 0),
            lisaobj.PackedCode(0, 6, packed),
            lisaobj.EndBlock(6),
        ]
    return layout(blocks)


LIB_SEGMENTS = [("SegOne", 17, 0x220000, b"\x4e\xfa\x00\x06\x4e\xfa\x00\x06\x4e\x75\x4e\x75"),
                ("segone", 96, 0xC00000, b"\x4e\xfa\x00\x02\x4e\x75")]
LIB_UNITS = [("UNITA", 5, lisaobj.UNIT_INTRINSIC, 0x4E), ("UNITB", 9, lisaobj.UNIT_SHARED, 0x5C4)]
LIB_FILE = 3


def make_library(segments=LIB_SEGMENTS, units=LIB_UNITS, table_units=None, with_tables=True):
    """A linked intrinsic library laid out like Apple's iospaslib.obj."""
    if table_units is None:
        table_units = [(name, number, kind) for name, number, kind, _ in units] + [("IMPORTED", 40, 1)]
    head = 4 if with_tables else 2

    def blocks(at):
        first_unit = head + 1
        first_seg = first_unit + len(units)
        out = [lisaobj.VersionCtrl(),
               lisaobj.SegLocation([(name, number, 0, 0, 1, LIB_FILE, at[first_seg + 3 * i + 1], 0, len(code) + 8)
                                    for i, (name, number, _, code) in enumerate(segments)])]
        if with_tables:
            out += [lisaobj.UnitIndex([(u[0], at[first_unit + i]) for i, u in enumerate(units)]),
                    lisaobj.UnitTable(max(n for _, n, _ in table_units), table_units),
                    lisaobj.SegmentTable([(name, number) for name, number, _, _ in segments])]
        else:
            out.append(lisaobj.OSData())
        out += [lisaobj.UnitBlock(name, 0, 0, 0, size, kind, b"interface\r") for name, _, kind, size in units]
        for name, _, addr, code in segments:
            out += [lisaobj.ModuleName("IntrinSg", name, 0), lisaobj.CodeBlock(addr, code),
                    lisaobj.EndBlock(len(code))]
        return out
    return layout(blocks)


def make_directory(seg_rows=None, unit_rows=None, names=None):
    """An Intrinsic.Lib with the library as file 3 among entries of other files, all values stale."""
    if seg_rows is None:
        seg_rows = [("OTHER", 1, 0, 0, 1, 4, 0x1111, 0x22, 0x33),
                    ("SegOne", 17, 0, 0, 1, LIB_FILE, 0xAAAA, 0xBB, 0xCC),
                    ("segone", 96, 0, 0, 1, LIB_FILE, 0xDDDD, 0xEE, 0xFF),
                    ("LAST", 2, 0, 0, 1, 1, 0x4444, 0x55, 0x66)]
    if unit_rows is None:
        unit_rows = [("UNITB", 9, LIB_FILE, 0, 0x7777), ("ELSE", 2, 4, 1, 0x10), ("UNITA", 5, LIB_FILE, 0, 0x7777)]
    if names is None:
        names = [(1, "-#BOOT-OBJIOLIB.OBJ"), (LIB_FILE, "-#BOOT-TESTLIB.OBJ"), (4, "-#BOOT-SYS1LIB.OBJ")]

    def blocks(at):
        return [lisaobj.VersionCtrl(), lisaobj.UnitLocation(unit_rows), lisaobj.SegLocation(seg_rows),
                lisaobj.StringBlock.build(names, at[3]), lisaobj.CodeBlock(0, b"\x23\xc8" * 68)]
    return layout(blocks)


class CodeSegmentTests(unittest.TestCase):
    def test_executable_segments(self):
        obj = make_executable()
        segs = lisaobj.code_segments(obj, TABLE)
        self.assertEqual(segs, [(1, "        ", 0x20000, PLAIN_CODE), (2, "", 0x40000, b""),
                                (3, "SEGTWO  ", 0x60000, expand(PACKED_ITEMS))])
        self.assertEqual(lisaobj.code_segments(lisaobj.parse(obj.emit()), TABLE), segs)

    def test_packed_segment_needs_a_table(self):
        with self.assertRaisesRegex(LisaObjError, "segment 3 is packed: an unpack table"):
            lisaobj.code_segments(make_executable())

    def test_size_mismatch_raises(self):
        with self.assertRaisesRegex(LisaObjError, "segment 1: 12 bytes of code, the table says 22"):
            lisaobj.code_segments(make_executable(size_unpacked_delta=2), TABLE)
        obj = make_executable()
        exe = obj.only(lisaobj.Executable)
        exe.segments[2] = exe.segments[2]._replace(size_packed=1)
        with self.assertRaisesRegex(LisaObjError, "segment 3: PackedCode block is"):
            lisaobj.code_segments(obj, TABLE)
        exe.segments[2] = exe.segments[2]._replace(segment_addr=0)
        with self.assertRaisesRegex(LisaObjError, "segment 3: no file address but sizes"):
            lisaobj.code_segments(obj, TABLE)
        exe.segments[2] = exe.segments[2]._replace(segment_addr=obj.offsets()[2])
        with self.assertRaisesRegex(LisaObjError, "is ModuleName, not code"):
            lisaobj.code_segments(obj, TABLE)
        exe.segments[2] = exe.segments[2]._replace(segment_addr=5)
        with self.assertRaisesRegex(LisaObjError, "no block starts"):
            lisaobj.code_segments(obj, TABLE)

    def test_library_segments(self):
        self.assertEqual(lisaobj.code_segments(make_library()),
                         [(number, lisaobj.name_text(lisaobj.obj_name(name)), addr, code)
                          for name, number, addr, code in LIB_SEGMENTS])

    def test_other_files_are_refused(self):
        with self.assertRaisesRegex(LisaObjError, "intrinsic-unit directory"):
            lisaobj.code_segments(make_directory())
        with self.assertRaisesRegex(LisaObjError, "not an executable or an intrinsic library"):
            lisaobj.code_segments(lisaobj.ObjFile([lisaobj.CodeBlock(0, b"")]))


class InstallTests(unittest.TestCase):
    def install(self, directory=None, library=None, name="TestLib.Obj"):
        directory = directory or make_directory()
        library = library or make_library()
        return lisaobj.install_library(directory.emit(), library.emit(), name)

    def test_install_updates_only_the_library_entries(self):
        directory, library = make_directory(), make_library()
        before = directory.emit()
        after = lisaobj.parse(self.install(directory, library))
        lib_segs = library.only(lisaobj.SegLocation).entries
        segs = after.only(lisaobj.SegLocation).entries
        self.assertEqual(segs[0], directory.only(lisaobj.SegLocation).entries[0])
        self.assertEqual(segs[3], directory.only(lisaobj.SegLocation).entries[3])
        for got, lib in zip(segs[1:3], lib_segs):
            self.assertEqual(got, lib)
            self.assertIsInstance(library.block_at(got.file_location), lisaobj.CodeBlock)
            self.assertEqual(got.size_unpacked, library.block_at(got.file_location).size)
        self.assertEqual(after.only(lisaobj.UnitLocation).entries,
                         [(lisaobj.obj_name("UNITB"), 9, LIB_FILE, 2, 0x5C4),
                          (lisaobj.obj_name("ELSE"), 2, 4, 1, 0x10),
                          (lisaobj.obj_name("UNITA"), 5, LIB_FILE, 1, 0x4E)])
        self.assertEqual(len(after.emit()), len(before))
        for a, b in zip(directory.blocks, after.blocks):
            if not isinstance(a, (lisaobj.SegLocation, lisaobj.UnitLocation)):
                self.assertEqual(a.emit(), b.emit())
        self.assertEqual(after.trailer, directory.trailer)

    def test_install_is_idempotent_and_ignores_name_case(self):
        once = self.install()
        self.assertEqual(lisaobj.install_library(once, make_library().emit(), "TESTLIB.OBJ"), once)
        self.assertEqual(lisaobj.install_library(once, make_library().emit(), "testlib.obj"), once)

    def test_library_without_unit_table_matches_units_by_name(self):
        library = make_library(with_tables=False)
        self.assertEqual(library.of_type(lisaobj.UnitTable), [])
        self.assertEqual(lisaobj.parse(self.install(library=library)).only(lisaobj.UnitLocation),
                         lisaobj.parse(self.install()).only(lisaobj.UnitLocation))

    def test_unknown_file_name(self):
        with self.assertRaisesRegex(LisaObjError, "file name 'NOPE.OBJ' is not in the directory"):
            self.install(name="NOPE.OBJ")
        with self.assertRaisesRegex(LisaObjError, "'BOOT-TESTLIB.OBJ' is not in the directory"):
            self.install(name="BOOT-TESTLIB.OBJ")

    def test_duplicate_file_name(self):
        names = [(3, "-#BOOT-TESTLIB.OBJ"), (5, "-other-TestLib.Obj")]
        with self.assertRaisesRegex(LisaObjError, "in the directory 2 times"):
            self.install(directory=make_directory(names=names))

    def test_library_segment_missing_from_directory(self):
        extra = LIB_SEGMENTS + [("NewSeg", 50, 0x300000, b"\x4e\x75")]
        with self.assertRaisesRegex(LisaObjError, "segment 'NewSeg  ' is in the library but not in the directory"):
            self.install(library=make_library(segments=extra))

    def test_directory_segment_missing_from_library(self):
        with self.assertRaisesRegex(LisaObjError, "segment 'segone  ' is in the directory for .* not in the library"):
            self.install(library=make_library(segments=LIB_SEGMENTS[:1]))

    def test_segment_names_are_case_sensitive(self):
        renamed = [LIB_SEGMENTS[0], ("SEGONE", 96, 0xC00000, b"\x4e\x75")]
        with self.assertRaisesRegex(LisaObjError, "segment 'segone  ' is in the directory"):
            self.install(library=make_library(segments=renamed))

    def test_segment_number_disagrees(self):
        renumbered = [LIB_SEGMENTS[0], ("segone", 97, 0xC00000, b"\x4e\x75")]
        with self.assertRaisesRegex(LisaObjError, "segment 'segone  ' is number 97 in the library, 96 in the dir"):
            self.install(library=make_library(segments=renumbered))

    def test_library_unit_missing_from_directory(self):
        units = LIB_UNITS + [("UNITC", 11, 1, 0)]
        with self.assertRaisesRegex(LisaObjError, "unit 'UNITC   ' is in the library but not in the directory"):
            self.install(library=make_library(units=units))

    def test_directory_unit_missing_from_library(self):
        with self.assertRaisesRegex(LisaObjError, "unit 'UNITB   ' is in the directory for .* not in the library"):
            self.install(library=make_library(units=LIB_UNITS[:1]))

    def test_unit_number_disagrees(self):
        table = [("UNITA", 5, 1), ("UNITB", 10, 2)]
        with self.assertRaisesRegex(LisaObjError, "unit 'UNITB   ' is number 10 in the library, 9 in the directory"):
            self.install(library=make_library(table_units=table))

    def test_unit_block_without_unit_table_entry(self):
        with self.assertRaisesRegex(LisaObjError, "unit 'UNITB   ' has a UnitBlock but no UnitTable entry"):
            self.install(library=make_library(table_units=[("UNITA", 5, 1)]))

    def test_unit_type_disagrees_inside_the_library(self):
        table = [("UNITA", 5, 1), ("UNITB", 9, 1)]
        with self.assertRaisesRegex(LisaObjError, "unit 'UNITB   ' is type 1 in the library's UnitTable, 2 in"):
            self.install(library=make_library(table_units=table))

    def test_duplicate_library_items(self):
        with self.assertRaisesRegex(LisaObjError, "library segment 'SegOne  ' appears twice"):
            self.install(library=make_library(segments=[LIB_SEGMENTS[0], LIB_SEGMENTS[0]]))
        with self.assertRaisesRegex(LisaObjError, "library unit 'UNITA   ' appears twice"):
            self.install(library=make_library(units=[LIB_UNITS[0], LIB_UNITS[0]]))

    def test_inputs_must_have_the_tables(self):
        library = make_library().emit()
        with self.assertRaisesRegex(LisaObjError, "exactly one StringBlock"):
            lisaobj.install_library(library, library, "TESTLIB.OBJ")
        with self.assertRaisesRegex(LisaObjError, "exactly one SegLocation"):
            lisaobj.install_library(make_directory().emit(), lisaobj.ObjFile([lisaobj.VersionCtrl()]).emit(),
                                    "TESTLIB.OBJ")


class LinkTableTests(unittest.TestCase):
    def library(self, entries):
        return lisaobj.ObjFile([
            lisaobj.VersionCtrl(),
            lisaobj.SegLocation([("SegOne", 17, 0, 0, 1, 3, 0x100, 0, 20)]),
            lisaobj.UnitTable(9, [("UNITA", 5, 1), ("OTHER", 9, 1)]),
            lisaobj.UnitBlock("UNITA", 0, 0, 0, 0x4E, lisaobj.UNIT_INTRINSIC, b""),
        ] + [lisaobj.EntryPoint(link, user, loc) for link, user, loc in entries])

    def test_units_segments_and_entries(self):
        table = lisaobj.link_table(self.library([("%_NEW", "%_NEW", 0x220008), ("blockio", "BLOCKIO", 0x22000C)]))
        self.assertEqual(table, "U UNITA 5 1 78\nS SegOne 17\nE %_NEW 220008\nE BLOCKIO 22000C\n")

    def test_routine_behind_each_jump_table_slot(self):
        library = self.library([("%_NEW", "%_NEW", 0x220008), ("blockio", "BLOCKIO", 0x22000C)])
        library.blocks.append(lisaobj.CodeBlock(0x220000, b"\x4e\xfa\x00\x06\x4e\xfa\xff\xfc\x4e\x75\x4e\x75"))
        self.assertEqual(lisaobj.link_table(library),
                         "U UNITA 5 1 78\nS SegOne 17\nE %_NEW 220008\nE BLOCKIO 22000C\n"
                         "R %_NEW 220010\nR BLOCKIO 22000A\n")

    def test_a_file_without_entries_or_tables_is_refused(self):
        with self.assertRaisesRegex(lisaobj.LisaObjError, "not a linked intrinsic library"):
            lisaobj.link_table(self.library([]))
        with self.assertRaisesRegex(lisaobj.LisaObjError, "not a linked intrinsic library"):
            lisaobj.link_table(make_library(with_tables=False))

    def test_conflicting_entries_are_refused(self):
        with self.assertRaisesRegex(lisaobj.LisaObjError, "two addresses"):
            lisaobj.link_table(self.library([("A", "A", 8), ("a", "A", 12)]))


class EntryOrderTests(unittest.TestCase):
    def test_order(self):
        names = [b"%_GET", b"blockio", b"SETHLT", b"SETHLTAD", b"X2D", b"X2DEC", b"F32%R_R", b"FP%OUTPU",
                 b"FLUSH", b"FLUSH_EX", b"C2X", b"CLASSC", b"%_GETDWM", b"YIELD_CP"]
        self.assertEqual(sorted(names, key=lisaobj.entry_sort_key),
                         [b"C2X", b"CLASSC", b"F32%R_R", b"FLUSH_EX", b"FLUSH", b"FP%OUTPU", b"SETHLTAD",
                          b"SETHLT", b"X2DEC", b"X2D", b"YIELD_CP", b"blockio", b"%_GETDWM", b"%_GET"])

    def test_key_pads_and_validates(self):
        self.assertEqual(lisaobj.entry_sort_key(b"AB"), lisaobj.entry_sort_key("AB      "))
        self.assertLess(lisaobj.entry_sort_key(b"_"), lisaobj.entry_sort_key(b"%"))
        self.assertLess(lisaobj.entry_sort_key(b"%"), lisaobj.entry_sort_key(b" "))
        with self.assertRaises(LisaObjError):
            lisaobj.entry_sort_key(b"NINECHARS")


class CliTests(unittest.TestCase):
    def setUp(self):
        os.makedirs(SCRATCH, exist_ok=True)
        self.tmp = tempfile.TemporaryDirectory(dir=SCRATCH)
        self.addCleanup(self.tmp.cleanup)

    def path(self, name, contents=None):
        path = os.path.join(self.tmp.name, name)
        if contents is not None:
            with open(path, "wb") as f:
                f.write(contents)
        return path

    def run_cli(self, *args):
        out, err = io.StringIO(), io.StringIO()
        with redirect_stdout(out), redirect_stderr(err):
            code = lisaobj.main(["lisaobj.py", *args])
        return code, out.getvalue(), err.getvalue()

    def test_dump(self):
        raw = make_library().emit() + b""
        code, out, err = self.run_cli("dump", self.path("lib.obj", raw))
        self.assertEqual((code, err), (0, ""))
        lines = out.splitlines()
        self.assertEqual(lines[0], "000000 $99 VersionCtrl  " + "00" * 24)
        self.assertIn("         segment 'SegOne  ' #17 usedesc=$0 usecount=0 sys=1 file=3", lines[2])
        self.assertTrue(any("$82" not in line and "UnitBlock    unit 'UNITA   '" in line for line in lines))
        self.assertTrue(lines[-1].endswith("(zero fill after the mark)"))
        obj = lisaobj.ObjFile([lisaobj.EntryPoint("%_INIT", "INIT", 0xC00008), lisaobj.UnknownBlock(0x89, b"x")])
        code, out, err = self.run_cli("dump", self.path("unit.obj", obj.emit()))
        self.assertEqual(code, 0)
        self.assertIn("$82 EntryPoint   '%_INIT  ' user 'INIT    ' loc=$C00008", out)
        self.assertIn("unknown block types: $89", err)

    def test_install(self):
        directory, library = make_directory().emit(), make_library().emit()
        out_path = self.path("out.lib")
        code, _, err = self.run_cli("install", self.path("Intrinsic.Lib", directory), self.path("lib.obj", library),
                                    "testlib.obj", out_path)
        self.assertEqual(code, 0, err)
        with open(out_path, "rb") as f:
            self.assertEqual(f.read(), lisaobj.install_library(directory, library, "TESTLIB.OBJ"))
        code, _, err = self.run_cli("install", self.path("Intrinsic.Lib"), self.path("lib.obj"), "nope.obj",
                                    self.path("bad.lib"))
        self.assertEqual(code, 1)
        self.assertIn("lisaobj: error: file name 'nope.obj' is not in the directory", err)
        self.assertFalse(os.path.exists(self.path("bad.lib")))
        code, _, err = self.run_cli("install", self.path("Intrinsic.Lib"), self.path("lib.obj"), "testlib.obj",
                                    self.path("lib.obj"))
        self.assertEqual(code, 1)
        self.assertIn("refusing to overwrite", err)

    def test_segments(self):
        exe = self.path("prog.obj", make_executable().emit())
        table = self.path("SYSTEM.UNPACK", lisaobj.ObjFile([lisaobj.PackTable(1, TABLE)]).emit())
        prefix = self.path("seg")
        code, out, err = self.run_cli("segments", exe, "--unpack-table", table, prefix)
        self.assertEqual(code, 0, err)
        self.assertEqual(len(out.splitlines()), 3)
        for n, expected in ((1, PLAIN_CODE), (2, b""), (3, expand(PACKED_ITEMS))):
            with open(f"{prefix}.{n}", "rb") as f:
                self.assertEqual(f.read(), expected)
        code, _, err = self.run_cli("segments", exe, self.path("other"))
        self.assertEqual(code, 1)
        self.assertIn("unpack table", err)
        code, out, _ = self.run_cli("segments", self.path("lib.obj", make_library().emit()), self.path("lib"))
        self.assertEqual(code, 0)
        with open(self.path("lib") + ".96", "rb") as f:
            self.assertEqual(f.read(), LIB_SEGMENTS[1][3])

    def test_usage_and_errors(self):
        self.assertEqual(self.run_cli()[0], 2)
        self.assertEqual(self.run_cli("dump")[0], 2)
        self.assertEqual(self.run_cli("segments", "a", "b", "c")[0], 2)
        code, _, err = self.run_cli("dump", self.path("bad.obj", b"\x85\x00\x00\x02"))
        self.assertEqual(code, 1)
        self.assertIn("bad.obj: block $85 at $0: size 2", err)
        self.assertEqual(self.run_cli("dump", self.path("missing.obj"))[0], 1)


class ReferenceDiskTests(unittest.TestCase):
    """Checks against Apple's own files; they are read from the reference disk, never stored here."""

    @classmethod
    def setUpClass(cls):
        if not os.path.exists(REFERENCE_IMAGE):
            raise unittest.SkipTest(
                f"SKIPPED: reference disk image not found at {os.path.normpath(REFERENCE_IMAGE)}; "
                "the tests against Apple's object files did not run")
        with open(REFERENCE_IMAGE, "rb") as f:
            volume = lisafs.Volume(f.read())
        cls.files = {e.name: volume.read_file(e) for e in volume.files()}
        cls.objects = {}
        cls.rejected = {}
        for name, data in cls.files.items():
            if data and data[0] in lisaobj.BLOCK_CLASSES:
                try:
                    cls.objects[name] = lisaobj.parse(data)
                except LisaObjError as err:
                    cls.rejected[name] = str(err)

    def by_name(self, wanted):
        matches = [name for name in self.files if name.upper() == wanted.upper()]
        self.assertLessEqual(len(matches), 1, wanted)
        return matches[0] if matches else None

    def libraries(self):
        """Files that are linked intrinsic libraries: a SegLocation and no UnitLocation."""
        return {name: obj for name, obj in self.objects.items()
                if obj.of_type(lisaobj.SegLocation) and not obj.of_type(lisaobj.UnitLocation)}

    def test_every_object_file_parses(self):
        self.assertEqual(set(self.rejected), NOT_OBJECT_FILES, self.rejected)
        self.assertGreater(len(self.objects), 80)

    def test_round_trip_is_byte_identical(self):
        for name, obj in self.objects.items():
            self.assertEqual(obj.emit(), self.files[name], name)

    def test_unknown_block_types(self):
        unknown = {name: obj.unknown_types for name, obj in self.objects.items() if obj.unknown_types}
        self.assertEqual(unknown, EXPECTED_UNKNOWN)

    def test_eof_mark_and_trailers(self):
        nonzero = set()
        for name, obj in self.objects.items():
            self.assertEqual(obj.trailer[:4], lisaobj.EOF_MARK, name)
            self.assertEqual(len(self.files[name]) % 512, 0, name)
            if any(obj.trailer[4:]):
                nonzero.add(name)
        # A regular unit keeps its interface text after the EOFMark, at UnitBlock.TextAddr.
        self.assertEqual(nonzero, {"OEMSyscall.Obj", "PasLibCall.Obj", "SysCall.Obj"})
        for name in nonzero:
            unit = self.objects[name].of_type(lisaobj.UnitBlock)[0]
            self.assertEqual(unit.text_addr + unit.text_size, len(self.files[name]), name)
            self.assertGreaterEqual(unit.text_addr, len(self.files[name]) - len(self.objects[name].trailer) + 4)

    def test_unit_index_points_at_unit_blocks(self):
        checked = 0
        for name, obj in self.objects.items():
            for index in obj.of_type(lisaobj.UnitIndex):
                self.assertEqual(index.reserved, 0, name)
                self.assertEqual([e.unit_name for e in index.entries],
                                 [b.unit_name for b in obj.of_type(lisaobj.UnitBlock)], name)
                for e in index.entries:
                    target = obj.block_at(e.file_addr)
                    self.assertIsInstance(target, lisaobj.UnitBlock, name)
                    self.assertEqual(target.unit_name, e.unit_name, name)
                    checked += 1
        self.assertGreater(checked, 0)

    def test_string_block_builder_reproduces_apples(self):
        obj = self.objects[self.by_name("Intrinsic.Lib")]
        offset, strings = next((at, b) for at, b in obj.located() if isinstance(b, lisaobj.StringBlock))
        self.assertEqual(lisaobj.StringBlock.build(strings.strings(offset), offset).emit(), strings.emit())

    def test_every_packed_block_unpacks(self):
        table = lisaobj.load_pack_table(self.files[self.by_name("SYSTEM.UNPACK")])
        count = 0
        for name, obj in self.objects.items():
            for b in obj.of_type(lisaobj.PackedCode):
                self.assertEqual(len(lisaobj.unpack_code(b.packed, b.csize, table)), b.csize, name)
                count += 1
        self.assertGreater(count, 100)

    def test_code_segments_of_every_program_and_library(self):
        table = lisaobj.load_pack_table(self.files[self.by_name("SYSTEM.UNPACK")])
        count = 0
        for name, obj in self.objects.items():
            if obj.of_type(lisaobj.Executable) or name in self.libraries():
                segs = lisaobj.code_segments(obj, table)
                self.assertTrue(segs, name)
                count += len(segs)
        self.assertGreater(count, 300)

    def test_installing_apples_libraries_is_the_identity(self):
        directory = self.files[self.by_name("Intrinsic.Lib")]
        obj = self.objects[self.by_name("Intrinsic.Lib")]
        offset, strings = next((at, b) for at, b in obj.located() if isinstance(b, lisaobj.StringBlock))
        missing, identical = set(), set()
        for number, text in strings.strings(offset):
            file_name = text.rsplit("-", 1)[-1]
            on_disk = self.by_name(file_name)
            if on_disk is None:
                missing.add(file_name)
                continue
            result = lisaobj.install_library(directory, self.files[on_disk], file_name)
            if file_name in STALE_LIBRARIES:
                self.check_stale(obj, lisaobj.parse(result), self.objects[on_disk], number, file_name)
            else:
                self.assertEqual(result, directory, file_name)
                identical.add(file_name)
        self.assertEqual(missing, EXPECTED_MISSING_LIBRARIES)
        self.assertEqual(len(identical), 10, identical)

    def check_stale(self, before, after, library, number, file_name):
        """The directory describes another build: its recorded locations are not block starts in this file."""
        self.assertEqual(before.trailer, after.trailer)
        for a, b in zip(before.blocks, after.blocks):
            if not isinstance(a, lisaobj.SegLocation):
                self.assertEqual(a, b, file_name)
        starts = set(library.offsets())
        old = [e for e in before.only(lisaobj.SegLocation).entries if e.file_number == number]
        self.assertTrue(any(e.file_location not in starts for e in old), file_name)
        for a, b in zip(before.only(lisaobj.SegLocation).entries, after.only(lisaobj.SegLocation).entries):
            if a.file_number != number:
                self.assertEqual(a, b)
            else:
                self.assertEqual(a._replace(file_location=0, size_packed=0, size_unpacked=0),
                                 b._replace(file_location=0, size_packed=0, size_unpacked=0))
                self.assertIsInstance(library.block_at(b.file_location), lisaobj.PackedCode)

    def segment_entries(self):
        """(file, segment name, code block, entry points in file order) for each library segment."""
        for name, obj in self.libraries().items():
            module, entries = None, []
            for b in obj.blocks:
                if isinstance(b, lisaobj.ModuleName):
                    module, entries = b, []
                elif isinstance(b, lisaobj.EntryPoint):
                    entries.append(b)
                elif isinstance(b, lisaobj.CodeBlock) and module is not None:
                    self.assertEqual(module.module_name, lisaobj.INTRINSIC_MODULE, name)
                    yield name, module.segment_name, b, entries

    def test_jump_table_slots_are_consecutive(self):
        segments = 0
        for name, segment, code, entries in self.segment_entries():
            locs = sorted(e.loc for e in entries)
            base = code.addr + lisaobj.JUMP_TABLE_BASE
            self.assertEqual(locs, [base + lisaobj.JUMP_SLOT * i for i in range(len(entries))], (name, segment))
            segments += 1
        self.assertGreater(segments, 60)

    def test_jump_table_order_follows_entry_sort_key(self):
        pairs = 0
        for name, segment, code, entries in self.segment_entries():
            apple = [e.link_name for e in sorted(entries, key=lambda e: e.loc)]
            self.assertEqual(sorted(apple, key=lisaobj.entry_sort_key), apple, (name, segment))
            self.assertEqual(len(set(apple)), len(apple), (name, segment))
            pairs += max(0, len(apple) - 1)
        self.assertGreater(pairs, 2000)


def make_entry_library(codes, units=((b"UNITA", 0x4E),), entries=None):
    """A library of segments SEGA ($280000: entries AAA, BBB) and SEGB ($2A0000: entry CCC)."""
    if entries is None:
        entries = {"SEGA": [("AAA", 0x280008), ("BBB", 0x28000C)], "SEGB": [("CCC", 0x2A0008)]}
    bases = {"SEGA": 0x280000, "SEGB": 0x2A0000}

    def blocks(at):
        out = [lisaobj.VersionCtrl(), None]
        out += [lisaobj.UnitBlock(name, 0, 0, 0, size, lisaobj.UNIT_INTRINSIC, b"interface\r") for name, size in units]
        where = {}
        for name, contents in codes.items():
            out.append(lisaobj.ModuleName("IntrinSg", name, 0))
            out += [lisaobj.EntryPoint(e, e, loc) for e, loc in entries[name]]
            where[name] = len(out)
            out += [lisaobj.CodeBlock(bases[name], contents), lisaobj.EndBlock(len(contents))]
        out[1] = lisaobj.SegLocation([(name, 20 + i, 0, 0, 1, 4, at[where[name]], 0, len(contents) + 8)
                                      for i, (name, contents) in enumerate(codes.items())])
        return out
    return layout(blocks)


JUMPS_A = b"\x4e\xfa\x00\x06\x4e\xfa\x00\x04"        # SEGA's two jump-table slots
APPLE_A = JUMPS_A + b"\x4e\x75" * 4
APPLE_B = b"\x4e\xfa\x00\x02" + b"\xa0\x28\x00\x08" + b"\x4e\x75"       # CCC: IUJSR $280008 (AAA's slot)
OUR_A = JUMPS_A + b"\x70\x01\x4e\x75" * 5


class MergeTests(unittest.TestCase):
    def test_our_segment_replaces_apples_code_and_nothing_else(self):
        apple = make_entry_library({"SEGA": APPLE_A, "SEGB": APPLE_B})
        ours = make_entry_library({"SEGA": OUR_A})
        merged_bytes, names, relinked = lisaobj.merge_library(apple.emit(), ours.emit())
        self.assertEqual((names, relinked), (["SEGA"], 0))
        merged = lisaobj.parse(merged_bytes)
        self.assertEqual(len(merged_bytes) % 512, 0)
        segments = {s.name.rstrip(): s for s in lisaobj.code_segments(merged)}
        self.assertEqual(segments["SEGA"].code, OUR_A)
        self.assertEqual(segments["SEGB"].code, APPLE_B)
        self.assertEqual([type(b) for b in merged.blocks], [type(b) for b in apple.blocks])
        self.assertEqual(merged.of_type(lisaobj.EntryPoint), apple.of_type(lisaobj.EntryPoint))
        self.assertEqual(merged.of_type(lisaobj.UnitBlock), apple.of_type(lisaobj.UnitBlock))
        self.assertEqual([b.csize for b in merged.of_type(lisaobj.EndBlock)], [len(OUR_A), len(APPLE_B)])
        rows = {lisaobj.name_text(e.seg_name).rstrip(): e for e in merged.only(lisaobj.SegLocation).entries}
        self.assertEqual(rows["SEGA"].size_unpacked, len(OUR_A) + 8)
        self.assertEqual(rows["SEGB"].file_location,
                         apple.only(lisaobj.SegLocation).entries[1].file_location + len(OUR_A) - len(APPLE_A))

    def test_all_segments_and_none(self):
        apple = make_entry_library({"SEGA": APPLE_A, "SEGB": APPLE_B})
        both = make_entry_library({"SEGA": OUR_A, "SEGB": APPLE_B + b"\x4e\x71"})
        merged, names, _ = lisaobj.merge_library(apple.emit(), both.emit())
        self.assertEqual(names, ["SEGA", "SEGB"])
        self.assertEqual([s.code for s in lisaobj.code_segments(lisaobj.parse(merged))], [OUR_A, APPLE_B + b"\x4e\x71"])

    def test_entry_points_must_be_apples(self):
        apple = make_entry_library({"SEGA": APPLE_A, "SEGB": APPLE_B}).emit()
        moved = make_entry_library({"SEGA": OUR_A}, entries={"SEGA": [("AAA", 0x280008), ("BBB", 0x280010)]})
        with self.assertRaisesRegex(LisaObjError, "segment 'SEGA': 1 entry points differ .* BBB"):
            lisaobj.merge_library(apple, moved.emit())
        extra = make_entry_library({"SEGA": OUR_A}, entries={"SEGA": [("AAA", 0x280008), ("BBB", 0x28000C),
                                                                      ("NEW", 0x280010)]})
        with self.assertRaisesRegex(LisaObjError, "1 entry points differ .* NEW"):
            lisaobj.merge_library(apple, extra.emit())

    def test_unit_data_must_have_apples_size(self):
        apple = make_entry_library({"SEGA": APPLE_A, "SEGB": APPLE_B}).emit()
        with self.assertRaisesRegex(LisaObjError, "unit 'UNITA   ': 80 bytes of data, .* Apple's has 78"):
            lisaobj.merge_library(apple, make_entry_library({"SEGA": OUR_A}, units=((b"UNITA", 0x50),)).emit())
        with self.assertRaisesRegex(LisaObjError, "unit 'UNITZ   ' is not in Apple's library"):
            lisaobj.merge_library(apple, make_entry_library({"SEGA": OUR_A}, units=((b"UNITZ", 0x4E),)).emit())

    def test_apple_calls_inside_a_replaced_segment_are_relinked(self):
        # SEGB calls $280010 and loads the address $280012, both past SEGA's two slots.
        inside = (b"\x4e\xfa\x00\x02" + b"\xa0\x28\x00\x10" +
                  (0xA8800000 | (0x280012 >> 1)).to_bytes(4, "big") + b"\x4e\x75")
        apple = make_entry_library({"SEGA": APPLE_A, "SEGB": inside}).emit()
        ours = make_entry_library({"SEGA": OUR_A}).emit()
        merged, names, relinked = lisaobj.merge_library(apple, ours, {0x280010: 0x280014, 0x280012: 0x28001A})
        self.assertEqual((names, relinked), (["SEGA"], 2))
        codes = {s.name.rstrip(): s.code for s in lisaobj.code_segments(lisaobj.parse(merged))}
        self.assertEqual(codes["SEGB"], b"\x4e\xfa\x00\x02" + b"\xa0\x28\x00\x14" +
                         (0xA8800000 | (0x28001A >> 1)).to_bytes(4, "big") + b"\x4e\x75")
        self.assertEqual(codes["SEGA"], OUR_A)
        with self.assertRaisesRegex(LisaObjError, "at \\$280012, .* not in the relink table"):
            lisaobj.merge_library(apple, ours, {0x280010: 0x280014})
        with self.assertRaisesRegex(LisaObjError, "cannot name the odd address"):
            lisaobj.merge_library(apple, ours, {0x280010: 0x280014, 0x280012: 0x28001B})

    def test_relink_table(self):
        self.assertEqual(lisaobj.parse_relink_table("441B54 441F00 RETURNVA\n\n3E014A 3E0200 SPOKENAM\n"),
                         {0x441B54: 0x441F00, 0x3E014A: 0x3E0200})
        with self.assertRaisesRegex(LisaObjError, "relink table line 1"):
            lisaobj.parse_relink_table("zz 10 X\n")
        with self.assertRaisesRegex(LisaObjError, "line 2: \\$10 is given two new addresses"):
            lisaobj.parse_relink_table("10 20 A\n10 30 B\n")

    def test_apple_code_that_calls_inside_a_replaced_segment(self):
        # SEGB calls $280010: past SEGA's two slots, an address inside Apple's code.
        inside = b"\x4e\xfa\x00\x02" + b"\xa0\x28\x00\x10" + b"\x4e\x75"
        apple = make_entry_library({"SEGA": APPLE_A, "SEGB": inside}).emit()
        with self.assertRaisesRegex(LisaObjError, "Apple's segment 'SEGB' calls into segment 'SEGA' at \\$280010"):
            lisaobj.merge_library(apple, make_entry_library({"SEGA": OUR_A}).emit())
        # The same call as a load-address word: $A8000000 + address/2.
        lea = b"\x4e\xfa\x00\x02" + (0xA8000000 | (0x280010 >> 1)).to_bytes(4, "big") + b"\x4e\x75"
        with self.assertRaisesRegex(LisaObjError, "calls into segment 'SEGA'"):
            lisaobj.merge_library(make_entry_library({"SEGA": APPLE_A, "SEGB": lea}).emit(),
                                  make_entry_library({"SEGA": OUR_A}).emit())

    def test_segment_apple_does_not_have(self):
        apple = make_entry_library({"SEGA": APPLE_A}).emit()
        with self.assertRaisesRegex(LisaObjError, "segment 'SEGB' is not in Apple's library"):
            lisaobj.merge_library(apple, make_entry_library({"SEGB": APPLE_B}).emit())

    def test_calls_past_jump_table(self):
        word = (0xA4 << 24 | 0x280012).to_bytes(4, "big")
        self.assertEqual(lisaobj.calls_past_jump_table(b"\x4e\x71" + word, 0, 0x280000, 100, 8), [(2, 0x280012)])
        self.assertEqual(lisaobj.calls_past_jump_table(b"\x4e\x71" + word, 0, 0x280000, 100, 12), [(2, 0x280012)])
        slot = (0xAC << 24 | 0x28000C).to_bytes(4, "big")
        self.assertEqual(lisaobj.calls_past_jump_table(slot, 0, 0x280000, 100, 8), [])
        self.assertEqual(lisaobj.calls_past_jump_table(word, 4, 0x280000, 100, 8), [])      # inside its own table
        self.assertEqual(lisaobj.calls_past_jump_table(word, 0, 0x2A0000, 100, 8), [])      # another segment


if __name__ == "__main__":
    unittest.main()
