'use strict';

const assert = require('node:assert/strict');
const path = require('node:path');
const core = require('../editor/core');

const root = '/tmp/m9';
const file = path.join(root, 'root.sa');
const source = (line, column, at = file) => ({ path: at, line, column });
const model = {
  input: file,
  reports: {
    registers: {
      maximumPressure: 1,
      variables: [{ id: 0, name: 'value', source: source(1, 9), width: 64, scope: 0, fixed: null }],
      epochs: [{ id: 1, variable: 0, register: 'x0', firstLiveLine: 1, lastLiveLine: 2 }],
      references: [
        { variable: 0, epoch: 1, name: 'value', source: source(2, 5), width: 64, register: 'x0', access: 'write' },
        { variable: 0, epoch: 1, name: 'value', source: source(3, 10), width: 32, register: 'w0', access: 'read' }
      ]
    },
    lifetimes: [{ variable: 0, name: 'value', declaration: source(1, 9), scope: 0,
      valueEpochs: [0, 1], ends: [{ kind: 'forget', source: source(4, 1) }] }],
    symbols: [{ kind: 'register', name: 'value', source: source(1, 9) },
      { kind: 'label', name: '.Lend', source: source(5, 1) }],
    instructions: [{ gas: '    mov x0, #1\n' }, { gas: '    cmp w0, #1\n' }]
  },
  sourceMap: [{ operands: [[{ text: '.Lend', source: source(6, 3) }]] }]
};

assert.equal(core.symbolAt(model, file, 2, 9, root).reference.register, 'w0');
assert.equal(core.symbolAt(model, file, 0, 8, root).variable.name, 'value');
assert.equal(core.symbolAt(model, file, 5, 3, root).symbol.name, '.Lend');
assert.equal(core.references(model, 0).length, 3);
assert.deepEqual(core.semanticTokens(model, file, root).map(token => token.type),
  ['variable', 'variable', 'variable', 'function', 'function']);
assert.equal(core.gas(model), '    mov x0, #1\n    cmp w0, #1\n');
assert.match(core.registerText(model), /epoch 1: x0/);
const graph = core.lifetimeGraph(model);
assert.equal(graph.lifetimes[0].name, 'value');
assert.equal(graph.lifetimes[0].ends[0].kind, 'forget');
assert.equal(graph.lifetimes[0].epochs[0].register, 'x0');
assert.equal(core.samePath('root.sa', file, root), true);
console.log('editor core: ok');
