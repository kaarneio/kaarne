// SPDX-License-Identifier: AGPL-3.0-or-later
// web/views/agentQueriesTenant.js — the agent-queries rail tenant.
//
// A right-rail tenant: the index queries agents ran (search / graph / parse / index / git), newest first, from
// GET /api/tool-calls. Clicking a row answers "what did that query touch":
//   - the open wiki Tree or trail already shows the target -> that card is highlighted (a class, no navigation);
//   - otherwise a path or symbol target opens the wiki on it (#/wiki?repo=<id>&path=<path>, or the tree with the
//     symbol's trail open), and anything else opens the session that ran the query.
//
// Coverage is honest, and said in the footer: the tool_call table only holds calls made by sessions Kaarne
// itself runs (orchestrated sessions); a plain terminal Claude Code or Codex session is not in it.
//
// Polling (one place polls a feed): this module is the one place that reads the feed, only while its
// panel is mounted. mount() reads at once and every POLL_MS after; unmount() (panel collapsed or hidden, rail
// closed or destroyed) clears the timer. init() makes ONE read so the badge is right at page load, and starts no
// timer. The badge is "queries since you last opened this panel" (a localStorage timestamp, written on close).
//
// The rail itself (rightRail.js) is untouched: this registers through the same quickChatTenant.js passthroughs
// every other tenant uses. CSP: no inline style strings; the look is style.css's .aq-*.

import { api, listAllRepos } from '../api.js';
import { el, replace, fmtAgo, icon } from '../dom.js';
import { navigateHash } from '../ui/tabRoute.js';
import { storedScope } from '../ui/scope.js';
import { inScopeWorkspace } from '../ui/scopeRows.js';
import { registerTenant, updateBadge } from './quickChatTenant.js';
import { readKey, writeKey } from '../ui/prefs.js';

export const TENANT_ID = 'agent-queries';
export const POLL_MS = 15000;
export const FEED_LIMIT = 50;
export const FEED_URL = `/api/tool-calls?workspace=all&limit=${FEED_LIMIT}`;
export const LAST_OPENED_KEY = 'kaarne.agentQueries.lastOpened';
export const FOOTER_TEXT = 'orchestrated sessions only';
export const FOOTER_TITLE = 'Only calls made by sessions kaarne runs are recorded. A Claude Code or Codex session started in a terminal is not listed here.';
export const HIGHLIGHT_CLASS = 'aq-hit';
export const HIGHLIGHT_MS = 4000;

// ---- pure: one row ------------------------------------------------------------------------------------------

// 'mcp__kaarne__graph' -> 'graph'
export function toolLabel(name) {
  const s = String(name ?? '');
  const i = s.lastIndexOf('__');
  return i === -1 ? s : s.slice(i + 2);
}

// The parameters the server sent (a JSON text, bounded to 2 KB), or null when absent or cut mid-way.
export function parseParams(call) {
  if (!call || typeof call.parameters !== 'string' || !call.parameters || call.parametersTruncated) return null;
  try {
    const v = JSON.parse(call.parameters);
    return v && typeof v === 'object' && !Array.isArray(v) ? v : null;
  } catch {
    return null;
  }
}

const str = (v) => (typeof v === 'string' && v.length ? v : null);
const baseName = (p) => String(p).replaceAll('\\', '/').split('/').filter(Boolean).pop() ?? String(p);
const shortId = (id) => (String(id).length > 10 ? `${String(id).slice(0, 8)}…` : String(id));

// What the call pointed at: the server's `target` (symbolId / path / line / query / repo), falling back to
// the parameters when the server sent no target (an older server) or only part of it.
export function rowTarget(call) {
  const t = call?.target && typeof call.target === 'object' ? call.target : {};
  const p = parseParams(call) ?? {};
  const symbolId = str(t.symbolId) ?? str(p.symbolId) ?? str(p.symbol_id) ?? str(p.symbol);
  const path = str(t.path) ?? str(p.path) ?? str(p.file) ?? str(p.file_path);
  return {
    symbolId,
    path,
    line: Number.isInteger(t.line) ? t.line : (Number.isInteger(p.line) ? p.line : null),
    query: str(t.query) ?? str(p.query),
    repo: str(t.repo) ?? str(p.repo),
  };
}

