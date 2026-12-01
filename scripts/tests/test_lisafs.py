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

    pages = {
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
