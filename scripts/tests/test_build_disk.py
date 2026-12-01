import io
import os
import sys
import tempfile
import unittest
from contextlib import redirect_stderr

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), ".."))
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))

import lisafs  # noqa: E402
import lisaobj  # noqa: E402
import build_disk as msi  # noqa: E402
from test_lisafs import BOOT_CODE, DATA_B, SCRATCH, add_boot_block, build_image, make_object  # noqa: E402
from test_lisaobj import LIB_FILE, LIB_UNITS, make_directory, make_library  # noqa: E402

NEW_ALPHA = b"ours" * 200


class SubstituteTests(unittest.TestCase):
    def setUp(self):
        os.makedirs(SCRATCH, exist_ok=True)
        self.tmp = tempfile.TemporaryDirectory(dir=SCRATCH)
        self.addCleanup(self.tmp.cleanup)
        self.build = os.path.join(self.tmp.name, "build")
        self.image = bytes(add_boot_block(build_image(interleaved=True)))
        self.put("ALPHA", "alpha.bin", NEW_ALPHA)
        self.put("BOOT", "system.bt_Test", make_object(BOOT_CODE))

    def put(self, target, name, contents):
        os.makedirs(os.path.join(self.build, target), exist_ok=True)
        with open(os.path.join(self.build, target, name), "wb") as f:
            f.write(contents)

    def substitute(self, substitutions=(("alpha.bin", "ALPHA"),), libraries=(), left_out=()):
        return msi.substitute(self.image, self.build, list(substitutions), ("system.bt_Test", "BOOT"),
                              libraries=libraries, left_out=left_out)

    def test_files_and_boot_blocks_are_replaced(self):
        image, rows = self.substitute()
        volume = lisafs.Volume(image)
        self.assertEqual(volume.read_file(volume.find("alpha.bin")), NEW_ALPHA)
        self.assertEqual(volume.read_file(volume.find("Beta.Text")), DATA_B)
        self.assertEqual(volume.block_data(lisafs.interleave(9)), BOOT_CODE[512:1024])
        self.assertEqual(rows, [("(boot blocks)", "ours", None, len(BOOT_CODE)),
                                ("alpha.bin", "ours", 700, len(NEW_ALPHA)),
                                ("Beta.Text", "Apple's", 1024, 1024)])

    def test_report_counts_files_and_bytes(self):
        report = msi.format_report(self.substitute()[1])
        self.assertIn("ours: 1 files, 800 bytes (plus the boot blocks)", report)
        self.assertIn("Apple's: 1 files, 1024 bytes", report)
        self.assertIn("alpha.bin (Apple's was 700)", report)

    def test_target_that_was_not_built_is_an_error(self):
        with self.assertRaisesRegex(lisafs.LisaFSError, "MISSING was not built"):
            self.substitute([("alpha.bin", "MISSING")])
        os.remove(os.path.join(self.build, "BOOT", "system.bt_Test"))
        with self.assertRaisesRegex(lisafs.LisaFSError, "BOOT was not built"):
            self.substitute()

    def test_file_not_on_the_disk_is_an_error(self):
        self.put("GHOST", "ghost.bin", b"x")
        with self.assertRaisesRegex(lisafs.LisaFSError, "no file named"):
            self.substitute([("ghost.bin", "GHOST")])

    def with_directory(self):
        """The test volume with Beta.Text holding a stale intrinsic directory."""
        volume = lisafs.Volume(self.image)
        volume.replace_file(volume.find("Beta.Text"), make_directory().emit())
        self.image = bytes(volume.image)

    def test_library_is_installed_in_the_directory(self):
        self.with_directory()
        library = make_library()
        self.put("LIB", "alpha.bin", library.emit())
        image, rows = msi.substitute(self.image, self.build, [], ("system.bt_Test", "BOOT"),
                                     libraries=[("alpha.bin", "LIB", "TESTLIB.OBJ", msi.WHOLE)],
                                     directory="Beta.Text", left_out=[])
        volume = lisafs.Volume(image)
        self.assertEqual(volume.read_file(volume.find("alpha.bin")), library.emit())
        directory = lisaobj.parse(volume.read_file(volume.find("Beta.Text")))
        mine = [e for e in directory.only(lisaobj.SegLocation).entries if e.file_number == LIB_FILE]
        self.assertEqual(mine, library.only(lisaobj.SegLocation).entries)
        self.assertEqual([r[:2] for r in rows],
                         [("(boot blocks)", "ours"), ("alpha.bin", "ours"), ("Beta.Text", "updated")])
        self.assertIn("updated: 1 files", msi.format_report(rows))

    def test_our_segments_go_into_apples_library(self):
        """A library that is partly ours: Apple's file on the disk gets our segments' code."""
        apple = make_library()
        ours = make_library(segments=[("segone", 96, 0xC00000, b"\x4e\xfa\x00\x02\x70\x01\x4e\x75")])
        volume = lisafs.Volume(self.image)
        volume.replace_file(volume.find("alpha.bin"), apple.emit())
        volume.replace_file(volume.find("Beta.Text"), make_directory().emit())
        self.image = bytes(volume.image)
        self.put("LIB", "alpha.bin", ours.emit())
        with self.assertRaisesRegex(lisafs.LisaFSError, "LIB was not built: .*alpha.bin.relink is missing"):
            msi.substitute(self.image, self.build, [], ("system.bt_Test", "BOOT"),
                           libraries=[("alpha.bin", "LIB", "TESTLIB.OBJ", msi.SEGMENTS)],
                           directory="Beta.Text", left_out=[])
        self.put("LIB", "alpha.bin.relink", b"")
        image, rows = msi.substitute(self.image, self.build, [], ("system.bt_Test", "BOOT"),
                                     libraries=[("alpha.bin", "LIB", "TESTLIB.OBJ", msi.SEGMENTS)],
                                     directory="Beta.Text", left_out=[])
        volume = lisafs.Volume(image)
        merged = lisaobj.parse(volume.read_file(volume.find("alpha.bin")))
        codes = {s.name.rstrip(): s.code for s in lisaobj.code_segments(merged)}
        self.assertEqual(codes["SegOne"], apple.of_type(lisaobj.CodeBlock)[0].code)
        self.assertEqual(codes["segone"], ours.of_type(lisaobj.CodeBlock)[0].code)
        directory = lisaobj.parse(volume.read_file(volume.find("Beta.Text")))
        mine = [e for e in directory.only(lisaobj.SegLocation).entries if e.file_number == LIB_FILE]
        self.assertEqual(mine, merged.only(lisaobj.SegLocation).entries)
        self.assertEqual([r[:2] for r in rows], [("(boot blocks)", "ours"),
                                                 ("alpha.bin (segments segone)", "partly ours"),
                                                 ("Beta.Text", "updated")])
        report = msi.format_report(rows)
        self.assertIn("partly ours: 1 files", report)
        self.assertNotIn("ours: 1 files", report.replace("partly ours: 1 files", ""))

    def test_segments_that_cannot_replace_apples_are_an_error(self):
        self.with_directory()
        volume = lisafs.Volume(self.image)
        volume.replace_file(volume.find("alpha.bin"), make_library().emit())
        self.image = bytes(volume.image)
        self.put("LIB", "alpha.bin", make_library(segments=[("NOSUCH", 96, 0xC00000, b"\x4e\x75")]).emit())
        self.put("LIB", "alpha.bin.relink", b"not a table\n")
        with self.assertRaisesRegex(lisafs.LisaFSError, "cannot put our segments into alpha.bin: relink table line 1"):
            msi.substitute(self.image, self.build, [], ("system.bt_Test", "BOOT"),
                           libraries=[("alpha.bin", "LIB", "TESTLIB.OBJ", msi.SEGMENTS)],
                           directory="Beta.Text", left_out=[])
        self.put("LIB", "alpha.bin.relink", b"")
        with self.assertRaisesRegex(lisafs.LisaFSError, "cannot put our segments into alpha.bin: segment 'NOSUCH'"):
            msi.substitute(self.image, self.build, [], ("system.bt_Test", "BOOT"),
                           libraries=[("alpha.bin", "LIB", "TESTLIB.OBJ", msi.SEGMENTS)],
                           directory="Beta.Text", left_out=[])

    def test_library_must_keep_the_entry_addresses(self):
        def library(loc):
            return lisaobj.ObjFile([lisaobj.EntryPoint("%_NEW", "%_NEW", loc)]).emit()
        msi.check_entries_kept("x", library(0x220008), library(0x220008))
        with self.assertRaisesRegex(lisafs.LisaFSError, "1 entry points .* %_NEW"):
            msi.check_entries_kept("x", library(0x220008), library(0x22000C))
        with self.assertRaisesRegex(lisafs.LisaFSError, "1 entry points"):
            msi.check_entries_kept("x", library(0x220008), lisaobj.ObjFile([]).emit())

    def test_library_must_keep_the_unit_data_sizes(self):
        def library(size, name="UNITA"):
            return lisaobj.ObjFile([lisaobj.UnitBlock(name, 0, 0, 0, size, 0, b"interface\r")]).emit()
        msi.check_unit_data_kept("x", library(0x222), library(0x222))
        with self.assertRaisesRegex(lisafs.LisaFSError, r"1 units .* UNITA \(546, was 544\)"):
            msi.check_unit_data_kept("x", library(0x220), library(0x222))
        with self.assertRaisesRegex(lisafs.LisaFSError, r"UNITA \(missing, was 544\)"):
            msi.check_unit_data_kept("x", library(0x220), library(0x220, "UNITB"))
        with self.assertRaisesRegex(lisafs.LisaFSError, "x: "):
            msi.check_unit_data_kept("x", library(0x220), b"\x7f not an object file")

    def test_whole_library_with_other_unit_data_is_refused(self):
        self.with_directory()
        volume = lisafs.Volume(self.image)
        volume.replace_file(volume.find("alpha.bin"), make_library().emit())
        self.image = bytes(volume.image)
        units = [(name, number, kind, size + 2) for name, number, kind, size in LIB_UNITS]
        self.put("LIB", "alpha.bin", make_library(units=units).emit())
        with self.assertRaisesRegex(lisafs.LisaFSError, "alpha.bin: 2 units of the file on the disk"):
            msi.substitute(self.image, self.build, [], ("system.bt_Test", "BOOT"),
                           libraries=[("alpha.bin", "LIB", "TESTLIB.OBJ", msi.WHOLE)],
                           directory="Beta.Text", left_out=[])

    def test_library_the_directory_does_not_list_is_an_error(self):
        self.with_directory()
        self.put("LIB", "alpha.bin", make_library().emit())
        with self.assertRaisesRegex(lisafs.LisaFSError, "cannot install alpha.bin in Beta.Text"):
            msi.substitute(self.image, self.build, [], ("system.bt_Test", "BOOT"),
                           libraries=[("alpha.bin", "LIB", "NOSUCH.OBJ", msi.WHOLE)], directory="Beta.Text", left_out=[])
        with self.assertRaisesRegex(lisafs.LisaFSError, "GONE was not built"):
            msi.substitute(self.image, self.build, [], ("system.bt_Test", "BOOT"),
                           libraries=[("alpha.bin", "GONE", "TESTLIB.OBJ", msi.WHOLE)], directory="Beta.Text", left_out=[])

    def test_left_out_files_are_deleted_and_reported(self):
        image, rows = self.substitute(left_out=["Beta.Text"])
        volume = lisafs.Volume(image)
        with self.assertRaisesRegex(lisafs.LisaFSError, "no file named"):
            volume.find("Beta.Text")
        self.assertEqual(volume.read_file(volume.find("alpha.bin")), NEW_ALPHA)
        self.assertEqual(rows[-1], ("Beta.Text", "left out", 1024, 0))
        report = msi.format_report(rows)
        self.assertIn("left out: 1 files, 1024 bytes", report)
        self.assertIn("Apple's: 0 files, 0 bytes", report)

    def test_file_to_leave_out_must_be_on_the_disk(self):
        with self.assertRaisesRegex(lisafs.LisaFSError, "no file named"):
            self.substitute(left_out=["system.debug"])

    def test_report_omits_left_out_when_nothing_was(self):
        self.assertNotIn("left out", msi.format_report(self.substitute()[1]))

    def test_no_apple_library_is_needed_today(self):
        """Our programs link against libraries we build: nothing is extracted from the disk."""
        out = os.path.join(self.tmp.name, "none")
        self.assertEqual(msi.APPLE_LIBRARIES, [])
        self.assertEqual(msi.extract_libraries(self.image, out), [])
        self.assertEqual(os.listdir(out), [])
        self.assertEqual([mode for _file, _target, _name, mode in msi.LIBRARIES], [msi.WHOLE, msi.WHOLE])

    def test_libraries_are_extracted_with_their_entry_tables(self):
        volume = lisafs.Volume(self.image)
        library = lisaobj.ObjFile([
            lisaobj.VersionCtrl(),
            lisaobj.SegLocation([("SegOne", 17, 0, 0, 1, 3, 0x100, 0, 20)]),
            lisaobj.UnitTable(9, [("UNITA", 5, 1), ("OTHER", 9, 1)]),
            lisaobj.UnitBlock("UNITA", 0, 0, 0, 0x4E, lisaobj.UNIT_INTRINSIC, b""),
            lisaobj.EntryPoint("%_NEW", "%_NEW", 0x220008),
        ]).emit()
        volume.replace_file(volume.find("alpha.bin"), library)
        out = os.path.join(self.tmp.name, "libs")
        written = msi.extract_libraries(bytes(volume.image), out, [("alpha.bin", "TESTLIB")])
        self.assertEqual(written, [os.path.join(out, "alpha.bin"), os.path.join(out, "TESTLIB.entries")])
        with open(written[0], "rb") as f:
            self.assertEqual(f.read(), library)
        with open(written[1]) as f:
            self.assertEqual(f.read(), "U UNITA 5 1 78\nS SegOne 17\nE %_NEW 220008\n")

    def test_library_that_is_not_an_object_file_is_an_error(self):
        with self.assertRaisesRegex(lisafs.LisaFSError, "Beta.Text"):
            msi.extract_libraries(self.image, os.path.join(self.tmp.name, "libs"), [("Beta.Text", "X")])
        with self.assertRaisesRegex(lisafs.LisaFSError, "no file named"):
            msi.extract_libraries(self.image, os.path.join(self.tmp.name, "libs"), [("nosuch.obj", "X")])

    def test_cli_refuses_to_overwrite_the_reference(self):
        ref = os.path.join(self.tmp.name, "ref.image")
        with open(ref, "wb") as f:
            f.write(self.image)
        with redirect_stderr(io.StringIO()) as err:
            self.assertEqual(msi.main(["x", "image", ref, self.build, ref]), 1)
            self.assertEqual(msi.main(["x", "image", ref]), 2)
            self.assertEqual(msi.main(["x", ref, self.build, ref]), 2)
        self.assertIn("refusing to overwrite", err.getvalue())
        with open(ref, "rb") as f:
            self.assertEqual(f.read(), self.image)


if __name__ == "__main__":
    unittest.main()
