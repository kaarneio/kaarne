// SPDX-License-Identifier: AGPL-3.0-or-later
// web/ui/list.js — dataTable(), pager(), keyedList(). pager() unifies
// search.js:174 (pagerControl), workPlans.js:196 (its own duplicate) and
// browse.js:117's inline Previous/Next pair — all three are the exact same
// Prev/Next-off-hasMore shape (never a fabricated "page N
// of M", since /api/search's scope="all" merge has no cheap single COUNT).
//
// Kit-only: imports only dom.js's el/clear, nothing from a view.

import { el, clear } from '../dom.js';

// dataTable({columns, rows, emptyText}) — columns: [{label, render(row) ->
// node|string|null, className?, headerClassName?}]. A plain, non-live
// table; keyedList() below is the patchable sibling for a list that mutates
// in place after the initial render.
export function dataTable({ columns, rows, emptyText = 'Nothing here yet.' }) {
  if (!rows.length) return el('p', { class: 'muted' }, emptyText);
  return el('table', {},
    el('thead', {}, el('tr', {}, columns.map((c) => el('th', { class: c.headerClassName }, c.label)))),
    el('tbody', {}, rows.map((row) => el('tr', {},
      columns.map((c) => el('td', { class: c.className }, c.render(row)))))));
}

// pager(page, hasMore, goToPage) — the Prev/Next pair every paginated view
// already renders, byte-identical across its three prior hand-rolled copies.
export function pager(page, hasMore, goToPage) {
  return el('div', { class: 'pager' },
    el('button', { class: 'btn btn-small', type: 'button', disabled: page <= 1, onclick: () => goToPage(page - 1) }, 'Previous'),
    el('span', { class: 'pager-page' }, `Page ${page}`),
    el('button', { class: 'btn btn-small', type: 'button', disabled: !hasMore, onclick: () => goToPage(page + 1) }, 'Next'));
}

// keyedList(host, {key, renderItem, emptyText}) — a live list bound to a
// host element, keyed by key(item), that patches by key instead of a full
// clear()+rebuild on every change: the "patch from the echoed row" shape
// the design calls for (a create card slides into the top of
// the list it creates into — upsert(item, true) is that insertion point).
// Returns { set(items), upsert(item, atStart?), remove(id) }.
export function keyedList(host, { key, renderItem, emptyText = 'Nothing here yet.' }) {
  const nodesByKey = new Map();
  let count = 0;
  let emptyNode = null;

  function syncEmpty() {
    if (count === 0) {
      if (!emptyNode) { emptyNode = el('p', { class: 'muted ui-keyed-list-empty' }, emptyText); host.append(emptyNode); }
    } else if (emptyNode) {
      emptyNode.remove();
      emptyNode = null;
    }
  }

  function set(items) {
    clear(host);
    nodesByKey.clear();
    for (const item of items) {
      const node = renderItem(item);
      nodesByKey.set(key(item), node);
      host.append(node);
    }
    count = items.length;
    syncEmpty();
  }

  function upsert(item, atStart = false) {
    const k = key(item);
    const node = renderItem(item);
    const existing = nodesByKey.get(k);
    if (existing) {
      existing.replaceWith(node);
    } else {
      count += 1;
      if (atStart) host.insertBefore(node, host.firstChild);
      else host.append(node);
    }
    nodesByKey.set(k, node);
    syncEmpty();
  }

  function remove(id) {
    const node = nodesByKey.get(id);
    if (!node) return;
    node.remove();
    nodesByKey.delete(id);
    count -= 1;
    syncEmpty();
  }

  return { set, upsert, remove };
}