function subjectOf(target, nameOf) {
  if (target.symbolId) {
    const name = nameOf?.(target.symbolId);
    if (name) return name;
  }
  if (target.path) return target.line != null ? `${baseName(target.path)}:${target.line}` : baseName(target.path);
  if (target.symbolId) return `#${shortId(target.symbolId)}`;
  return 'a symbol';
}

const EDGE_PHRASES = {
  calls: { parents: 'callers of', children: 'callees of', both: 'calls around' },
  inherits: { parents: 'types derived from', children: 'bases of', both: 'inheritance of' },
  imports: { parents: 'importers of', children: 'imports of', both: 'imports around' },
  contains: { parents: 'parent of', children: 'members of', both: 'members and parent of' },
  all: { parents: 'all inbound edges of', children: 'all outbound edges of', both: 'all edges of' },
};

// The one line a row shows after the tool name. `nameOf(symbolId)` is an optional resolver (the open tree knows
// the names of the symbols it shows); without it a symbol is named by file:line, or by a short id.
export function summarize(call, { nameOf = null } = {}) {
  const tool = toolLabel(call?.name);
  const p = parseParams(call) ?? {};
  const target = rowTarget(call);
  const subject = () => subjectOf(target, nameOf);
  switch (tool) {
    case 'search': {
      const q = target.query ? `“${target.query}”` : 'a search';
      return str(p.scope) && p.scope !== 'all' ? `${q} ${p.scope}` : q;
    }
    case 'graph': {
      if (p.trail === 'why') return `why ${subject()}`;
      if (p.trail === 'caused') return `caused by ${shortId(str(p.workId) ?? str(p.memoryId) ?? '?')}`;
      if (p.trail === 'changes') return `changes since ${str(p.base) ?? '?'}${str(p.head) ? `..${p.head}` : ''}`;
      const edge = EDGE_PHRASES[str(p.edgeKind) ?? 'contains'] ?? EDGE_PHRASES.contains;
      return `${edge[str(p.direction) ?? 'children'] ?? edge.children} ${subject()}`;
    }
    case 'parse':
      return target.path ? baseName(target.path) : 'source text';
    case 'index': {
      const action = str(p.action) ?? 'index';
      return target.path ? `${action} ${baseName(target.path)}` : action;
    }
    case 'git': {
      const action = str(p.action) ?? 'git';
      const range = str(p.base) ? `${p.base}${str(p.head) ? `..${p.head}` : ''}` : (str(p.ref) ?? null);
      const paths = Array.isArray(p.paths) ? p.paths.filter((x) => typeof x === 'string') : [];
      const tail = range ?? (paths.length ? paths.map(baseName).join(', ') : null);
      return tail ? `${action} ${tail}` : action;
    }
    default:
      return str(p.action) ?? tool;
  }
}

// 'implementer' -> 'Implementer'
export function roleLabel(role) {
  const r = str(role);
  return r ? r.charAt(0).toUpperCase() + r.slice(1) : 'Session';
}

// "2m", "9m", "3h", "2d" — the sketch's compact age.
export function shortAge(iso, now = Date.now()) {
  const ms = Date.parse(iso);
  if (!Number.isFinite(ms)) return '—';
  const s = Math.max(0, Math.floor((now - ms) / 1000));
  if (s < 60) return 'now';
  if (s < 3600) return `${Math.floor(s / 60)}m`;
  if (s < 86400) return `${Math.floor(s / 3600)}h`;
  return `${Math.floor(s / 86400)}d`;
}

