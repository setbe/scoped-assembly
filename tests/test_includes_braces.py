#!/usr/bin/env python3
"""Include expansion, brace lifetimes, and linker symbol operands."""

import pathlib
import shutil
import subprocess
import sys
import tempfile
import unittest


SA = pathlib.Path(sys.argv.pop(1)).resolve()
ASSEMBLER = shutil.which("aarch64-none-elf-as")
OBJDUMP = shutil.which("aarch64-none-elf-objdump")
READELF = shutil.which("aarch64-none-elf-readelf")


class IncludesAndBraces(unittest.TestCase):
    def compile(self, files):
        with tempfile.TemporaryDirectory() as tmp:
            root = pathlib.Path(tmp)
            for name, content in files.items():
                path = root / name
                path.parent.mkdir(parents=True, exist_ok=True)
                path.write_text(content)
            output = root / "output.s"
            proc = subprocess.run([str(SA), str(root / "input.sa"), "-o", str(output)],
                                  capture_output=True, text=True)
            return proc, output.read_text() if output.exists() else None

    def reject(self, source, code):
        proc, gas = self.compile({"input.sa": source})
        self.assertNotEqual(proc.returncode, 0, source)
        self.assertIsNone(gas)
        self.assertIn(code, proc.stderr, source)

    def test_boot_example_with_includes(self):
        files = {
            "input.sa": '''.section .text.boot, "ax"
.global _start
reg u64 error_code @x0
{
reg u64 dtb
reg u64 dtb_end
reg u64 kernel
reg u64 kernel_end
_start:
    mov dtb, @x0
    adrp kernel, __kernel_start
    adrp kernel_end, __kernel_aligned_end
    #include "exception_handlers.sa"
    cbnz error_code, uart_send
    #include "dtb_header_validation.sa"
    cbnz error_code, uart_send
    mov error_code, #0x7E7E
uart_send:
}
''',
            "exception_handlers.sa": "mov error_code, #0\n",
            "dtb_header_validation.sa": "mov dtb_end, #1\n",
        }
        proc, gas = self.compile(files)
        self.assertEqual(proc.returncode, 0, proc.stderr)
        self.assertIn('.section .text.boot, "ax"', gas)
        self.assertIn(".global _start\n_start:", gas)
        self.assertIn("adrp x", gas)
        self.assertIn("__kernel_start", gas)
        self.assertIn("__kernel_aligned_end", gas)
        self.assertEqual(gas.count("cbnz x0"), 2)
        self.assertEqual(sum(line.startswith("    ") for line in gas.splitlines()), 8)
        if ASSEMBLER and OBJDUMP:
            with tempfile.TemporaryDirectory() as tmp:
                source = pathlib.Path(tmp, "boot.s")
                obj = pathlib.Path(tmp, "boot.o")
                source.write_text(gas)
                subprocess.run([ASSEMBLER, str(source), "-o", str(obj)], check=True)
                dump = subprocess.run([OBJDUMP, "-d", str(obj)], capture_output=True,
                                      text=True, check=True).stdout
                encoded = [line for line in dump.splitlines() if "\t" in line and
                           line.strip().split("\t")[0].strip().endswith(":")]
                self.assertEqual(len(encoded), 8, dump)
                if READELF:
                    relocations = subprocess.run([READELF, "-r", str(obj)],
                                                 capture_output=True, text=True, check=True).stdout
                    self.assertIn("__kernel_start", relocations)
                    self.assertIn("__kernel_aligned_end", relocations)

    def test_nested_include_and_source_location(self):
        proc, gas = self.compile({
            "input.sa": 'scope outer:\n    #include "parts/body.sa"\nEND outer\n',
            "parts/body.sa": 'reg u64 value\n#include "nested.sa"\n',
            "parts/nested.sa": 'mov value, #3\n',
        })
        self.assertEqual(proc.returncode, 0, proc.stderr)
        self.assertIn("mov x0, #3", gas)
        proc, _ = self.compile({
            "input.sa": '#include "bad.sa"\n',
            "bad.sa": 'mov @sp, @x0\n',
        })
        self.assertIn("bad.sa:1:5: error [SA_INVALID_OPERAND]", proc.stderr)

    def test_brace_ends_every_declared_lifetime(self):
        proc, gas = self.compile({"input.sa": '''{
reg u64 first @x0
reg u64 second
mov first, #1
mov second, #2
}
reg u64 replacement @x0
mov replacement, #3
'''})
        self.assertEqual(proc.returncode, 0, proc.stderr)
        self.assertIn("mov x0, #3", gas)
        self.reject("{\nreg u64 local\nmov local, #1\n}\nmov @x0, local\n",
                    "SA_UNKNOWN_REGISTER")

    def test_bad_includes_and_delimiters(self):
        proc, _ = self.compile({"input.sa": '#include "other.sa"\n',
                                "other.sa": '#include "input.sa"\n'})
        self.assertIn("SA_INCLUDE_CYCLE", proc.stderr)
        self.reject('#include "missing.sa"\n', "SA_INCLUDE_OPEN")
        self.reject('#define X 1\n', "SA_INCLUDE_SYNTAX")
        self.reject("{\n", "SA_SYNTAX")
        self.reject("}\n", "SA_SYNTAX")

    def test_hash_immediate_on_continuation_line(self):
        proc, gas = self.compile({"input.sa": "add @x0,\n    @x1,\n    #1\n"})
        self.assertEqual(proc.returncode, 0, proc.stderr)
        self.assertIn("add x0, x1, #1", gas)

    def test_linker_namespace_and_operand_forms(self):
        self.reject("reg u64 __kernel\n", "SA_RESERVED_NAME")
        self.reject("const __kernel = 1\n", "SA_RESERVED_NAME")
        self.reject("reg u64 value\nrename value -> __kernel\n", "SA_RESERVED_NAME")
        self.reject("adrp @x0, local\n", "SA_INVALID_OPERAND")
        self.reject("adrp @w0, __kernel\n", "SA_INVALID_OPERAND")
        self.reject("mov @x0, #65536\n", "SA_INVALID_OPERAND")
        self.reject(' .section .text, "aM"\n', "SA_INVALID_INDENT")
        self.reject('.section .text, "aM"\n', "SA_INVALID_OPERAND")


if __name__ == "__main__":
    unittest.main()
