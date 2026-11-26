#!/usr/bin/env python3
"""Per-file external register contracts and editor fragment checks."""

import pathlib
import subprocess
import sys
import tempfile
import unittest


SA = pathlib.Path(sys.argv.pop(1)).resolve()


class ExternContracts(unittest.TestCase):
    def compile(self, files, *args):
        with tempfile.TemporaryDirectory() as tmp:
            root = pathlib.Path(tmp)
            for name, source in files.items():
                path = root / name
                path.parent.mkdir(parents=True, exist_ok=True)
                path.write_text(source)
            output = root / "out.s"
            command = [str(SA), str(root / "main.sa"), *args]
            if "--check" not in args:
                command.extend(["-o", str(output)])
            result = subprocess.run(command, capture_output=True, text=True)
            return result, output.read_text() if output.exists() else None

    def test_included_file_uses_parent_variable(self):
        result, gas = self.compile({
            "main.sa": 'reg u64 code_error @x0\n{\n#include "part.sa"\ncbnz code_error, done\ndone:\n}\n',
            "part.sa": 'extern u64 code_error\nmov code_error, #7\n',
        })
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("mov x0, #7", gas)
        self.assertNotIn("extern", gas)

    def test_nested_contract_and_fragment_mode(self):
        files = {
            "main.sa": 'extern u64 code_error\n#include "child.sa"\nmov code_error, #1\n',
            "child.sa": 'extern u64 code_error\nmov code_error, #2\n',
        }
        result, gas = self.compile(files, "--fragment", "--check")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIsNone(gas)
        result, gas = self.compile(files)
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("SA_EXTERN_UNRESOLVED", result.stderr)
        self.assertIsNone(gas)

    def test_missing_or_mismatched_contract(self):
        files = {"main.sa": '#include "child.sa"\n',
                 "child.sa": 'extern u64 code_error\nmov code_error, #2\n'}
        result, _ = self.compile(files)
        self.assertIn("SA_EXTERN_UNRESOLVED", result.stderr)
        files["main.sa"] = 'reg u32 code_error\n#include "child.sa"\n'
        result, _ = self.compile(files)
        self.assertIn("SA_EXTERN_WIDTH", result.stderr)

    def test_unreachable_include_still_checks_contract(self):
        result, _ = self.compile({
            "main.sa": 'b done\n#include "child.sa"\ndone:\n',
            "child.sa": 'extern u64 code_error\nmov code_error, #2\n',
        })
        self.assertIn("SA_EXTERN_UNRESOLVED", result.stderr)

    def test_contract_requires_active_lifetime(self):
        result, _ = self.compile({
            "main.sa": 'reg u64 code_error\nforget code_error\n#include "child.sa"\n',
            "child.sa": 'extern u64 code_error\nmov code_error, #2\n',
        })
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("SA_REGISTER_USE_AFTER_FORGET", result.stderr)

    def test_header_and_name_validation(self):
        for source, code in [
            ('mov @x0, #1\nextern u64 value\n', "SA_EXTERN_POSITION"),
            ('extern u16 value\n', "SA_EXTERN_DECL"),
            ('extern u64 value @x0\n', "SA_EXTERN_DECL"),
            ('extern u64 value\nextern u32 value\n', "SA_EXTERN_REDECLARED"),
            ('extern u64 __linker\n', "SA_RESERVED_NAME"),
            ('extern u64 SCTLR_EL2\n', "SA_SYSTEM_REGISTER_NAME"),
        ]:
            result, _ = self.compile({"main.sa": source}, "--fragment", "--check")
            self.assertIn(code, result.stderr, source)


if __name__ == "__main__":
    unittest.main()
