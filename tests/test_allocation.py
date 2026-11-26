#!/usr/bin/env python3
"""Value epochs and allocation constraints."""

import pathlib
import shutil
import subprocess
import sys
import tempfile
import unittest


SA = pathlib.Path(sys.argv.pop(1)).resolve()
ASSEMBLER = shutil.which("aarch64-none-elf-as")
OBJDUMP = shutil.which("aarch64-none-elf-objdump")


def reserve_except(*kept):
    return "reserve " + ", ".join(f"@x{i}" for i in range(31) if i not in kept) + "\n"


class FeatureTests(unittest.TestCase):
    def compile(self, source, *args):
        with tempfile.TemporaryDirectory() as tmp:
            source_path = pathlib.Path(tmp, "input.sa")
            gas_path = pathlib.Path(tmp, "output.s")
            report_path = pathlib.Path(tmp, "allocation.txt")
            source_path.write_text(source)
            command = [str(SA), str(source_path), "-o", str(gas_path),
                       "--allocation-report", str(report_path), *args]
            result = subprocess.run(command, capture_output=True, text=True)
            return result, (gas_path.read_text() if gas_path.exists() else None), \
                (report_path.read_text() if report_path.exists() else None)

    def test_value_epochs_reassign_one_variable_without_moves(self):
        source = reserve_except(0, 1) + """\
reg u64 a
reg u64 b
reg u64 c
add a, @sp, #1
add b, @sp, #2
str a, [@sp]
add c, @sp, #3
str b, [@sp]
add a, @sp, #4
str c, [@sp]
str a, [@sp]
"""
        result, gas, report = self.compile(source)
        self.assertEqual(result.returncode, 0, result.stderr)
        first = next(line.split(",")[0] for line in gas.splitlines() if "#1" in line)
        second = next(line.split(",")[0] for line in gas.splitlines() if "#4" in line)
        self.assertNotEqual(first, second)
        self.assertEqual(gas.count("    "), 8)
        self.assertIn("epochs=7", report)  # three declaration epochs, four writes

    def test_scoped_reserve_and_explicit_operand_are_local(self):
        source = """\
scope first:
    reserve @x0
    reg u64 a
    add a, @sp, #1
    str a, [@sp]
END first
scope second:
    reg u64 b
    add b, @sp, #2
    str b, [@sp]
END second
"""
        result, gas, _ = self.compile(source)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("add x1, sp, #1", gas)
        self.assertIn("add x0, sp, #2", gas)

    def test_raw_register_value_survives_dead_named_epoch(self):
        source = reserve_except(5) + """\
add @x5, @sp, #1
reg u64 value
add value, @sp, #2
str value, [@sp]
add @x6, @x5, #1
"""
        result, gas, _ = self.compile(source)
        self.assertNotEqual(result.returncode, 0)
        self.assertIsNone(gas)
        self.assertIn("SA_OPERAND_CONFLICT", result.stderr)

    def test_one_live_epoch_keeps_assignment_across_branch_merge(self):
        source = """\
entry start:
    reg u64 condition @x20 in
END start
reg u64 value
add value, @sp, #1
cbz condition, alternate
add @x0, @sp, #2
b joined
alternate:
add @x1, @sp, #2
joined:
str value, [@sp]
"""
        result, gas, report = self.compile(source)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("add x2, sp, #1", gas)
        self.assertIn("str x2, [sp]", gas)
        self.assertIn("fixed condition @x20", report)

    def test_exact_fallback_finds_solution_and_budget_is_distinct(self):
        source = reserve_except(0, 1) + """\
reg u64 a
reg u64 b
reg u64 c
add a, @sp, #1
add b, @sp, #2
str a, [@sp]
add c, @sp, #3
str b, [@sp]
add @x1, @x2, #0
str c, [@sp]
"""
        result, gas, report = self.compile(source)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("solver=exact", report)
        self.assertIn("maximum_pressure=2", report)
        self.assertIn("reserved scope=0:", report)
        self.assertIn("add x1, sp, #2", gas)
        self.assertIn("add x0, sp, #3", gas)
        exhausted, output, _ = self.compile(source, "--allocation-budget", "0")
        self.assertNotEqual(exhausted.returncode, 0)
        self.assertIsNone(output)
        self.assertIn("SA_ALLOCATION_BUDGET", exhausted.stderr)
        self.assertNotIn("SA_ALLOCATION_IMPOSSIBLE", exhausted.stderr)
        repeated, repeated_gas, repeated_report = self.compile(source)
        self.assertEqual(repeated.returncode, 0, repeated.stderr)
        self.assertEqual(gas, repeated_gas)
        self.assertEqual(report, repeated_report)
        printed, _, _ = self.compile(source, "--report-registers")
        self.assertEqual(printed.returncode, 0, printed.stderr)
        self.assertEqual(printed.stdout, report)

    def test_proven_pressure_reports_required_and_available(self):
        source = reserve_except(0, 1) + """\
reg u64 a
reg u64 b
reg u64 c
add a, @sp, #1
add b, @sp, #2
add c, @sp, #3
str a, [@sp]
str b, [@sp]
str c, [@sp]
"""
        result, gas, _ = self.compile(source)
        self.assertNotEqual(result.returncode, 0)
        self.assertIsNone(gas)
        self.assertIn("SA_ALLOCATION_IMPOSSIBLE", result.stderr)
        self.assertIn("required 3 registers, available 2", result.stderr)

    @unittest.skipUnless(ASSEMBLER and OBJDUMP, "AArch64 binutils required")
    def test_epoch_output_assembles_as_written(self):
        source = reserve_except(0, 1) + """\
reg u64 a
reg u64 b
add a, @sp, #1
add b, @sp, #2
str a, [@sp]
str b, [@sp]
"""
        with tempfile.TemporaryDirectory() as tmp:
            src = pathlib.Path(tmp, "input.sa")
            asm = pathlib.Path(tmp, "output.s")
            obj = pathlib.Path(tmp, "output.o")
            src.write_text(source)
            subprocess.run([str(SA), str(src), "-o", str(asm)], check=True)
            self.assertEqual(asm.read_text().count("    "), 4)
            subprocess.run([ASSEMBLER, str(asm), "-o", str(obj)], check=True)
            dump = subprocess.run([OBJDUMP, "-d", str(obj)], check=True,
                                  capture_output=True, text=True).stdout
            encoded = [line for line in dump.splitlines() if "\t" in line and
                       line.strip().split("\t")[0].strip().endswith(":")]
            self.assertEqual(len(encoded), 4)


if __name__ == "__main__":
    unittest.main()
