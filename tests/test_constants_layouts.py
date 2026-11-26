#!/usr/bin/env python3
"""Constant expressions and structure layouts."""

import pathlib
import shutil
import subprocess
import sys
import tempfile
import unittest


SA = pathlib.Path(sys.argv.pop(1)).resolve()
ROOT = pathlib.Path(__file__).resolve().parents[1]
ASSEMBLER = shutil.which("aarch64-none-elf-as")


class FeatureTests(unittest.TestCase):
    def compile(self, source, check=False):
        with tempfile.TemporaryDirectory() as tmp:
            path = pathlib.Path(tmp, "input.sa")
            output = pathlib.Path(tmp, "output.s")
            path.write_text(source)
            cmd = [str(SA), str(path), "--check"] if check else [str(SA), str(path), "-o", str(output)]
            result = subprocess.run(cmd, capture_output=True, text=True)
            return result, output.read_text() if output.exists() else None

    def reject(self, source, diagnostic):
        result, output = self.compile(source)
        self.assertNotEqual(result.returncode, 0, source)
        self.assertIsNone(output)
        self.assertIn(diagnostic, result.stderr, source)

    @unittest.skipUnless(ASSEMBLER, "AArch64 assembler required")
    def test_layout_fixture_assembles(self):
        with tempfile.TemporaryDirectory() as tmp:
            source = ROOT / "tests/fixtures/constants_layouts_positive.sa"
            output = pathlib.Path(tmp, "output.s")
            obj = pathlib.Path(tmp, "output.o")
            subprocess.run([str(SA), str(source), "-o", str(output)], check=True)
            gas = output.read_text()
            self.assertIn("ldr w0, [x1, #12]", gas)
            self.assertIn("ldr x2, [x3, #16]", gas)
            self.assertIn("add x4, x4, #16384", gas)
            self.assertIn(".word 32, 16383", gas)
            self.assertNotIn("struct", gas)
            self.assertNotIn("assert", gas)
            subprocess.run([ASSEMBLER, str(output), "-o", str(obj)], check=True)
            repeat = pathlib.Path(tmp, "repeat.s")
            subprocess.run([str(SA), str(source), "-o", str(repeat)], check=True)
            self.assertEqual(output.read_bytes(), repeat.read_bytes())

    def test_forward_references_and_expressions(self):
        program = """\
const u64 LIMIT = sizeof(container) + STEP
const STEP = 2 * 3 + 4 << 1
const BIG = 1 << 128
struct container:
    payload: inner[2]
END container
struct inner:
    value: u32
END inner
assert LIMIT == 28
assert BIG >> 128 == 1
assert 1 || is_power_of_two(1 / 0)
assert 0 && 1 / 0 == 0 || 1
assert (-1 & 3) == 3
assert (~0) == -1
.word LIMIT
"""
        result, gas = self.compile(program)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(gas, ".word 28\n")

    def test_packed_default_alignment(self):
        source = """\
struct P packed:
    tag: u8
    value: u64
END P
assert offsetof(P.value) == 1
assert alignof(P) == 1
assert sizeof(P) == 9
"""
        result, gas = self.compile(source)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(gas, "")

    def test_invalid_layouts(self):
        cases = [
            ("struct T:\n    a: u32\n    b: u32 offset 2\nEND T\n", "SA_INVALID_LAYOUT"),
            ("struct T:\n    a: u8 align 3\nEND T\n", "SA_INVALID_LAYOUT"),
            ("struct T:\n    a: u64 align 4\nEND T\n", "SA_INVALID_LAYOUT"),
            ("struct T:\n    a: u8[0]\nEND T\n", "SA_INVALID_LAYOUT"),
            ("struct T:\n    a: u8\n    a: u16\nEND T\n", "SA_DUPLICATE_FIELD"),
            ("struct T:\n    a: Missing\nEND T\n", "SA_UNKNOWN_TYPE"),
            ("struct T:\n    a: T\nEND T\n", "SA_COMPTIME_CYCLE"),
            ("struct A:\n    b: B\nEND A\nstruct B:\n    a: A\nEND B\n", "SA_COMPTIME_CYCLE"),
            ("struct T packed align 3:\n    a: u8\nEND T\n", "SA_INVALID_LAYOUT"),
            ("struct T:\n    a: u8\nEND Wrong\n", "SA_SYNTAX"),
        ]
        for source, code in cases:
            with self.subTest(source=source):
                self.reject(source, code)

    def test_invalid_expressions_and_paths(self):
        cases = [
            ("const A = B\nconst B = A\n", "SA_COMPTIME_CYCLE"),
            ("const A = 1 / 0\n", "SA_DIVIDE_BY_ZERO"),
            ("const u8 A = 256\n", "SA_CONST_OVERFLOW"),
            ("const u8 A = -1\n", "SA_CONST_OVERFLOW"),
            ("const u8 = 1\n", "SA_COMPTIME_SYNTAX"),
            ("assert 2 == 3\n", "SA_ASSERT_FAILED"),
            ("assert UNKNOWN == 0\n", "SA_UNKNOWN_CONST"),
            ("struct T:\n    a: u8\nEND T\nassert sizeof(T.nope) == 1\n", "SA_UNKNOWN_FIELD"),
            ("struct T:\n    a: u8[2]\nEND T\nassert offsetof(T.a[2]) == 0\n", "SA_INVALID_LAYOUT"),
            ("const A = 1 << 4097\n", "SA_COMPTIME_BUDGET"),
            ("const A = sizeof(T)\nstruct T:\n    a: u8[A]\nEND T\n", "SA_COMPTIME_CYCLE"),
        ]
        for source, code in cases:
            with self.subTest(source=source):
                self.reject(source, code)

    def test_unencodable_computed_offset(self):
        self.reject(
            "struct T:\n    pad: u8[32769]\n    data: u64\nEND T\n"
            "ldr @x0, [@x1, T.data]\n",
            "SA_INVALID_OPERAND",
        )


if __name__ == "__main__":
    unittest.main()
