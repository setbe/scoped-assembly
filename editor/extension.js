'use strict';

const vscode = require('vscode');
const fs = require('fs');
const path = require('path');
const { spawn } = require('child_process');
const core = require('./core');
const lifetimeMarkup = require('./lifetimes_markup');

const language = { language: 'scoped-assembly', scheme: 'file' };
const tokenTypes = ['variable', 'type', 'function'];
const tokenModifiers = ['declaration'];

function transpilerFor(document, extensionPath) {
  const setting = vscode.workspace.getConfiguration('scopedAssembly', document.uri).get('transpilerPath', '').trim();
  if (setting) return setting;
  const folder = vscode.workspace.getWorkspaceFolder(document.uri);
  if (folder) {
    const local = path.join(folder.uri.fsPath, 'build', 'scoped-asm');
    if (fs.existsSync(local)) return local;
  }
  const bundled = path.join(extensionPath, 'bin', process.platform === 'win32' ? 'scoped-asm.exe' : 'scoped-asm');
  if (fs.existsSync(bundled)) return bundled;
  return 'scoped-asm';
}

function isMain(document) {
  return path.basename(document.uri.fsPath) === 'main.sa';
}

function run(document, extensionPath, fragment = true) {
  const args = [document.uri.fsPath, '--check', '--source-stdin', '--diagnostics=json', '--semantic-json', '-'];
  if (fragment) args.push('--fragment');
  return new Promise(resolve => {
    const executable = transpilerFor(document, extensionPath);
    const child = spawn(executable, args, { cwd: path.dirname(document.uri.fsPath), windowsHide: true });
    let stdout = '';
    let stderr = '';
    let done = false;
    const finish = result => {
      if (done) return;
      done = true;
      clearTimeout(timer);
      resolve(result);
    };
    const timer = setTimeout(() => {
      child.kill();
      finish({ error: 'SA transpiler did not respond within 10 seconds. Check the selected executable and try again.' });
    }, 10000);
    child.on('error', error => finish({ error: error.code === 'ENOENT' ?
      `Cannot find the SA transpiler at ${executable}. Build it with make, install the bundled extension, or set scopedAssembly.transpilerPath.` :
      `Cannot start the SA transpiler at ${executable}: ${error.message}` }));
    child.stdout.on('data', chunk => {
      stdout += chunk;
      if (stdout.length > 16 * 1024 * 1024) child.kill();
    });
    child.stderr.on('data', chunk => {
      stderr += chunk;
      if (stderr.length > 16 * 1024 * 1024) child.kill();
    });
    child.on('close', code => {
      try {
        if (code === 0) {
          const model = JSON.parse(stdout);
          if (model.schemaVersion !== 2) throw new Error('unsupported semantic schema; update the SA transpiler and extension together');
          finish({ model });
        } else {
          const parsed = JSON.parse(stderr);
          if (parsed.schemaVersion !== 1 || !Array.isArray(parsed.diagnostics))
            throw new Error('unsupported diagnostic schema');
          finish({ diagnostics: parsed.diagnostics });
        }
      } catch (error) {
        finish({ error: `The SA transpiler returned an unreadable result (exit code ${code}): ${error.message}${stderr.trim() ? `; output: ${stderr.trim().slice(0, 500)}` : ''}` });
      }
    });
    child.stdin.on('error', () => {});
    child.stdin.end(document.getText());
  });
}

function byteToColumn(line, byteColumn) {
  const bytes = Buffer.from(line, 'utf8');
  return bytes.subarray(0, Math.max(0, byteColumn)).toString('utf8').length;
}

function columnToByte(line, column) {
  return Buffer.byteLength(line.slice(0, column), 'utf8');
}

function rangeFromSource(document, source, name) {
  const line = Math.max(0, source.line - 1);
  let column = Math.max(0, source.column - 1);
  if (document && line < document.lineCount) {
    column = byteToColumn(document.lineAt(line).text, column);
  } else {
    try { column = byteToColumn(fs.readFileSync(source.path, 'utf8').split(/\r?\n/)[line] || '', column); }
    catch (_) { /* Source may have disappeared after analysis. */ }
  }
  return new vscode.Range(line, column, line, column + name.length);
}

function diagnosticRange(document, sourceRange) {
  const startLine = Math.max(0, sourceRange.start.line - 1);
  const endLine = Math.max(0, sourceRange.end.line - 1);
  const startText = document && startLine < document.lineCount ? document.lineAt(startLine).text : '';
  const endText = document && endLine < document.lineCount ? document.lineAt(endLine).text : '';
  return new vscode.Range(startLine, byteToColumn(startText, sourceRange.start.column - 1),
    endLine, byteToColumn(endText, sourceRange.end.column - 1));
}

