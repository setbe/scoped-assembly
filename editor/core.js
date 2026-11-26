'use strict';

const path = require('path');

function samePath(a, b, root) {
  if (!a || !b) return false;
  const resolve = value => path.resolve(path.isAbsolute(value) ? value : path.join(root, value));
  return resolve(a) === resolve(b);
}

function span(location, name) {
  const line = Math.max(0, (location.line || 1) - 1);
  const column = Math.max(0, (location.column || 1) - 1);
  return { line, column, end: column + Buffer.byteLength(name || '') };
}

function contains(location, name, line, column) {
  const s = span(location, name);
  return s.line === line && s.column <= column && column < s.end;
}

function index(model) {
  const reports = model.reports || {};
  const registers = reports.registers || {};
  return {
    variables: registers.variables || [],
    epochs: registers.epochs || [],
    references: registers.references || [],
    lifetimes: reports.lifetimes || [],
    layouts: reports.layout || [],
    bitTypes: model.bitTypes || [],
    fieldReferences: model.fieldReferences || [],
    symbols: reports.symbols || [],
    sourceMap: model.sourceMap || [],
    instructions: reports.instructions || [],
    pressure: registers.maximumPressure || 0
  };
}

function symbolAt(model, file, line, column, root) {
  const data = index(model);
  const field = (kind, owner, name) => {
    const types = kind === 'bits' ? data.bitTypes : data.layouts;
    return types.find(type => type.name === owner)?.fields.find(item => item.name === name);
  };
  for (const reference of data.fieldReferences) {
    if (samePath(reference.source.path, file, root) &&
        contains(reference.source, reference.name, line, column)) {
      const item = field(reference.kind, reference.owner, reference.name);
      if (item) return { kind: 'field', fieldKind: reference.kind, owner: reference.owner,
        field: item, reference };
    }
  }
  for (const [kind, types] of [['bits', data.bitTypes], ['struct', data.layouts]])
    for (const type of types)
      for (const item of type.fields)
        if (item.source && samePath(item.source.path, file, root) &&
            contains(item.source, item.name, line, column))
          return { kind: 'field', fieldKind: kind, owner: type.name, field: item, reference: null };
  for (const ref of data.references) {
    if (samePath(ref.source.path, file, root) && contains(ref.source, ref.name, line, column))
      return { kind: 'register', variable: data.variables.find(v => v.id === ref.variable), reference: ref };
  }
  for (const variable of data.variables) {
    if (samePath(variable.source.path, file, root) && contains(variable.source, variable.name, line, column))
      return { kind: 'register', variable, reference: null };
  }
  for (const mapping of data.sourceMap) {
    for (const operand of mapping.operands || []) {
      for (const token of operand) {
        const symbol = data.symbols.find(s => s.name === token.text && s.kind !== 'register');
        if (symbol && samePath(token.source.path, file, root) &&
            contains(token.source, token.text, line, column))
          return { kind: 'symbol', symbol };
      }
    }
  }
  for (const symbol of data.symbols) {
    if (samePath(symbol.source.path, file, root) && contains(symbol.source, symbol.name, line, column))
      return { kind: 'symbol', symbol };
  }
  return null;
}

function references(model, variableId) {
  const data = index(model);
  const variable = data.variables.find(v => v.id === variableId);
  if (!variable) return [];
  return [{ source: variable.source, name: variable.name },
    ...data.references.filter(ref => ref.variable === variableId).map(ref => ({ source: ref.source, name: ref.name }))];
}

function semanticTokens(model, file, root) {
  const data = index(model);
  const tokens = [];
  const add = (location, name, type, modifiers = []) => {
    if (samePath(location.path, file, root)) tokens.push({ ...span(location, name), type, modifiers });
  };
  for (const variable of data.variables) add(variable.source, variable.name, 'variable', ['declaration']);
  for (const ref of data.references) add(ref.source, ref.name, 'variable');
  for (const type of [...data.bitTypes, ...data.layouts])
    for (const field of type.fields)
      if (field.source) add(field.source, field.name, 'variable', ['declaration']);
  for (const ref of data.fieldReferences) add(ref.source, ref.name, 'variable');
  const types = { constant: 'variable', struct: 'type', bits: 'type', macro: 'function', label: 'function' };
  for (const symbol of data.symbols)
    if (types[symbol.kind]) add(symbol.source, symbol.name, types[symbol.kind], ['declaration']);
  for (const mapping of data.sourceMap)
    for (const operand of mapping.operands || [])
      for (const token of operand) {
        const symbol = data.symbols.find(item => item.name === token.text && types[item.kind]);
        if (symbol) add(token.source, token.text, types[symbol.kind]);
      }
  tokens.sort((a, b) => a.line - b.line || a.column - b.column || b.end - a.end);
  return tokens.filter((token, n) => n === 0 || token.line !== tokens[n - 1].line ||
    token.column !== tokens[n - 1].column);
}

function gas(model) {
  return index(model).instructions.map(item => item.gas).join('');
}

function registerText(model) {
  const data = index(model);
  const lines = [`Register allocation - ${model.input}`, `Maximum pressure: ${data.pressure}`, ''];
  for (const variable of data.variables) {
    const epochs = data.epochs.filter(epoch => epoch.variable === variable.id);
    lines.push(`${variable.name}  u${variable.width}  scope ${variable.scope}${variable.fixed ? `  fixed ${variable.fixed}` : ''}`);
    lines.push(`  declared ${variable.source.path}:${variable.source.line}`);
    for (const epoch of epochs)
      lines.push(`  epoch ${epoch.id}: ${epoch.register || 'unassigned'}  GAS ${epoch.firstLiveLine ?? '-'}-${epoch.lastLiveLine ?? '-'}`);
    lines.push('');
  }
  return lines.join('\n');
}

function lifetimeGraph(model) {
  const data = index(model);
  return {
    input: model.input,
    maximumPressure: data.pressure,
    lifetimes: data.lifetimes.map(lifetime => {
      const variable = data.variables.find(item => item.id === lifetime.variable);
      return {
        variable: lifetime.variable,
        name: lifetime.name,
        scope: lifetime.scope,
        width: variable?.width ?? null,
        fixed: variable?.fixed ?? null,
        declaration: lifetime.declaration,
        ends: lifetime.ends || [],
        epochs: (lifetime.valueEpochs || []).map(id => data.epochs.find(epoch => epoch.id === id))
          .filter(Boolean)
      };
    })
  };
}

module.exports = { samePath, span, index, symbolAt, references, semanticTokens, gas, registerText, lifetimeGraph };
