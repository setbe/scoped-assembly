'use strict';

const assert = require('node:assert/strict');
const Module = require('node:module');
const path = require('node:path');
const fs = require('node:fs');
const os = require('node:os');

const providers = {};
const commands = {};
const diagnostics = new Map();
let virtualProvider;
let lifetimeView;
let onOpenDocument;
const noop = () => ({ dispose() {} });
const file = '/tmp/scoped-asm-editor-unsaved.sa';
const staged = fs.mkdtempSync(path.join(os.tmpdir(), 'scoped-asm-editor-'));
fs.mkdirSync(path.join(staged, 'bin'));
fs.copyFileSync(path.resolve(__dirname, '../build/scoped-asm'), path.join(staged, 'bin/scoped-asm'));
fs.chmodSync(path.join(staged, 'bin/scoped-asm'), 0o755);
const document = {
  uri: { fsPath: file, scheme: 'file' }, languageId: 'scoped-assembly', version: 1,
  text: 'reg u64 value\nmov value, #1\ncmp :u32:value, #1\n',
  getText() { return this.text; },
  get lineCount() { return this.text.split('\n').length; },
  lineAt(line) { return { text: this.text.split('\n')[line] }; }
};
const vscode = {
  workspace: {
    textDocuments: [],
    getConfiguration() { return { get(key, fallback) { return fallback; } }; },
    getWorkspaceFolder() { return undefined; },
    registerTextDocumentContentProvider(_scheme, provider) { virtualProvider = provider; return noop(); },
    openTextDocument(uri) {
      const opened = { uri, languageId: uri.scheme === 'sa-preview' ? 'scoped-assembly' : '', text: uri.scheme === 'sa-preview' ?
        virtualProvider.provideTextDocumentContent(uri) : '' };
      onOpenDocument?.(opened);
      return Promise.resolve(opened);
    },
    onDidOpenTextDocument(callback) { onOpenDocument = callback; return noop(); },
    onDidChangeTextDocument: noop, onDidSaveTextDocument: noop,
    onDidCloseTextDocument: noop, onDidChangeConfiguration: noop
  },
  languages: {
    createDiagnosticCollection() { return {
      clear() { diagnostics.clear(); },
      set(uri, values) { diagnostics.set(uri.fsPath, values); }, dispose() {}
    }; },
    registerHoverProvider(_selector, value) { providers.hover = value; return noop(); },
    registerDefinitionProvider(_selector, value) { providers.definition = value; return noop(); },
    registerReferenceProvider(_selector, value) { providers.references = value; return noop(); },
    registerDocumentSymbolProvider(_selector, value) { providers.symbols = value; return noop(); },
    registerDocumentSemanticTokensProvider(_selector, value) { providers.tokens = value; return noop(); },
    setTextDocumentLanguage() { throw new Error('GAS preview must not request the unavailable asm language'); }
  },
  commands: { registerCommand(name, fn) { commands[name] = fn; return noop(); } },
  window: {
    activeTextEditor: { document },
    showTextDocument: async value => { vscode.window.lastPreview = value; },
    showWarningMessage: message => { throw new Error(message); },
    createWebviewPanel(_type, title, _column, options) {
      assert.equal(options.enableScripts, true);
      const webview = {
        cspSource: 'vscode-resource:', html: '', messages: [],
        asWebviewUri(uri) { return `vscode-resource:${uri.fsPath}`; },
        async postMessage(message) { this.messages.push(message); return true; },
        onDidReceiveMessage(callback) { this.receive = callback; return noop(); }
      };
      lifetimeView = { title, webview, onDidDispose: noop, reveal: noop };
      return lifetimeView;
    }
  },
  Uri: {
    file(fsPath) { return { fsPath, scheme: 'file', toString() { return fsPath; } }; },
    from(value) { return value; }
  },
  EventEmitter: class { constructor() { this.event = () => {}; } fire() {} dispose() {} },
  Range: class { constructor(startLine, startCol, endLine, endCol) { Object.assign(this, { startLine, startCol, endLine, endCol }); } },
  Location: class { constructor(uri, range) { Object.assign(this, { uri, range }); } },
  Hover: class { constructor(contents) { this.contents = contents; } },
  Diagnostic: class { constructor(range, message, severity) { Object.assign(this, { range, message, severity }); } },
  DiagnosticRelatedInformation: class {},
  DiagnosticSeverity: { Error: 0, Warning: 1 },
  DocumentSymbol: class { constructor(name, detail, kind, range) { Object.assign(this, { name, detail, kind, range }); } },
  SymbolKind: { Variable: 0, Constant: 1, Struct: 2, Function: 3 },
  SemanticTokensLegend: class {},
  SemanticTokensBuilder: class {
    constructor() { this.tokens = []; }
    push(...args) { this.tokens.push(args); }
    build() { return this.tokens; }
  },
  ViewColumn: { Beside: 2 }
};

