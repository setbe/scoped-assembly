#!/usr/bin/env python3
"""Struct and bits declarations belong to the global type namespace."""

import json
import pathlib
import subprocess
import sys
import tempfile
import unittest


SA = pathlib.Path(sys.argv.pop(1)).resolve()


class ScopedTypes(unittest.TestCase):
    def run_sa(self, source, *options):
        with tempfile.TemporaryDirectory() as tmp:
            path = pathlib.Path(tmp, "main.sa")
            path.write_text(source)
            return subprocess.run([str(SA), str(path), *options], capture_output=True, text=True)

    def test_named_scope_exports_both_types(self):
        source = """\
.word Packet.payload
scope definitions:
    bits Flags : u32:
        ready: 3
    END Flags
    struct Packet:
        header: u8
        payload: u64
    END Packet
END definitions
.word Flags.ready.mask
assert offsetof(Packet.payload) == 8
"""
        result = self.run_sa(source, "--check", "--semantic-json", "-")
        self.assertEqual(result.returncode, 0, result.stderr)
        model = json.loads(result.stdout)
        self.assertEqual(model["bitTypes"][0]["fields"][0]["mask"], "8")
        self.assertEqual(model["reports"]["layout"][0]["fields"][1]["offset"], "8")
        self.assertIn({"kind": "bits", "owner": "Flags", "name": "ready"},
                      [{key: value for key, value in ref.items() if key != "source"}
                       for ref in model["fieldReferences"]])

    def test_brace_scope_and_include_export_types(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = pathlib.Path(tmp)
            (root / "types.sa").write_text("""\
{
    struct Header:
        tag: u8
        data: u64
    END Header
    bits Status : u64:
        valid: 0
    END Status
}
""")
            main = root / "main.sa"
            main.write_text("""\
#include "types.sa"
scope consumer:
    .word Header.data
    .word Status.valid.mask
END consumer
""")
            result = subprocess.run([str(SA), str(main), "-o", str(root / "output.s")],
                                    capture_output=True, text=True)
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertEqual((root / "output.s").read_text(), ".word 8\n.word 1\n")

    def test_duplicate_names_in_different_scopes_are_rejected(self):
        for first, second in [("struct T:\n    a: u8\nEND T", "struct T:\n    b: u16\nEND T"),
                              ("bits T : u8:\n    a: 0\nEND T", "bits T : u8:\n    b: 1\nEND T"),
                              ("struct T:\n    a: u8\nEND T", "bits T : u8:\n    b: 1\nEND T")]:
            with self.subTest(first=first, second=second):
                source = "{\n" + "\n".join("    " + line for line in first.splitlines()) + "\n}\n" + \
                         "{\n" + "\n".join("    " + line for line in second.splitlines()) + "\n}\n"
                result = self.run_sa(source, "--check")
                self.assertNotEqual(result.returncode, 0)
                self.assertIn("SA_DUPLICATE_", result.stderr)


if __name__ == "__main__":
    unittest.main()
