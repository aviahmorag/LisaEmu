import io
import os
import struct
import sys
import tempfile
import unittest
from contextlib import redirect_stderr, redirect_stdout

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), ".."))

import lisafs  # noqa: E402

SCRATCH = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "..", ".claude-tmp")

MDDF_PAGE, SLIST_PAGE, HINT_A, HINT_B, ROOT_PAGE = 0, 1, 2, 3, 4
BITMAP_PAGE, FS_PAGES = 13, 26
USED_PAGES = (0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 12, 13)
FREE_PAGES = FS_PAGES - len(USED_PAGES)
FILE_A, FILE_B = 5, 6
DATA_A = bytes(range(256)) * 2 + b"A" * 188                 # 700 bytes, pages 8-9
DATA_B = b"first-extent".ljust(512, b"1") + b"second-extent".ljust(512, b"2")  # pages 10 and 12


def make_tag(fileid, abspage, relpage=0):
    return (struct.pack(">HHhH", 0, 0, fileid, 0x8200) + abspage.to_bytes(3, "big") + b"\0"
            + relpage.to_bytes(2, "big") + b"\xff" * 6)


def pstr(text, size):
    return (bytes([len(text)]) + text.encode()).ljust(size, b"\0")


def hint_page(name, blocks, extents):
    fmap = struct.pack(">ihh", blocks, 9, len(extents)) + b"".join(struct.pack(">ih", a, c) for a, c in extents)
    return (pstr(name, 128) + fmap).ljust(512, b"\0")


def catalog_record(name, sfile, size, phys):
    key = b"\x24\0\0" + name.upper().encode().ljust(33, b"\0")
    return key + b"\x03\0" + struct.pack(">hiiiihHi", sfile, 0, 0, size, phys, 1, 0, 0)


def catalog_leaf(records):
    body = b"".join(records)
    offsets, pos = [], 0
    for rec in records + [b""]:
        offsets.append(pos)
        pos += len(rec)
    table = b"".join(struct.pack(">h", off) for off in reversed(offsets))
    desc = struct.pack(">hiibb", len(records), -1, -1, 0, 0)
    return body + b"\0" * (2048 - len(body) - len(table) - len(desc)) + table + desc


