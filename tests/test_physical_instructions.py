#!/usr/bin/env python3
"""Physical instructions and AArch64 assembler checks."""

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
    def translate(self, text, *args):
        with tempfile.TemporaryDirectory() as tmp:
            source = pathlib.Path(tmp, "input.sa")
            output = pathlib.Path(tmp, "output.s")
            source.write_text(text)
            result = subprocess.run(
                [str(SA), str(source), "-o", str(output), *args],
                capture_output=True, text=True,
            )
            return result, output.read_text() if output.exists() else None

    def check_reject(self, text, code):
        result, emitted = self.translate(text)
        self.assertNotEqual(result.returncode, 0, text)
        self.assertIsNone(emitted)
        self.assertIn(code, result.stderr)

    @unittest.skipUnless(ASSEMBLER and OBJDUMP, "AArch64 binutils required")
    def test_positive_assembled_and_ordered(self):
        with tempfile.TemporaryDirectory() as tmp:
            source = ROOT / "tests/fixtures/physical_instructions_positive.sa"
            generated = pathlib.Path(tmp, "output.s")
            obj = pathlib.Path(tmp, "output.o")
            subprocess.run([str(SA), str(source), "-o", str(generated)], check=True)
            gas = generated.read_text()
            self.assertNotIn("@", gas)
            self.assertEqual(len([x for x in gas.splitlines() if x.startswith("    ") and not x.lstrip().startswith(".")]), 13)
            subprocess.run([ASSEMBLER, str(generated), "-o", str(obj)], check=True)
            dump = subprocess.run([OBJDUMP, "-d", str(obj)], check=True,
                                  capture_output=True, text=True).stdout
            # One machine instruction for each SA instruction occurrence.
            encoded = [line for line in dump.splitlines() if "\t" in line and ":" in line]
            self.assertEqual(len(encoded), 13, dump)
            again = pathlib.Path(tmp, "again.s")
            subprocess.run([str(SA), str(source), "-o", str(again)], check=True)
            self.assertEqual(generated.read_bytes(), again.read_bytes())

    def test_cli_check_does_not_emit(self):
        with tempfile.TemporaryDirectory() as tmp:
            source = pathlib.Path(tmp, "input.sa")
            source.write_text("add @x0, @x1, @x2\n")
            result = subprocess.run([str(SA), str(source), "--check"], capture_output=True)
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertEqual(list(pathlib.Path(tmp).glob("*.s")), [])

    def test_positive_minimal(self):
        result, gas = self.translate("add @x0, @x1, @x2\n")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(gas, "    add x0, x1, x2\n")

    def test_asciz_literal_after_branch_in_instruction_stream(self):
        source = '''reg u64 message_address @x0
adr message_address, .Lmessage
b .Lafter_literal
.Lmessage: .asciz "Hello, #1"
.p2align 2
.Lafter_literal:
mov message_address, #0
'''
        result, gas = self.translate(source)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn('.Lmessage:\n.asciz "Hello, #1"\n.p2align 2\n', gas)
        self.assertIn('b .Lafter_literal\n', gas)
        if ASSEMBLER:
            with tempfile.TemporaryDirectory() as tmp:
                path = pathlib.Path(tmp) / 'literal.s'
                path.write_text(gas)
                assembled = subprocess.run(
                    [ASSEMBLER, str(path), '-o', str(path.with_suffix('.o'))],
                    capture_output=True, text=True,
                )
                self.assertEqual(assembled.returncode, 0, assembled.stderr)

    def test_reachable_embedded_literal_is_rejected(self):
        self.check_reject('reg u64 address @x0\nmov address, #0\n'
                          '.Lmessage: .asciz "unsafe fallthrough"\n', 'SA_REQUIRES_CFG')

    def test_negative_forms(self):
        cases = [
            ("add x0, @x1, @x2\n", "SA_INVALID_OPERAND"),
            ("add @x0, @x1, #0x1000000\n", "SA_INVALID_OPERAND"),
            ("add @x0, @x1, @w2\n", "SA_INVALID_OPERAND"),
            ("add @sp, @x1, @x2\n", "SA_INVALID_OPERAND"),
            ("and @sp, @x1, @x2\n", "SA_INVALID_OPERAND"),
            ("ldr @x0, [@w1]\n", "SA_INVALID_OPERAND"),
            ("ldr @x0, [@x1, #7]\n", "SA_INVALID_OPERAND"),
            ("str @x0, [@x1, #-8]\n", "SA_INVALID_OPERAND"),
            ("cbz @sp, there\nthere:\n", "SA_INVALID_OPERAND"),
            ("b nowhere\n", "SA_UNDEFINED_LABEL"),
            ("b.al there\nthere:\n", "SA_UNSUPPORTED_FORM"),
            ("mov @sp, @x1\n", "SA_INVALID_OPERAND"),
            ("mrs @x0, @Unknown_EL2\n", "SA_INVALID_OPERAND"),
            (".macro m\n", "SA_GAS_MACRO_SYNTAX"),
            (".byte 256\n", "SA_INVALID_OPERAND"),
            (".hword 65536\n", "SA_INVALID_OPERAND"),
            (".balign 3\n", "SA_INVALID_OPERAND"),
            (".p2align 17\n", "SA_INVALID_OPERAND"),
            (".space 1048577\n", "SA_INVALID_OPERAND"),
            (".section text\n", "SA_INVALID_OPERAND"),
            (".type symbol, %unknown\n", "SA_INVALID_OPERAND"),
            (".size symbol, -1\n", "SA_INVALID_OPERAND"),
            (".section .text; mov x0, x1\n", "SA_INVALID_CHARACTER"),
            ("name:\nname:\n", "SA_DUPLICATE_LABEL"),
        ]
        for text, code in cases:
            with self.subTest(text=text):
                self.check_reject(text, code)

    def test_invalid_utf8(self):
        with tempfile.TemporaryDirectory() as tmp:
            source = pathlib.Path(tmp, "input.sa")
            source.write_bytes(b"add @x0, @x1, @x2\n\xff")
            result = subprocess.run([str(SA), str(source), "--check"],
                                    capture_output=True, text=True)
            self.assertIn("SA_INVALID_UTF8", result.stderr)

    @unittest.skipUnless(ASSEMBLER, "AArch64 assembler required")
    def test_boundary_forms_assemble(self):
        forms = [
            "add @sp, @sp, #4096",
            "sub @wsp, @wsp, #4095",
            "add @xzr, @xzr, @xzr",
            "cmp @sp, #4096",
            "cmp @xzr, @xzr",
            "ldr @wzr, [@sp, #0]",
            "str @xzr, [@x0, #32760]",
            "and @xzr, @xzr, @xzr",
            "ldr @w0, [@x1]",
            "str @x0, [@x1]",
            "cmp @w0, @w1",
        ]
        with tempfile.TemporaryDirectory() as tmp:
            source = pathlib.Path(tmp, "edges.sa")
            gas = pathlib.Path(tmp, "edges.s")
            obj = pathlib.Path(tmp, "edges.o")
            source.write_text("\n".join(forms) + "\n")
            subprocess.run([str(SA), str(source), "-o", str(gas)], check=True)
            subprocess.run([ASSEMBLER, str(gas), "-o", str(obj)], check=True)

    @unittest.skipUnless(ASSEMBLER, "AArch64 assembler required")
    def test_all_conditional_branches_assemble(self):
        conditions = "eq ne cs cc mi pl vs vc hi ls ge lt gt le".split()
        source_text = "target:\n" + "".join(f"b.{c} target\n" for c in conditions)
        result, gas = self.translate(source_text)
        self.assertEqual(result.returncode, 0, result.stderr)
        with tempfile.TemporaryDirectory() as tmp:
            path = pathlib.Path(tmp, "conditions.s")
            path.write_text(gas)
            subprocess.run([ASSEMBLER, str(path), "-o", str(path.with_suffix(".o"))], check=True)

    def test_parser_rejections(self):
        cases = [
            ("add @x0, @x1,\n@x2\n", "SA_SYNTAX"),
            ("add @x0, [@x1\n", "SA_SYNTAX"),
            (".ascii \"bad\\q\"\n", "SA_INVALID_OPERAND"),
            ("  add @x0, @x1, @x2\n", "SA_INVALID_INDENT"),
            ("add @x0, @x1, @x2\r", "SA_INVALID_CHARACTER"),
        ]
        for text, code in cases:
            with self.subTest(text=text):
                self.check_reject(text, code)


if __name__ == "__main__":
    unittest.main()
