#!/usr/bin/env python3
"""Checked AArch64 forms and multiline comment handling."""

import json
import pathlib
import shutil
import subprocess
import sys
import tempfile
import unittest


SA = pathlib.Path(sys.argv.pop(1)).resolve()
ASSEMBLER = shutil.which('aarch64-none-elf-as')


class InstructionsAndComments(unittest.TestCase):
    def compile(self, source, *options):
        temporary = tempfile.TemporaryDirectory()
        root = pathlib.Path(temporary.name)
        input_file = root / 'input.sa'
        output_file = root / 'output.s'
        input_file.write_text(source)
        result = subprocess.run([str(SA), str(input_file), '-o', str(output_file), *options],
                                capture_output=True, text=True)
        return temporary, root, output_file, result

    def test_all_requested_mnemonics_assemble(self):
        source = '''\
reg u64 base @x20
reg u64 out
reg u64 left
reg u64 right
reg u32 byte
mov base, #0
mov left, #1
mov right, #2
movz out, #0
movk out, #0x1234, lsl #16
movn out, #0xff
ubfx out, left, #0, #8
ldrb byte, [base, #1]
strb byte, [base, #2]
ldrb byte, [base], #1
ldp left, right, [base, #-16]
stp left, right, [base, #16]
bic out, left, right
bic out, left, #3
adr out, .Lnext
cmp left, #0
csel out, left, right, eq
.Lnext:
'''
        temporary, root, output, result = self.compile(source)
        with temporary:
            self.assertEqual(result.returncode, 0, result.stderr)
            gas = output.read_text()
            for mnemonic in ('movk', 'movn', 'ubfx', 'ldrb', 'strb', 'ldp',
                             'stp', 'bic', 'adr', 'csel'):
                self.assertIn('    ' + mnemonic + ' ', gas)
            self.assertIn('adr ', gas)
            self.assertIn('.Lnext:\n', gas)
            if ASSEMBLER:
                assembled = subprocess.run([ASSEMBLER, str(output), '-o', str(root / 'output.o')],
                                           capture_output=True, text=True)
                self.assertEqual(assembled.returncode, 0, assembled.stderr)

    def test_invalid_operands_are_rejected(self):
        bad_sources = (
            'movn @w0, #1, lsl #32\n',
            'ubfx @w0, @w1, #31, #2\n',
            'ldrb @x0, [@x1]\n',
            'strb @w0, [@x1, #4096]\n',
            'ldp @x0, @w1, [@sp]\n',
            'ldp @x0, @x0, [@sp]\n',
            'stp @x0, @x1, [@sp, #3]\n',
            'bic @x0, @x1, #0\n',
            'adr @w0, .Ltarget\n.Ltarget:\n',
            'csel @x0, @x1, @w2, eq\n',
            'csel @x0, @x1, @x2, nonsense\n',
        )
        for source in bad_sources:
            with self.subTest(source=source):
                temporary, _, _, result = self.compile(source)
                with temporary:
                    self.assertNotEqual(result.returncode, 0)

    def test_lsl_lsr_immediate_and_register_forms(self):
        source = '''\
reg u64 wide
reg u64 amount
reg u32 narrow
reg u32 narrow_amount
mov wide, #1
mov amount, #2
mov narrow, #1
mov narrow_amount, #2
lsl wide, wide, #63
lsr wide, wide, amount
lsl narrow, narrow, #31
lsr narrow, narrow, narrow_amount
lsl @x0, @x1, @x2
lsr @w3, @w4, #0
'''
        temporary, root, output, result = self.compile(source)
        with temporary:
            self.assertEqual(result.returncode, 0, result.stderr)
            gas = output.read_text()
            self.assertEqual(gas.count('    lsl '), 3)
            self.assertEqual(gas.count('    lsr '), 3)
            if ASSEMBLER:
                assembled = subprocess.run([ASSEMBLER, str(output), '-o', str(root / 'output.o')],
                                           capture_output=True, text=True)
                self.assertEqual(assembled.returncode, 0, assembled.stderr)

    def test_lsl_lsr_reject_invalid_operands(self):
        bad_sources = (
            'lsl @w0, @w1, #32\n',
            'lsr @x0, @x1, #64\n',
            'lsl @x0, @x1, #-1\n',
            'lsr @w0, @x1, #1\n',
            'lsl @x0, @x1, @w2\n',
            'lsr @sp, @x1, #1\n',
            'lsl @x0, @sp, #1\n',
            'lsr @w0, @w1, @wsp\n',
            'lsl @x0, @x1\n',
        )
        for source in bad_sources:
            with self.subTest(source=source):
                temporary, _, _, result = self.compile(source)
                with temporary:
                    self.assertNotEqual(result.returncode, 0)

    def test_lsl_lsr_register_amount_must_be_initialized(self):
        for name in ('lsl', 'lsr'):
            with self.subTest(name=name):
                source = f'reg u64 value\nreg u64 amount\nmov value, #1\n{name} value, value, amount\n'
                temporary, _, _, result = self.compile(source)
                with temporary:
                    self.assertNotEqual(result.returncode, 0)
                    self.assertIn('SA_REGISTER_UNINITIALIZED', result.stderr)

    def test_movk_requires_initialized_variable(self):
        temporary, _, _, result = self.compile('reg u64 value\nmovk value, #1\n')
        with temporary:
            self.assertNotEqual(result.returncode, 0)
            self.assertIn('SA_REGISTER_UNINITIALIZED', result.stderr)

    def test_pair_and_writeback_variable_constraints(self):
        source = '''\
reg u64 base
reg u32 byte
reg u64 first
mov base, #0
ldrb byte, [base], #1
strb byte, [base], #1
adr first, here
{
here:
    mov first, #1
}
'''
        temporary, root, output, result = self.compile(source)
        with temporary:
            self.assertNotEqual(result.returncode, 0)
            self.assertIn('SA_SCOPE_ENTRY', result.stderr)

        source = '''\
reg u64 base
reg u32 byte
mov base, #0
ldrb byte, [base], #1
strb byte, [base], #1
{
    reg u64 target
    adr target, here
here:
    mov target, #1
}
'''
        temporary, root, output, result = self.compile(source)
        with temporary:
            self.assertEqual(result.returncode, 0, result.stderr)
            gas = output.read_text()
            self.assertIn('adr ', gas)
            self.assertIn('.Lsa_s1_here:', gas)
            self.assertIn(', .Lsa_s1_here\n', gas)
            if ASSEMBLER:
                assembled = subprocess.run([ASSEMBLER, str(output), '-o', str(root / 'output.o')],
                                           capture_output=True, text=True)
                self.assertEqual(assembled.returncode, 0, assembled.stderr)

        temporary, _, _, result = self.compile(
            'reg u64 base\nldrb @w0, [base], #1\n')
        with temporary:
            self.assertNotEqual(result.returncode, 0)
            self.assertIn('SA_REGISTER_UNINITIALIZED', result.stderr)

        temporary, _, _, result = self.compile(
            'reg u64 base\nreg u64 item\nmov base, #0\nldp item, item, [base]\n')
        with temporary:
            self.assertNotEqual(result.returncode, 0)
            self.assertIn('SA_OPERAND_CONFLICT', result.stderr)

    def test_block_comments_keep_source_positions_and_strings(self):
        source = '''\
/* opening
    invalid @ text
    another comment */
           // comment-only lines do not need indentation groups
.ascii "/* literal */"
mov /* inline */ @x0, #1 // /* line comment
/* comment */
mov @x1, #2
'''
        temporary, root, output, result = self.compile(source)
        with temporary:
            self.assertEqual(result.returncode, 0, result.stderr)
            gas = output.read_text()
            self.assertIn('.ascii "/* literal */"\n', gas)
            self.assertIn('mov x0, #1\n', gas)
            self.assertIn('mov x1, #2\n', gas)
            self.assertNotIn('invalid', gas)
            if ASSEMBLER:
                assembled = subprocess.run([ASSEMBLER, str(output), '-o', str(root / 'output.o')],
                                           capture_output=True, text=True)
                self.assertEqual(assembled.returncode, 0, assembled.stderr)
        temporary, _, _, result = self.compile('mov @x0, #1\n/* unfinished\n',
                                                '--diagnostics=json')
        with temporary:
            self.assertNotEqual(result.returncode, 0)
            diagnostic = json.loads(result.stderr)['diagnostics'][0]
            self.assertEqual(diagnostic['code'], 'SA_UNTERMINATED_COMMENT')
            self.assertEqual(diagnostic['range']['start']['line'], 2)

    def test_block_comment_inside_gas_macro(self):
        source = '''\
.macro SIMPLE
/* .endm
   ignored */
    mov x0, #1
.endm
SIMPLE
'''
        temporary, root, output, result = self.compile(source)
        with temporary:
            self.assertEqual(result.returncode, 0, result.stderr)
            gas = output.read_text()
            self.assertEqual(gas.count('.endm'), 1)
            if ASSEMBLER:
                assembled = subprocess.run([ASSEMBLER, str(output), '-o', str(root / 'output.o')],
                                           capture_output=True, text=True)
                self.assertEqual(assembled.returncode, 0, assembled.stderr)


if __name__ == '__main__':
    unittest.main()
