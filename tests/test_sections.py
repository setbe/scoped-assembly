#!/usr/bin/env python3
"""Checked GAS section stack and macro cleanup directives."""

import pathlib
import shutil
import subprocess
import sys
import tempfile
import unittest


SA = pathlib.Path(sys.argv.pop(1)).resolve()
ASSEMBLER = shutil.which("aarch64-none-elf-as")


class Sections(unittest.TestCase):
    def compile(self, source):
        with tempfile.TemporaryDirectory() as tmp:
            root = pathlib.Path(tmp)
            (root / "main.sa").write_text(source)
            output = root / "main.s"
            result = subprocess.run([str(SA), str(root / "main.sa"), "-o", str(output)],
                                    capture_output=True, text=True)
            return result, output.read_text() if output.exists() else None

    def test_sections_and_macro_assemble(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = pathlib.Path(tmp)
            (root / "main.sa").write_text('''\
.section .text.boot, "ax"
.global _start
reg u64 code_error @x0
_start:
#include "handlers.sa"
''')
            (root / "handlers.sa").write_text('''\
extern u64 code_error
.section .text.boot, "ax"
{
reg u64 current_el
.Lhandlers_init:
    mov code_error, #0x2123
    mrs current_el, @CurrentEL
    cmp current_el, #0x8
    b.ne .Lhandlers_exit
    rename current_el -> vectors
    adrp vectors, __exception_vectors_start
    msr @VBAR_EL2, vectors
    forget vectors
    isb
    b .Lhandlers_init_success
}
.pushsection .text.exception_vectors, "ax"
.macro EXCEPTION_VECTOR id
    mov @w0, #((\\id << 8) | 0x23)
    b .Lexception_fatal
    .balign 128
.endm
EXCEPTION_VECTOR 0x22
.purgem EXCEPTION_VECTOR
.popsection
.pushsection .text.exception_handlers, "ax"
.Lexception_fatal:
    b .Lhandlers_exit
.popsection
.Lhandlers_init_success:
    mov code_error, #0
.Lhandlers_exit:
''')
            output = root / "main.s"
            result = subprocess.run([str(SA), str(root / "main.sa"), "-o", str(output)],
                                    capture_output=True, text=True)
            self.assertEqual(result.returncode, 0, result.stderr)
            gas = output.read_text()
            self.assertIn('.pushsection .text.exception_vectors, "ax"\n', gas)
            self.assertIn('.purgem EXCEPTION_VECTOR\n.popsection\n', gas)
            self.assertIn('mov w0, #((\\id << 8) | 0x23)', gas)
            self.assertNotIn('mov @w0', gas)
            if ASSEMBLER:
                assembled = subprocess.run([ASSEMBLER, str(output), "-o", str(root / "main.o")],
                                           capture_output=True, text=True)
                self.assertEqual(assembled.returncode, 0, assembled.stderr)

    def test_section_stack_and_directive_forms(self):
        for source, code in [
            ('.popsection\n', 'SA_SECTION_STACK'),
            ('.pushsection .text.foo, "ax"\n', 'SA_SECTION_STACK'),
            ('.pushsection .text.foo, "bad"\n.popsection\n', 'SA_INVALID_OPERAND'),
            ('.pushsection\n', 'SA_OPERAND_COUNT'),
            ('.purgem\n', 'SA_OPERAND_COUNT'),
            ('.purgem M, N\n', 'SA_OPERAND_COUNT'),
            ('.popsection .text\n', 'SA_OPERAND_COUNT'),
        ]:
            with self.subTest(source=source):
                result, gas = self.compile(source)
                self.assertNotEqual(result.returncode, 0)
                self.assertIn(code, result.stderr)
                self.assertIsNone(gas)

    def test_reselecting_same_section_after_register_instruction(self):
        same, gas = self.compile('.section .text.boot, "ax"\nreg u64 value\n'
                                 'mov value, #1\n.section .text.boot, "ax"\n'
                                 'mov value, #2\n')
        self.assertEqual(same.returncode, 0, same.stderr)
        self.assertEqual(gas.count('.section .text.boot'), 2)
        changed, _ = self.compile('.section .text.boot, "ax"\nreg u64 value\n'
                                  'mov value, #1\n.section .data, "aw"\n')
        self.assertIn('SA_REQUIRES_CFG', changed.stderr)


if __name__ == "__main__":
    unittest.main()
