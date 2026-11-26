#!/usr/bin/env python3
"""AArch64 forms, system registers and NZCV."""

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
    def compile(self, source, *args):
        with tempfile.TemporaryDirectory() as tmp:
            src = pathlib.Path(tmp, "input.sa")
            out = pathlib.Path(tmp, "output.s")
            src.write_text(source)
            result = subprocess.run([str(SA), str(src), "-o", str(out), *args],
                                    capture_output=True, text=True)
            return result, out.read_text() if out.exists() else None

    def reject(self, source, code, *args):
        result, gas = self.compile(source, *args)
        self.assertNotEqual(result.returncode, 0, source)
        self.assertIsNone(gas)
        self.assertIn(code, result.stderr, source)

    @unittest.skipUnless(ASSEMBLER and OBJDUMP, "AArch64 binutils required")
    def test_positive_forms_assemble_one_for_one(self):
        with tempfile.TemporaryDirectory() as tmp:
            source = ROOT / "tests/fixtures/architectural_effects_positive.sa"
            gas_path = pathlib.Path(tmp, "output.s")
            object_path = pathlib.Path(tmp, "output.o")
            repeat_path = pathlib.Path(tmp, "repeat.s")
            subprocess.run([str(SA), str(source), "-o", str(gas_path), "--target-el=el2"], check=True)
            gas = gas_path.read_text()
            self.assertNotIn("bounds", gas)
            self.assertNotIn("incremented", gas)
            self.assertNotIn("decremented", gas)
            self.assertNotIn("masked", gas)
            self.assertIn("b.lo lower", gas)
            self.assertEqual(sum(line.startswith("    ") for line in gas.splitlines()), 16)
            subprocess.run([ASSEMBLER, str(gas_path), "-o", str(object_path)], check=True)
            dump = subprocess.run([OBJDUMP, "-d", str(object_path)],
                                  capture_output=True, text=True, check=True).stdout
            encoded = [line for line in dump.splitlines() if "\t" in line and
                       line.strip().split("\t")[0].strip().endswith(":")]
            self.assertEqual(len(encoded), 16, dump)
            subprocess.run([str(SA), str(source), "-o", str(repeat_path), "--target-el=el2"], check=True)
            self.assertEqual(gas_path.read_bytes(), repeat_path.read_bytes())

    def test_named_flags_survive_non_clobbering_instructions(self):
        source = """\
cmp @x0, @x1 -> bounds
add @x2, @x2, #1
mrs @x3, @NZCV
b.lo bounds, done
done:
"""
        result, gas = self.compile(source)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("cmp x0, x1", gas)
        self.assertIn("b.lo done", gas)
        self.assertNotIn("bounds", gas)

    def test_wfi_preserves_registers_and_flags(self):
        source = """\
reg u64 value
mov value, #1
cmp value, #1 -> equal
wfi
b.eq equal, done
done:
str value, [@sp]
"""
        result, gas = self.compile(source)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("    wfi\n", gas)
        self.assertIn("    b.eq done\n", gas)
        self.reject("wfi sy\n", "SA_OPERAND_COUNT")
        if ASSEMBLER:
            with tempfile.TemporaryDirectory() as tmp:
                path = pathlib.Path(tmp, "wfi.s")
                path.write_text(gas)
                subprocess.run([ASSEMBLER, str(path), "-o", str(path.with_suffix(".o"))],
                               check=True, capture_output=True, text=True)

    def test_named_flags_with_auto_allocated_destination(self):
        source = """\
reg u64 counter
movz counter, #1
adds counter, counter, #1 -> updated
b.eq updated, done
done:
str counter, [@sp]
"""
        result, gas = self.compile(source)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("movz x0, #1", gas)
        self.assertIn("adds x0, x0, #1", gas)
        self.assertIn("b.eq done", gas)

    def test_flags_clobber_and_merge(self):
        self.reject("""\
cmp @x0, @x1 -> bounds
adds @x2, @x2, #1
b.lo bounds, done
done:
""", "SA_FLAGS_CLOBBER")
        self.reject("""\
cmp @x0, @x1 -> bounds
cbz @x2, alternate
msr @NZCV, @x3
b joined
alternate:
add @x4, @x4, #1
joined:
b.lo bounds, done
done:
""", "SA_FLAGS_CLOBBER")
        self.reject("b.lo missing, done\ndone:\n", "SA_FLAGS_UNDEFINED")

    def test_flags_loop_backedge(self):
        self.reject("""\
cmp @x0, @x1 -> bounds
again:
b.lo bounds, done
adds @x2, @x2, #1
b again
done:
""", "SA_FLAGS_CLOBBER")
        result, gas = self.compile("""\
again:
cmp @x0, @x1 -> bounds
b.lo bounds, done
add @x0, @x0, #1
b again
done:
""")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("b.lo done", gas)

    def test_flag_token_scope_and_duplicate(self):
        self.reject("""\
scope inner:
    cmp @x0, @x1 -> local
END inner
b.eq local, done
done:
""", "SA_FLAGS_UNDEFINED")
        self.reject("cmp @x0, @x1 -> same\ncmp @x2, @x3 -> same\n", "SA_FLAGS_REDECLARED")
        self.reject("add @x0, @x1, #1 -> not_flags\n", "SA_FLAGS_PRODUCER")
        self.reject("msr @NZCV, @x0 -> explicit_flags\n", "SA_FLAGS_PRODUCER")
        self.reject("cmp @x0, @x1 -> flags\n.section .data\n", "SA_REQUIRES_CFG")

    def test_system_register_and_target_rejections(self):
        self.reject("msr @CurrentEL, @x0\n", "SA_INVALID_OPERAND")
        self.reject("mrs @w0, @SCTLR_EL2\n", "SA_INVALID_OPERAND")
        self.reject("mrs @x0, @Unknown_EL2\n", "SA_INVALID_OPERAND")
        self.reject("mrs @x0, @SCTLR_EL2\n", "SA_TARGET_EL", "--target-el=el1")
        self.reject("mrs @x0, @CurrentEL\n", "SA_TARGET_EL", "--target-el=el0")
        result, gas = self.compile("mrs @x0, @SCTLR_EL2\n", "--target-el=el2")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(gas, "    mrs x0, SCTLR_EL2\n")

    def test_new_form_boundaries(self):
        cases = [
            "adds @sp, @x0, #1\n",
            "subs @x0, @x1, #16777216\n",
            "ands @sp, @x1, @x2\n",
            "movz @x0, #65536\n",
            "movz @w0, #1, lsl #32\n",
            "movz @x0, #1, lsl #8\n",
            "dsb bad\n",
            "isb ish\n",
        ]
        for source in cases:
            with self.subTest(source=source):
                self.reject(source, "SA_INVALID_OPERAND")

    @unittest.skipUnless(ASSEMBLER and OBJDUMP, "AArch64 binutils required")
    def test_whitelisted_el2_register_encodings(self):
        names = ["SCTLR_EL2", "TTBR0_EL2", "TCR_EL2", "VBAR_EL2", "HCR_EL2", "MAIR_EL2"]
        source = "".join(f"mrs @x0, @{name}\nmsr @{name}, @x0\n" for name in names)
        result, gas = self.compile(source, "--target-el=el2")
        self.assertEqual(result.returncode, 0, result.stderr)
        with tempfile.TemporaryDirectory() as tmp:
            asm = pathlib.Path(tmp, "system.s")
            obj = pathlib.Path(tmp, "system.o")
            asm.write_text(gas)
            subprocess.run([ASSEMBLER, str(asm), "-o", str(obj)], check=True)
            dump = subprocess.run([OBJDUMP, "-d", str(obj)],
                                  capture_output=True, text=True, check=True).stdout
            encoded = [line for line in dump.splitlines() if "\t" in line and
                       line.strip().split("\t")[0].strip().endswith(":")]
            self.assertEqual(len(encoded), 2 * len(names), dump)

    def test_link_register_and_indirect_edges(self):
        self.reject("""\
entry start:
    reg u64 owner @x30 in
END start
bl target
b done
target:
ret
done:
wfi
""", "SA_FIXED_CLOBBER")
        self.reject("bl target\ntarget:\n", "SA_CALL_CONTRACT_REQUIRED")
        self.reject("br @x0\n", "SA_CONTROL_FLOW_CONTRACT")
        self.reject("blr @x0\n", "SA_CALL_CONTRACT_REQUIRED")
        self.reject("ret\n", "SA_CALL_CONTRACT_REQUIRED")


if __name__ == "__main__":
    unittest.main()