function activate(context) {
  const models = new Map();
  const rootModels = new Map();
  const rootPending = new Map();
  const pending = new Map();
  const timers = new Map();
  const collections = new Map();
  const revisions = new Map();
  const registerPreviews = new Map();
  const lifetimePanels = new Map();
  const emitter = new vscode.EventEmitter();
  const provider = {
    onDidChange: emitter.event,
    provideTextDocumentContent(uri) {
      if (uri.query === 'registers') {
        const preview = registerPreviews.get(uri.path);
        return preview?.model ? core.registerText(preview.model) :
          `${preview?.error || 'Run Show register allocation from an SA source file.'}\n`;
      }
      const model = models.get(uri.path)?.model;
      if (!model) return 'No generated GAS is available. Check the SA diagnostics for this file and try again.\n';
      if (uri.query === 'gas') return core.gas(model);
      return '';
    }
  };
  context.subscriptions.push(emitter, vscode.workspace.registerTextDocumentContentProvider('sa-preview', provider));

  function clearRegisterPreviews() {
    for (const key of registerPreviews.keys()) {
      registerPreviews.set(key, { error: 'SA source changed. Run Show register allocation again to refresh the whole-tree result.' });
      emitter.fire(vscode.Uri.from({ scheme: 'sa-preview', path: key, query: 'registers' }));
    }
  }

  function invalidateRoots() {
    clearRegisterPreviews();
    for (const root of vscode.workspace.textDocuments) {
      if (root.languageId !== 'scoped-assembly' || root.uri.scheme !== 'file' || !isMain(root)) continue;
      const key = root.uri.fsPath;
      revisions.set(key, (revisions.get(key) || 0) + 1);
      schedule(root);
    }
  }

  if (typeof vscode.workspace.createFileSystemWatcher === 'function') {
    const watcher = vscode.workspace.createFileSystemWatcher('**/*.{sa,sah}');
    context.subscriptions.push(watcher, watcher.onDidChange(invalidateRoots),
      watcher.onDidCreate(invalidateRoots), watcher.onDidDelete(invalidateRoots));
  }

  function collectionFor(key) {
    if (!collections.has(key)) {
      const collection = vscode.languages.createDiagnosticCollection(`scoped-assembly:${collections.size}`);
      collections.set(key, collection);
      context.subscriptions.push(collection);
    }
    return collections.get(key);
  }

  async function analyze(document) {
    if (document.languageId !== 'scoped-assembly' || document.uri.scheme !== 'file') return null;
    const key = document.uri.fsPath;
    const revision = revisions.get(key) || 0;
    if (models.get(key)?.version === document.version && models.get(key)?.revision === revision)
      return models.get(key).model;
    if (pending.get(key)?.version === document.version && pending.get(key)?.revision === revision)
      return pending.get(key).promise;
    const version = document.version;
    const promise = run(document, context.extensionPath).then(async result => {
      if (document.version !== version || (revisions.get(key) || 0) !== revision) return null;
      const collection = collectionFor(key);
      collection.clear();
      if (result.model) {
        models.set(key, { version, revision, model: result.model, result });
      } else {
        models.set(key, { version, revision, model: null, result });
        const entries = result.error ? [{ path: key, code: 'SA_EDITOR', message: result.error,
          severity: 'error', range: { start: { line: 1, column: 1 }, end: { line: 1, column: 2 } } }] : result.diagnostics;
        const byFile = new Map();
        for (const entry of entries || []) {
          const file = path.resolve(entry.path || key);
          const uri = vscode.Uri.file(file);
          const opened = vscode.workspace.textDocuments.find(doc => doc.uri.fsPath === file);
          const range = diagnosticRange(opened, entry.range);
          const severity = entry.severity === 'warning' ? vscode.DiagnosticSeverity.Warning : vscode.DiagnosticSeverity.Error;
          const diagnostic = new vscode.Diagnostic(range,
            entry.help ? `${entry.message}\nHow to fix: ${entry.help}` : entry.message, severity);
          diagnostic.code = entry.code;
          diagnostic.source = 'sa';
          diagnostic.relatedInformation = (entry.related || []).map(related =>
            new vscode.DiagnosticRelatedInformation(
              new vscode.Location(vscode.Uri.file(path.resolve(related.path || file)), diagnosticRange(null, related.range)),
              related.message));
          if (!byFile.has(uri.toString())) byFile.set(uri.toString(), { uri, diagnostics: [] });
          byFile.get(uri.toString()).diagnostics.push(diagnostic);
        }
        for (const value of byFile.values()) collection.set(value.uri, value.diagnostics);
      }
      for (const kind of ['gas', 'registers'])
        emitter.fire(vscode.Uri.from({ scheme: 'sa-preview', path: key, query: kind }));
      if (lifetimePanels.has(key)) void refreshLifetimePanel(key);
      return result.model || null;
    }).finally(() => {
      if (pending.get(key)?.version === version && pending.get(key)?.revision === revision)
        pending.delete(key);
    });
    pending.set(key, { version, revision, promise });
    return promise;
  }

  async function analyzeRoot(document) {
    const key = document.uri.fsPath;
    const version = document.version;
    const revision = revisions.get(key) || 0;
    if (rootModels.get(key)?.version === version && rootModels.get(key)?.revision === revision)
      return rootModels.get(key).model;
    if (rootPending.get(key)?.version === version && rootPending.get(key)?.revision === revision)
      return rootPending.get(key).promise;
    const promise = run(document, context.extensionPath, false).then(result => {
      if (document.version !== version || (revisions.get(key) || 0) !== revision) return null;
      const model = result.model || null;
      rootModels.set(key, { version, revision, model, result });
      return model;
    }).finally(() => {
      if (rootPending.get(key)?.version === version && rootPending.get(key)?.revision === revision)
        rootPending.delete(key);
    });
    rootPending.set(key, { version, revision, promise });
    return promise;
  }

  function schedule(document) {
    if (document.languageId !== 'scoped-assembly' || document.uri.scheme !== 'file') return;
    const key = document.uri.fsPath;
    clearTimeout(timers.get(key));
    const delay = vscode.workspace.getConfiguration('scopedAssembly', document.uri).get('diagnosticDelay', 250);
    timers.set(key, setTimeout(() => { timers.delete(key); void analyze(document); }, delay));
  }

  function sourceLocation(source, name) {
    const sourcePath = path.resolve(source.path);
    const document = vscode.workspace.textDocuments.find(doc => doc.uri.fsPath === sourcePath);
    return new vscode.Location(vscode.Uri.file(sourcePath), rangeFromSource(document, source, name));
  }

  function containsFile(model, file, root) {
    const data = core.index(model);
    const same = source => source?.path && core.samePath(source.path, file, root);
    return data.variables.some(value => same(value.source)) ||
      data.references.some(value => same(value.source)) ||
      data.symbols.some(value => same(value.source)) ||
      data.sourceMap.some(mapping => same(mapping.source) ||
        (mapping.operands || []).some(operand => operand.some(token => same(token.source))));
  }

  function analysisFailure(result, sourcePath, wholeTree = false) {
    const label = wholeTree ? 'Whole-tree analysis' : 'SA analysis';
    if (result?.error) return `${label} of ${sourcePath} failed: ${result.error}`;
    const diagnostic = result?.diagnostics?.[0];
    if (diagnostic) {
      const at = `${diagnostic.path || sourcePath}:${diagnostic.range?.start?.line || 1}:${diagnostic.range?.start?.column || 1}`;
      return `${label} failed at ${at}: [${diagnostic.code}] ${diagnostic.message}${diagnostic.help ? ` How to fix: ${diagnostic.help}` : ''}`;
    }
    return `${label} of ${sourcePath} produced no result. Check that the SA transpiler is installed and try again.`;
  }

  async function verifyModel(document) {
    const roots = isMain(document) ? [document] : vscode.workspace.textDocuments.filter(root =>
      root.languageId === 'scoped-assembly' && root.uri.scheme === 'file' && isMain(root));
    if (!roots.length) return { model: null, reason: 'No main.sa is open. Open the program root and retry.' };
    let found = null;
    let failure = null;
    for (const root of roots) {
      const model = await analyzeRoot(root);
      if (!model) {
        failure ||= analysisFailure(rootModels.get(root.uri.fsPath)?.result, root.uri.fsPath, true);
        continue;
      }
      if (!isMain(document) && !containsFile(model, document.uri.fsPath, path.dirname(root.uri.fsPath))) continue;
      const dirty = vscode.workspace.textDocuments.filter(open =>
        open.languageId === 'scoped-assembly' && open.uri.scheme === 'file' &&
        open.isDirty && open.uri.fsPath !== root.uri.fsPath &&
        containsFile(model, open.uri.fsPath, path.dirname(root.uri.fsPath)));
      if (dirty.length) return { model: null, reason: `Save included file ${dirty[0].uri.fsPath} and retry; whole-tree analysis reads included files from disk.` };
      if (found) return { model: null, reason: `Multiple open main.sa roots include ${document.uri.fsPath}; register allocation is ambiguous.` };
      found = model;
    }
    if (found) return { model: found, reason: null };
    return { model: null, reason: failure ||
      `${document.uri.fsPath} is not part of any open main.sa program. Open the root that includes it.` };
  }

  async function verifiedModel(document) {
    return (await verifyModel(document)).model;
  }

  async function refreshLifetimePanel(key) {
    const panel = lifetimePanels.get(key);
    if (!panel) return;
    const request = ++panel.request;
    const document = vscode.workspace.textDocuments.find(item => item.uri.fsPath === key) ||
      (vscode.window.activeTextEditor?.document?.uri.fsPath === key ? vscode.window.activeTextEditor.document : null);
    const cached = models.get(key);
    if (!document || !cached || cached.version !== document.version || !cached.model) {
      panel.webview.html = lifetimeMarkup.page(null, {
        error: cached?.result ? analysisFailure(cached.result, key) : 'No current SA analysis is available. Reopen the source and try again.',
        styleUri: panel.styleUri, scriptUri: panel.scriptUri, cspSource: panel.webview.cspSource
      });
      return;
    }
    const verified = await verifyModel(document);
    if (lifetimePanels.get(key) !== panel || panel.request !== request ||
        document.version !== cached.version || cached.revision !== (revisions.get(key) || 0)) return;
    const graph = core.lifetimeGraph(verified.model || cached.model);
    panel.locations = new Set();
    for (const lifetime of graph.lifetimes)
      for (const source of [lifetime.declaration, ...lifetime.ends.map(end => end.source)])
        if (source?.path && Number.isInteger(source.line))
          panel.locations.add(`${path.resolve(source.path)}:${source.line}`);
    panel.webview.html = lifetimeMarkup.page(graph, {
      wholeTree: Boolean(verified.model), reason: verified.reason,
      styleUri: panel.styleUri, scriptUri: panel.scriptUri, cspSource: panel.webview.cspSource
    });
  }

  async function showLifetimes() {
    const document = vscode.window.activeTextEditor?.document;
    if (!document || document.languageId !== 'scoped-assembly') return;
    const model = await analyze(document);
    if (!model) {
      vscode.window.showWarningMessage(analysisFailure(models.get(document.uri.fsPath)?.result, document.uri.fsPath));
      return;
    }
    const key = document.uri.fsPath;
    let panel = lifetimePanels.get(key);
    if (!panel) {
      const view = vscode.window.createWebviewPanel('scopedAssembly.lifetimes',
        `SA Lifetimes   ${path.basename(key)}`, vscode.ViewColumn.Beside,
        { enableScripts: true, localResourceRoots: [vscode.Uri.file(path.join(context.extensionPath, 'media'))] });
      const media = name => view.webview.asWebviewUri(vscode.Uri.file(path.join(context.extensionPath, 'media', name)));
      panel = { view, webview: view.webview, request: 0, locations: new Set(),
        styleUri: media('lifetimes.css'), scriptUri: media('lifetimes.js') };
      lifetimePanels.set(key, panel);
      view.onDidDispose(() => lifetimePanels.delete(key));
      view.webview.onDidReceiveMessage(async message => {
        if (message?.type !== 'openSource' || typeof message.path !== 'string' ||
            !Number.isInteger(message.line) || message.line < 1) return;
        const sourcePath = path.resolve(message.path);
        if (!panel.locations.has(`${sourcePath}:${message.line}`)) return;
        const target = await vscode.workspace.openTextDocument(vscode.Uri.file(sourcePath));
        await vscode.window.showTextDocument(target, { viewColumn: vscode.ViewColumn.One,
          selection: new vscode.Range(message.line - 1, 0, message.line - 1, 0), preserveFocus: true });
      });
      view.webview.html = lifetimeMarkup.page(null, {
        error: 'Loading lifetime graph…', styleUri: panel.styleUri,
        scriptUri: panel.scriptUri, cspSource: view.webview.cspSource
      });
    } else {
      // The existing panel keeps its filters while new transpiler data is posted.
      panel.view?.reveal(vscode.ViewColumn.Beside);
    }
    await refreshLifetimePanel(key);
  }

  async function lookup(document, position) {
    const model = await analyze(document);
    if (!model) return null;
    const line = document.lineAt(position.line).text;
    const byteColumn = columnToByte(line, position.character);
    const item = core.symbolAt(model, document.uri.fsPath, position.line, byteColumn, path.dirname(document.uri.fsPath));
    if (!item) return { model, item, verified: false };
    if (item.kind === 'field') return { model, item, verified: true };

    // A fragment allocates its externs and local variables without its include-site context.
    // Its register numbers are useful to the transpiler, but are not valid editor facts.
    const whole = await verifiedModel(document);
    if (!whole) return { model, item, verified: false };
    const candidate = core.symbolAt(whole, document.uri.fsPath, position.line, byteColumn,
      path.dirname(whole.input));
    if (!candidate || candidate.kind !== item.kind ||
        (candidate.kind === 'register' && candidate.variable?.name !== item.variable?.name) ||
        (candidate.kind === 'symbol' && candidate.symbol?.name !== item.symbol?.name))
      return { model, item, verified: false };
    return { model: whole, item: candidate, verified: true };
  }

  context.subscriptions.push(
    vscode.workspace.onDidOpenTextDocument(document => {
      if (document.languageId !== 'scoped-assembly' || document.uri.scheme !== 'file') return;
      clearRegisterPreviews(); schedule(document);
    }),
    vscode.workspace.onDidChangeTextDocument(event => {
      if (event.document.languageId !== 'scoped-assembly' || event.document.uri.scheme !== 'file') return;
      clearRegisterPreviews(); schedule(event.document);
    }),
    vscode.workspace.onDidSaveTextDocument(document => {
      if (document.languageId !== 'scoped-assembly' || document.uri.scheme !== 'file') return;
      clearRegisterPreviews();
      for (const open of vscode.workspace.textDocuments) {
        if (open.languageId !== 'scoped-assembly' || open.uri.scheme !== 'file') continue;
        const key = open.uri.fsPath;
        revisions.set(key, (revisions.get(key) || 0) + 1);
        schedule(open);
      }
      schedule(document);
    }),
    vscode.workspace.onDidChangeConfiguration(event => {
      if (!event.affectsConfiguration('scopedAssembly')) return;
      clearRegisterPreviews();
      for (const open of vscode.workspace.textDocuments) {
        if (open.languageId !== 'scoped-assembly' || open.uri.scheme !== 'file') continue;
        const key = open.uri.fsPath;
        revisions.set(key, (revisions.get(key) || 0) + 1);
        schedule(open);
      }
    }),
    vscode.workspace.onDidCloseTextDocument(document => {
      if (document.languageId !== 'scoped-assembly' || document.uri.scheme !== 'file') return;
      clearRegisterPreviews();
      const key = document.uri.fsPath;
      clearTimeout(timers.get(key));
      timers.delete(key);
      models.delete(key);
      rootModels.delete(key);
      collections.get(key)?.clear();
    }),
    vscode.languages.registerHoverProvider(language, { async provideHover(document, position) {
      const found = await lookup(document, position);
      const item = found?.item;
      if (!item) return null;
      if (item.kind === 'field') {
        const lines = [`**${item.owner}.${item.field.name}**`];
        if (item.fieldKind === 'bits')
          for (const name of ['shift', 'width', 'mask', 'max']) lines.push(`.${name} = ${item.field[name]}`);
        else lines.push(`.offset = ${item.field.offset}`);
        return new vscode.Hover(lines.join('  \n'));
      }
      if (item.kind === 'symbol') return new vscode.Hover(`**${item.symbol.name}**   ${item.symbol.kind}`);
      const variable = item.variable;
      if (!variable) return null;
      const data = core.index(found.model);
      const epoch = data.epochs.find(value => value.id === item.reference?.epoch);
      const register = item.reference?.register || epoch?.register || variable.fixed || 'unassigned';
      const lines = [`**${variable.name}**`, `Type: u${variable.width}`];
      if (found.verified) {
        lines.push(`Physical register: ${register}`,
          `Allocation: ${variable.fixed ? 'fixed' : 'allocated'}`);
      } else {
        lines.push('Allocation: unavailable until main.sa passes the whole-tree check');
      }
      lines.push(`Scope: ${variable.scope}`);
      if (item.reference) lines.push(`Access: ${item.reference.access}   ${item.reference.width}-bit view`);
      return new vscode.Hover(lines.join('  \n'));
    } }),
    vscode.languages.registerDefinitionProvider(language, { async provideDefinition(document, position) {
      const item = (await lookup(document, position))?.item;
      if (!item) return null;
      if (item.kind === 'field') return sourceLocation(item.field.source, item.field.name);
      if (item.kind === 'register' && item.variable) return sourceLocation(item.variable.source, item.variable.name);
      if (item.kind === 'symbol') return sourceLocation(item.symbol.source, item.symbol.name);
      return null;
    } }),
    vscode.languages.registerReferenceProvider(language, { async provideReferences(document, position, context) {
      const found = await lookup(document, position);
      if (!found?.item) return [];
      if (found.item.kind === 'register' && found.item.variable)
        return core.references(found.model, found.item.variable.id)
          .filter((_, index) => context.includeDeclaration || index > 0)
          .map(ref => sourceLocation(ref.source, ref.name));
      if (found.item.kind === 'symbol') {
        const target = found.item.symbol;
        const sites = [];
        if (context.includeDeclaration) sites.push(sourceLocation(target.source, target.name));
        for (const mapping of core.index(found.model).sourceMap)
          for (const operand of mapping.operands || [])
            for (const token of operand)
              if (token.text === target.name) sites.push(sourceLocation(token.source, token.text));
        return sites;
      }
      return [];
    } }),
    vscode.languages.registerDocumentSymbolProvider(language, { async provideDocumentSymbols(document) {
      const model = await analyze(document);
      if (!model) return [];
      const kinds = { register: vscode.SymbolKind.Variable, constant: vscode.SymbolKind.Constant,
        struct: vscode.SymbolKind.Struct, bits: vscode.SymbolKind.Struct,
        macro: vscode.SymbolKind.Function, label: vscode.SymbolKind.Function };
      return core.index(model).symbols.filter(symbol => core.samePath(symbol.source.path, document.uri.fsPath,
        path.dirname(document.uri.fsPath))).map(symbol => {
        const range = rangeFromSource(document, symbol.source, symbol.name);
        return new vscode.DocumentSymbol(symbol.name, symbol.kind, kinds[symbol.kind] || vscode.SymbolKind.Variable,
          range, range);
      });
    } }),
    vscode.languages.registerDocumentSemanticTokensProvider(language, { async provideDocumentSemanticTokens(document) {
      const model = await analyze(document);
      const builder = new vscode.SemanticTokensBuilder();
      if (!model) return builder.build();
      for (const token of core.semanticTokens(model, document.uri.fsPath, path.dirname(document.uri.fsPath))) {
        if (token.line >= document.lineCount) continue;
        const text = document.lineAt(token.line).text;
        const start = byteToColumn(text, token.column);
        const end = byteToColumn(text, token.end);
        builder.push(token.line, start, end - start, tokenTypes.indexOf(token.type),
          token.modifiers.includes('declaration') ? 1 : 0);
      }
      return builder.build();
    } }, new vscode.SemanticTokensLegend(tokenTypes, tokenModifiers))
  );

  async function preview(kind) {
    const document = vscode.window.activeTextEditor?.document;
    if (!document || document.languageId !== 'scoped-assembly') return;
    const model = await analyze(document);
    if (!model) {
      vscode.window.showWarningMessage(analysisFailure(models.get(document.uri.fsPath)?.result, document.uri.fsPath));
      return;
    }
    if (kind === 'registers') {
      const verified = await verifyModel(document);
      registerPreviews.set(document.uri.fsPath, verified.model ? { model: verified.model } :
        { error: verified.reason });
      emitter.fire(vscode.Uri.from({ scheme: 'sa-preview', path: document.uri.fsPath, query: 'registers' }));
    }
    const uri = vscode.Uri.from({ scheme: 'sa-preview', path: document.uri.fsPath, query: kind });
    const virtual = await vscode.workspace.openTextDocument(uri);
    await vscode.window.showTextDocument(virtual, { viewColumn: vscode.ViewColumn.Beside, preview: false });
  }

  context.subscriptions.push(
    vscode.commands.registerCommand('scopedAssembly.previewGas', () => preview('gas')),
    vscode.commands.registerCommand('scopedAssembly.showLifetimes', showLifetimes),
    vscode.commands.registerCommand('scopedAssembly.showRegisters', () => preview('registers'))
  );
  for (const document of vscode.workspace.textDocuments) schedule(document);
}

function deactivate() {}
module.exports = { activate, deactivate };
