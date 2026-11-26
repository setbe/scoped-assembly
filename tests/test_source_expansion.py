#!/usr/bin/env python3
"""Bitfields and source expansion."""

import pathlib
import shutil
import subprocess
import sys
import tempfile
import unittest


SA = pathlib.Path(sys.argv.pop(1)).resolve()
ASSEMBLER = shutil.which("aarch64-none-elf-as")
OBJDUMP = shutil.which("aarch64-none-elf-objdump")


class FeatureTests(unittest.TestCase):
    def compile(self, source):
        with tempfile.TemporaryDirectory() as tmp:
            path = pathlib.Path(tmp, "input.sa")
            out = pathlib.Path(tmp, "output.s")
            path.write_text(source)
            result = subprocess.run([str(SA), str(path), "-o", str(out)],
                                    capture_output=True, text=True)
            return result, out.read_text() if out.exists() else None

    def reject(self, source, code):
        result, gas = self.compile(source)
        self.assertNotEqual(result.returncode, 0, source)
        self.assertIsNone(gas)
        self.assertIn(code, result.stderr, source)
        return result.stderr

    def test_bitfield_metadata_values_and_instructions(self):
        source = """\
bits page_descriptor : u64:
    valid: 0
    attr_index: 2..4
    attr_index.NORMAL = 3
    reserved: 5..7
END page_descriptor
assert page_descriptor.valid.shift == 0
assert page_descriptor.attr_index.width == 3
assert page_descriptor.attr_index.max == 7
assert page_descriptor.attr_index.mask == 28
assert page_descriptor.attr_index.NORMAL == 3
assert page_descriptor.attr_index.NORMAL.bits == 12
assert sizeof(page_descriptor) == 8
.quad page_descriptor.attr_index.NORMAL.bits
orr @x0, @x0, #page_descriptor.valid.mask
ubfx @x1, @x0, #page_descriptor.attr_index.shift, #page_descriptor.attr_index.width
"""
        result, gas = self.compile(source)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(gas, ".quad 12\n    orr x0, x0, #1\n    ubfx x1, x0, #2, #3\n")
        if ASSEMBLER and OBJDUMP:
            with tempfile.TemporaryDirectory() as tmp:
                assembly = pathlib.Path(tmp, "output.s")
                obj = pathlib.Path(tmp, "output.o")
                assembly.write_text(gas)
                subprocess.run([ASSEMBLER, str(assembly), "-o", str(obj)], check=True)
                dump = subprocess.run([OBJDUMP, "-d", str(obj)], capture_output=True,
                                      text=True, check=True).stdout
                self.assertIn("orr", dump)
                self.assertIn("ubfx", dump)

    def test_macro_hygiene_and_determinism(self):
        source = """\
macro step(value):
    reg u64 temp
    mov temp, #1
    add value, value, temp
    b done
    done:
END step
reg u64 temp @x5
mov temp, #7
reg u64 value
mov value, #0
step(value)
step(value)
str temp, [@sp]
"""
        result, gas = self.compile(source)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(sum(line.startswith("    ") for line in gas.splitlines()), 9)
        self.assertIn("str x5, [sp]", gas)
        labels = [line for line in gas.splitlines() if line.endswith("_done:")]
        self.assertEqual(len(labels), 2, gas)
        self.assertNotEqual(labels[0], labels[1])
        again, gas_again = self.compile(source)
        self.assertEqual(again.returncode, 0, again.stderr)
        self.assertEqual(gas, gas_again)
        if ASSEMBLER:
            with tempfile.TemporaryDirectory() as tmp:
                assembly = pathlib.Path(tmp, "output.s")
                assembly.write_text(gas)
                subprocess.run([ASSEMBLER, str(assembly), "-o", str(pathlib.Path(tmp, "output.o"))], check=True)

    def test_macro_argument_and_compiletime_assert(self):
        source = """\
const PAGE_SIZE = 4096
macro align_down(value, alignment):
    assert is_power_of_two(alignment)
    and value, value, #~(alignment - 1)
END align_down
reg u64 address
mov address, #8192
align_down(address, PAGE_SIZE)
"""
        result, gas = self.compile(source)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("and x0, x0, #-4096", gas)
        if ASSEMBLER:
            with tempfile.TemporaryDirectory() as tmp:
                assembly = pathlib.Path(tmp, "output.s")
                assembly.write_text(gas)
                subprocess.run([ASSEMBLER, str(assembly), "-o", str(pathlib.Path(tmp, "output.o"))], check=True)

    def test_conditional_and_half_open_repeat(self):
        source = """\
const TARGET_GRANULE = 16384
enable if TARGET_GRANULE == 16384:
    mov @x1, #14
else:
    mov @x1, #12
repeat i in 0..4:
    str @xzr, [@x0, #(i * 8)]
"""
        result, gas = self.compile(source)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(gas, "    mov x1, #14\n" +
                         "".join(f"    str xzr, [x0, #{i * 8}]\n" for i in range(4)))
        if ASSEMBLER:
            with tempfile.TemporaryDirectory() as tmp:
                assembly = pathlib.Path(tmp, "output.s")
                assembly.write_text(gas)
                subprocess.run([ASSEMBLER, str(assembly), "-o", str(pathlib.Path(tmp, "output.o"))], check=True)

    def test_nested_macro_repeat_and_inactive_branch(self):
        source = """\
macro store_word(base, index):
    str @xzr, [base, #(index * 8)]
END store_word
macro fill(base):
    repeat i in 0..3:
        store_word(base, i)
END fill
enable if 0:
    unknown_instruction @x0
else:
    fill(@x0)
"""
        result, gas = self.compile(source)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(gas, "".join(f"    str xzr, [x0, #{i * 8}]\n" for i in range(3)))

    def test_named_value_uses_its_field_maximum(self):
        result, gas = self.compile("bits B : u32:\n    f: 4..6\n    f.ALL = B.f.max\nEND B\n.word B.f.ALL.bits\n")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(gas, ".word 112\n")
        result, gas = self.compile("bits Byte : u8:\n    top: 7\nEND Byte\n.byte Byte.top.mask\n")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(gas, ".byte 128\n")
        result, gas = self.compile("bits B : u8:\n    f: 0..3\n    f.A = B.f.B + 1\n    f.B = 2\nEND B\n.byte B.f.A\n")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(gas, ".byte 3\n")

    def test_macro_local_bitfield_and_register_names(self):
        source = """\
macro write_bit():
    bits Local : u32:
        value: 0
    END Local
    reg u64 value
    mov value, #Local.value.mask
END write_bit
write_bit()
write_bit()
"""
        result, gas = self.compile(source)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(sum(line.startswith("    ") for line in gas.splitlines()), 2)
        self.assertEqual(gas.count("#1"), 2)

    def test_macro_local_constant_controls_generation(self):
        source = """\
macro emit_one():
    const SELECT = 1
    enable if SELECT:
        mov @x0, #1
    else:
        mov @x0, #2
END emit_one
emit_one()
emit_one()
"""
        result, gas = self.compile(source)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(gas, "    mov x0, #1\n    mov x0, #1\n")

    def test_repeat_iteration_labels_are_hygienic(self):
        result, gas = self.compile("repeat i in 0..2:\n    local:\n    mov @x0, #i\n")
        self.assertEqual(result.returncode, 0, result.stderr)
        labels = [line for line in gas.splitlines() if line.endswith("_local:")]
        self.assertEqual(len(labels), 2, gas)
        self.assertNotEqual(labels[0], labels[1])
        self.assertIn("mov x0, #0\n", gas)
        self.assertIn("mov x0, #1\n", gas)

    def test_bitfield_rejections(self):
        self.reject("bits T : u32:\n    a: 0..3\n    b: 3..5\nEND T\n", "SA_BITS_OVERLAP")
        self.reject("bits T : u32:\n    a: 31..32\nEND T\n", "SA_BITS_RANGE")
        self.reject("bits T : u32:\n    a: 4..2\nEND T\n", "SA_BITS_RANGE")
        self.reject("bits T : u32:\n    a: 0..2\n    a.BAD = 8\nEND T\n", "SA_BITS_VALUE")
        self.reject("bits T : u32:\n    a: 0..2\n    a.mask = 1\nEND T\n", "SA_BITS_SYNTAX")
        self.reject("bits T : u32:\n    a: 0..2\n    a.ONE = 1\n    a.ONE = 2\nEND T\n", "SA_DUPLICATE_FIELD")
        self.reject("bits T : u32:\n    a: 0..2\n    a.ONE = T.a.TWO\n    a.TWO = T.a.ONE\nEND T\n", "SA_COMPTIME_CYCLE")
        self.reject("bits T : u32:\n    a: 0\n    a: 1\nEND T\n", "SA_DUPLICATE_FIELD")
        self.reject("bits T : u32:\n    a: 0\nEND T\nassert T.b.mask == 1\n", "SA_UNKNOWN_FIELD")
        self.reject("orr @x0, @x0, #0\n", "SA_INVALID_OPERAND")
        self.reject("ubfx @x0, @x1, #63, #2\n", "SA_INVALID_OPERAND")

    def test_expansion_rejections_and_trace(self):
        self.reject("macro a():\n    a()\nEND a\na()\n", "SA_MACRO_RECURSION")
        self.reject("macro a(x):\n    mov x, #1\nEND a\na()\n", "SA_MACRO_CALL")
        self.reject("macro a(x,):\n    mov x, #1\nEND a\n", "SA_MACRO_SYNTAX")
        self.reject("{\nmacro a():\n    mov @x0, #1\nEND a\n}\n", "SA_MACRO_SYNTAX")
        self.reject("repeat i in 4..0:\n    mov @x0, #1\n", "SA_REPEAT_RANGE")
        self.reject("repeat i in 0..10001:\n    mov @x0, #1\n", "SA_EXPANSION_BUDGET")
        self.reject("macro a(x):\n    reg u64 x\nEND a\na(@x0)\n", "SA_MACRO_HYGIENE")
        self.reject("macro a():\n    reg u64 __bad\nEND a\na()\n", "SA_RESERVED_NAME")
        self.reject("repeat i in 0..1:\n    reg u64 __bad\n", "SA_RESERVED_NAME")
        self.reject("macro change(name):\n    rename old -> name\nEND change\nreg u64 old\nchange(__bad)\n",
                    "SA_RESERVED_NAME")
        diagnostic = self.reject("macro bad(x):\n    mov @sp, x\nEND bad\nbad(@x0)\n",
                                 "SA_INVALID_OPERAND")
        self.assertIn("expanded from macro 'bad'", diagnostic)

    def test_include_and_macro_trace(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = pathlib.Path(tmp)
            (root / "input.sa").write_text('#include "defs.sa"\nbad(@x0)\n')
            (root / "defs.sa").write_text('macro bad(x):\n    mov @sp, x\nEND bad\n')
            output = root / "output.s"
            result = subprocess.run([str(SA), str(root / "input.sa"), "-o", str(output)],
                                    capture_output=True, text=True)
            self.assertNotEqual(result.returncode, 0)
            self.assertFalse(output.exists())
            self.assertIn("defs.sa:2:", result.stderr)
            self.assertIn("expanded from macro 'bad' invoked at", result.stderr)
            self.assertIn("input.sa:2:1", result.stderr)


if __name__ == "__main__":
    unittest.main()
