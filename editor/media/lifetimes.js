'use strict';

const vscode = acquireVsCodeApi();
const filter = document.getElementById('filter');
const shown = document.getElementById('shown');
const cards = Array.from(document.querySelectorAll('.lifetime-card'));

if (filter && shown) {
  filter.addEventListener('input', () => {
    const query = filter.value.trim().toLowerCase();
    let visible = 0;
    for (const card of cards) {
      card.hidden = Boolean(query && !card.dataset.search.includes(query));
      if (!card.hidden) visible++;
    }
    shown.textContent = `${visible} of ${cards.length} shown`;
  });
}

function openSource(target) {
  const item = target.closest('[data-source-path][data-source-line]');
  if (!item) return;
  const line = Number(item.dataset.sourceLine);
  if (Number.isInteger(line) && line > 0)
    vscode.postMessage({ type: 'openSource', path: item.dataset.sourcePath, line });
}

document.addEventListener('click', event => openSource(event.target));
document.addEventListener('keydown', event => {
  if (event.key !== 'Enter' && event.key !== ' ') return;
  if (!event.target.closest('.end-node')) return;
  event.preventDefault();
  openSource(event.target);
});