// How many rows started after `sinceMs`. A null baseline (never opened) counts nothing: the first look is not "new".
export function countSince(calls, sinceMs) {
  if (!Number.isFinite(sinceMs)) return 0;
  return (calls ?? []).filter((c) => Date.parse(c.startedAt) > sinceMs).length;
}

// ---- pure: highlight ----------------------------------------------------------------------------------------

const normPath = (p) => String(p).replaceAll('\\', '/').replace(/^(\.?\/)+/, '');
// 'C:/Projects/app/src/a.cpp' (what an agent typed) matches the repo-relative card path 'src/a.cpp'.
const pathMatches = (target, cardPath) => {
  const t = normPath(target);
  const c = normPath(cardPath);
  return t === c || t.endsWith(`/${c}`);
};

// Finds the card in the open wiki Tree (.wt-root) or trail (.tr-root) that `target` points at, or null. A symbol
// wins over its file; a card that is not on screen (a directory not opened, a trail that does not reach it) is
// simply not found, which is the cue to navigate. `root` is any DOM node (document in the app).
export function findHighlightCard(target, root = document) {
  if (!target || !root?.querySelectorAll) return null;
  const isView = (n) => n.classList?.contains('wt-root') || n.classList?.contains('tr-root');
  const views = [...(isView(root) ? [root] : []), ...root.querySelectorAll('.wt-root, .tr-root')];
  for (const view of views) {
    const hit = findIn(view, target);
    if (hit) return hit;
  }
  return null;
}

function findIn(view, target) {
  const tree = view.classList?.contains('wt-root');
  const cards = [...view.querySelectorAll(tree ? '.wt-card[data-id]' : '[data-node-id]')];
  const idOf = (c) => c.getAttribute(tree ? 'data-id' : 'data-node-id') ?? '';
  const kindOf = (c) => c.getAttribute('data-kind') ?? idOf(c).split(':')[0];
  if (target.symbolId) {
    const wanted = tree ? `s:${target.symbolId}` : `symbol:${target.symbolId}`;
    const byId = cards.find((c) => idOf(c) === wanted);
    if (byId) return byId;
  }
  if (target.path) {
    const byPath = cards.find((c) => {
      const id = idOf(c);
      if (tree) return id.startsWith('f:') && pathMatches(target.path, id.slice(2));
      const m = /^file:\d+:(.+)$/.exec(id);
      return kindOf(c) === 'file' && m && pathMatches(target.path, m[1]);
    });
    if (byPath) return byPath;
  }
  return null;
}

let highlighted = null;
let highlightTimer = null;

export function clearHighlight() {
  if (highlightTimer) clearTimeout(highlightTimer);
  highlightTimer = null;
  highlighted?.classList?.remove(HIGHLIGHT_CLASS);
  highlighted = null;
}

// Marks `card` (one at a time) and drops the mark after HIGHLIGHT_MS.
export function highlightCard(card) {
  clearHighlight();
  card.classList.add(HIGHLIGHT_CLASS);
  // The tree's frame pans by a CSS transform; scrolling the card into view moves the frame's own scroll to it, and the page to the frame.
  try { card.scrollIntoView?.({ block: 'center', inline: 'center' }); } catch { /* a view that cannot scroll keeps the ring only */ }
  highlighted = card;
  highlightTimer = setTimeout(clearHighlight, HIGHLIGHT_MS);
}

