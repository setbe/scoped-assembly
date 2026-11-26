#!/usr/bin/env python3
"""System-register name protection, TST, and opaque GAS macros."""

import json
import pathlib
import shutil
import subprocess
import sys
import tempfile
import unittest


SA = pathlib.Path(sys.argv.pop(1)).resolve()
ASSEMBLER = shutil.which('aarch64-none-elf-as')


class GasMacrosAndTst(unittest.TestCase):
    def compile(self, source, *args):
        with tempfile.TemporaryDirectory() as tmp:
            root = pathlib.Path(tmp)
            input_file = root / 'input.sa'
            input_file.write_text(source)
            return subprocess.run([str(SA), str(input_file), *map(str, args)],
                                  capture_output=True, text=True)

    def test_system_register_names_are_reserved_case_insensitively(self):
        for name in ('CurrentEL', 'currentel', 'NzCv', 'sCtLr_El2',
                     'TTBR0_EL2', 'Cntvct_El0', 'SPSR_EL2', 'FPCR'):
            with self.subTest(name=name):
                result = self.compile(f'reg u64 {name}\n', '--check', '--diagnostics=json')
                self.assertNotEqual(result.returncode, 0)
                self.assertEqual(json.loads(result.stderr)['diagnostics'][0]['code'],
                                 'SA_SYSTEM_REGISTER_NAME')
        result = self.compile('reg u64 value\nmov value, #1\nrename value -> nZcV\n',
                              '--check', '--diagnostics=json')
        self.assertEqual(json.loads(result.stderr)['diagnostics'][0]['code'],
                         'SA_SYSTEM_REGISTER_NAME')
        unused = self.compile('macro unused():\n    reg u64 cUrReNtEl\nEND unused\n',
                              '--check', '--diagnostics=json')
        self.assertEqual(json.loads(unused.stderr)['diagnostics'][0]['code'],
                         'SA_SYSTEM_REGISTER_NAME')
        self.assertEqual(self.compile('reg u64 nzcv_state\n', '--check').returncode, 0)

    def test_tst_reads_registers_and_sets_named_flags(self):
        source = '''\
reg u64 value
mov value, #1
tst value, #1 -> masked
b.ne masked, done
done:
tst @w0, @w1
'''
        with tempfile.TemporaryDirectory() as tmp:
            root = pathlib.Path(tmp)
            input_file = root / 'input.sa'
            output = root / 'input.s'
            input_file.write_text(source)
            result = subprocess.run([str(SA), str(input_file), '-o', str(output)],
                                    capture_output=True, text=True)
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertRegex(output.read_text(), r'tst x[0-9]+, #1\n')
            self.assertIn('tst w0, w1\n', output.read_text())
            if ASSEMBLER:
                assembled = subprocess.run([ASSEMBLER, str(output), '-o', str(root / 'input.o')],
                                           capture_output=True, text=True)
                self.assertEqual(assembled.returncode, 0, assembled.stderr)
        for bad in ('tst @x0, #0\n', 'tst @sp, @x0\n', 'tst @x0, @w1\n', 'tst @x0\n'):
            with self.subTest(bad=bad):
                self.assertNotEqual(self.compile(bad, '--check').returncode, 0)

    def test_gas_macro_is_preserved_and_assembled_by_gas(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = pathlib.Path(tmp)
            (root / 'vectors.sa').write_text('''\
.macro EXCEPTION_VECTOR id
    mov error_code, #((\\id << 8) | 0x23)
    b .Lexception_fatal
    .balign 128
.endm
''')
            input_file = root / 'input.sa'
            output = root / 'input.s'
            semantic = root / 'semantic.json'
            input_file.write_text('''\
reg u64 error_code @x0
#include "vectors.sa"
.global _start
_start:
EXCEPTION_VECTOR 1
''')
            result = subprocess.run([str(SA), str(input_file), '-o', str(output),
                                     '--semantic-json', str(semantic), '--emit-source-map'],
                                    capture_output=True, text=True)
            self.assertEqual(result.returncode, 0, result.stderr)
            gas = output.read_text()
            self.assertIn('.macro EXCEPTION_VECTOR id\n', gas)
            self.assertIn('mov x0, #((\\id << 8) | 0x23)\n', gas)
            self.assertIn('b .Lexception_fatal\n', gas)
            self.assertIn('.balign 128\n.endm\n', gas)
            self.assertIn('EXCEPTION_VECTOR 1\n', gas)
            self.assertNotIn('mov x0, #((1 << 8)', gas)
            model = json.loads(semantic.read_text())
            self.assertEqual(len(model['sourceMap']), len(gas.splitlines()))
            self.assertEqual(model['sourceMap'][0]['source']['path'], str(root / 'vectors.sa'))
            if ASSEMBLER:
                assembled = subprocess.run([ASSEMBLER, str(output), '-o', str(root / 'input.o')],
                                           capture_output=True, text=True)
                self.assertEqual(assembled.returncode, 0, assembled.stderr)

    def test_gas_macro_errors(self):
        for source, code in [
            ('.macro X id\n    mov @x0, #1\n', 'SA_GAS_MACRO_SYNTAX'),
            ('.macro X id\n.endm\n.macro X id\n.endm\n', 'SA_GAS_MACRO_REDECLARED'),
            ('reg u64 value\n.macro X id\n    mov value, #1\n.endm\n', 'SA_GAS_MACRO_VARIABLE'),
        ]:
            with self.subTest(code=code):
                result = self.compile(source, '--check', '--diagnostics=json')
                self.assertNotEqual(result.returncode, 0)
                self.assertEqual(json.loads(result.stderr)['diagnostics'][0]['code'], code)


if __name__ == '__main__':
    unittest.main()