const originalLoad = Module._load;
Module._load = function(request, parent, isMain) {
  if (request === 'vscode') return vscode;
  return originalLoad.call(this, request, parent, isMain);
};
const extension = require('../editor/extension');
Module._load = originalLoad;
extension.activate({ subscriptions: [], extensionPath: staged });

(async () => {
  const hover = await providers.hover.provideHover(document, { line: 2, character: 11 });
  assert.doesNotMatch(hover.contents, /Physical register:/);
  const definition = await providers.definition.provideDefinition(document, { line: 2, character: 11 });
  assert.equal(definition.range.startLine, 0);
  assert.equal(definition.range.startCol, 8);
  const references = await providers.references.provideReferences(document, { line: 2, character: 11 }, { includeDeclaration: true });
  assert.equal(references.length, 3);
  const tokens = await providers.tokens.provideDocumentSemanticTokens(document);
  assert.equal(tokens.length, 3);
  await commands['scopedAssembly.previewGas']();
  assert.equal(vscode.window.lastPreview.text, '    mov x0, #1\n    cmp w0, #1\n');
  await commands['scopedAssembly.showLifetimes']();
  assert.match(lifetimeView.webview.html, /media\/lifetimes\.js/);
  assert.match(lifetimeView.webview.html, /Content-Security-Policy/);
  assert.match(lifetimeView.webview.html, /<svg class="lifetime-chart"/);
  assert.match(lifetimeView.webview.html, /value/);
  await lifetimeView.webview.receive({ type: 'openSource', path: '/tmp/not-in-graph.sa', line: 1 });
  assert.notEqual(vscode.window.lastPreview.uri?.fsPath, '/tmp/not-in-graph.sa');
  await lifetimeView.webview.receive({ type: 'openSource', path: file, line: 1 });
  assert.equal(vscode.window.lastPreview.uri.fsPath, file);

  document.version++;
  document.text = 'extern u64 code_error\nmov code_error, #1\n';
  await commands['scopedAssembly.previewGas']();
  assert.match(vscode.window.lastPreview.text, /mov x[0-9]+, #1/);
  assert.equal(diagnostics.size, 0);

  const rootPath = path.join(staged, 'main.sa');
  const childPath = path.join(staged, 'child.sa');
  const childText = 'extern u64 code_error\n{\nreg u64 current_el\nmov current_el, #1\n}\n';
  fs.writeFileSync(childPath, childText);
  const main = {
    uri: vscode.Uri.file(rootPath), languageId: 'scoped-assembly', version: 1, isDirty: false,
    text: 'reg u64 code_error @x0\n#include "child.sa"\nmov code_error, #0\n',
    getText() { return this.text; },
    get lineCount() { return this.text.split('\n').length; },
    lineAt(line) { return { text: this.text.split('\n')[line] }; }
  };
  const child = {
    uri: vscode.Uri.file(childPath), languageId: 'scoped-assembly', version: 1, isDirty: false,
    text: childText,
    getText() { return this.text; },
    get lineCount() { return this.text.split('\n').length; },
    lineAt(line) { return { text: this.text.split('\n')[line] }; }
  };
  vscode.workspace.textDocuments.push(main, child);
  const position = { line: 3, character: 6 };
  const wholeHover = await providers.hover.provideHover(child, position);
  assert.match(wholeHover.contents, /\*\*current_el\*\*/);
  assert.match(wholeHover.contents, /Physical register: x[1-9]/);
  assert.doesNotMatch(wholeHover.contents, /Physical register: x0/);
  vscode.window.activeTextEditor.document = child;
  await commands['scopedAssembly.showRegisters']();
  assert.match(vscode.window.lastPreview.text, /current_el  u64/);
  assert.match(vscode.window.lastPreview.text, /epoch [0-9]+: x[1-9]/);
  const unrelated = {
    uri: vscode.Uri.file(path.join(staged, 'unrelated.sa')),
    languageId: 'scoped-assembly', version: 1, isDirty: true
  };
  vscode.workspace.textDocuments.push(unrelated);
  await commands['scopedAssembly.showRegisters']();
  assert.match(vscode.window.lastPreview.text, /current_el  u64/);
  vscode.workspace.textDocuments.pop();

  child.text = 'extern u64 code_error\n{\nreg u64 current_el\nmov current_el, #1\nrename current_el -> vectors\nmov vectors, #2\n}\n';
  fs.writeFileSync(childPath, child.text);
  child.version++;
  main.version++;
  const renamedHover = await providers.hover.provideHover(child, { line: 5, character: 6 });
  assert.match(renamedHover.contents, /\*\*current_el\*\*/);
  assert.match(renamedHover.contents, /Physical register: x[1-9]/);

  child.isDirty = true;
  await commands['scopedAssembly.showRegisters']();
  assert.match(vscode.window.lastPreview.text, /Save included file .*child\.sa/);
  const dirtyHover = await providers.hover.provideHover(child, { line: 5, character: 6 });
  assert.doesNotMatch(dirtyHover.contents, /Physical register:/);
  child.isDirty = false;
  main.text = '#include "missing.sa"\n';
  main.version++;
  await commands['scopedAssembly.showRegisters']();
  assert.match(vscode.window.lastPreview.text, /Whole-tree analysis failed/);
  assert.match(vscode.window.lastPreview.text, /missing\.sa/);
  const failingRootHover = await providers.hover.provideHover(child, { line: 5, character: 6 });
  assert.doesNotMatch(failingRootHover.contents, /Physical register:/);
  vscode.workspace.textDocuments.splice(vscode.workspace.textDocuments.indexOf(main), 1);
  const fragmentHover = await providers.hover.provideHover(child, { line: 5, character: 6 });
  assert.doesNotMatch(fragmentHover.contents, /Physical register:/);
  vscode.workspace.textDocuments.splice(vscode.workspace.textDocuments.indexOf(child), 1);
  vscode.window.activeTextEditor.document = document;

  const metadataText = 'bits Flags : u64:\n    low: 2..4\n    top: 63\nEND Flags\n' +
    'struct Header:\n    tag: u8\n    data: u64\nEND Header\n' +
    '.word Flags.low.mask\n.quad Flags.top.mask\n.word offsetof(Header.data)\n' +
    'struct Outer:\n    prefix: u8\n    inner: Header\nEND Outer\n.word Outer.inner.data\n';
  const metadata = {
    uri: vscode.Uri.file(path.join(staged, 'metadata.sa')),
    languageId: 'scoped-assembly', version: 1, text: metadataText,
    getText() { return this.text; },
    get lineCount() { return this.text.split('\n').length; },
    lineAt(line) { return { text: this.text.split('\n')[line] }; }
  };
  const at = (line, name) => ({ line, character: metadata.lineAt(line).text.indexOf(name) + 1 });
  const bitDeclaration = await providers.hover.provideHover(metadata, at(1, 'low'));
  assert.match(bitDeclaration.contents, /\.shift = 2/);
  assert.match(bitDeclaration.contents, /\.width = 3/);
  assert.match(bitDeclaration.contents, /\.mask = 28/);
  assert.match(bitDeclaration.contents, /\.max = 7/);
  const bitReference = await providers.hover.provideHover(metadata, at(8, 'low'));
  assert.equal(bitReference.contents, bitDeclaration.contents);
  const wideMask = await providers.hover.provideHover(metadata, at(9, 'top'));
  assert.match(wideMask.contents, /\.mask = 9223372036854775808/);
  const structDeclaration = await providers.hover.provideHover(metadata, at(6, 'data'));
  assert.match(structDeclaration.contents, /\.offset = 8/);
  const structReference = await providers.hover.provideHover(metadata, at(10, 'data'));
  assert.equal(structReference.contents, structDeclaration.contents);
  const fieldDefinition = await providers.definition.provideDefinition(metadata, at(10, 'data'));
  assert.equal(fieldDefinition.range.startLine, 6);
  const nestedField = await providers.hover.provideHover(metadata, at(15, 'data'));
  assert.match(nestedField.contents, /\*\*Header.data\*\*/);
  assert.match(nestedField.contents, /\.offset = 8/);

  document.version++;
  document.text = 'reg u64 value\nstr value, [@sp]\n';
  await providers.tokens.provideDocumentSemanticTokens(document);
  assert.equal(diagnostics.get(file)[0].code, 'SA_REGISTER_UNINITIALIZED');
  console.log('editor integration: ok');
})().catch(error => { console.error(error); process.exitCode = 1; })
  .finally(() => fs.rmSync(staged, { recursive: true, force: true }));
