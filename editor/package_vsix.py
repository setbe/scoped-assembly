#!/usr/bin/env python3
"""Build a deterministic VSIX without npm or a Marketplace account."""

import json
import pathlib
import sys
import xml.etree.ElementTree as ET
import zipfile


EDITOR = pathlib.Path(__file__).resolve().parent
ROOT = EDITOR.parent
OUTPUT = pathlib.Path(sys.argv[1] if len(sys.argv) > 1 else 'dist/scoped-assembly.vsix')
FILES = [
    'package.json', 'extension.js', 'core.js', 'lifetimes_markup.js', 'language-configuration.json',
    'media/lifetimes.js', 'media/lifetimes.css',
    'syntaxes/scoped-assembly.tmLanguage.json',
    'snippets/scoped-assembly.code-snippets',
]
VS_NS = 'http://schemas.microsoft.com/developer/vsx-schema/2011'
CT_NS = 'http://schemas.openxmlformats.org/package/2006/content-types'


def element(parent, name, text=None, **attrs):
    node = ET.SubElement(parent, f'{{{VS_NS}}}{name}', attrs)
    if text is not None:
        node.text = text
    return node


def manifest(package):
    ET.register_namespace('', VS_NS)
    root = ET.Element(f'{{{VS_NS}}}PackageManifest', {'Version': '2.0.0'})
    meta = element(root, 'Metadata')
    element(meta, 'Identity', Language='en-US', Id=package['name'],
            Version=package['version'], Publisher=package['publisher'])
    element(meta, 'DisplayName', package['displayName'])
    element(meta, 'Description', package['description'])
    element(meta, 'Tags', 'scoped-assembly,sa')
    element(meta, 'Categories', 'Programming Languages')
    element(meta, 'GalleryFlags', '')
    properties = element(meta, 'Properties')
    for key, value in {
        'Microsoft.VisualStudio.Code.Engine': package['engines']['vscode'],
        'Microsoft.VisualStudio.Code.ExtensionDependencies': '',
        'Microsoft.VisualStudio.Code.ExtensionPack': '',
        'Microsoft.VisualStudio.Code.ExtensionKind': 'workspace',
        'Microsoft.VisualStudio.Code.LocalizedLanguages': '',
        'Microsoft.VisualStudio.Code.EnabledApiProposals': '',
        'Microsoft.VisualStudio.Services.GitHubFlavoredMarkdown': 'true',
        'Microsoft.VisualStudio.Services.Content.Pricing': 'Free',
    }.items():
        element(properties, 'Property', Id=key, Value=value)
    installation = element(root, 'Installation')
    element(installation, 'InstallationTarget', Id='Microsoft.VisualStudio.Code')
    element(root, 'Dependencies')
    assets = element(root, 'Assets')
    element(assets, 'Asset', Type='Microsoft.VisualStudio.Code.Manifest',
            Path='extension/package.json', Addressable='true')
    return ET.tostring(root, encoding='utf-8', xml_declaration=True)


def content_types():
    ET.register_namespace('', CT_NS)
    root = ET.Element(f'{{{CT_NS}}}Types')
    for ext, mime in [('json', 'application/json'), ('vsixmanifest', 'text/xml'),
                      ('js', 'application/javascript'), ('css', 'text/css'),
                      ('code-snippets', 'application/json')]:
        ET.SubElement(root, f'{{{CT_NS}}}Default', Extension=ext, ContentType=mime)
    return ET.tostring(root, encoding='utf-8', xml_declaration=True)


def add(archive, name, data, executable=False):
    info = zipfile.ZipInfo(name, date_time=(1980, 1, 1, 0, 0, 0))
    info.compress_type = zipfile.ZIP_DEFLATED
    info.external_attr = (0o755 if executable else 0o644) << 16
    archive.writestr(info, data)


def main():
    package = json.loads((EDITOR / 'package.json').read_text())
    for entry in FILES:
        if not (EDITOR / entry).is_file():
            raise FileNotFoundError(entry)
    transpiler_name = 'scoped-asm.exe' if sys.platform == 'win32' else 'scoped-asm'
    transpiler = ROOT / 'build' / transpiler_name
    if not transpiler.is_file():
        raise FileNotFoundError(f'build the SA transpiler first: {transpiler}')
    OUTPUT.parent.mkdir(parents=True, exist_ok=True)
    with zipfile.ZipFile(OUTPUT, 'w') as archive:
        add(archive, '[Content_Types].xml', content_types())
        add(archive, 'extension.vsixmanifest', manifest(package))
        for entry in FILES:
            add(archive, 'extension/' + entry, (EDITOR / entry).read_bytes())
        add(archive, 'extension/bin/' + transpiler_name, transpiler.read_bytes(), executable=True)
    print(OUTPUT)


if __name__ == '__main__':
    main()
