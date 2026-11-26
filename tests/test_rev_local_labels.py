#!/usr/bin/env python3
"""Regression coverage for REV and GAS-local labels inside SA braces."""

import pathlib
import shutil
import subprocess
import sys
import tempfile
import unittest


SA = pathlib.Path(sys.argv.pop(1)).resolve()
ASSEMBLER = shutil.which('aarch64-none-elf-as')


class RevLocalLabels(unittest.TestCase):
    def compile(self, source):
        directory = tempfile.TemporaryDirectory()
        root = pathlib.Path(directory.name)
        input_path = root / 'input.sa'
        output_path = root / 'output.s'
        input_path.write_text(source)
        result = subprocess.run([str(SA), str(input_path), '-o', str(output_path)],
                                capture_output=True, text=True)
        return directory, root, output_path, result

    def test_rev_and_local_branch(self):
        source = '''\
{
    reg u32 auto_word
    mov auto_word, #1
    rev auto_word, auto_word
    reg u32 word @w2
    mov word, #1
    rev word, word
    b .Ldone
.Ldone:
    rev @x3, @x4
}
'''
        directory, root, output, result = self.compile(source)
        with directory:
            self.assertEqual(result.returncode, 0, result.stderr)
            gas = output.read_text()
            self.assertRegex(gas, r'rev w[0-9]+, w[0-9]+\n')
            self.assertIn('rev w2, w2\n', gas)
            self.assertIn('rev x3, x4\n', gas)
            self.assertIn('b .Ldone\n', gas)
            self.assertIn('.Ldone:\n', gas)
            if ASSEMBLER:
                assembled = subprocess.run([ASSEMBLER, str(output), '-o', str(root / 'output.o')],
                                           capture_output=True, text=True)
                self.assertEqual(assembled.returncode, 0, assembled.stderr)

    def test_rev_rejects_invalid_forms(self):
        for source in ('rev @w0, @x1\n', 'rev @sp, @x0\n', 'rev @x0\n'):
            with self.subTest(source=source):
                directory, _, _, result = self.compile(source)
                with directory:
                    self.assertNotEqual(result.returncode, 0)

    def test_gas_macro_inside_braces_reaches_local_label(self):
        source = '''\
reg u64 error_code @x0
{
    .macro EXCEPTION_VECTOR id
        mov error_code, #((\\id << 8) | 0x23)
        b .Lexception_fatal
        .balign 128
    .endm

    b .Lafter
    .Lexception_fatal:
        mov @x1, #0
    .Lafter:
        EXCEPTION_VECTOR 1
}
'''
        directory, root, output, result = self.compile(source)
        with directory:
            self.assertEqual(result.returncode, 0, result.stderr)
            gas = output.read_text()
            self.assertIn('mov x0, #((\\id << 8) | 0x23)', gas)
            self.assertIn('b .Lexception_fatal\n', gas)
            self.assertIn('.Lexception_fatal:\n', gas)
            self.assertIn('EXCEPTION_VECTOR 1\n', gas)
            if ASSEMBLER:
                assembled = subprocess.run([ASSEMBLER, str(output), '-o', str(root / 'output.o')],
                                           capture_output=True, text=True)
                self.assertEqual(assembled.returncode, 0, assembled.stderr)


if __name__ == '__main__':
    unittest.main()
