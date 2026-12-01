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
import make_substituted_image as msi  # noqa: E402
from test_lisafs import BOOT_CODE, DATA_B, SCRATCH, add_boot_block, build_image, make_object  # noqa: E402
from test_lisaobj import LIB_FILE, make_directory, make_library  # noqa: E402

NEW_ALPHA = b"ours" * 200


class SubstituteTests(unittest.TestCase):
    def setUp(self):
        os.makedirs(SCRATCH, exist_ok=True)
        self.tmp = tempfile.TemporaryDirectory(dir=SCRATCH)
        self.addCleanup(self.tmp.cleanup)
        self.build = os.path.join(self.tmp.name, "build")
        self.image = bytes(add_boot_block(build_image(interleaved=True)))
        self.put("ALPHA.REAL", "alpha.bin", NEW_ALPHA)
        self.put("BOOT.REAL", "system.bt_Test", make_object(BOOT_CODE))

    def put(self, target, name, contents):
        os.makedirs(os.path.join(self.build, target), exist_ok=True)
        with open(os.path.join(self.build, target, name), "wb") as f:
            f.write(contents)

    def substitute(self, substitutions=(("alpha.bin", "ALPHA.REAL"),), libraries=()):
        return msi.substitute(self.image, self.build, list(substitutions), ("system.bt_Test", "BOOT.REAL"),
                              libraries=libraries)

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
        with self.assertRaisesRegex(lisafs.LisaFSError, "MISSING.REAL was not built"):
            self.substitute([("alpha.bin", "MISSING.REAL")])
        os.remove(os.path.join(self.build, "BOOT.REAL", "system.bt_Test"))
        with self.assertRaisesRegex(lisafs.LisaFSError, "BOOT.REAL was not built"):
            self.substitute()

    def test_file_not_on_the_disk_is_an_error(self):
        self.put("GHOST.REAL", "ghost.bin", b"x")
        with self.assertRaisesRegex(lisafs.LisaFSError, "no file named"):
            self.substitute([("ghost.bin", "GHOST.REAL")])

    def with_directory(self):
        """The test volume with Beta.Text holding a stale intrinsic directory."""
        volume = lisafs.Volume(self.image)
        volume.replace_file(volume.find("Beta.Text"), make_directory().emit())
        self.image = bytes(volume.image)

    def test_library_is_installed_in_the_directory(self):
        self.with_directory()
        library = make_library()
        self.put("LIB.REAL", "alpha.bin", library.emit())
        image, rows = msi.substitute(self.image, self.build, [], ("system.bt_Test", "BOOT.REAL"),
                                     libraries=[("alpha.bin", "LIB.REAL", "TESTLIB.OBJ")],
                                     directory="Beta.Text")
        volume = lisafs.Volume(image)
        self.assertEqual(volume.read_file(volume.find("alpha.bin")), library.emit())
        directory = lisaobj.parse(volume.read_file(volume.find("Beta.Text")))
        mine = [e for e in directory.only(lisaobj.SegLocation).entries if e.file_number == LIB_FILE]
        self.assertEqual(mine, library.only(lisaobj.SegLocation).entries)
        self.assertEqual([r[:2] for r in rows],
                         [("(boot blocks)", "ours"), ("alpha.bin", "ours"), ("Beta.Text", "updated")])
        self.assertIn("updated: 1 files", msi.format_report(rows))

    def test_library_must_keep_the_entry_addresses(self):
        def library(loc):
            return lisaobj.ObjFile([lisaobj.EntryPoint("%_NEW", "%_NEW", loc)]).emit()
        msi.check_entries_kept("x", library(0x220008), library(0x220008))
        with self.assertRaisesRegex(lisafs.LisaFSError, "1 entry points .* %_NEW"):
            msi.check_entries_kept("x", library(0x220008), library(0x22000C))
        with self.assertRaisesRegex(lisafs.LisaFSError, "1 entry points"):
            msi.check_entries_kept("x", library(0x220008), lisaobj.ObjFile([]).emit())

    def test_library_the_directory_does_not_list_is_an_error(self):
        self.with_directory()
        self.put("LIB.REAL", "alpha.bin", make_library().emit())
        with self.assertRaisesRegex(lisafs.LisaFSError, "cannot install alpha.bin in Beta.Text"):
            msi.substitute(self.image, self.build, [], ("system.bt_Test", "BOOT.REAL"),
                           libraries=[("alpha.bin", "LIB.REAL", "NOSUCH.OBJ")], directory="Beta.Text")
        with self.assertRaisesRegex(lisafs.LisaFSError, "GONE.REAL was not built"):
            msi.substitute(self.image, self.build, [], ("system.bt_Test", "BOOT.REAL"),
                           libraries=[("alpha.bin", "GONE.REAL", "TESTLIB.OBJ")], directory="Beta.Text")

    def test_cli_refuses_to_overwrite_the_reference(self):
        ref = os.path.join(self.tmp.name, "ref.image")
        with open(ref, "wb") as f:
            f.write(self.image)
        with redirect_stderr(io.StringIO()) as err:
            self.assertEqual(msi.main(["x", ref, self.build, ref]), 1)
            self.assertEqual(msi.main(["x", ref]), 2)
        self.assertIn("refusing to overwrite", err.getvalue())
        with open(ref, "rb") as f:
            self.assertEqual(f.read(), self.image)


if __name__ == "__main__":
    unittest.main()
