// SPDX-License-Identifier: AGPL-3.0-or-later
// Search results as a right-rail tenant. The top-bar search navigates to
// #/search, which tears a live session page down; with a rail on screen it opens THIS
// section instead, so the transcript keeps streaming:
//   - compact results (first page) of GET /api/search for the query + scope
//     the search was opened with;
//   - a row expands in place to a preview of whatever the hit already carries
//     (memory/task body excerpt, symbol path + kind, file line) — no extra
//     fetch in v1;
//   - "Open" makes a pinned tab (app.js's openInTab, handed in through init —
//     this module never imports app.js, same stateGetter seam as every other
//     tenant) and never touches location.hash;
//   - "Full results" is a plain link to the #/search page for the same query.
// Below 800 px (no rail, style.css) and on bare routes (pop-out) the top bar
// navigates exactly as it always did — searchDestination() below is that rule.
//
// Registers into the shared rail through quickChatTenant.js's passthroughs; the
// rail tenant contract itself (rightRail.js) is untouched. Hits render through
// searchHits.js — the same functions the #/search page uses.
//
// CSP: no el(..., {style: '...'}) — all layout is style.css's .search-tenant-*.

import { api, friendlyMessage } from '../api.js';
import { el, replace, icon, fmtCount } from '../dom.js';
import { registerTenant, activate } from './quickChatTenant.js';
import { memoriesList, workList, fileLinesList, workHitHref } from './searchHits.js';

const TENANT_ID = 'search';
// style.css hides the rail at max-width: 800px — "wider than 800" shows it.
export const RAIL_MIN_VIEWPORT = 800;

const SCOPE_LABELS = { all: 'All', symbols: 'Symbols', memories: 'Memories', files: 'Files', work: 'Work' };
const TYPE_LABELS = { symbol: 'Symbols', memory: 'Memories', work: 'Work', file_line: 'Files' };
const TYPE_TAB = { symbol: 'symbols', memory: 'memories', work: 'work', file_line: 'files' };
const SCOPE_TYPE = { symbols: 'symbol', memories: 'memory', work: 'work', files: 'file_line' };
const PREVIEW_CHARS = 600;

// Pure (exported for the node tests): where does a top-bar submit go?
//   'rail' — open the rail's Search section with the query, stay on the page;
//   'page' — navigate to #/search as before.
// A page is used for an empty query, Shift+Enter (the explicit "full page"
// gesture), a bare route (pop-out has no rail), a viewport at or below the
// rail's 800 px cut-off, or when the tenant was never registered.
export function searchDestination({ query, shift = false, bare = false, viewportWidth, railReady = true }) {
  if (!query || shift || bare || !railReady) return 'page';
  if (!(viewportWidth > RAIL_MIN_VIEWPORT)) return 'page';
  return 'rail';
}

// Pure: the #/search?… hash for a query/scope (same shape app.js's top bar builds).
export function fullResultsHash(query, scope) {
  return `#/search?tab=${scope}${query ? '&q=' + encodeURIComponent(query) : ''}&page=1`;
}

// Pure: which of the four hit shapes this is. `resultType` is on every row of
// scope=all; a scoped request may leave it off, so the scope decides then.
export function hitType(hit, scope) {
  return hit.resultType ?? SCOPE_TYPE[scope] ?? 'symbol';
}

// Pure: the hash a hit's "Open" pins as a tab. A work hit has its own page;
// every other kind has no detail page, so it opens the full results for the
// hit's own tab (the same page a "Full results" click lands on, narrowed).
export function hitOpenHash(hit, query, scope) {
  const type = hitType(hit, scope);
  if (type === 'work') return workHitHref(hit);
  return fullResultsHash(query, TYPE_TAB[type] ?? 'all');
}

function hitTitle(hit, type) {
  if (type === 'symbol') return hit.symbol;
  if (type === 'file_line') return `${hit.path}:${hit.startLine}`;
  return hit.title ?? '';
}

function hitSubtitle(hit, type) {
  if (type === 'symbol') return hit.path;
  if (type === 'work') return hit.workKind ?? '';
  if (type === 'memory') return hit.scope ?? '';
  return hit.repo ?? '';
}

// The expanded body of a row. Reuses the moved renderers for everything they
// already show; a memory adds its body excerpt (the page's list leaves that to
// the Memories tab).
export function hitPreview(hit, scope) {
  const type = hitType(hit, scope);
  if (type === 'work') return workList([hit]);
  if (type === 'file_line') return fileLinesList([hit]);
  if (type === 'memory') {
    const body = hit.body ? String(hit.body) : '';
    const excerpt = body.slice(0, PREVIEW_CHARS) + (body.length > PREVIEW_CHARS ? '…' : '');
    return el('div', {}, memoriesList([hit]),
      body ? el('pre', { class: 'search-tenant-excerpt' }, excerpt) : el('p', { class: 'muted small' }, '(no body)'));
  }
  const fact = (label, value, mono) => [el('dt', {}, label), el('dd', { class: mono ? 'mono' : '' }, value)];
  return el('dl', { class: 'search-tenant-facts' },
    fact('Symbol', hit.symbol ?? '', true),
    fact('Kind', hit.kind ?? '', false),
    fact('Path', hit.path ?? '', true),
    hit.repo ? fact('Repo', hit.repo, false) : null,
    typeof hit.score === 'number' ? fact('Score', hit.score.toFixed(2), false) : null);
}

