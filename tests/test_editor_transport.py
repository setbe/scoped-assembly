#!/usr/bin/env python3
"""Editor transport and extension packaging."""

import json
import pathlib
import os
import subprocess
import sys
import tempfile
import unittest
import xml.etree.ElementTree as ET
import zipfile


SA = pathlib.Path(sys.argv.pop(1)).resolve()
ROOT = pathlib.Path(__file__).resolve().parents[1]


class FeatureTests(unittest.TestCase):
    def test_stdin_uses_unsaved_root_and_resolves_includes(self):
        with tempfile.TemporaryDirectory() as tmp:
            directory = pathlib.Path(tmp)
            root = directory / 'root.sa'
            root.write_text('bad saved content\n')
            (directory / 'child.sa').write_text('mov @x1, #2\n')
            result = subprocess.run(
                [str(SA), str(root), '--source-stdin', '--check', '--semantic-json', '-'],
                input='#include "child.sa"\nmov @x0, #1\n', text=True, capture_output=True)
            self.assertEqual(result.returncode, 0, result.stderr)
            model = json.loads(result.stdout)
            self.assertEqual(model['schemaVersion'], 2)
            self.assertEqual([item['gas'].strip() for item in model['reports']['instructions']],
                             ['mov x1, #2', 'mov x0, #1'])
            self.assertEqual(model['reports']['instructions'][0]['source']['path'],
                             str(directory / 'child.sa'))
            self.assertEqual(model['reports']['instructions'][1]['source']['path'], str(root))

            bad = subprocess.run(
                [str(SA), str(root), '--source-stdin', '--check', '--diagnostics=json',
                 '--semantic-json', '-'],
                input='reg u64 value\nstr value, [@sp]\n', text=True, capture_output=True)
            self.assertNotEqual(bad.returncode, 0)
            self.assertEqual(bad.stdout, '')
            diagnostic = json.loads(bad.stderr)['diagnostics'][0]
            self.assertEqual(diagnostic['code'], 'SA_REGISTER_UNINITIALIZED')
            self.assertEqual(diagnostic['path'], str(root))
            self.assertEqual(diagnostic['range']['start']['line'], 2)

    def test_vsix_layout(self):
        with tempfile.TemporaryDirectory() as tmp:
            output = pathlib.Path(tmp) / 'scoped-assembly.vsix'
            subprocess.run(['python3', str(ROOT / 'editor/package_vsix.py'), str(output)], check=True,
                           capture_output=True, text=True)
            with zipfile.ZipFile(output) as archive:
                names = set(archive.namelist())
                self.assertIn('extension.vsixmanifest', names)
                self.assertIn('[Content_Types].xml', names)
                self.assertIn('extension/package.json', names)
                self.assertIn('extension/extension.js', names)
                self.assertIn('extension/core.js', names)
                self.assertIn('extension/lifetimes_markup.js', names)
                self.assertIn('extension/media/lifetimes.js', names)
                self.assertIn('extension/media/lifetimes.css', names)
                transpiler_name = 'scoped-asm.exe' if os.name == 'nt' else 'scoped-asm'
                packaged_transpiler = 'extension/bin/' + transpiler_name
                self.assertIn(packaged_transpiler, names)
                self.assertTrue(archive.getinfo(packaged_transpiler).external_attr >> 16 & 0o111)
                transpiler_copy = pathlib.Path(tmp) / transpiler_name
                transpiler_copy.write_bytes(archive.read(packaged_transpiler))
                transpiler_copy.chmod(0o755)
                version = subprocess.run([str(transpiler_copy), '--version'], capture_output=True, text=True)
                self.assertEqual(version.returncode, 0, version.stderr)
                self.assertIn('scoped-asm 0.12.2', version.stdout)
                package = json.loads(archive.read('extension/package.json'))
                self.assertEqual(package['contributes']['languages'][0]['id'], 'scoped-assembly')
                self.assertEqual(package['contributes']['languages'][0]['extensions'], ['.sa', '.sah'])
                manifest = ET.fromstring(archive.read('extension.vsixmanifest'))
                ns = {'v': 'http://schemas.microsoft.com/developer/vsx-schema/2011'}
                identity = manifest.find('v:Metadata/v:Identity', ns)
                self.assertEqual(identity.attrib['Id'], package['name'])
                self.assertEqual(identity.attrib['Version'], package['version'])


if __name__ == '__main__':
    unittest.main()
