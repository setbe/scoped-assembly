#!/usr/bin/env python3
"""Pure .sah imports affect SA analysis without adding GAS source."""

import pathlib
import subprocess
import sys
import tempfile
import unittest


SA = pathlib.Path(sys.argv.pop(1)).resolve()


class Headers(unittest.TestCase):
    def run_tree(self, files, entry="main.sa", *, check=False, depfile=False):
        with tempfile.TemporaryDirectory() as tmp:
            root = pathlib.Path(tmp)
            for name, source in files.items():
                path = root / name
                path.parent.mkdir(parents=True, exist_ok=True)
                path.write_text(source)
            output = root / "output.s"
            dependencies = root / "output.d"
            command = [str(SA), str(root / entry)]
            if check:
                command.append("--check")
            else:
                command += ["-o", str(output)]
                if depfile:
                    command += ["--depfile", str(dependencies)]
            result = subprocess.run(command, capture_output=True, text=True)
            gas = output.read_text() if output.exists() else None
            deps = dependencies.read_text() if dependencies.exists() else None
            return result, gas, deps

    def test_repeated_and_diamond_imports_emit_no_header_text(self):
        files = {
            "main.sa": '''#include "left.sah"
#include "right.sah"
#include "./shared.sah"
reg u32 value
mov value, #SHARED_VALUE
ldr @w1, [@x2, Header.offset]
tbnz @w1, #Flags.ready.shift, done
done:
''',
            "left.sah": '#include "shared.sah"\n',
            "right.sah": '#include "./shared.sah"\n',
            "shared.sah": '''// Compile-time declarations only.
const SHARED_VALUE = 3
struct Header:
    offset: u32
END Header
bits Flags : u32:
    ready: 2
END Flags
assert Flags.ready.mask == 4
''',
        }
        result, gas, deps = self.run_tree(files, depfile=True)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(gas, "    mov w0, #3\n    ldr w1, [x2, #0]\n    tbnz w1, #2, done\ndone:\n")
        self.assertNotIn("shared.sah", gas)
        self.assertEqual(deps.count("shared.sah"), 1)
        self.assertIn("left.sah", deps)
        self.assertIn("right.sah", deps)

    def test_header_inside_scope_is_available_globally(self):
        files = {
            "main.sa": '''mov @w0, #LIMIT
{
#include "limit.sah"
}
mov @w1, #LIMIT
''',
            "limit.sah": "const LIMIT = 7\n",
        }
        result, gas, _ = self.run_tree(files)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(gas, "    mov w0, #7\n    mov w1, #7\n")

    def test_header_can_be_checked_and_emits_empty_gas(self):
        files = {"device.sah": '''const VALUE = 9
assert VALUE == 9
macro put_value(destination):
    mov destination, #VALUE
END put_value
'''}
        result, gas, _ = self.run_tree(files, "device.sah", check=True)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIsNone(gas)
        result, gas, _ = self.run_tree(files, "device.sah")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(gas, "")

    def test_sa_macro_from_header_expands_only_at_call_sites(self):
        files = {
            "main.sa": '''reg u64 counter @x0
mov counter, #0
increment(counter)
#include "macros.sah"
#include "./macros.sah"
increment(counter)
''',
            "macros.sah": '''macro increment(target):
    reg u64 step
    mov step, #1
    add target, target, step
END increment
''',
        }
        result, gas, _ = self.run_tree(files)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(gas.count("    add x0, x0, "), 2)
        self.assertEqual(gas.count("    mov x0, #0"), 1)
        self.assertNotIn("macro", gas)
        self.assertNotIn("END", gas)
        self.assertNotIn("increment", gas)

    def test_header_macro_calls_do_not_keep_dead_values_in_allocation_states(self):
        files = {
            "main.sa": '#include "choices.sah"\n' +
                ''.join(f'reg u64 result_{i}\n' for i in range(18)) +
                ''.join(f'choose(result_{i})\n' for i in range(18)),
            "choices.sah": '''macro choose(destination):
    cbz @x0, alternate
    mov destination, #1
    b done
    alternate:
    mov destination, #2
    done:
END choose
''',
        }
        result, gas, _ = self.run_tree(files)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(gas.count('    mov '), 36)
        self.assertNotIn('mov x2,', gas)
        self.assertNotIn('macro choose', gas)

    def test_distinct_headers_cannot_redeclare_the_same_macro(self):
        definition = "macro clear(destination):\n    mov destination, #0\nEND clear\n"
        result, gas, _ = self.run_tree({
            "main.sa": '#include "a.sah"\n#include "b.sah"\n',
            "a.sah": definition,
            "b.sah": definition,
        })
        self.assertNotEqual(result.returncode, 0)
        self.assertIsNone(gas)
        self.assertIn("SA_MACRO_REDECLARED", result.stderr)

    def test_header_macro_instructions_are_checked_when_called(self):
        result, gas, _ = self.run_tree({
            "main.sa": '#include "bad.sah"\ninvalid(@w0)\n',
            "bad.sah": '''macro invalid(destination):
    frobnicate destination
END invalid
''',
        })
        self.assertNotEqual(result.returncode, 0)
        self.assertIsNone(gas)
        self.assertIn("SA_UNSUPPORTED_INSTRUCTION", result.stderr)
        self.assertIn("bad.sah", result.stderr)

    def test_sa_includes_remain_textual_and_repeated(self):
        files = {
            "main.sa": '#include "body.sa"\n#include "body.sa"\n',
            "body.sa": 'mov @w0, #1\n',
        }
        result, gas, _ = self.run_tree(files)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(gas, "    mov w0, #1\n    mov w0, #1\n")

    def test_forbidden_header_content(self):
        cases = {
            "instruction": "mov @w0, #1\n",
            "register": "reg u32 value\n",
            "label": "loop:\n",
            "directive": '.section .text, "ax"\n',
            "gas macro": ".macro M\n.endm\n",
            "scope": "{\n}\n",
            "extern": "extern u64 value\n",
        }
        for name, source in cases.items():
            with self.subTest(name=name):
                result, gas, _ = self.run_tree({
                    "main.sa": '#include "bad.sah"\n',
                    "bad.sah": source,
                })
                self.assertNotEqual(result.returncode, 0)
                self.assertIsNone(gas)
                self.assertIn("bad.sah", result.stderr)
                self.assertIn("SA_HEADER_CONTENT", result.stderr)

    def test_header_cannot_include_sa_and_cycles_are_errors(self):
        result, _, _ = self.run_tree({
            "main.sa": '#include "header.sah"\n',
            "header.sah": '#include "body.sa"\n',
            "body.sa": "mov @w0, #1\n",
        })
        self.assertIn("SA_HEADER_INCLUDE", result.stderr)
        result, _, _ = self.run_tree({
            "main.sa": '#include "a.sah"\n',
            "a.sah": '#include "b.sah"\n',
            "b.sah": '#include "a.sah"\n',
        })
        self.assertIn("SA_INCLUDE_CYCLE", result.stderr)

    def test_distinct_headers_cannot_redeclare_the_same_constant(self):
        result, _, _ = self.run_tree({
            "main.sa": '#include "a.sah"\n#include "b.sah"\n',
            "a.sah": "const VALUE = 1\n",
            "b.sah": "const VALUE = 2\n",
        })
        self.assertIn("SA_DUPLICATE_CONST", result.stderr)

    def test_symlink_alias_is_the_same_header(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = pathlib.Path(tmp)
            (root / "data.sah").write_text("const VALUE = 5\n")
            (root / "alias.sah").symlink_to("data.sah")
            (root / "main.sa").write_text(
                '#include "data.sah"\n#include "alias.sah"\nmov @w0, #VALUE\n'
            )
            output = root / "output.s"
            result = subprocess.run(
                [str(SA), str(root / "main.sa"), "-o", str(output)],
                capture_output=True, text=True,
            )
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertEqual(output.read_text(), "    mov w0, #5\n")


if __name__ == "__main__":
    unittest.main()