// The name of a symbol an open tree or trail shows, for "callers of list_backlinks".
export function domSymbolName(symbolId, root = document) {
  if (!symbolId || !root?.querySelector) return null;
  const card = root.querySelector(`.wt-card[data-id="s:${cssEsc(symbolId)}"]`) ?? root.querySelector(`[data-node-id="symbol:${cssEsc(symbolId)}"]`);
  const title = card?.querySelector?.('.wt-title, h2');
  const text = (title?.textContent ?? '').trim();
  return text || null;
}
const cssEsc = (s) => String(s).replace(/["\\]/g, '\\$&');

// ---- pure: where a click goes when nothing is highlighted --------------------------------------------------

// A tool call's `repo` is a repo key (or a root path ending in one); the wiki's ?repo= is the numeric id.
export function resolveRepoId(repoValue, repos) {
  const rows = Array.isArray(repos) ? repos : [];
  const v = str(repoValue);
  if (!v) return null;
  const norm = v.replaceAll('\\', '/').replace(/\/+$/, '');
  const row = rows.find((r) => String(r.id) === v || r.repoKey === v || norm.endsWith(`/${r.repoKey}`));
  return row ? row.id : null;
}

// { hash } for the destination: the wiki for a path or symbol target whose repo is known, else the session.
//   path   -> #/wiki?repo=<id>&path=<path> (relative to the repo root when the agent typed an absolute path)
//   symbol -> #/wiki?repo=<id>&view=tree&trail=<symbolId> (the tree draws the trail from the address alone)
export function destinationFor(call, { repoId = null, repos = [] } = {}) {
  const target = rowTarget(call);
  const id = repoId ?? resolveRepoId(target.repo, repos);
  if (id != null && (target.path || target.symbolId)) {
    if (target.path) {
      const row = repos.find((r) => String(r.id) === String(id));
      let rel = normPath(target.path);
      // Only an absolute path is cut: a repo-relative one may hold "/<repoKey>/" itself (src/kaarne/...). Tested
      // before normPath, which drops the leading slash of a POSIX path.
      const slashed = target.path.replaceAll('\\', '/');
      if (row && /^([A-Za-z]:)?\//.test(slashed)) {
        const marker = `/${row.repoKey}/`;
        const at = slashed.indexOf(marker);
        if (at !== -1) rel = slashed.slice(at + marker.length);
      }
      return { kind: 'wiki', hash: `#/wiki?repo=${encodeURIComponent(id)}&path=${encodeURIComponent(rel)}` };
    }
    return { kind: 'wiki', hash: `#/wiki?repo=${encodeURIComponent(id)}&view=tree&trail=${encodeURIComponent(target.symbolId)}` };
  }
  return { kind: 'session', hash: `#/orchestrator/${encodeURIComponent(call.sessionId)}` };
}

// The repo the open wiki page is on (its ?repo=), so a row with no repo of its own still lands in the right place.
export function currentWikiRepo(hash) {
  const h = String(hash ?? '');
  if (!h.startsWith('#/wiki')) return null;
  const q = h.includes('?') ? new URLSearchParams(h.slice(h.indexOf('?') + 1)) : new URLSearchParams();
  return q.get('repo');
}

// ---- state (the tenant is a singleton, like its siblings) ---------------------------------------------------

let calls = [];
let error = null;
let loaded = false;
let pollTimer = null;
let redraw = null;     // set while the panel is mounted
let fetchSeq = 0;
let baselineMs = null; // lastOpened as read when the panel mounted: what "new" is measured against
let getScope = () => storedScope();
let repoCache = null;
export const testState = () => ({ polling: pollTimer !== null, mounted: redraw !== null, calls: calls.length, loaded });

function readLastOpened() {
  try {
    const n = Number(readKey(LAST_OPENED_KEY));
    return Number.isFinite(n) && n > 0 ? n : null;
  } catch {
    return null;
  }
}
function writeLastOpened(ms) {
  try { writeKey(LAST_OPENED_KEY, String(ms)); } catch { /* private mode: the badge just restarts */ }
}

function scoped() {
  const scope = getScope();
  return calls.filter((c) => inScopeWorkspace(scope, c.workspace));
}

function paintBadge() {
  updateBadge(TENANT_ID, countSince(scoped(), baselineMs ?? readLastOpened()));
}

async function fetchFeed() {
  const mine = ++fetchSeq;
  try {
    const res = await api.get(FEED_URL, { fresh: true });
    if (mine !== fetchSeq) return;
    calls = Array.isArray(res?.toolCalls) ? res.toolCalls : [];
    error = null;
  } catch (e) {
    if (mine !== fetchSeq) return;
    error = e; // keep the rows already held: a blip must not blank the list
  }
  loaded = true;
  paintBadge();
  redraw?.();
}

function startPolling() {
  stopPolling();
  fetchFeed();
  pollTimer = setInterval(() => { if (!document.hidden) fetchFeed(); }, POLL_MS);
}
function stopPolling() {
  if (pollTimer) clearInterval(pollTimer);
  pollTimer = null;
  fetchSeq++; // an answer still in flight is dropped
}

// ---- DOM ---------------------------------------------------------------------------------------------------

async function openRow(call) {
  const target = rowTarget(call);
  const card = findHighlightCard(target);
  if (card) {
    highlightCard(card);
    return 'highlight';
  }
  let repos = repoCache;
  if (!repos) {
    try {
      repos = repoCache = await listAllRepos();
    } catch {
      repos = [];
    }
  }
  const dest = destinationFor(call, { repoId: resolveRepoId(target.repo, repos) ?? currentWikiRepo(location.hash), repos });
  navigateHash(dest.hash);
  return dest.kind;
}

export function rowNode(call, { now = Date.now(), nameOf = domSymbolName, onOpen = openRow } = {}) {
  const tool = toolLabel(call.name);
  const summary = summarize(call, { nameOf });
  const who = [roleLabel(call.role), call.sessionTitle].filter(Boolean).join(' · ');
  const btn = el('button', {
    class: 'aq-row' + (call.error ? ' aq-row-error' : ''), type: 'button',
    title: `${tool} ${summary}\n${call.sessionTitle ?? 'session'} (${call.workspace ?? ''})${call.error ? '\nthe call failed' : ''}`,
    'data-tool': tool,
    onclick: () => { onOpen(call); },
  },
    el('span', { class: 'aq-line' },
      el('span', { class: 'aq-tool' }, tool),
      el('span', { class: 'aq-summary' }, summary)),
    el('span', { class: 'aq-who muted small' },
      el('span', { class: 'aq-role' }, who),
      el('span', { class: 'aq-age' }, shortAge(call.startedAt, now))));
  return el('li', { class: 'aq-item' }, btn);
}

export function listNode(rows, opts = {}) {
  if (!rows.length) return el('p', { class: 'muted aq-empty' }, 'No index queries recorded yet.');
  return el('ul', { class: 'aq-list' }, rows.map((c) => rowNode(c, opts)));
}

export function footerNode() {
  return el('p', { class: 'aq-footer muted small', title: FOOTER_TITLE }, FOOTER_TEXT);
}

function draw(slot) {
  const rows = scoped();
  replace(slot,
    !loaded ? el('p', { class: 'muted' }, 'Loading…') : listNode(rows),
    error && loaded ? el('p', { class: 'muted small aq-error' }, `Could not refresh (${error.message ?? error}); showing the last read.`) : null,
    footerNode());
}

export function tenantDef() {
  return {
    id: TENANT_ID,
    label: 'Agent queries',
    icon: icon('history', 16),
    summary: () => (calls.length ? `${scoped().length} recent` : null),
    mount(slot) {
      baselineMs = readLastOpened() ?? Date.now(); // the first ever open is not "everything is new"
      redraw = () => draw(slot);
      draw(slot);
      paintBadge();
      startPolling();
      return {
        unmount: () => {
          stopPolling();
          redraw = null;
          clearHighlight();
          writeLastOpened(Date.now());
          baselineMs = null;
          updateBadge(TENANT_ID, 0);
        },
      };
    },
  };
}

// app.js's one integration point; call AFTER quickChatTenant.init(). One read for the badge; no timer.
export function init({ scope = null } = {}) {
  getScope = typeof scope === 'function' ? scope : () => storedScope();
  registerTenant(tenantDef());
  fetchFeed();
}

// The scope moved: repaint the list and the badge from the rows held. Nothing is fetched.
export function scopeChanged() {
  paintBadge();
  redraw?.();
}
