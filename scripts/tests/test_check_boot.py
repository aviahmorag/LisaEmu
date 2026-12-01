import hashlib
import io
import os
import sys
import tempfile
import unittest
from contextlib import redirect_stderr, redirect_stdout

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), ".."))

import check_boot  # noqa: E402
import lisaobj  # noqa: E402

SCRATCH = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "..", ".claude-tmp", "tests")


def code(seed: int, size: int) -> bytes:
    """Reproducible bytes with no repeats, so every sample window is distinctive."""
    out = b""
    block = 0
    while len(out) < size:
        out += hashlib.sha256(f"{seed}:{block}".encode()).digest()
        block += 1
    return out[:size]


class ScreenTests(unittest.TestCase):
    def test_hash_covers_exactly_the_screen_page(self):
        ram = bytearray(check_boot.MAIN_SCREEN + check_boot.SCREEN_BYTES + 100)
        base = check_boot.screen_hash(bytes(ram))
        ram[check_boot.MAIN_SCREEN + check_boot.SCREEN_BYTES] = 1      # first byte after the screen
        ram[check_boot.MAIN_SCREEN - 1] = 1                             # last byte before it
        self.assertEqual(check_boot.screen_hash(bytes(ram)), base)
        ram[check_boot.MAIN_SCREEN + check_boot.SCREEN_BYTES - 1] = 1
        self.assertNotEqual(check_boot.screen_hash(bytes(ram)), base)

    def test_dump_without_the_screen_is_an_error(self):
        with self.assertRaisesRegex(check_boot.CheckError, "outside"):
            check_boot.screen_hash(bytes(1000))

    def test_stored_hash_is_read_and_validated(self):
        os.makedirs(SCRATCH, exist_ok=True)
        with tempfile.TemporaryDirectory(dir=SCRATCH) as tmp:
            path = os.path.join(tmp, "x.sha256")
            with open(path, "w") as f:
                f.write("# comment\n\n" + "ab" * 32 + "\n")
            self.assertEqual(check_boot.expected_screen_hash(path), "ab" * 32)
            with open(path, "w") as f:
                f.write("# comment only\n")
            with self.assertRaisesRegex(check_boot.CheckError, "no hash"):
                check_boot.expected_screen_hash(path)
            with open(path, "w") as f:
                f.write("not-a-hash\n")
            with self.assertRaisesRegex(check_boot.CheckError, "not a sha256"):
                check_boot.expected_screen_hash(path)

    def test_the_tracked_hash_file_is_valid(self):
        self.assertEqual(len(check_boot.expected_screen_hash()), 64)


class SamplingTests(unittest.TestCase):
    def test_file_loaded_whole_is_found(self):
        data = code(1, 4000)
        ram = bytes(5000) + data + bytes(5000)
        found, total = check_boot.share_in_ram(ram, data)
        self.assertEqual(found, total)
        self.assertGreater(total, 30)

    def test_other_code_is_not_found(self):
        found, total = check_boot.share_in_ram(bytes(5000) + code(2, 4000), code(1, 4000))
        self.assertEqual(found, 0)

    def test_part_of_a_file_counts_in_proportion(self):
        data = code(1, 9600)
        found, total = check_boot.share_in_ram(bytes(100) + data[:4800], data)
        self.assertTrue(0.4 * total <= found <= 0.6 * total, (found, total))

    def test_uniform_windows_are_not_sampled(self):
        data = code(1, 2000) + bytes(2000)
        self.assertEqual(len(check_boot.sample_windows(data)), len(check_boot.sample_windows(code(1, 2000) + bytes(40))))
        with self.assertRaisesRegex(check_boot.CheckError, "too small or too uniform"):
            check_boot.share_in_ram(bytes(100), bytes(5000))

    def test_files_in_ram_report(self):
        os.makedirs(SCRATCH, exist_ok=True)
        with tempfile.TemporaryDirectory(dir=SCRATCH) as tmp:
            os.makedirs(os.path.join(tmp, "A"))
            os.makedirs(os.path.join(tmp, "B"))
            with open(os.path.join(tmp, "A", "a.bin"), "wb") as f:
                f.write(code(1, 3000))
            with open(os.path.join(tmp, "B", "b.bin"), "wb") as f:
                f.write(code(2, 3000))
            report = check_boot.Report()
            with redirect_stdout(io.StringIO()) as out:
                check_boot.check_files_in_ram(report, code(1, 3000), tmp, [("A", "a.bin", 0.9), ("B", "b.bin", 0.9)])
            self.assertEqual(report.failures, 1)
            self.assertIn("ok    a.bin", out.getvalue())
            self.assertIn("FAIL  b.bin: 0/", out.getvalue())
            with self.assertRaises(OSError):
                check_boot.check_files_in_ram(report, b"", tmp, [("C", "missing.bin", 0.9)])


class LibrarySegmentTests(unittest.TestCase):
    def library(self, segments):
        blocks = []
        for name, contents in segments:
            blocks += [lisaobj.ModuleName("IntrinSg", name, 0), lisaobj.CodeBlock(0x220000, contents),
                       lisaobj.EndBlock(len(contents))]
        return lisaobj.ObjFile(blocks).emit()

    def test_each_segment_is_sampled_on_its_own(self):
        os.makedirs(SCRATCH, exist_ok=True)
        with tempfile.TemporaryDirectory(dir=SCRATCH) as tmp:
            os.makedirs(os.path.join(tmp, "LIB"))
            with open(os.path.join(tmp, "LIB", "lib.obj"), "wb") as f:
                f.write(self.library([("ONE", code(1, 3000)), ("TWO", code(2, 3000)), ("SPARE", code(3, 3000))]))
            report = check_boot.Report()
            with redirect_stdout(io.StringIO()) as out:
                check_boot.check_library_segments_in_ram(
                    report, code(1, 3000) + code(3, 3000), tmp, [("LIB", "lib.obj", ["ONE", "TWO", "GONE"], 0.9)])
            text = out.getvalue()
            self.assertEqual(report.failures, 2)
            self.assertIn("ok    lib.obj segment ONE", text)
            self.assertIn("FAIL  lib.obj segment TWO: 0/", text)
            self.assertIn("FAIL  lib.obj: segment GONE is not in the file we built", text)
            self.assertIn("--    lib.obj segment SPARE: ours, ", text)

    def test_file_that_is_not_an_object_file(self):
        with self.assertRaisesRegex(check_boot.CheckError, "not an object file"):
            check_boot.library_segments(b"\x85\x00\x00\x02")


class CliTests(unittest.TestCase):
    def test_usage_and_errors(self):
        with redirect_stderr(io.StringIO()) as err:
            self.assertEqual(check_boot.main(["x"]), 2)
            self.assertEqual(check_boot.main(["x", "run", "only-one"]), 2)
            self.assertEqual(check_boot.main(["x", "screen", "/nonexistent/ram.bin"]), 1)
        self.assertIn("check_boot: error", err.getvalue())

    def test_screen_command_compares_with_the_expected_desktop(self):
        os.makedirs(SCRATCH, exist_ok=True)
        with tempfile.TemporaryDirectory(dir=SCRATCH) as tmp:
            path = os.path.join(tmp, "blank.ram")
            with open(path, "wb") as f:
                f.write(bytes(check_boot.MAIN_SCREEN + check_boot.SCREEN_BYTES))
            with redirect_stdout(io.StringIO()) as out:
                self.assertEqual(check_boot.main(["x", "screen", path]), 1)
            self.assertIn("NOT the expected desktop", out.getvalue())


if __name__ == "__main__":
    unittest.main()