def build_image(interleaved=False, catalog_size_a=len(DATA_A)):
    """A 48-block volume with two files; returns a mutable bytearray."""
    mddf = bytearray(512)
    mddf[0:2] = struct.pack(">h", 17)
    mddf[12:46] = pstr("TEST", 34)
    mddf[126:128] = struct.pack(">h", 512)
    mddf[136:148] = struct.pack(">iihh", BITMAP_PAGE, FS_PAGES, (FS_PAGES + 7) // 8, 1)
    mddf[186:190] = struct.pack(">i", FREE_PAGES)
    mddf[176:178] = struct.pack(">h", 2)
    mddf[148:156] = struct.pack(">ihh", SLIST_PAGE, 36, 1)
    mddf[156:162] = struct.pack(">hhh", FILE_A, 7, 36)
    mddf[276:278] = struct.pack(">h", 128)
    mddf[302:308] = struct.pack(">ih", ROOT_PAGE, 1)

    slist = bytearray(b"\xff" * 512)
    slist[FILE_A * 14:FILE_A * 14 + 14] = struct.pack(">iiih", HINT_A, 8, len(DATA_A), 1)
    slist[FILE_B * 14:FILE_B * 14 + 14] = struct.pack(">iiih", HINT_B, 10, len(DATA_B), 1)

    leaf = catalog_leaf([
        catalog_record("alpha.bin", FILE_A, catalog_size_a, 1024),
        catalog_record("Beta.Text", FILE_B, len(DATA_B), 1024),
    ])

    bitmap = bytearray(512)
    for page in USED_PAGES:
        bitmap[page >> 3] |= 1 << (page & 7)

    pages = {
        BITMAP_PAGE: (make_tag(2, BITMAP_PAGE), bytes(bitmap)),
        MDDF_PAGE: (make_tag(1, MDDF_PAGE), bytes(mddf)),
        SLIST_PAGE: (make_tag(3, SLIST_PAGE), bytes(slist)),
        HINT_A: (make_tag(-FILE_A, HINT_A), hint_page("alpha.bin", 2, [(8, 2)])),
        HINT_B: (make_tag(-FILE_B, HINT_B), hint_page("Beta.Text", 2, [(10, 1), (12, 1)])),
        8: (make_tag(FILE_A, 8, 0), DATA_A[:512]),
        9: (make_tag(FILE_A, 9, 1), DATA_A[512:].ljust(512, b"\0")),
        10: (make_tag(FILE_B, 10, 0), DATA_B[:512]),
        12: (make_tag(FILE_B, 12, 1), DATA_B[512:]),
    }
    for i in range(4):
        pages[ROOT_PAGE + i] = (make_tag(4, ROOT_PAGE + i, i), leaf[i * 512:(i + 1) * 512])

    image = bytearray(48 * lisafs.BLOCK_SIZE)
    for page, (tag, data) in pages.items():
        block = lisafs.interleave(22 + page) if interleaved else 2 + page
        image[block * lisafs.BLOCK_SIZE:(block + 1) * lisafs.BLOCK_SIZE] = tag + data
    return image


def block_offset(volume, page):
    return volume.page_block(page) * lisafs.BLOCK_SIZE


class TagTests(unittest.TestCase):
    def test_parse_fields(self):
        raw = bytes.fromhex("0000000000118200" "00322b" "9a" "0169" "000019" "ffffff")
        tag = lisafs.parse_tag(raw)
        self.assertEqual((tag.fileid, tag.dataused, tag.abspage), (17, 0x8200, 0x322B))
        self.assertEqual((tag.checksum, tag.relpage), (0x9A, 361))
        self.assertEqual((tag.fwdlink, tag.bkwdlink), (0x19, lisafs.NO_LINK))

    def test_hint_page_fileid_is_negative(self):
        self.assertEqual(lisafs.parse_tag(make_tag(-17, 206)).fileid, -17)

    def test_wrong_length_raises(self):
        with self.assertRaises(lisafs.LisaFSError):
            lisafs.parse_tag(b"\0" * 19)

    def test_interleave_round_trip(self):
        self.assertEqual(lisafs.interleave(38), 46)
        self.assertEqual(sorted(lisafs.interleave(b) for b in range(64)), list(range(64)))
        for block in range(64):
            self.assertEqual(lisafs.deinterleave(lisafs.interleave(block)), block)


class VolumeTests(unittest.TestCase):
    def check_volume(self, interleaved):
        volume = lisafs.Volume(bytes(build_image(interleaved)))
        self.assertEqual(volume.interleaved, interleaved)
        self.assertEqual(volume.volname, "TEST")
        files = volume.files()
        self.assertEqual([(f.fileid, f.name, f.size, f.blocks) for f in files],
                         [(FILE_A, "alpha.bin", 700, 2), (FILE_B, "Beta.Text", 1024, 2)])
        self.assertEqual(volume.read_file(files[0]), DATA_A)
        self.assertEqual(volume.read_file(files[1]), DATA_B)
        # Blocks before the MDDF are boot blocks; the MDDF itself is filesystem.
        boot_block = lisafs.interleave(21) if interleaved else 1
        self.assertEqual(volume.usage([boot_block, volume.page_block(MDDF_PAGE), volume.page_block(9)]),
                         {"boot": 1, "fs": 1, FILE_A: 1})

    def test_linear_image(self):
        self.check_volume(interleaved=False)

    def test_interleaved_image(self):
        self.check_volume(interleaved=True)

    def test_find_by_name_and_id(self):
        volume = lisafs.Volume(bytes(build_image()))
        self.assertEqual(volume.find("BETA.text").fileid, FILE_B)
        self.assertEqual(volume.find("5").name, "alpha.bin")
        with self.assertRaises(lisafs.LisaFSError):
            volume.find("missing.file")
        with self.assertRaises(lisafs.LisaFSError):
            volume.find("99")

    def test_bad_image_size_raises(self):
        for image in (b"", b"\0" * (lisafs.BLOCK_SIZE + 1), bytes(build_image())[:-1]):
            with self.assertRaises(lisafs.LisaFSError):
                lisafs.Volume(image)

    def test_missing_mddf_raises(self):
        with self.assertRaises(lisafs.LisaFSError):
            lisafs.Volume(b"\0" * (4 * lisafs.BLOCK_SIZE))

    def test_flat_catalog_version_raises(self):
        image = build_image()
        off = 2 * lisafs.BLOCK_SIZE + lisafs.TAG_SIZE
        image[off:off + 2] = struct.pack(">h", 15)
        with self.assertRaises(lisafs.LisaFSError):
            lisafs.Volume(bytes(image))

    def test_data_page_with_wrong_tag_raises(self):
        image = build_image()
        volume = lisafs.Volume(bytes(image))
        off = block_offset(volume, 9)
        image[off:off + lisafs.TAG_SIZE] = make_tag(FILE_B, 9, 1)
        volume = lisafs.Volume(bytes(image))
        with self.assertRaises(lisafs.LisaFSError):
            volume.read_file(volume.find("alpha.bin"))

    def test_hint_page_with_wrong_tag_raises(self):
        image = build_image()
        off = block_offset(lisafs.Volume(bytes(image)), HINT_A)
        image[off:off + lisafs.TAG_SIZE] = make_tag(-FILE_B, HINT_A)
        with self.assertRaises(lisafs.LisaFSError):
            lisafs.Volume(bytes(image)).files()

    def test_catalog_size_mismatch_raises(self):
        with self.assertRaises(lisafs.LisaFSError):
            lisafs.Volume(bytes(build_image(catalog_size_a=699))).files()

    def test_file_missing_from_catalog_raises(self):
        image = build_image()
        volume = lisafs.Volume(bytes(image))
        off = block_offset(volume, SLIST_PAGE) + lisafs.TAG_SIZE + 7 * 14
        image[off:off + 14] = struct.pack(">iiih", HINT_A, 8, 700, 1)
        with self.assertRaises(lisafs.LisaFSError):
            lisafs.Volume(bytes(image)).files()

    def test_ambiguous_block_order_raises(self):
        image = build_image()
        off = block_offset(lisafs.Volume(bytes(image)), SLIST_PAGE)
        image[off:off + lisafs.TAG_SIZE] = make_tag(4, SLIST_PAGE)
        with self.assertRaises(lisafs.LisaFSError):
            lisafs.Volume(bytes(image))


def xor_all(block):
    out = 0
    for byte in block:
        out ^= byte
    return out


class DeleteTests(unittest.TestCase):
    def deleted(self, name, interleaved=False):
        volume = lisafs.Volume(bytes(build_image(interleaved)))
        volume.delete_file(volume.find(name))
        return lisafs.Volume(bytes(volume.image))

    def check_delete(self, interleaved):
        volume = self.deleted("alpha.bin", interleaved)
        files = volume.files()                               # strict s-list/catalog cross-check
        self.assertEqual([(f.fileid, f.name) for f in files], [(FILE_B, "Beta.Text")])
        self.assertEqual(volume.read_file(files[0]), DATA_B)
        for page in (8, 9, HINT_A):
            self.assertFalse(volume.page_in_use(page))
            self.assertEqual(volume.page_tag(page).fileid, 0)
        mddf = volume.page_data(MDDF_PAGE)
        self.assertEqual(struct.unpack(">i", mddf[186:190])[0], FREE_PAGES + 3)
        self.assertEqual(struct.unpack(">h", mddf[176:178])[0], 1)
        self.assertEqual(struct.unpack(">h", mddf[158:160])[0], FILE_A)
        self.assertEqual(volume._sentry(FILE_A), (0, 0, 0, 2))

    def test_delete_linear(self):
        self.check_delete(False)

    def test_delete_interleaved(self):
        self.check_delete(True)

    def test_delete_last_record_in_node(self):
        volume = self.deleted("Beta.Text")
        self.assertEqual([f.name for f in volume.files()], ["alpha.bin"])
        self.assertEqual(volume.read_file(volume.files()[0]), DATA_A)

    def test_delete_only_record_raises(self):
        volume = self.deleted("alpha.bin")
        with self.assertRaises(lisafs.LisaFSError):
            volume.delete_file(volume.find("Beta.Text"))

    def test_deleted_name_is_gone(self):
        with self.assertRaises(lisafs.LisaFSError):
            self.deleted("alpha.bin").find("alpha.bin")


class ReplaceTests(unittest.TestCase):
    def replaced(self, name, contents, interleaved=False, min_pages=0):
        volume = lisafs.Volume(bytes(build_image(interleaved)))
        entry = volume.replace_file(volume.find(name), contents, min_pages)
        # Everything below re-reads the written image from scratch.
        return lisafs.Volume(bytes(volume.image)), entry

    def free_count(self, volume):
        return struct.unpack(">i", volume.page_data(MDDF_PAGE)[186:190])[0]

    def check_grow(self, interleaved):
        contents = bytes(range(251)) * 9                     # 2259 bytes, 5 pages
        volume, entry = self.replaced("alpha.bin", contents, interleaved)
        self.assertEqual((entry.size, entry.blocks, entry.extents), (2259, 5, ((14, 5),)))
        files = volume.files()                               # strict s-list/catalog cross-check
        self.assertEqual([(f.fileid, f.size, f.blocks) for f in files], [(FILE_A, 2259, 5), (FILE_B, 1024, 2)])
        self.assertEqual(volume.read_file(files[0]), contents)
        self.assertEqual(volume.read_file(files[1]), DATA_B)  # the other file is untouched
        self.assertEqual(self.free_count(volume), FREE_PAGES + 2 - 5)
        self.assertEqual([volume.page_in_use(p) for p in (8, 9)], [False, False])
        self.assertTrue(all(volume.page_in_use(p) for p in range(14, 19)))
        self.assertFalse(volume.page_in_use(19))

    def test_grow_linear(self):
        self.check_grow(interleaved=False)

    def test_grow_interleaved(self):
        self.check_grow(interleaved=True)

    def test_new_pages_are_tagged_linked_and_checksummed(self):
        volume, _ = self.replaced("alpha.bin", b"x" * 1100)   # 3 pages at 14..16
        tags = [volume.page_tag(p) for p in (14, 15, 16)]
        self.assertEqual([t.fileid for t in tags], [FILE_A] * 3)
        self.assertEqual([t.relpage for t in tags], [0, 1, 2])
        self.assertEqual([t.abspage for t in tags], [14, 15, 16])
        self.assertEqual([t.fwdlink for t in tags], [15, 16, lisafs.NO_LINK])
        self.assertEqual([t.bkwdlink for t in tags], [lisafs.NO_LINK, 14, 15])
        # Bit 15 = checksum present; low bits = bytes in use (last page is partial).
        self.assertEqual([t.dataused for t in tags], [0x8200, 0x8200, 0x8000 | (1100 - 1024)])
        for page in (14, 15, 16, MDDF_PAGE, SLIST_PAGE, HINT_A, BITMAP_PAGE, 8, 9):
            off = block_offset(volume, page)
            self.assertEqual(xor_all(volume.image[off:off + lisafs.BLOCK_SIZE]), 0, f"page {page}")

    def test_released_pages_no_longer_claim_the_file(self):
        volume, _ = self.replaced("alpha.bin", b"y" * 1100)
        for page in (8, 9):
            tag = volume.page_tag(page)
            self.assertEqual((tag.fileid, tag.abspage, tag.fwdlink), (0, page, lisafs.NO_LINK))

    def test_metadata_matches_the_new_extent(self):
        volume, _ = self.replaced("alpha.bin", b"z" * 1100)
        self.assertEqual(volume._sentry(FILE_A), (HINT_A, 14, 1100, 1))
        fmap = volume.page_data(HINT_A)[128:128 + 14]
        self.assertEqual(struct.unpack(">ihhih", fmap), (3, 9, 1, 14, 3))
        self.assertEqual(volume._catalog()[FILE_A], ("ALPHA.BIN", 1100, 3 * 512))

    def test_shrink_reuses_freed_space(self):
        volume, entry = self.replaced("Beta.Text", b"tiny")
        # Beta's pages 10 and 12 are released first, so first fit is page 10.
        self.assertEqual((entry.size, entry.blocks, entry.extents), (4, 1, ((10, 1),)))
        self.assertEqual(volume.read_file(volume.find("Beta.Text")), b"tiny")
        self.assertEqual(self.free_count(volume), FREE_PAGES + 1)
        self.assertFalse(volume.page_in_use(12))

    def test_min_pages_reserves_extra_allocation(self):
        volume, entry = self.replaced("alpha.bin", DATA_A, min_pages=6)
        self.assertEqual((entry.size, entry.blocks, entry.extents), (700, 6, ((14, 6),)))
        self.assertEqual(volume.read_file(volume.find("alpha.bin")), DATA_A)
        self.assertEqual(volume._catalog()[FILE_A], ("ALPHA.BIN", 700, 6 * 512))

    def test_empty_contents(self):
        volume, entry = self.replaced("alpha.bin", b"")
        self.assertEqual((entry.size, entry.blocks, entry.extents), (0, 0, ()))
        self.assertEqual(self.free_count(volume), FREE_PAGES + 2)

    def test_no_contiguous_space_raises_and_reports_it(self):
        volume = lisafs.Volume(bytes(build_image()))
        with self.assertRaisesRegex(lisafs.LisaFSError, "no contiguous run"):
            volume.replace_file(volume.find("alpha.bin"), b"q" * (13 * 512))

    def test_file_page_not_allocated_in_bitmap_raises(self):
        image = build_image()
        off = block_offset(lisafs.Volume(bytes(image)), BITMAP_PAGE) + lisafs.TAG_SIZE + 1
        image[off] &= ~1                                      # page 8 marked free
        volume = lisafs.Volume(bytes(image))
        with self.assertRaisesRegex(lisafs.LisaFSError, "not marked allocated"):
            volume.replace_file(volume.find("alpha.bin"), b"data")

    def test_patch_spanning_two_pages(self):
        volume = lisafs.Volume(bytes(build_image()))
        volume._patch_span(ROOT_PAGE, 510, b"ABCD")
        self.assertEqual(volume.page_data(ROOT_PAGE)[510:], b"AB")
        self.assertEqual(volume.page_data(ROOT_PAGE + 1)[:2], b"CD")

    def test_seal_block(self):
        block = make_tag(FILE_A, 8) + bytes(range(256)) * 2
        sealed = lisafs.seal_block(block)
        self.assertEqual(xor_all(sealed), 0)
        self.assertEqual(sealed[:11] + sealed[12:], block[:11] + block[12:])
        unchecked = bytearray(block)
        unchecked[6] = 0x02                                   # no checksum flag
        self.assertEqual(lisafs.seal_block(bytes(unchecked)), bytes(unchecked))
        with self.assertRaises(lisafs.LisaFSError):
            lisafs.seal_block(block[:-1])


def cdd_entry(name, driver_id, devtype, connectors=(), attachments=("lisaparallel",)):
    info = struct.pack(">hiBBBBh3hBBiihh", 5, driver_id, 1, 0, 0, devtype, 0, 0, 0, 0, 0, 0, 30, 8,
                       len(attachments), len(connectors))
    return (pstr(name, 34) + struct.pack(">h", 3) + info
            + b"".join(pstr(s, 34) for s in attachments + tuple(connectors)))


class CddTests(unittest.TestCase):
    def test_decode(self):
        raw = (struct.pack(">hh", 5, 2) + cdd_entry("Profile", 35, 0)
               + cdd_entry("2 Port Card", 34, 4, connectors=("a", "b")))
        profile, card = lisafs.parse_cdd(raw.ljust(1024, b"\0"))
        self.assertEqual((profile.driver_id, profile.name, profile.blockstructured), (35, "Profile", True))
        self.assertEqual((profile.fs_start_block, profile.start_block, profile.bootable), (30, 8, True))
        self.assertEqual((card.driver_id, card.devicetype, card.blockstructured), (34, "non_io", False))
        self.assertEqual((card.attachments, card.connectors), (("lisaparallel",), ("a", "b")))

    def test_empty(self):
        self.assertEqual(lisafs.parse_cdd(struct.pack(">hh", 5, 0)), [])

    def test_bad_version_raises(self):
        with self.assertRaises(lisafs.LisaFSError):
            lisafs.parse_cdd(struct.pack(">hh", 4, 0))

    def test_truncated_raises(self):
        raw = struct.pack(">hh", 5, 2) + cdd_entry("Profile", 35, 0)
        with self.assertRaises(lisafs.LisaFSError):
            lisafs.parse_cdd(raw)


def make_object(code, data_size=0x120, entry=6, segments=1, with_version=True, size_unpacked=None):
    """An executable object file with one CodeBlock, as Apple's linker lays it out."""
    mem_loc = 0x220000
    blocks = b""
    if with_version:
        blocks += b"\x99\0\0\x1c" + bytes(24)
    code_block_size = 8 + len(code)
    executable = (struct.pack(">iiiiiiiiii", 0x00F80100, 0x1C, data_size, 0, 0x100, 0x100, 0x2800,
                              0x20000, 0x1000, 0x20000)
                  + struct.pack(">h", segments)
                  + struct.pack(">iHHi", 0, 0, code_block_size if size_unpacked is None else size_unpacked,
                                mem_loc)
                  + struct.pack(">hHi", 1, 0x4EF9, mem_loc + 8 + entry) + bytes.fromhex("22582f084ed1"))
    blocks += b"\x98" + (4 + len(executable)).to_bytes(3, "big") + executable
    blocks += b"\x80\0\0\x18" + b"MainProg        " + bytes(4)
    blocks += b"\x84\0\0\x0c" + bytes(8)
    blocks += b"\x85" + code_block_size.to_bytes(3, "big") + struct.pack(">i", mem_loc) + code
    blocks += b"\x81\0\0\x08" + struct.pack(">i", len(code)) + b"\0\0\0\x04"
    return blocks


BOOT_CODE = (bytes.fromhex("4efa0016aaaa0850") + bytes(8) + bytes(range(256)) * 6)[:1300]
FS_BLOCK0 = 14      # with the MDDF at logical block 22, the volume starts at block 8


def add_boot_block(image, fs_block0=FS_BLOCK0, volume=36):
    """Give an interleaved test image the boot block PWBT left on a real disk."""
    data = bytearray(512)
    data[0:8] = bytes.fromhex("4efa0016aaaa0850")
    data[14:16] = struct.pack(">H", fs_block0)
    tag = struct.pack(">HHhH", 0, volume, 0xAAAA - 0x10000, 0x8200) + b"\xff\xff\xff\0\0\0" + b"\xff" * 6
    image[0:lisafs.BLOCK_SIZE] = lisafs.seal_block(tag + bytes(data))
    return image


class BootTests(unittest.TestCase):
    def setUp(self):
        self.volume = lisafs.Volume(bytes(add_boot_block(build_image(interleaved=True))))

    def logical(self, n):
        block = lisafs.interleave(n)
        return self.volume.block_tag(block), self.volume.block_data(block)

    def test_parse_object(self):
        program = lisafs.parse_boot_object(make_object(BOOT_CODE))
        self.assertEqual((program.code, program.data_size, program.entry), (BOOT_CODE, 0x120, 6))
        self.assertEqual(lisafs.parse_boot_object(make_object(BOOT_CODE, with_version=False)).entry, 6)

    def test_parse_object_errors(self):
        for bad, message in (
            (b"\x85\0\0\x08" + bytes(4), "not executable"),
            (make_object(BOOT_CODE, segments=2), "one segment"),
            (make_object(BOOT_CODE, size_unpacked=40), "segment table says 40"),
            (make_object(BOOT_CODE, entry=5000), "outside"),
            (make_object(BOOT_CODE, data_size=0x8000), "16-bit"),
            (make_object(BOOT_CODE)[:60], "bad block size"),
        ):
            with self.assertRaisesRegex(lisafs.LisaFSError, message):
                lisafs.parse_boot_object(bad)

    def test_layout_comes_from_the_boot_block(self):
        self.assertEqual(self.volume.boot_layout(), (8, FS_BLOCK0))

    def test_write_places_code_as_pwbt_does(self):
        used = self.volume.write_boot_blocks(lisafs.parse_boot_object(make_object(BOOT_CODE)))
        self.assertEqual(used, 3)
        # Block 0 of the device, then the blocks after the mount table (9, 10, ...).
        code = b"".join(self.logical(n)[1] for n in (0, 9, 10))
        self.assertEqual(code[:8], BOOT_CODE[:8])
        self.assertEqual(struct.unpack(">HHHH", code[8:16]), (0x120, len(BOOT_CODE), 6, FS_BLOCK0))
        self.assertEqual(code[16:len(BOOT_CODE)], BOOT_CODE[16:])
        self.assertEqual(code[len(BOOT_CODE):], bytes(3 * 512 - len(BOOT_CODE)))
        for rel, n in enumerate([0] + list(range(9, 8 + FS_BLOCK0 - 1))):
            tag, data = self.logical(n)
            self.assertEqual(tag.fileid & 0xFFFF, 0xAAAA if rel == 0 else 0xBBBB)
            self.assertEqual((tag.volume, tag.relpage, tag.abspage, tag.fwdlink, tag.dataused),
                             (36, rel, 0xFFFFFF, 0xFFFFFF, 0x8200))
            raw = self.volume.image[lisafs.interleave(n) * lisafs.BLOCK_SIZE:][:lisafs.BLOCK_SIZE]
            self.assertEqual(xor_all(raw), 0)
            if rel >= 3:
                self.assertEqual(data, bytes(512))
        # The mount-table block and the filesystem are untouched.
        self.assertEqual(self.logical(8)[1], bytes(512))
        self.assertEqual([f.name for f in self.volume.files()], ["alpha.bin", "Beta.Text"])

    def test_code_too_big_raises(self):
        big = (BOOT_CODE * 6)[:13 * 512 + 2]
        with self.assertRaisesRegex(lisafs.LisaFSError, "13 boot blocks hold 6656"):
            self.volume.write_boot_blocks(lisafs.parse_boot_object(make_object(big)))
        exact = (BOOT_CODE * 6)[:13 * 512]
        self.assertEqual(self.volume.write_boot_blocks(lisafs.parse_boot_object(make_object(exact))), 13)

    def test_code_without_boot_header_raises(self):
        with self.assertRaisesRegex(lisafs.LisaFSError, "boot block header"):
            self.volume.write_boot_blocks(lisafs.parse_boot_object(make_object(bytes(600))))

    def test_disk_without_boot_block_raises(self):
        volume = lisafs.Volume(bytes(build_image(interleaved=True)))
        with self.assertRaisesRegex(lisafs.LisaFSError, "not a boot block"):
            volume.write_boot_blocks(lisafs.parse_boot_object(make_object(BOOT_CODE)))

    def test_inconsistent_boot_block_raises(self):
        volume = lisafs.Volume(bytes(add_boot_block(build_image(interleaved=True), fs_block0=40)))
        with self.assertRaisesRegex(lisafs.LisaFSError, "does not fit"):
            volume.boot_layout()


class CliTests(unittest.TestCase):
    def setUp(self):
        os.makedirs(SCRATCH, exist_ok=True)
        self.tmp = tempfile.TemporaryDirectory(dir=SCRATCH)
        self.addCleanup(self.tmp.cleanup)
        self.image = os.path.join(self.tmp.name, "test.image")
        with open(self.image, "wb") as f:
            f.write(build_image(interleaved=True))

    def run_cli(self, *args):
        out, err = io.StringIO(), io.StringIO()
        with redirect_stdout(out), redirect_stderr(err):
            code = lisafs.main(["lisafs.py", *args])
        return code, out.getvalue(), err.getvalue()

    def test_ls(self):
        code, out, _ = self.run_cli("ls", self.image)
        self.assertEqual(code, 0)
        self.assertEqual([line.split() for line in out.splitlines()],
                         [["5", "700", "2", "alpha.bin"], ["6", "1024", "2", "Beta.Text"]])

    def test_extract(self):
        dest = os.path.join(self.tmp.name, "out.bin")
        code, _, _ = self.run_cli("extract", self.image, "ALPHA.BIN", dest)
        self.assertEqual(code, 0)
        with open(dest, "rb") as f:
            self.assertEqual(f.read(), DATA_A)

    def test_replace_writes_a_copy(self):
        new = os.path.join(self.tmp.name, "new.bin")
        out = os.path.join(self.tmp.name, "out.image")
        with open(new, "wb") as f:
            f.write(b"N" * 1500)
        with open(self.image, "rb") as f:
            before = f.read()
        code, _, err = self.run_cli("replace", self.image, "alpha.bin", new, out)
        self.assertEqual(code, 0, err)
        with open(self.image, "rb") as f:
            self.assertEqual(f.read(), before)                # the source image is never modified
        dest = os.path.join(self.tmp.name, "back.bin")
        self.assertEqual(self.run_cli("extract", out, "alpha.bin", dest)[0], 0)
        with open(dest, "rb") as f:
            self.assertEqual(f.read(), b"N" * 1500)
        code, listing, _ = self.run_cli("ls", out)
        self.assertEqual([line.split() for line in listing.splitlines()],
                         [["5", "1500", "3", "alpha.bin"], ["6", "1024", "2", "Beta.Text"]])

    def test_replace_min_pages_argument(self):
        new = os.path.join(self.tmp.name, "new.bin")
        out = os.path.join(self.tmp.name, "out.image")
        with open(new, "wb") as f:
            f.write(b"N")
        self.assertEqual(self.run_cli("replace", self.image, "5", new, out, "4")[0], 0)
        self.assertEqual(self.run_cli("ls", out)[1].splitlines()[0].split(), ["5", "1", "4", "alpha.bin"])
        self.assertEqual(self.run_cli("replace", self.image, "5", new, out, "many")[0], 1)

    def test_replace_refuses_to_overwrite_the_source(self):
        new = os.path.join(self.tmp.name, "new.bin")
        with open(new, "wb") as f:
            f.write(b"N")
        code, _, err = self.run_cli("replace", self.image, "alpha.bin", new, self.image)
        self.assertEqual(code, 1)
        self.assertIn("refusing to overwrite", err)

    def test_usage_command(self):
        volume = lisafs.Volume(bytes(build_image(interleaved=True)))
        trace = os.path.join(self.tmp.name, "blocks")
        blocks = [lisafs.interleave(3), volume.page_block(MDDF_PAGE), volume.page_block(8),
                  volume.page_block(8), volume.page_block(12)]
        with open(trace, "w") as f:
            f.write("".join(f"{b}\n" for b in blocks))
        code, out, _ = self.run_cli("usage", self.image, trace)
        self.assertEqual(code, 0)
        self.assertEqual([line.split() for line in out.splitlines()],
                         [["boot", "1", "blocks", "read"], ["fs", "1", "blocks", "read"],
                          ["5", "1", "of", "2", "pages", "700", "alpha.bin"],
                          ["6", "1", "of", "2", "pages", "1024", "Beta.Text"]])

    def test_bootwrite_writes_a_copy(self):
        with open(self.image, "wb") as f:
            f.write(add_boot_block(build_image(interleaved=True)))
        with open(self.image, "rb") as f:
            before = f.read()
        obj = os.path.join(self.tmp.name, "system.bt_Test")
        with open(obj, "wb") as f:
            f.write(make_object(BOOT_CODE))
        out = os.path.join(self.tmp.name, "out.image")
        code, _, err = self.run_cli("bootwrite", self.image, obj, out)
        self.assertEqual(code, 0)
        self.assertIn("1300 bytes of code in 3 blocks", err)
        with open(self.image, "rb") as f:
            self.assertEqual(f.read(), before)
        with open(out, "rb") as f:
            volume = lisafs.Volume(f.read())
        self.assertEqual(volume.block_data(lisafs.interleave(9)), BOOT_CODE[512:1024])
        self.assertEqual(self.run_cli("bootwrite", self.image, obj, self.image)[0], 1)

    def test_usage_rejects_bad_trace(self):
        trace = os.path.join(self.tmp.name, "blocks")
        with open(trace, "w") as f:
            f.write("12\nxyz\n")
        code, _, err = self.run_cli("usage", self.image, trace)
        self.assertEqual(code, 1)
        self.assertIn("one decimal block number", err)
        with open(trace, "w") as f:
            f.write("99999\n")
        self.assertEqual(self.run_cli("usage", self.image, trace)[0], 1)

    def test_errors_exit_non_zero(self):
        bad = os.path.join(self.tmp.name, "bad.image")
        with open(bad, "wb") as f:
            f.write(b"\0" * 100)
        code, _, err = self.run_cli("ls", bad)
        self.assertEqual(code, 1)
        self.assertIn("not a positive multiple", err)
        self.assertEqual(self.run_cli("extract", self.image, "nope", os.path.join(self.tmp.name, "x"))[0], 1)
        self.assertFalse(os.path.exists(os.path.join(self.tmp.name, "x")))
        self.assertEqual(self.run_cli("bogus")[0], 2)


if __name__ == "__main__":
    unittest.main()