// One result row: a toggle line + a hidden preview with Open. `openTab` is the
// injected pinned-tab path (hash, title).
export function hitRow(hit, { query, scope, openTab }) {
  const type = hitType(hit, scope);
  const title = hitTitle(hit, type);
  const chevron = el('span', { class: 'search-tenant-chevron', 'aria-hidden': 'true' }, '▸');
  const preview = el('div', { class: 'search-tenant-preview' },
    hitPreview(hit, scope),
    el('div', { class: 'search-tenant-actions' },
      el('button', {
        class: 'btn btn-small search-tenant-open', type: 'button',
        title: 'Open this result as a pinned tab — the page you are on stays as it is',
        onclick: () => openTab?.(hitOpenHash(hit, query, scope), title),
      }, 'Open')));
  preview.hidden = true;
  const toggle = el('button', { class: 'search-tenant-toggle', type: 'button', 'aria-expanded': 'false' },
    chevron,
    el('span', { class: 'search-tenant-title' }, title),
    el('span', { class: 'search-tenant-sub muted small' }, hitSubtitle(hit, type)));
  toggle.addEventListener('click', () => {
    preview.hidden = !preview.hidden;
    toggle.setAttribute('aria-expanded', preview.hidden ? 'false' : 'true');
    chevron.textContent = preview.hidden ? '▸' : '▾';
  });
  return el('li', { class: 'search-tenant-row' }, toggle, preview);
}

// The results list. scope=all is grouped by hit type with a heading per group
// (the page's own All-tab rule); a scoped search is one flat list.
export function resultsNode(hits, ctx) {
  if (!hits.length) return el('p', { class: 'muted' }, 'No matches.');
  if (ctx.scope !== 'all') return el('ul', { class: 'search-tenant-list' }, hits.map((h) => hitRow(h, ctx)));
  const byType = new Map();
  for (const h of hits) {
    const t = hitType(h, ctx.scope);
    if (!byType.has(t)) byType.set(t, []);
    byType.get(t).push(h);
  }
  return el('div', {}, ['symbol', 'memory', 'work', 'file_line']
    .filter((t) => byType.has(t))
    .map((t) => el('div', { class: 'search-tenant-group' },
      el('h3', { class: 'search-tenant-group-title' }, `${TYPE_LABELS[t]} (${fmtCount(byType.get(t).length)})`),
      el('ul', { class: 'search-tenant-list' }, byType.get(t).map((h) => hitRow(h, ctx))))));
}

// --- module state: the rail tenant is a singleton, like quickChatTenant's ----

let openTabFn = null;
let current = { query: '', scope: 'all' };
let redraw = null; // set while the section is mounted
let seq = 0;
let registered = false;

export function tenantDef() {
  return {
    id: TENANT_ID,
    label: 'Search',
    icon: icon('search', 16),
    mount(slot) {
      redraw = () => draw(slot);
      draw(slot);
      return { unmount: () => { redraw = null; seq++; } };
    },
  };
}

async function draw(slot) {
  const mine = ++seq;
  const { query, scope } = current;
  if (!query) {
    replace(slot, el('p', { class: 'muted search-tenant-empty' }, 'Search from the top bar — results appear here and the page you are on keeps running.'));
    return;
  }
  const head = el('div', { class: 'search-tenant-head' },
    el('span', { class: 'search-tenant-query' }, `“${query}”`),
    el('span', { class: 'muted small' }, ` in ${SCOPE_LABELS[scope] ?? scope}`),
    el('a', { class: 'search-tenant-full', href: fullResultsHash(query, scope), title: 'Open the full search page (leaves this page)' }, 'Full results'));
  const results = el('div', { class: 'search-tenant-results' }, el('p', { class: 'muted' }, 'Searching…'));
  replace(slot, head, results);
  try {
    const data = await api.get(`/api/search?${new URLSearchParams({ q: query, scope, page: '1' }).toString()}`);
    if (mine !== seq) return; // a newer search replaced this one
    replace(results,
      resultsNode(data.hits ?? [], { query, scope, openTab: openTabFn }),
      data.hasMore ? el('p', { class: 'muted small' }, 'More results on the full page.') : null);
  } catch (e) {
    if (mine !== seq) return;
    replace(results, el('p', { class: 'muted' }, `Search failed: ${friendlyMessage(e)}`));
  }
}

// app.js's one integration point. `openTab` is app.js's openInTab (hash, title).
// Registers the tenant after the others (quickChatTenant.init must have run).
export function init({ openTab }) {
  openTabFn = openTab;
  registered = true;
  registerTenant(tenantDef());
}

// True once init() ran — the top bar's "is there a rail section to open" half.
export function isReady() {
  return registered;
}

// Opens the Search section (expanding a collapsed rail) with this search.
export function openSearch(query, scope) {
  current = { query, scope };
  const wasOpen = redraw !== null;
  activate(TENANT_ID); // mounts the section if it was closed — mount() draws …
  if (wasOpen) redraw?.(); // … an already-open one is re-run for the new query
}
