#!/usr/bin/env python3
"""Direct local calls and return-address preservation."""

import json
import pathlib
import shutil
import subprocess
import sys
import tempfile
import unittest

SA = pathlib.Path(sys.argv.pop(1)).resolve()
ASSEMBLER = shutil.which('aarch64-none-elf-as')


class LocalCalls(unittest.TestCase):
    def run_sa(self, source, *options):
        with tempfile.TemporaryDirectory() as tmp:
            input_path = pathlib.Path(tmp, 'input.sa')
            output_path = pathlib.Path(tmp, 'output.s')
            input_path.write_text(source)
            result = subprocess.run([str(SA), str(input_path), '-o', str(output_path),
                                     *options], capture_output=True, text=True)
            gas = output_path.read_text() if output_path.exists() else None
            if result.returncode == 0 and ASSEMBLER:
                asm = subprocess.run([ASSEMBLER, str(output_path), '-o', str(pathlib.Path(tmp, 'output.o'))],
                                     capture_output=True, text=True)
                self.assertEqual(asm.returncode, 0, asm.stderr)
            return result, gas

    def reject(self, source, code):
        result, gas = self.run_sa(source, '--diagnostics=json')
        self.assertNotEqual(result.returncode, 0, source)
        self.assertIsNone(gas)
        diagnostic = json.loads(result.stderr)['diagnostics'][0]
        self.assertEqual(diagnostic['code'], code, diagnostic)
        return diagnostic

    def test_call_returns_with_values_written_in_callee(self):
        source = '''reg u64 a
reg u64 b
bl foo
str a, [@sp]
str b, [@sp, #8]
b done
foo:
mov a, #0
mov b, #1
ret
done:
wfi
'''
        result, gas = self.run_sa(source)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(gas.count('    bl foo\n'), 1)
        self.assertEqual(gas.count('    ret\n'), 1)
        self.assertIn('    mov x0, #0\n', gas)
        self.assertIn('    mov x1, #1\n', gas)
        self.assertNotIn('x30', gas)
        result, _ = self.run_sa(source, '--report-cfg', '--report-format=json')
        cfg = json.loads(result.stdout)['reports']['cfg']
        self.assertEqual(cfg[2]['successors'], [6])
        self.assertEqual(cfg[9]['successors'], [3])

    def test_fixed_registers_and_brace_scope(self):
        source = '''{
reg u64 a @x0
reg u64 b @x1
bl foo
str a, [@sp]
str b, [@sp, #8]
b done
foo:
mov a, #0
mov b, #1
ret
done:
}
'''
        result, gas = self.run_sa(source)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn('bl .Lsa_s1_foo', gas)
        self.assertIn('mov x0, #0', gas)
        self.assertIn('mov x1, #1', gas)

    def test_return_flow_checks_initialization(self):
        self.reject('''reg u64 a
bl foo
str a, [@sp]
b done
foo:
cbz @x1, skip
mov a, #1
skip:
ret
done:
''', 'SA_REGISTER_UNINITIALIZED')

    def test_call_contract_boundaries(self):
        self.reject('ret\n', 'SA_CALL_CONTRACT_REQUIRED')
        self.reject('''bl foo
b done
foo:
mov @x30, #1
ret
done:
''', 'SA_RETURN_ADDRESS_CLOBBER')
        self.reject('''bl foo
b done
foo:
ret @x1
done:
''', 'SA_CALL_CONTRACT_REQUIRED')
        self.reject('''bl foo
bl foo
b done
foo:
ret
done:
''', 'SA_CALL_CONTRACT_REQUIRED')
        self.reject('''bl foo
b done
foo:
bl bar
ret
bar:
ret
done:
''', 'SA_CALL_CONTRACT_REQUIRED')
        self.reject('''outer:
{
bl outer
}
''', 'SA_CALL_CONTRACT_REQUIRED')
        self.reject('''.global foo
bl foo
b done
foo:
ret
done:
''', 'SA_CALL_CONTRACT_REQUIRED')
        self.reject('''reg u64 outer
{
bl foo
b done
foo:
mov outer, #1
ret
done:
}
''', 'SA_CALL_CONTRACT_REQUIRED')
        self.reject('''bl foo
b done
foo:
{
reg u64 local
mov local, #1
}
ret
done:
''', 'SA_CALL_CONTRACT_REQUIRED')


if __name__ == '__main__':
    unittest.main()
