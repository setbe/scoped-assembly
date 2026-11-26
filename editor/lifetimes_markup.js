'use strict';

const path = require('path');

function escape(value) {
  return String(value ?? '').replace(/[&<>"']/g, character => ({
    '&': '&amp;', '<': '&lt;', '>': '&gt;', '"': '&quot;', "'": '&#39;'
  })[character]);
}

function location(source) {
  return source?.path ? `${path.basename(source.path)}:${source.line || '?'}` : 'unknown';
}

function sourceAttributes(source) {
  return source?.path && Number.isInteger(source.line) && source.line > 0
    ? ` data-source-path="${escape(source.path)}" data-source-line="${source.line}"`
    : '';
}

function sourceButton(source, label) {
  return `<button type="button" class="source-link"${sourceAttributes(source)}>${escape(label)}</button>`;
}

function chart(lifetime) {
  const ends = lifetime.ends || [];
  const height = 36 + Math.max(1, ends.length) * 44;
  const startY = height / 2;
  const startX = 60;
  const sameFile = ends.filter(end => end.source?.path === lifetime.declaration.path &&
    end.source.line >= lifetime.declaration.line);
  const maxDistance = Math.max(1, ...sameFile.map(end => end.source.line - lifetime.declaration.line));
  let content = `<line x1="${startX}" y1="${startY}" x2="870" y2="${startY}" class="axis"/>` +
    `<circle cx="${startX}" cy="${startY}" r="9" class="start-node"/>` +
    `<text x="${startX + 18}" y="${startY - 15}" class="chart-label">declared   ${escape(location(lifetime.declaration))}</text>`;
  if (!ends.length) {
    content += `<path d="M ${startX + 10} ${startY} L 870 ${startY}" class="path-open"/>` +
      `<text x="880" y="${startY + 5}" text-anchor="end" class="chart-label">open</text>`;
  }
  for (const [index, end] of ends.entries()) {
    const y = 40 + index * 44;
    const distance = end.source?.path === lifetime.declaration.path &&
      end.source.line >= lifetime.declaration.line ? end.source.line - lifetime.declaration.line : null;
    const x = distance === null ? 790 : 390 + 400 * distance / maxDistance;
    content += `<path d="M ${startX + 9} ${startY} C 230 ${startY}, 230 ${y}, ${x} ${y}" class="lifetime-path${end.kind === 'forget' ? ' forget-path' : ''}"/>` +
      `<g class="end-node" tabindex="0" role="button" aria-label="Open ${escape(end.kind)} at ${escape(location(end.source))}"${sourceAttributes(end.source)}>` +
      `<circle cx="${x}" cy="${y}" r="7" class="end-dot"/>` +
      `<text x="${Math.min(x + 13, 850)}" y="${y + 5}" class="chart-label">${escape(end.kind)}   ${escape(location(end.source))}</text>` +
      `<title>${escape(end.kind)}: ${escape(end.source?.path)}:${escape(end.source?.line)}</title></g>`;
  }
  return `<svg class="lifetime-chart" viewBox="0 0 920 ${height}" role="img" aria-label="Lifetime graph for ${escape(lifetime.name)}">${content}</svg>`;
}

function card(lifetime) {
  const epochs = lifetime.epochs || [];
  const epochMarkup = epochs.length ? epochs.map(epoch => {
    const range = epoch.firstLiveLine == null ? 'GAS -' :
      `GAS ${epoch.firstLiveLine}-${epoch.lastLiveLine ?? epoch.firstLiveLine}`;
    return `<span class="epoch">#${escape(epoch.id)}   ${escape(epoch.register || 'unassigned')}   ${escape(range)}</span>`;
  }).join('') : '<span class="muted">none</span>';
  const search = [lifetime.name, lifetime.declaration?.path, `scope ${lifetime.scope}`,
    ...epochs.map(epoch => epoch.register)].join(' ').toLowerCase();
  return `<article class="lifetime-card" data-search="${escape(search)}">` +
    `<div class="card-heading"><div class="identity"><h2>${escape(lifetime.name)}</h2>` +
    `<span class="pill">${lifetime.width ? `u${escape(lifetime.width)}` : 'register'}</span>` +
    `<span class="pill">scope ${escape(lifetime.scope)}</span>` +
    `${lifetime.fixed ? `<span class="pill">fixed ${escape(lifetime.fixed)}</span>` : ''}</div>` +
    sourceButton(lifetime.declaration, `Declared ${location(lifetime.declaration)}`) +
    `</div>${chart(lifetime)}<div class="card-footer"><span class="footer-label">Value epochs</span>${epochMarkup}</div></article>`;
}

function page(graph, options = {}) {
  const csp = `default-src 'none'; style-src ${options.cspSource || "'none'"}; script-src ${options.cspSource || "'none'"};`;
  const head = `<!doctype html><html lang="en"><head><meta charset="utf-8">` +
    `<meta name="viewport" content="width=device-width,initial-scale=1">` +
    `<meta http-equiv="Content-Security-Policy" content="${escape(csp)}">` +
    `<link rel="stylesheet" href="${escape(options.styleUri)}"></head><body><div id="app">`;
  const tail = `</div><script src="${escape(options.scriptUri)}"></script></body></html>`;
  if (!graph) return head + `<p class="empty">${escape(options.error || 'No SA analysis is available.')}</p>` + tail;
  const lifetimes = graph.lifetimes || [];
  const count = lifetimes.reduce((total, item) => total + (item.ends || []).length, 0);
  const stats = [['Lifetimes', lifetimes.length], ['End events', count],
    ['Maximum pressure', graph.maximumPressure ?? 0]].map(([label, value]) =>
    `<div class="stat"><strong>${escape(value)}</strong><span>${escape(label)}</span></div>`).join('');
  const notice = options.wholeTree ? '' : `<p class="notice">${escape(options.reason || 'Fragment analysis. Open main.sa and save included files for a whole-tree view.')}</p>`;
  const cards = lifetimes.map(card).join('') ||
    '<p class="empty" id="empty">This source has no register lifetimes.</p>';
  return head + `<header class="page-header"><div class="eyebrow">SCOPED ASSEMBLY   LIFETIME GRAPH</div>` +
    `<h1>Register lifetimes</h1><p class="subtitle">${escape(graph.input)}</p>${notice}</header>` +
    `<section class="summary">${stats}</section>` +
    `<div class="toolbar"><input id="filter" class="filter" type="search" placeholder="Filter by variable, file, scope or register" aria-label="Filter lifetimes">` +
    `<span id="shown" class="shown">${lifetimes.length} of ${lifetimes.length} shown</span></div>` +
    `<main id="cards" class="cards">${cards}</main>` + tail;
}

module.exports = { page };
