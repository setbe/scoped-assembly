#!/usr/bin/env python3
"""TBZ/TBNZ operand, CFG, and assembler regression coverage."""

import json
import pathlib
import shutil
import subprocess
import sys
import tempfile
import unittest


SA = pathlib.Path(sys.argv.pop(1)).resolve()
ASSEMBLER = shutil.which('aarch64-none-elf-as')


class BitBranches(unittest.TestCase):
    def compile(self, source, *options):
        temporary = tempfile.TemporaryDirectory()
        root = pathlib.Path(temporary.name)
        input_path = root / 'input.sa'
        output_path = root / 'output.s'
        input_path.write_text(source)
        result = subprocess.run([str(SA), str(input_path), '-o', str(output_path), *options],
                                capture_output=True, text=True)
        return temporary, root, output_path, result

    def test_both_forms_with_views_and_scoped_label(self):
        source = '''\
reg u64 word @x5
mov word, #1
scope body:
    again:
    tbnz word, #63, again
    tbz :u32:word, #31, again
END body
tbnz @xzr, #0, done
done:
'''
        temporary, root, output, result = self.compile(source, '--semantic-json', '-')
        with temporary:
            self.assertEqual(result.returncode, 0, result.stderr)
            gas = output.read_text()
            self.assertIn('tbnz x5, #63, .Lsa_s1_again', gas)
            self.assertIn('tbz w5, #31, .Lsa_s1_again', gas)
            self.assertIn('tbnz xzr, #0, done', gas)
            cfg = json.loads(result.stdout)['reports']['cfg']
            branches = [node for node in cfg if node['name'] in ('tbz', 'tbnz')]
            self.assertEqual(len(branches), 3)
            self.assertTrue(all(len(node['successors']) == 2 for node in branches))
            if ASSEMBLER:
                assembled = subprocess.run([ASSEMBLER, str(output), '-o', str(root / 'output.o')],
                                           capture_output=True, text=True)
                self.assertEqual(assembled.returncode, 0, assembled.stderr)

    def test_invalid_forms(self):
        cases = (
            ('tbnz @w0, #32, done\ndone:\n', 'SA_INVALID_OPERAND'),
            ('tbz @x0, #64, done\ndone:\n', 'SA_INVALID_OPERAND'),
            ('tbnz @x0, #-1, done\ndone:\n', 'SA_INVALID_OPERAND'),
            ('tbnz @wsp, #0, done\ndone:\n', 'SA_INVALID_OPERAND'),
            ('tbz @x0, @x1, done\ndone:\n', 'SA_INVALID_OPERAND'),
            ('tbnz @x0, #1, missing\n', 'SA_UNDEFINED_LABEL'),
            ('tbnz @x0, #1\n', 'SA_OPERAND_COUNT'),
            ('tbz @x0, #1, done, @x1\ndone:\n', 'SA_OPERAND_COUNT'),
        )
        for source, code in cases:
            with self.subTest(source=source):
                temporary, _, _, result = self.compile(source)
                with temporary:
                    self.assertNotEqual(result.returncode, 0)
                    self.assertIn(code, result.stderr)

    def test_variable_must_be_initialized(self):
        for mnemonic in ('tbz', 'tbnz'):
            with self.subTest(mnemonic=mnemonic):
                temporary, _, _, result = self.compile(
                    f'reg u64 word\n{mnemonic} word, #1, done\ndone:\n')
                with temporary:
                    self.assertNotEqual(result.returncode, 0)
                    self.assertIn('SA_REGISTER_UNINITIALIZED', result.stderr)


if __name__ == '__main__':
    unittest.main()
