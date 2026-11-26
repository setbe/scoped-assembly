#!/usr/bin/env python3
"""Scopes, control flow and definite initialization."""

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
    def compile(self, source):
        with tempfile.TemporaryDirectory() as tmp:
            path = pathlib.Path(tmp, "input.sa")
            output = pathlib.Path(tmp, "output.s")
            path.write_text(source)
            result = subprocess.run([str(SA), str(path), "-o", str(output)], capture_output=True, text=True)
            return result, output.read_text() if output.exists() else None

    def reject(self, source, code):
        result, gas = self.compile(source)
        self.assertNotEqual(result.returncode, 0, source)
        self.assertIsNone(gas)
        self.assertIn(code, result.stderr, source)

    @unittest.skipUnless(ASSEMBLER and OBJDUMP, "AArch64 binutils required")
    def test_fixture_loop_assembles_exact_instruction_count(self):
        with tempfile.TemporaryDirectory() as tmp:
            source = ROOT / "tests/fixtures/control_flow_positive.sa"
            output = pathlib.Path(tmp, "output.s")
            obj = pathlib.Path(tmp, "output.o")
            subprocess.run([str(SA), str(source), "-o", str(output)], check=True)
            gas = output.read_text()
            self.assertIn(".Lsa_s1_again:\n", gas)
            self.assertIn("cbnz x19, .Lsa_s1_again", gas)
            self.assertEqual(gas.count("\n    "), 6)
            subprocess.run([ASSEMBLER, str(output), "-o", str(obj)], check=True)
            dump = subprocess.run([OBJDUMP, "-d", str(obj)], check=True, capture_output=True, text=True).stdout
            encoded = [line for line in dump.splitlines() if "\t" in line and line.strip().split("\t")[0].strip().endswith(":")]
            self.assertEqual(len(encoded), 6)
            repeat = pathlib.Path(tmp, "repeat.s")
            subprocess.run([str(SA), str(source), "-o", str(repeat)], check=True)
            self.assertEqual(output.read_bytes(), repeat.read_bytes())

    def test_scope_exit_and_shadowing(self):
        source = """\
reg u64 a
add a, @x1, #1
scope inner:
    reg u64 a
    add a, @x2, #2
    str a, [@sp]
END inner
str a, [@sp]
"""
        result, gas = self.compile(source)
        self.assertEqual(result.returncode, 0, result.stderr)
        lines = [line.strip() for line in gas.splitlines()]
        self.assertEqual(lines[0], "add x0, x1, #1")
        self.assertEqual(lines[1], "add x1, x2, #2")
        self.assertEqual(lines[2], "str x1, [sp]")
        self.assertEqual(lines[3], "str x0, [sp]")

    def test_disjoint_scopes_reuse_register_and_labels_are_distinct(self):
        source = """\
scope first:
    reg u64 a
    add a, @x1, #1
    again:
    str a, [@sp]
END first
scope second:
    reg u64 b
    add b, @x1, #2
    again:
    str b, [@sp]
END second
"""
        result, gas = self.compile(source)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn(".Lsa_s1_again:\n", gas)
        self.assertIn(".Lsa_s2_again:\n", gas)
        self.assertIn("add x0, x1, #1", gas)
        self.assertIn("add x0, x1, #2", gas)

    def test_branch_out_of_scope_ends_local_lifetime(self):
        source = """\
scope work:
    reg u64 local
    add local, @x1, #1
    b done
END work
done:
add @x2, @x2, #1
"""
        result, gas = self.compile(source)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("    b done\n", gas)
        self.assertNotIn("scope", gas)
        self.reject(source + "str local, [@sp]\n", "SA_UNKNOWN_REGISTER")

    def test_definite_initialization_at_merge(self):
        self.reject("""\
entry start:
    reg u64 condition @x1 in
END start
reg u64 value
cbz condition, merge
add value, @x2, #1
merge:
str value, [@sp]
""", "SA_REGISTER_UNINITIALIZED")

    def test_label_with_register_variables_without_branch(self):
        result, gas = self.compile("reg u64 value\nadd value, @x1, #1\nnext:\nstr value, [@sp]\n")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("next:\n    str x0, [sp]", gas)

    def test_both_arms_initialize_same_variable(self):
        source = """\
entry start:
    reg u64 condition @x1 in
END start
reg u64 value
cbz condition, alternate
add value, @x2, #1
b joined
alternate:
add value, @x3, #2
joined:
str value, [@sp]
"""
        result, gas = self.compile(source)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("add x0, x2, #1", gas)
        self.assertIn("add x0, x3, #2", gas)
        self.assertIn("str x0, [sp]", gas)

    def test_lifetime_and_name_merges(self):
        self.reject("""\
entry start:
    reg u64 condition @x1 in
END start
reg u64 value
add value, @x2, #1
cbz condition, merge
forget value
merge:
add @x3, @x3, #1
""", "SA_LIFETIME_MERGE")
        self.reject("""\
entry start:
    reg u64 condition @x1 in
END start
cbz condition, merge
reg u64 value
merge:
add @x3, @x3, #1
""", "SA_LIFETIME_MERGE")
        self.reject("""\
entry start:
    reg u64 condition @x1 in
END start
reg u64 value
add value, @x2, #1
cbz condition, merge
rename value -> changed
merge:
add @x3, @x3, #1
""", "SA_LIFETIME_MERGE")

    def test_scope_entry_and_duplicate_labels(self):
        self.reject("b inner\nscope work:\n    inner:\n    add @x0, @x0, #1\nEND work\n", "SA_SCOPE_ENTRY")
        self.reject("scope work:\n    label:\n    label:\nEND work\n", "SA_DUPLICATE_LABEL")
        self.reject("scope work:\n  label:\nEND work\n", "SA_INVALID_INDENT")
        self.reject("scope work:\n    label:\nEND other\n", "SA_SYNTAX")
        self.reject(".global other\nentry start:\n    reg u64 input @x0 in\nEND start\nother:\nstr input, [@sp]\n", "SA_ENTRY_CONTRACT")
        self.reject("scope work:\n    .type local, %function\n    local:\n    add @x0, @x0, #1\nEND work\n", "SA_SCOPE_SYMBOL")
        self.reject(".global local\nscope work:\n    local:\n    add @x0, @x0, #1\nEND work\n", "SA_SCOPE_SYMBOL")
        self.reject("scope work:\n    const X = 1\nEND work\n", "SA_SCOPED_COMPTIME_UNSUPPORTED")

    def test_unreachable_semantics_and_validation(self):
        result, gas = self.compile("b done\nreg u64 unreachable\nstr unreachable, [@sp]\ndone:\nadd @x0, @x0, #1\n")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("str x0, [sp]", gas)
        self.reject("b done\nmul @x0, @x1, @x2\ndone:\nadd @x0, @x0, #1\n", "SA_UNSUPPORTED_INSTRUCTION")

    def test_fixed_clobber_on_reachable_path(self):
        self.reject("""\
entry start:
    reg u64 value @x0 in
END start
cbz value, done
add @w0, @w1, #1
done:
str value, [@sp]
""", "SA_FIXED_CLOBBER")
        result, gas = self.compile("""\
scope work:
    reg u64 value @x0
    add value, @x1, #1
END work
add @x0, @x0, #1
""")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("add x0, x0, #1", gas)


if __name__ == "__main__":
    unittest.main()
