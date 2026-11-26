#!/usr/bin/env python3
"""Register lifetimes and physical allocation."""

import pathlib
import shutil
import subprocess
import sys
import tempfile
import unittest


SA = pathlib.Path(sys.argv.pop(1)).resolve()
ROOT = pathlib.Path(__file__).resolve().parents[1]
ASSEMBLER = shutil.which("aarch64-none-elf-as")
OBJDUMP = shutil.which("aarch64-none-elf-objdump")


class FeatureTests(unittest.TestCase):
    def compile(self, source):
        with tempfile.TemporaryDirectory() as tmp:
            path = pathlib.Path(tmp, "input.sa")
            output = pathlib.Path(tmp, "output.s")
            path.write_text(source)
            result = subprocess.run([str(SA), str(path), "-o", str(output)], capture_output=True, text=True)
            return result, output.read_text() if output.exists() else None

    def reject(self, source, diagnostic):
        result, output = self.compile(source)
        self.assertNotEqual(result.returncode, 0, source)
        self.assertIsNone(output)
        self.assertIn(diagnostic, result.stderr, source)

    @unittest.skipUnless(ASSEMBLER and OBJDUMP, "AArch64 binutils required")
    def test_fixture_assembles_without_extra_instructions(self):
        with tempfile.TemporaryDirectory() as tmp:
            source = ROOT / "tests/fixtures/register_variables_positive.sa"
            output = pathlib.Path(tmp, "output.s")
            obj = pathlib.Path(tmp, "output.o")
            subprocess.run([str(SA), str(source), "-o", str(output)], check=True)
            gas = output.read_text()
            self.assertEqual(gas.count("\n    "), 6)
            self.assertIn("_start:\n", gas)
            self.assertIn("sub x0, x1, x0", gas)
            self.assertIn("add w0, w0, #1", gas)
            self.assertNotIn("reg ", gas)
            self.assertNotIn("rename", gas)
            subprocess.run([ASSEMBLER, str(output), "-o", str(obj)], check=True)
            dump = subprocess.run([OBJDUMP, "-d", str(obj)], check=True, capture_output=True, text=True).stdout
            encoded = [line for line in dump.splitlines() if "\t" in line and line.strip().split("\t")[0].strip().endswith(":")]
            self.assertEqual(len(encoded), 6)
            repeat = pathlib.Path(tmp, "repeat.s")
            subprocess.run([str(SA), str(source), "-o", str(repeat)], check=True)
            self.assertEqual(output.read_bytes(), repeat.read_bytes())

    def test_auto_reuses_after_value_is_dead(self):
        program = """\
reg u64 old
reg u64 current
add old, @x1, #1
add current, old, #1
add old, @x1, #2
str current, [@sp]
"""
        result, gas = self.compile(program)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(gas, "    add x0, x1, #1\n    add x0, x0, #1\n    add x1, x1, #2\n    str x0, [sp]\n")

    def test_reserve_excludes_resource_but_dead_raw_source_can_be_reused(self):
        result, gas = self.compile("reserve @w0\nreg u64 value\nadd value, @x1, #1\n")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(gas, "    add x1, x1, #1\n")

    def test_variable_name_may_resemble_physical_register(self):
        result, gas = self.compile("reg u64 x0\nadd x0, @x1, #1\nstr x0, [@sp]\n")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(gas, "    add x0, x1, #1\n    str x0, [sp]\n")
        self.reject("reg u64 x0\nforget x0\nstr x0, [@sp]\n", "SA_REGISTER_USE_AFTER_FORGET")

    def test_fixed_lifetime_and_reuse(self):
        result, gas = self.compile("reg u64 a @x0\nadd a, @x1, #1\nforget a\nreg u64 b\nadd b, @x1, #2\n")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(gas, "    add x0, x1, #1\n    add x0, x1, #2\n")

    def test_entry_initializes_only_incoming_variables(self):
        result, gas = self.compile("entry start:\n    reg u64 input @x0 in\nEND start\nstr input, [@sp]\n")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(gas, "start:\n    str x0, [sp]\n")
        self.reject("entry start:\n    reg u64 input @x0\nEND start\nstr input, [@sp]\n", "SA_REGISTER_UNINITIALIZED")

    def test_explicit_gpr_width_views(self):
        cases = [
            ("reg u32 totalsize\nreg u64 totalsize_max\nmov totalsize, #40\n"
             "movz totalsize_max, #0x10, lsl #16\n"
             "cmp totalsize, :u32:totalsize_max\n",
             "cmp w0, w1"),
            ("reg u32 small\nmovz :u64:small, #0x10, lsl #16\n"
             "cmp small, #0\n",
             "movz x0, #16, lsl#16"),
            ("reg u64 wide\nmov :u32:wide, #7\n"
             "cmp :u64:wide, #7\n",
             "cmp x0, #7"),
            ("reg u64 old\nmov old, #9\nrename old -> new\n"
             "cmp :u32:new, #9\n",
             "cmp w0, #9"),
            ("reg u32 small\nmov :u64:small, @x1\n"
             "cmp small.u32, #0\n",
             "cmp w0, #0"),
            ("entry start:\n    reg u32 small @w0 in\nEND start\n"
             "mov small, #1\ncmp :u64:small, #1\n",
             "cmp x0, #1"),
            ("reg u64 wide\nmov wide, #1\nb done\n"
             "cmp :u32:wide, #1\ndone:\ncmp :u32:wide, #1\n",
             "cmp w0, #1"),
        ]
        for source, expected in cases:
            with self.subTest(source=source):
                result, gas = self.compile(source)
                self.assertEqual(result.returncode, 0, result.stderr)
                self.assertIn(expected, gas)

        self.reject("reg u64 wide\ncmp :u32:wide, #1\n", "SA_REGISTER_UNINITIALIZED")
        self.reject("reg u64 wide\nmov wide, #1\nforget wide\ncmp :u32:wide, #1\n",
                    "SA_REGISTER_USE_AFTER_FORGET")
        self.reject("reg u64 wide\nmov wide, #1\ncmp :u16:wide, #1\n",
                    "SA_REGISTER_VIEW")
        self.reject("reg u64 wide\nmov wide, #1\ncmp :u32:absent, #1\n",
                    "SA_UNKNOWN_REGISTER")
        self.reject("reg u64 wide\nmov wide, #1\ncmp :u32:@x0, #1\n",
                    "SA_REGISTER_VIEW")
        self.reject("entry start:\n    reg u32 small @w0 in\nEND start\n"
                    "cmp :u64:small, #1\n", "SA_REGISTER_UNINITIALIZED")

    @unittest.skipUnless(ASSEMBLER, "AArch64 assembler required")
    def test_width_views_assemble(self):
        source = ("reg u32 totalsize\nreg u64 totalsize_max\n"
                  "mov totalsize, #40\nmovz totalsize_max, #0x10, lsl #16\n"
                  "cmp totalsize, :u32:totalsize_max\n"
                  "mov :u32:totalsize_max, #1\n"
                  "cmp :u64:totalsize_max, #1\n")
        with tempfile.TemporaryDirectory() as tmp:
            path = pathlib.Path(tmp, "input.sa")
            gas = pathlib.Path(tmp, "output.s")
            obj = pathlib.Path(tmp, "output.o")
            path.write_text(source)
            subprocess.run([str(SA), str(path), "-o", str(gas)], check=True)
            subprocess.run([ASSEMBLER, str(gas), "-o", str(obj)], check=True,
                           capture_output=True, text=True)

    def test_lifetime_and_declaration_errors(self):
        cases = [
            ("reg u64 a\nstr a, [@sp]\n", "SA_REGISTER_UNINITIALIZED"),
            ("reg u64 a\nadd a, @x1, #1\nforget a\nstr a, [@sp]\n", "SA_REGISTER_USE_AFTER_FORGET"),
            ("reg u64 a\nforget a\nforget a\n", "SA_DOUBLE_FORGET"),
            ("forget absent\n", "SA_UNKNOWN_REGISTER"),
            ("reg u64 a\nreg u32 a\n", "SA_REGISTER_REDECLARED"),
            ("reg u64 a\nrename a -> b\nadd a, @x1, #1\n", "SA_REGISTER_RENAMED"),
            ("reg u64 a\nrename a -> b\nrename b -> b\n", "SA_REGISTER_REDECLARED"),
            ("reg u32 a\nadd a.u16, @x1, #1\n", "SA_REGISTER_VIEW"),
            ("reg u64 a\nadd a.u16, @x1, #1\n", "SA_REGISTER_VIEW"),
            ("reg u64 a @w0\n", "SA_FIXED_REGISTER"),
            ("reg u64 a @sp\n", "SA_FIXED_REGISTER"),
            ("reg u64 a @x0\nreg u32 b @w0\n", "SA_FIXED_CONFLICT"),
            ("reg u64 a @x0\nadd @w0, @w1, #1\n", "SA_FIXED_CLOBBER"),
            ("reg u64 a @x0 in\n", "SA_ENTRY_CONTRACT"),
            ("entry start:\n    reg u64 a in\nEND start\n", "SA_REGISTER_DECL"),
            ("reg f64 a\n", "SA_REGISTER_CLASS"),
            ("reg u64 a\nb a\n", "SA_UNDEFINED_LABEL"),
            ("reg u64 a\nadd a, @x1, #1\n.section .data\n", "SA_REQUIRES_CFG"),
            ("entry start:\n    reg u64 a @x0 in\nEND start\n.word 1\n", "SA_REQUIRES_CFG"),
            ("entry start:\n    reg u64 a @x0 in\nEND start\nentry again:\nEND again\n", "SA_ENTRY_CONTRACT"),
            ("add @x0, @x0, #1\nentry late:\nEND late\n", "SA_ENTRY_CONTRACT"),
        ]
        for source, code in cases:
            with self.subTest(source=source):
                self.reject(source, code)

    def test_proven_pressure_failure(self):
        declarations = "".join(f"reg u64 v{i}\n" for i in range(31))
        definitions = "".join(f"add v{i}, @sp, #1\n" for i in range(31))
        reads = "".join(f"str v{i}, [@sp]\n" for i in range(31))
        program = declarations + definitions + reads
        result, gas = self.compile(program)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(gas.count("    "), 62)
        self.reject("reserve @x30\n" + program, "SA_ALLOCATION_IMPOSSIBLE")


if __name__ == "__main__":
    unittest.main()
