#!/usr/bin/env python3
"""Keep the documented examples valid through SA and, when present, GAS."""

import pathlib
import shutil
import subprocess
import sys
import tempfile
import unittest


SA = pathlib.Path(sys.argv.pop(1)).resolve()
ROOT = pathlib.Path(__file__).resolve().parent.parent
ASSEMBLER = shutil.which("aarch64-none-elf-as")


class Examples(unittest.TestCase):
    def test_documented_programs(self):
        paths = sorted(ROOT.glob("examples/*.sa"))
        paths.append(ROOT / "examples/includes/main.sa")
        paths.append(ROOT / "examples/headers/main.sa")
        with tempfile.TemporaryDirectory() as tmp:
            for index, path in enumerate(paths):
                with self.subTest(path=path.relative_to(ROOT)):
                    output = pathlib.Path(tmp) / f"example-{index}.s"
                    result = subprocess.run(
                        [str(SA), str(path), "-o", str(output)],
                        capture_output=True, text=True,
                    )
                    self.assertEqual(result.returncode, 0, result.stderr)
                    self.assertTrue(output.is_file())
                    if ASSEMBLER:
                        obj = output.with_suffix(".o")
                        result = subprocess.run(
                            [ASSEMBLER, str(output), "-o", str(obj)],
                            capture_output=True, text=True,
                        )
                        self.assertEqual(result.returncode, 0, result.stderr)
                        self.assertTrue(obj.is_file())

    def test_included_fragment(self):
        result = subprocess.run(
            [str(SA), str(ROOT / "examples/includes/update.sa"),
             "--check", "--fragment"],
            capture_output=True, text=True,
        )
        self.assertEqual(result.returncode, 0, result.stderr)

    def test_el2_contract(self):
        result = subprocess.run(
            [str(SA), str(ROOT / "examples/system_registers.sa"),
             "--check", "--target-el=el2"],
            capture_output=True, text=True,
        )
        self.assertEqual(result.returncode, 0, result.stderr)

    def test_header_can_be_checked_directly(self):
        result = subprocess.run(
            [str(SA), str(ROOT / "examples/headers/device.sah"), "--check"],
            capture_output=True, text=True,
        )
        self.assertEqual(result.returncode, 0, result.stderr)


if __name__ == "__main__":
    unittest.main()
