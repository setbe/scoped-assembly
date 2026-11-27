#!/usr/bin/env python3
"""Diagnostics, source maps and build integration."""

import json
import os
import pathlib
import shutil
import subprocess
import sys
import tempfile
import unittest


SA = pathlib.Path(sys.argv.pop(1)).resolve()
ROOT = pathlib.Path(__file__).resolve().parents[1]
ASSEMBLER = shutil.which("aarch64-none-elf-as")
CMAKE = shutil.which("cmake")


class FeatureTests(unittest.TestCase):
    def run_sa(self, path, *args):
        return subprocess.run([str(SA), str(path), *map(str, args)],
                              capture_output=True, text=True)

    def test_json_diagnostics_and_ranges(self):
        with tempfile.TemporaryDirectory() as tmp:
            path = pathlib.Path(tmp, 'bad"name.sa')
            path.write_text("reg u64 value\nstr value, [@sp]\n")
            result = self.run_sa(path, "--check", "--diagnostics=json")
            self.assertNotEqual(result.returncode, 0)
            self.assertEqual(result.stdout, "")
            data = json.loads(result.stderr)
            self.assertEqual(data["schemaVersion"], 1)
            diagnostic = data["diagnostics"][0]
            self.assertEqual(diagnostic["code"], "SA_REGISTER_UNINITIALIZED")
            self.assertIn("Write a value", diagnostic["help"])
            self.assertEqual(diagnostic["path"], str(path))
            self.assertEqual(diagnostic["sourceLine"], "str value, [@sp]")
            self.assertEqual(diagnostic["related"], [])
            self.assertEqual(diagnostic["range"]["start"]["line"], 2)
            self.assertGreater(diagnostic["range"]["end"]["column"],
                               diagnostic["range"]["start"]["column"])
            text_result = self.run_sa(path, "--check")
            self.assertIn("str value, [@sp]", text_result.stderr)
            self.assertIn("^^^^^", text_result.stderr)
            self.assertIn("help: Write a value", text_result.stderr)

            macro = pathlib.Path(tmp, "macro.sa")
            macro.write_text("macro fail_now():\n    str missing, [@sp]\nEND fail_now\nfail_now()\n")
            result = self.run_sa(macro, "--check", "--diagnostics=json")
            self.assertNotEqual(result.returncode, 0)
            macro_diagnostic = json.loads(result.stderr)["diagnostics"][0]
            self.assertIn("expanded from macro", macro_diagnostic["expansionTrace"])
            self.assertEqual(macro_diagnostic["expansion"][0]["kind"], "macro")
            self.assertEqual(macro_diagnostic["expansion"][0]["call"]["line"], 4)

            forgotten = pathlib.Path(tmp, "forgotten.sa")
            forgotten.write_text("reg u64 value\nmov value, #1\nforget value\ncmp value, #1\n")
            result = self.run_sa(forgotten, "--check", "--diagnostics=json")
            self.assertNotEqual(result.returncode, 0)
            diagnostic = json.loads(result.stderr)["diagnostics"][0]
            self.assertEqual(diagnostic["code"], "SA_REGISTER_USE_AFTER_FORGET")
            self.assertEqual(diagnostic["related"][0]["range"]["start"]["line"], 3)

    def test_reports_and_semantic_interface(self):
        source = """\
const PAGE = 4096
struct pair:
    low: u32
    high: u64
END pair
reg u64 value
mov value, #PAGE
cmp value, #4096
"""
        with tempfile.TemporaryDirectory() as tmp:
            path = pathlib.Path(tmp, "input.sa")
            semantic = pathlib.Path(tmp, "semantic.json")
            path.write_text(source)
            reports = ["registers", "lifetimes", "layout", "cfg",
                       "instructions", "macros", "symbols"]
            args = ["--check", "--report-format=json", "--semantic-json", semantic]
            args.extend("--report-" + name for name in reports)
            result = self.run_sa(path, *args)
            self.assertEqual(result.returncode, 0, result.stderr)
            data = json.loads(result.stdout)
            self.assertEqual(set(data["reports"]), set(reports))
            layout = data["reports"]["layout"][0]
            self.assertEqual((layout["name"], layout["size"], layout["alignment"]),
                             ("pair", "16", "8"))
            self.assertEqual({field["name"]: field["offset"] for field in layout["fields"]},
                             {"low": "0", "high": "8"})
            self.assertEqual(data["reports"]["registers"]["variables"][0]["name"], "value")
            references = data["reports"]["registers"]["references"]
            self.assertEqual([(ref["generatedLine"], ref["access"], ref["register"])
                              for ref in references], [(1, "write", "x0"), (2, "read", "x0")])
            self.assertEqual(data["reports"]["symbols"][0]["name"], "PAGE")
            self.assertGreater(len(data["reports"]["cfg"]), 0)
            full = json.loads(semantic.read_text())
            self.assertEqual(full["schemaVersion"], 2)
            self.assertEqual(full["reports"], data["reports"])
            self.assertEqual(len(full["sourceMap"]), 2)
            again = self.run_sa(path, *args)
            self.assertEqual(again.returncode, 0, again.stderr)
            self.assertEqual(again.stdout, result.stdout)
            self.assertEqual(json.loads(semantic.read_text()), full)
            self.assertFalse(pathlib.Path(tmp, "input.s").exists())

    def test_width_view_reference_is_machine_readable(self):
        with tempfile.TemporaryDirectory() as tmp:
            path = pathlib.Path(tmp, "input.sa")
            path.write_text("reg u64 wide\nmov wide, #1\ncmp :u32:wide, #1\n")
            result = self.run_sa(path, "--check", "--report-registers", "--report-format=json")
            self.assertEqual(result.returncode, 0, result.stderr)
            reference = json.loads(result.stdout)["reports"]["registers"]["references"][1]
            self.assertEqual(reference["source"]["path"], str(path))
            self.assertEqual(reference["source"]["line"], 3)
            self.assertEqual(reference["name"], "wide")
            self.assertEqual((reference["width"], reference["register"]), (32, "w0"))

    def test_annotated_gas_and_expansion_source_map(self):
        with tempfile.TemporaryDirectory() as tmp:
            directory = pathlib.Path(tmp)
            included = directory / "included.sa"
            source = directory / "input.sa"
            output = directory / "output.s"
            included.write_text("mov @x1, #2\n")
            source.write_text("""\
#include "included.sa"
macro set_zero():
    mov @x0, #0
END set_zero
set_zero()
""")
            result = self.run_sa(source, "-o", output, "--annotate", "--emit-source-map")
            self.assertEqual(result.returncode, 0, result.stderr)
            lines = output.read_text().splitlines()
            mapping = json.loads(pathlib.Path(str(output) + ".map.json").read_text())
            self.assertEqual(len(lines), len(mapping["mappings"]))
            self.assertEqual(mapping["mappings"][0]["source"]["path"], str(included))
            self.assertEqual(mapping["mappings"][1]["source"]["path"], str(source))
            self.assertTrue(mapping["mappings"][1]["source"]["generated"])
            self.assertIn("expanded from macro", mapping["mappings"][1]
                          ["source"]["expansionTrace"])
            self.assertEqual(mapping["mappings"][1]["source"]["expansion"][0]
                             ["call"]["line"], 5)
            self.assertTrue(all(" // " in line for line in lines))
            self.assertEqual([entry["generatedLine"] for entry in mapping["mappings"]], [1, 2])
            self.assertEqual([entry["gas"] for entry in mapping["mappings"]],
                             [line + "\n" for line in lines])
            if ASSEMBLER:
                subprocess.run([ASSEMBLER, str(output), "-o", str(directory / "output.o")],
                               check=True, capture_output=True, text=True)
            plain = directory / "plain.s"
            self.assertEqual(self.run_sa(source, "-o", plain).returncode, 0)
            self.assertNotIn(" // ", plain.read_text())
            self.assertFalse(pathlib.Path(str(plain) + ".map.json").exists())

    def test_output_paths_and_stdout_conflicts(self):
        with tempfile.TemporaryDirectory() as tmp:
            path = pathlib.Path(tmp, "input.sa")
            path.write_text("mov @x0, #1\n")
            result = self.run_sa(path, "--check", "--emit-source-map", "--diagnostics=json")
            self.assertNotEqual(result.returncode, 0)
            self.assertEqual(json.loads(result.stderr)["diagnostics"][0]["code"], "SA_CLI")
            result = self.run_sa(path, "-o", pathlib.Path(tmp, "output.s"),
                                 "--source-map", path, "--diagnostics=json")
            self.assertNotEqual(result.returncode, 0)
            self.assertEqual(path.read_text(), "mov @x0, #1\n")
            result = self.run_sa(path, "--check", "--semantic-json", "-",
                                 "--report-layout", "--diagnostics=json")
            self.assertNotEqual(result.returncode, 0)

    def test_lifetime_ends_and_nested_expansion_frames(self):
        with tempfile.TemporaryDirectory() as tmp:
            directory = pathlib.Path(tmp)
            source = directory / "input.sa"
            output = directory / "output.s"
            source.write_text("""\
macro set_one(target):
    mov target, #1
END set_one
repeat i in 0..2:
    set_one(@x0)
reg u64 value
mov value, #2
forget value
{
    reg u64 scoped
    mov scoped, #3
}
""")
            result = self.run_sa(source, "-o", output, "--emit-source-map",
                                 "--report-lifetimes", "--report-format=json")
            self.assertEqual(result.returncode, 0, result.stderr)
            reports = json.loads(result.stdout)["reports"]
            self.assertEqual(reports["lifetimes"][0]["ends"][0]["kind"], "forget")
            self.assertEqual(reports["lifetimes"][1]["ends"][0]["kind"], "scope_exit")
            mapping = json.loads(pathlib.Path(str(output) + ".map.json").read_text())["mappings"]
            self.assertEqual([frame["kind"] for frame in mapping[0]["source"]["expansion"]],
                             ["repeat", "macro"])
            self.assertEqual(mapping[0]["source"]["expansion"][0]["name"], "0")
            self.assertEqual(mapping[1]["source"]["expansion"][0]["name"], "1")

    def test_make_integration(self):
        with tempfile.TemporaryDirectory() as tmp:
            path = pathlib.Path(tmp, "input.sa")
            included = pathlib.Path(tmp, "part.sa")
            output = pathlib.Path(tmp, "output.s")
            path.write_text('#include "part.sa"\n')
            included.write_text("mov @x0, #1\n")
            result = subprocess.run(["make", "-C", str(ROOT), "sa-transpile",
                                     "SA_INPUT=" + str(path), "SA_OUTPUT=" + str(output)],
                                    capture_output=True, text=True)
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertEqual(output.read_text(), "    mov x0, #1\n")
            depfile = pathlib.Path(str(output) + ".d").read_text()
            self.assertIn(str(path), depfile)
            self.assertIn(str(included), depfile)

    def test_make_install_updates_and_uninstalls(self):
        with tempfile.TemporaryDirectory() as tmp:
            prefix = pathlib.Path(tmp) / "prefix"
            executable = prefix / "bin" / "scoped-asm"
            executable.parent.mkdir(parents=True)
            executable.write_text("old version\n")

            command = ["make", "-C", str(ROOT), "PREFIX=" + str(prefix)]
            for _ in range(2):
                result = subprocess.run(command + ["install"], capture_output=True, text=True)
                self.assertEqual(result.returncode, 0, result.stderr)
                self.assertEqual(executable.read_bytes(), SA.read_bytes())
                version = subprocess.run([str(executable), "--version"],
                                         capture_output=True, text=True)
                self.assertEqual(version.returncode, 0, version.stderr)
                self.assertIn("scoped-asm 0.12.0", version.stdout)

            result = subprocess.run(command + ["uninstall"], capture_output=True, text=True)
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertFalse(executable.exists())
            result = subprocess.run(command + ["uninstall"], capture_output=True, text=True)
            self.assertEqual(result.returncode, 0, result.stderr)

            staged = pathlib.Path(tmp) / "staged"
            staged_executable = staged / "usr" / "bin" / "scoped-asm"
            staged_command = ["make", "-C", str(ROOT), "PREFIX=/usr", "DESTDIR=" + str(staged)]
            result = subprocess.run(staged_command + ["install"], capture_output=True, text=True)
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertTrue(staged_executable.exists())
            result = subprocess.run(staged_command + ["uninstall"], capture_output=True, text=True)
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertFalse(staged_executable.exists())

    @unittest.skipUnless(CMAKE, "CMake required")
    def test_cmake_integration(self):
        with tempfile.TemporaryDirectory() as tmp:
            directory = pathlib.Path(tmp)
            project = directory / "client"
            project.mkdir()
            (project / "boot.sa").write_text('#include "part.sa"\n')
            (project / "part.sa").write_text("mov @x0, #1\n")
            (project / "CMakeLists.txt").write_text(
                "cmake_minimum_required(VERSION 3.20)\n"
                "project(SAClient LANGUAGES CXX)\n"
                f'add_subdirectory("{ROOT}" sa-transpiler)\n'
                "sa_add_assembly(boot boot.sa)\n")
            build = directory / "build"
            subprocess.run([CMAKE, "-S", str(project), "-B", str(build)],
                           check=True, capture_output=True, text=True)
            subprocess.run([CMAKE, "--build", str(build), "--target", "boot", "--parallel", "8"],
                           check=True, capture_output=True, text=True)
            self.assertEqual((build / "boot.s").read_text(), "    mov x0, #1\n")
            source = project / "part.sa"
            source.write_text("mov @x0, #2\n")
            newer = (build / "boot.s").stat().st_mtime_ns + 2_000_000_000
            os.utime(source, ns=(newer, newer))
            subprocess.run([CMAKE, "--build", str(build), "--target", "boot", "--parallel", "8"],
                           check=True, capture_output=True, text=True)
            self.assertEqual((build / "boot.s").read_text(), "    mov x0, #2\n")


if __name__ == "__main__":
    unittest.main()
