'use strict';

const assert = require('node:assert/strict');
const fs = require('node:fs');
const path = require('node:path');
const vm = require('node:vm');
const { page } = require('../editor/lifetimes_markup');

const source = (line, file = '/tmp/main.sa') => ({ path: file, line });
const graph = {
  input: '/tmp/main.sa', maximumPressure: 2,
  lifetimes: [
    { name: 'value', scope: 1, width: 64, fixed: null, declaration: source(3),
      epochs: [{ id: 4, register: 'x2', firstLiveLine: 2, lastLiveLine: 6 }],
      ends: [{ kind: 'forget', source: source(9) },
        { kind: 'scope_exit', source: source(14, '/tmp/child.sa') }] },
    { name: 'other', scope: 0, width: 32, fixed: null, declaration: source(1),
      epochs: [], ends: [] }
  ]
};
const options = { wholeTree: true, styleUri: 'vscode-resource:/lifetimes.css',
  scriptUri: 'vscode-resource:/lifetimes.js', cspSource: 'vscode-resource:' };
const html = page(graph, options);
assert.match(html, /<svg class="lifetime-chart"/);
assert.match(html, /<path d="M /);
assert.match(html, /forget   main\.sa:9/);
assert.match(html, /scope_exit   child\.sa:14/);
assert.match(html, /#4   x2   GAS 2-6/);
assert.match(html, /2 of 2 shown/);
assert.match(html, /Content-Security-Policy/);
assert.match(html, /data-source-path="\/tmp\/main.sa" data-source-line="9"/);
assert.match(page(null, { ...options, error: 'Transpiler failed' }), /Transpiler failed/);
assert.match(page({ ...graph, input: '<script>alert(1)</script>' }, options),
  /&lt;script&gt;alert\(1\)&lt;\/script&gt;/);
assert.doesNotMatch(page(graph, options), /Loading lifetime graph/);

const events = {};
const filter = { value: '', addEventListener(name, handler) { events[`filter:${name}`] = handler; } };
const shown = { textContent: '' };
const cards = [
  { dataset: { search: 'value x2 /tmp/main.sa' }, hidden: false },
  { dataset: { search: 'other /tmp/main.sa' }, hidden: false }
];
const messages = [];
const document = {
  getElementById(id) { return id === 'filter' ? filter : id === 'shown' ? shown : null; },
  querySelectorAll() { return cards; },
  addEventListener(name, handler) { events[name] = handler; }
};
vm.runInNewContext(fs.readFileSync(path.resolve(__dirname, '../editor/media/lifetimes.js'), 'utf8'), {
  document, acquireVsCodeApi() { return { postMessage(message) { messages.push(message); } }; }
});
filter.value = 'x2';
events['filter:input']();
assert.deepEqual(cards.map(card => card.hidden), [false, true]);
assert.equal(shown.textContent, '1 of 2 shown');
const sourceNode = { dataset: { sourcePath: '/tmp/main.sa', sourceLine: '9' } };
events.click({ target: { closest() { return sourceNode; } } });
assert.equal(messages.at(-1).type, 'openSource');
assert.equal(messages.at(-1).line, 9);
console.log('lifetime webview: ok');
