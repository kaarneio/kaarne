// SPDX-License-Identifier: AGPL-3.0-or-later
// web/views/wikiTree.js — the wiki's Tree mode.
// The wiki is the home: this is a mode of the wiki page, `#/wiki?repo=<id>&view=tree`, and List stays the
// default. A left-to-right tree of cards — repo → directory → file → symbol — drawn with the generic graph kit
// (web/ui/graph.js: DOM cards over an SVG edge layer, one pan/zoom world).
//
// Bounded on purpose (the session graph is already slow when it grows, and DOM virtualisation is
// blocked — this view depends on neither):
//   - LAZY. Nothing below a card exists until the card is expanded: the repo's directory list is fetched
//     (GET /api/repos/:id/tree) when the repo card opens, a file's symbols (GET /api/repos/:id/file) when the file
//     card opens. A collapsed card's subtree is REMOVED from the DOM, not hidden.
//   - HARD CAP. At most HARD_CAP (300) cards are ever on screen, "+N more" cards included. Levels are filled
//     breadth-first (the repo's nearest cards win); what does not fit is counted into one "+N more" card under
//     its parent. The cap is a property of the model (buildVisible), so no data size can get past it.
//
// Overlays (GET /api/provenance/overlay?repo=<id>) are chips on the cards, switched by the overlay control
// WITHOUT a refetch: the overlay is fetched once with the repo's tree and every toggle only re-derives chips from
// it. OVERLAYS is the registry — the change-review overlay ("changed"; views/changeReview.js) is one more entry
// plus its data, not a new card model: GET /api/provenance/changes?repo=&base= is read when that overlay is switched
// on, its bar ("Changes since <ref>") sits above the tree, and its symbols are matched to the symbol cards.
//
// Edges: calls / inherits between the visible symbols of an expanded file, from /api/graph?level=symbol&file=<id>
// (that route takes a file ID, which /file does not return; the id comes from one /api/graph?level=file&repo=<id>
// read, made the first time an edge kind is switched on).
//
// State (what is open, which overlays and edges are on, the open trail) is the address: a reload restores it.
//   open=r|d:<dir>|f:<path>   overlay=work,stale,changed   edges=calls,inherits   trail=<symbolId>
//   base=<ref> (with overlay=changed)   fold=1 (fold unchanged)
//
// buildDirTree / buildVisible / overlayChips / parseTreeState are pure (web/wikiTree.test.mjs covers them);
// createCodeTree() is the DOM half.

import { api } from '../api.js';
import { el, replace, notice } from '../dom.js';
import { chip } from '../ui/chips.js';
import { pref } from '../ui/prefs.js';
import { errorNotice } from '../ui/states.js';
import { bezierPath, layoutLayers, bindPanZoom, graphCanvas } from '../ui/graph.js';
import { createTrail } from './trail.js';
import {
  DEFAULT_BASE, FOLD_FILE_LIMIT, isSafeRef, indexChanges, recentRefs, reviewedStore, createChangeBar, changedChips, symbolInfo,
  newestCommit, gitCommitHref,
} from './changeReview.js';

const SVG_NS = 'http://www.w3.org/2000/svg';

export const HARD_CAP = 300; // cards on screen, "+N more" cards included
export const VIEW_PREF_KEY = 'kaarne.wiki.view';
const viewPref = pref(VIEW_PREF_KEY, 'list');

// List | Tree: the address wins (`view=` is what a shared link carries), else the stored choice, else List.
export function resolveView(query, stored = viewPref.get()) {
  const v = query.get('view');
  if (v === 'tree' || v === 'list') return v;
  return stored === 'tree' ? 'tree' : 'list';
}
export const rememberView = (view) => viewPref.set(view === 'tree' ? 'tree' : 'list');

// ---- the address -------------------------------------------------------------------------------------------

export const OVERLAYS = [
  { key: 'work', label: 'work', title: 'Tasks and rulings behind the commits that touched it; click a count to see why the code exists' },
  { key: 'stale', label: 'stale', title: 'Files whose indexed copy no longer matches the disk' },
  { key: 'changed', label: 'changed', title: 'Changes since a ref: changed symbols, the callers they impact, and a reviewed tick for each' },
];
export const EDGE_KINDS = [
  { key: 'calls', label: 'calls', hint: 'a symbol calls another in the same file' },
  { key: 'inherits', label: 'inherits', hint: 'a class derives from another in the same file', dash: '7 4' },
];
const DEFAULT_OVERLAYS = ['work', 'stale'];
const REPO_ID = 'r';

// A set rides the address as `a|b|c`; the empty set is `-` (an absent key means "the default").
const readSet = (raw, sep, fallback, allowed = null) => {
  if (raw == null) return new Set(fallback);
  if (raw === '-' || raw === '') return new Set();
  return new Set(raw.split(sep).filter((x) => x && (!allowed || allowed.includes(x))));
};
const writeSet = (set, sep) => (set.size ? [...set].join(sep) : '-');

export function parseTreeState(query) {
  return {
    open: readSet(query.get('open'), '|', [REPO_ID]),
    overlays: readSet(query.get('overlay'), ',', DEFAULT_OVERLAYS, OVERLAYS.map((o) => o.key)),
    edges: readSet(query.get('edges'), ',', [], EDGE_KINDS.map((k) => k.key)),
    trail: query.get('trail') || null,
    base: isSafeRef(query.get('base')) ? query.get('base') : null, // the change review's base ref (null = DEFAULT_BASE)
    fold: query.get('fold') === '1',
  };
}

// The `updates` object withQuery() takes for this state.
export function treeStateUpdates(state) {
  return {
    open: writeSet(state.open, '|'),
    overlay: writeSet(state.overlays, ','),
    edges: state.edges.size ? writeSet(state.edges, ',') : null,
    trail: state.trail,
    base: state.overlays.has('changed') ? (state.base ?? null) : null,
    fold: state.overlays.has('changed') && state.fold ? '1' : null,
  };
}

// ---- the model (pure) --------------------------------------------------------------------------------------

const byName = (a, b) => (a < b ? -1 : a > b ? 1 : 0);

// A flat path list folded into directories. A chain of directories each holding only one directory
// (src → kaarne) is ONE card labelled `src/kaarne`, as the sketch has it, so depth costs a column only where
// the tree really branches. Returns { dirs, files, fileCount }; a dir is { label, path, dirs, files, fileCount }
// (`path` is the deepest directory of the chain — the key the overlay's `directories` uses).
export function buildDirTree(paths) {
  const root = { name: '', path: '', dirs: new Map(), files: [] };
  for (const path of paths) {
    const parts = path.split('/');
    let node = root;
    for (let i = 0; i < parts.length - 1; i++) {
      const dirPath = parts.slice(0, i + 1).join('/');
      if (!node.dirs.has(parts[i])) node.dirs.set(parts[i], { name: parts[i], path: dirPath, dirs: new Map(), files: [] });
      node = node.dirs.get(parts[i]);
    }
    node.files.push({ name: parts[parts.length - 1], path });
  }
  const finish = (n) => {
    const dirs = [...n.dirs.values()].sort((a, b) => byName(a.name, b.name)).map((d) => {
      let cur = d;
      let label = d.name;
      while (cur.dirs.size === 1 && cur.files.length === 0) {
        cur = cur.dirs.values().next().value;
        label += `/${cur.name}`;
      }
      const sub = finish(cur);
      return { label, path: cur.path, dirs: sub.dirs, files: sub.files, fileCount: sub.fileCount };
    });
    const files = [...n.files].sort((a, b) => byName(a.name, b.name));
    return { dirs, files, fileCount: files.length + dirs.reduce((sum, d) => sum + d.fileCount, 0) };
  };
  return finish(root);
}

export const dirId = (path) => `d:${path}`;
export const fileId = (path) => `f:${path}`;
export const symbolCardId = (symbolId) => `s:${symbolId}`;

// The visible cards for an open-set, capped. `loaded` = { tree: {status, root}|null, symbols: Map<path, {status, items, error}> }.
// Returns { nodes: Map<id, node>, rootIds, shown, hidden } where a node is
//   { id, kind: repo|dir|file|symbol|more, label, subtitle, column, children: id[], parentId, path, expandable,
//     expanded, status: null|'loading'|'error', error, fileCount, sym, count (more), el? }
// `hidden` is how many cards the cap kept out (the sum of the "+N more" counts).
// Change review adds two optional hooks, both on a child DESCRIPTOR ({kind, path, sym, ...}) and its parent card:
//   keep(desc, parent) → false drops the child before the cap is counted ("fold unchanged"); `filtered` counts them.
//   rank(desc, parent) → a number; higher first (stable), so changed cards are never the ones the cap cuts.
export function buildVisible({ repo, loaded, open, cap = HARD_CAP, keep = null, rank = null }) {
  const nodes = new Map();
  const add = (n) => { nodes.set(n.id, n); return n; };
  const rootNode = add({
    id: REPO_ID, kind: 'repo', label: repo.repoKey,
    subtitle: loaded.tree?.root ? `repo · ${plural(loaded.tree.root.fileCount, 'file')}` : 'repo', column: 0, children: [], parentId: null,
    path: '', expandable: true, expanded: open.has(REPO_ID), status: null, error: null,
    fileCount: loaded.tree?.root?.fileCount ?? null,
  });
  // Ranked (change review): the cards with rank > 0 are RESERVED their room before anyone else is counted, so the cap
  // can only ever cut the unranked ones — a deep expansion of an ordinary file cannot starve a changed symbol. A dry
  // run with only the ranked cards says how much room that is.
  let reserve = 0;
  if (rank) reserve = buildVisible({ repo, loaded, open, cap, keep: (d, p) => rank(d, p) > 0 && (!keep || keep(d, p)) }).nodes.size - 1;
  let rankedBudget = reserve; // cards still allowed for the ranked ones
  let budget = cap - 1 - reserve; // cards still allowed (the unranked ones, or all of them when nothing is ranked)
  let hidden = 0;
  let filtered = 0;

  // The children a card would show if it has room: descriptors, not yet nodes.
  const childrenOf = (n) => {
    if (n.kind === 'repo' || n.kind === 'dir') {
      const src = n.kind === 'repo' ? loaded.tree?.root : n.dir;
      if (!src) return [];
      return [
        ...src.dirs.map((d) => ({
          id: dirId(d.path), kind: 'dir', label: d.label, subtitle: `${d.fileCount} file${d.fileCount === 1 ? '' : 's'}`,
          path: d.path, expandable: true, fileCount: d.fileCount, dir: d,
        })),
        ...src.files.map((f) => ({
          id: fileId(f.path), kind: 'file', label: f.name, subtitle: null, path: f.path, expandable: true,
        })),
      ];
    }
    if (n.kind === 'file') {
      const entry = loaded.symbols.get(n.path);
      return (entry?.items ?? []).map((s) => ({
        id: symbolCardId(s.symbolId), kind: 'symbol', label: s.name,
        subtitle: [s.kind ?? 'symbol', s.startLine != null ? `line ${s.startLine}` : null].filter(Boolean).join(' · '),
        path: n.path, expandable: false, sym: s,
      }));
    }
    return [];
  };
  const statusOf = (n) => {
    if (n.kind === 'repo') {
      const t = loaded.tree;
      return !t || t.status === 'loading' ? { status: 'loading' } : t.status === 'error' ? { status: 'error', error: t.error } : { status: null };
    }
    if (n.kind === 'file') {
      const e = loaded.symbols.get(n.path);
      return !e || e.status === 'loading' ? { status: 'loading' } : e.status === 'error' ? { status: 'error', error: e.error } : { status: null };
    }
    return { status: null };
  };

  // Breadth-first: a level is filled completely before the next starts, so a deep expansion never
  // starves the cards nearest the repo.
  let level = [rootNode];
  while (level.length) {
    const next = [];
    for (const parent of level) {
      if (!parent.expanded) continue;
      Object.assign(parent, statusOf(parent));
      if (parent.status) continue;
      let kids = childrenOf(parent);
      if (keep) {
        const kept = kids.filter((k) => keep(k, parent));
        filtered += kids.length - kept.length;
        kids = kept;
      }
      let ranked = [];
      if (rank) {
        const split = kids.map((k) => ({ k, r: rank(k, parent) }));
        ranked = split.filter((x) => x.r > 0).sort((a, b) => b.r - a.r).map((x) => x.k); // stable
        kids = split.filter((x) => !(x.r > 0)).map((x) => x.k);
      }
      if (!kids.length && !ranked.length) continue;
      const rankedTake = Math.min(ranked.length, rankedBudget);
      rankedBudget -= rankedTake;
      hidden += ranked.length - rankedTake;
      const fits = kids.length <= budget;
      const take = fits ? kids.length : Math.max(0, budget - 1);
      for (const k of [...ranked.slice(0, rankedTake), ...kids.slice(0, take)]) {
        const child = add({
          children: [], parentId: parent.id, column: parent.column + 1, status: null, error: null, fileCount: null,
          ...k, expanded: k.expandable && open.has(k.id),
        });
        parent.children.push(child.id);
        next.push(child);
      }
      budget -= take;
      if (!fits) {
        const left = kids.length - take;
        hidden += left;
        if (budget >= 1) {
          const more = add({
            id: `more:${parent.id}`, kind: 'more', label: `+${left} more`, subtitle: null, column: parent.column + 1, children: [],
            parentId: parent.id, path: parent.path, expandable: false, expanded: false, status: null, error: null, count: left,
          });
          parent.children.push(more.id);
          budget -= 1;
        }
      }
    }
    level = next;
  }
  return { nodes, rootIds: [REPO_ID], shown: nodes.size, hidden, filtered };
}

// bindPanZoom writes `translate(<x>px, <y>px) scale(<z>)` into the world's style; read it back (centring a card needs
// the current pan and zoom, which bindPanZoom keeps private). Anything else reads as the identity view.
export function parseWorldTransform(s) {
  const text = s || '';
  const at = text.indexOf('translate(');
  const sc = text.indexOf('scale(');
  if (at < 0 || sc < 0) return { panX: 0, panY: 0, zoom: 1 };
  const [x, y] = text.slice(at + 10, text.indexOf(')', at)).split(',').map(parseFloat);
  const z = parseFloat(text.slice(sc + 6));
  return { panX: x || 0, panY: y || 0, zoom: z > 0 ? z : 1 };
}

// The open-set ids that reach `path` from the repo card: the repo, each directory card on the way (a chain of single
// directories is one card, whose id is its deepest path), the file. null = the tree has no such file.
export function openChainFor(root, path) {
  const ids = [REPO_ID];
  let cur = root;
  for (;;) {
    const d = cur.dirs.find((x) => path.startsWith(`${x.path}/`));
    if (!d) break;
    ids.push(dirId(d.path));
    cur = d;
  }
  return cur.files.some((f) => f.path === path) ? [...ids, fileId(path)] : null;
}

// ---- overlays ------------------------------------------------------------------------------------------------

const plural = (n, word) => `${n} ${word}${n === 1 ? '' : 's'}`;

// One entry per overlay key: (node, overlay) → [{ key, label, tone, title, trail? }]. `overlay` is the overlay route's JSON
// ({files, directories}) or null. A new overlay is one more entry here and one in OVERLAYS.
const overlayCounts = (node, overlay) => {
  if (!overlay) return null;
  if (node.kind === 'repo') return overlay.directories?.[''] ?? null;
  if (node.kind === 'dir') return overlay.directories?.[node.path] ?? null;
  if (node.kind === 'file') return overlay.files?.[node.path] ?? null;
  return null;
};

export const OVERLAY_PROVIDERS = {
  work(node, overlay) {
    if (node.kind === 'symbol') {
      const n = node.sym?.backlinkCount ?? 0;
      return n > 0 ? [{ key: 'work', label: String(n), tone: 'info', title: `${plural(n, 'work link')} here — open the trail`, trail: true }] : [];
    }
    const c = overlayCounts(node, overlay);
    if (!c) return [];
    const out = [];
    if (c.tasks > 0) out.push({ key: 'work', label: plural(c.tasks, 'task'), tone: 'info', title: `${plural(c.tasks, 'task')} and ${plural(c.plans, 'plan')} behind ${plural(c.commits, 'commit')} that touched this`, trail: node.kind === 'file' });
    if (c.rulings > 0) out.push({ key: 'work', label: plural(c.rulings, 'ruling'), tone: 'good', title: `${plural(c.rulings, 'ruling')} on the plans behind it` });
    return out;
  },
  stale(node, overlay) {
    const c = overlayCounts(node, overlay);
    if (!c) return [];
    if (node.kind === 'file') return c.stale ? [{ key: 'stale', label: 'stale', tone: 'warning', title: 'The indexed copy no longer matches the disk' }] : [];
    const n = c.staleFiles ?? 0;
    return n > 0 ? [{ key: 'stale', label: `${n} stale`, tone: 'warning', title: `${plural(n, 'file')} here no longer match the disk` }] : [];
  },
  // The change review's own data, not the overlay route's — `review` = { index, base, symbolsOf(path) } (changeReview.js).
  // Without it (the overlay is off, or its data has not arrived) the provider says nothing.
  changed(node, _overlay, review) {
    return changedChips(node, review);
  },
};

export function overlayChips(node, overlay, active, review = null) {
  if (node.kind === 'more') return [];
  return OVERLAYS.filter((o) => active.has(o.key)).flatMap((o) => OVERLAY_PROVIDERS[o.key]?.(node, overlay, review) ?? []);
}

// "last: <kind> <title> · <date>" — the newest counted reference, a file/dir card's body line under the work overlay.
export function lastRefLine(node, overlay) {
  const c = overlayCounts(node, overlay);
  if (!c?.lastRef) return null;
  const r = c.lastRef;
  return `last: ${r.kind} ${r.title || r.id}${r.date ? ` · ${r.date}` : ''}`;
}

// The symbol a file's work chip opens the trail for: a file has no trail of its own (the route's root is a
// symbol), so it is its most-linked symbol; none linked → none.
export function trailSymbolFor(symbols) {
  let best = null;
  for (const s of symbols ?? []) if ((s.backlinkCount ?? 0) > (best?.backlinkCount ?? 0)) best = s;
  return best;
}

// ---- the DOM half --------------------------------------------------------------------------------------------

const COLUMN_GAP = 52;
const ROW_GAP = 8;
const ROOT_GAP = 20;

const defaultFetchers = {
  tree: (repoId) => api.get(`/api/repos/${repoId}/tree`),
  file: (repoId, path) => api.get(`/api/repos/${repoId}/file?path=${encodeURIComponent(path)}`),
  overlay: (repoId) => api.get(`/api/provenance/overlay?repo=${repoId}`),
  fileIds: (repoId) => api.get(`/api/graph?level=file&repo=${repoId}`),
  fileGraph: (fileId) => api.get(`/api/graph?level=symbol&file=${fileId}`),
  changes: (repoId, base) => api.get(`/api/provenance/changes?repo=${repoId}&base=${encodeURIComponent(base)}`),
};

// createCodeTree({ repo:{id,repoKey}, state, onState, fetchers, makeTrail, cap, gitHref }) → controller.
//   state    — parseTreeState(); the controller mutates it and calls onState(state) after each user change.
//   fetchers — test seams for the six reads above.
//   makeTrail — createTrail's seam.
//   gitHref  — sha → the Git page's address for that commit, or null (no link). Default: changeReview's gitCommitHref.
export function createCodeTree({ repo, state, onState = () => {}, fetchers = {}, makeTrail = createTrail, cap = HARD_CAP, gitHref = gitCommitHref } = {}) {
  const f = { ...defaultFetchers, ...fetchers };
  let destroyed = false;
  let ro = null;
  let relayoutQueued = false;
  let fitted = false;

  const loaded = { tree: null, symbols: new Map() };
  let overlay = null; // the overlay route's JSON, once read
  let overlayError = null;
  let fileIdsLoading = false;
  let wantTrailPath = null; // a file's work chip clicked before its symbols were read
  let fileIds = null; // Map<path, fileId>, read on the first edge toggle
  let fileIdsError = null;
  const fileGraphs = new Map(); // path → { status, edges: [{src,dst,kind}] }
  let pending = 0;
  let idleWaiters = [];
  let trail = null;
  const stats = { cards: 0, hidden: 0, filtered: 0, lastRenderMs: 0, renders: 0, fetches: { tree: 0, file: 0, overlay: 0, fileIds: 0, fileGraph: 0, changes: 0 } };

  // ---- change review. One read per base ref; the bar, the ticks and the cursor are this controller's.
  const changeReads = new Map(); // base → { status: 'loading'|'ready'|'error', index, error }
  let reviewed = null; // reviewedStore for (repo, current base)
  let reviewedBase = null;
  let cursor = -1; // position in index.items of the last change visited
  let pendingFocus = null; // item key to bring into view once its card exists
  let currentCardId = null; // the card the last next/previous landed on
  let navNote = null;
  let foldWanted = !!state.fold; // open the way to every change once the tree and the changes are both here
  let recentKey = '';
  let followCurrent = false; // the view is following the card next/previous landed on
  let reviewCtx = null; // { index, base, symbolsOf } while the overlay is on and its data is here; set per render

  // ---- skeleton
  const { viewport, world, edgesSvg, cardsLayer } = graphCanvas();
  viewport.classList.add('wt-viewport');
  viewport.setAttribute('role', 'group');
  viewport.setAttribute('aria-label', 'Code tree');
  bindPanZoom(viewport, world, { activateSelector: '.wt-card[role="button"]' });
  viewport.addEventListener('pointerdown', () => { followCurrent = false; }, true);
  viewport.addEventListener('wheel', (e) => { if (e.isTrusted) followCurrent = false; }, true);

  // The arrow head of an impacted edge (change review): a polygon, so it is not mistaken for an edge path.
  const defs = document.createElementNS(SVG_NS, 'defs');
  const marker = document.createElementNS(SVG_NS, 'marker');
  for (const [k, v] of Object.entries({ id: 'wt-impact-arrow', viewBox: '0 0 10 10', refX: '9', refY: '5', markerWidth: '7', markerHeight: '7', orient: 'auto' })) marker.setAttribute(k, v);
  const arrow = document.createElementNS(SVG_NS, 'polygon');
  arrow.setAttribute('points', '0,0 10,5 0,10');
  arrow.setAttribute('class', 'wt-impact-arrow');
  marker.append(arrow);
  defs.append(marker);
  edgesSvg.append(defs);

  const overlayButtons = new Map();
  const edgeButtons = new Map();
  const countNote = el('span', { class: 'muted small wt-count', 'aria-live': 'polite' });
  const warnSlot = el('div', { class: 'wt-warn' });
  const trailSlot = el('div', { class: 'wt-trail-slot' });

  const toggleButton = (label, title, on, onclick) => el('button', {
    class: 'btn btn-small wt-toggle', type: 'button', 'aria-pressed': on ? 'true' : 'false', title, onclick,
  }, label);

  const bar = el('div', { class: 'wt-bar', role: 'toolbar', 'aria-label': 'Code tree controls' },
    el('span', { class: 'wt-bar-group' }, el('span', { class: 'muted small' }, 'edges'),
      EDGE_KINDS.map((k) => {
        const b = toggleButton(k.label, `Draw ${k.hint}`, state.edges.has(k.key), () => toggleEdge(k.key));
        edgeButtons.set(k.key, b);
        return b;
      })),
    el('span', { class: 'wt-bar-group' }, el('span', { class: 'muted small' }, 'overlay'),
      OVERLAYS.map((o) => {
        const b = toggleButton(o.label, o.title, state.overlays.has(o.key), () => toggleOverlay(o.key));
        overlayButtons.set(o.key, b);
        return b;
      })),
    countNote);

  const legend = el('div', { class: 'wt-legend small muted', role: 'group', 'aria-label': 'Legend' },
    legendSample('wt-edge-tree', 'contains'),
    EDGE_KINDS.map((k) => legendSample(`wt-edge-link wt-edge-${k.key}`, `${k.label} · ${k.hint}`, k.dash)),
    el('span', { class: 'wt-legend-item' }, chip('N tasks', { tone: 'info' }), 'work items behind a commit that touched it · click to see why'),
    el('span', { class: 'wt-legend-item' }, chip('stale', { tone: 'warning' }), 'indexed copy differs from the disk'));

  // The change review's legend, shown only while that overlay is on.
  const legendChanges = el('div', { class: 'wt-legend wt-legend-changes small muted', role: 'group', 'aria-label': 'Change review legend' },
    el('span', { class: 'wt-legend-item' }, chip('+ added', { tone: 'good' }), chip('~ modified', { tone: 'warning' }), 'symbols changed since the base ref'),
    legendSample('wt-edge-link wt-edge-impacted', 'impacted · a caller of a changed symbol (arrow into the symbol it calls)'),
    el('span', { class: 'wt-legend-item' }, el('span', { class: 'wt-tick-sample', 'aria-hidden': 'true' }, '☐'), 'reviewed tick · kept in this browser, per repo and base ref'));
  legendChanges.hidden = !state.overlays.has('changed');

  function legendSample(cls, text, dash) {
    const svg = document.createElementNS(SVG_NS, 'svg');
    svg.setAttribute('width', '40');
    svg.setAttribute('height', '10');
    svg.setAttribute('aria-hidden', 'true');
    const line = document.createElementNS(SVG_NS, 'path');
    line.setAttribute('d', 'M 2 5 L 38 5');
    line.setAttribute('class', cls);
    if (dash) line.setAttribute('stroke-dasharray', dash);
    svg.append(line);
    return el('span', { class: 'wt-legend-item' }, svg, text);
  }

  // "Changes since <ref>" (changeReview.js); hidden until the 'changed' overlay is on.
  const changeBar = createChangeBar({
    base: state.base ?? DEFAULT_BASE,
    onBase: (ref) => setBase(ref), onPrev: () => step(-1), onNext: () => step(1), onFold: () => toggleFold(),
  });

  const element = el('div', { class: 'wt-root', 'data-repo': String(repo.id) },
    bar, changeBar.element, warnSlot, legend, legendChanges,
    el('p', { class: 'muted small sg-caption' }, 'Click a card to open or close it · drag to pan, scroll or pinch to zoom.'),
    viewport, trailSlot);

  // ---- data
  const begin = () => { pending += 1; };
  const settleOne = () => {
    pending -= 1;
    if (pending === 0) { const w = idleWaiters; idleWaiters = []; w.forEach((r) => r()); }
  };
  function track(promise, onOk, onErr) {
    begin();
    return Promise.resolve(promise).then(
      (v) => { if (!destroyed) onOk(v); },
      (e) => { if (!destroyed) onErr(e); },
    ).finally(() => { settleOne(); if (!destroyed) render(); });
  }

  function ensureTree() {
    if (loaded.tree) return;
    loaded.tree = { status: 'loading', root: null, error: null };
    stats.fetches.tree += 1;
    stats.fetches.overlay += 1;
    track(
      Promise.resolve().then(() => f.tree(repo.id)),
      (res) => { loaded.tree = { status: 'ready', root: buildDirTree(res?.paths ?? []), error: null }; },
      (e) => { loaded.tree = { status: 'error', root: null, error: e }; },
    );
    // The overlay is an annotation: its failure leaves the tree (and an explanation) standing.
    track(
      Promise.resolve().then(() => f.overlay(repo.id)),
      (res) => { overlay = res ?? null; },
      (e) => { overlayError = e; },
    );
  }
  function ensureSymbols(path) {
    if (loaded.symbols.has(path)) return;
    loaded.symbols.set(path, { status: 'loading', items: [], error: null });
    stats.fetches.file += 1;
    track(
      Promise.resolve().then(() => f.file(repo.id, path)),
      (res) => {
        loaded.symbols.set(path, { status: 'ready', items: res?.symbols ?? [], error: null });
        if (wantTrailPath === path) {
          wantTrailPath = null;
          const s = trailSymbolFor(res?.symbols);
          if (s) { state.trail = String(s.symbolId); showTrail(s.symbolId, s.name); onState(state); }
        }
      },
      (e) => { loaded.symbols.set(path, { status: 'error', items: [], error: e }); },
    );
  }
  function ensureFileIds() {
    if (fileIds || fileIdsError || fileIdsLoading) return;
    fileIdsLoading = true;
    stats.fetches.fileIds += 1;
    track(
      Promise.resolve().then(() => f.fileIds(repo.id)),
      (res) => { fileIds = new Map((res?.nodes ?? []).map((n) => [n.path, n.id])); ensureData(); }, // the open files' symbol graphs can be asked for now
      (e) => { fileIdsError = e; },
    );
  }
  function ensureFileGraph(path) {
    if (fileGraphs.has(path) || !fileIds) return;
    const id = fileIds.get(path);
    if (id == null) { fileGraphs.set(path, { status: 'ready', edges: [] }); return; }
    fileGraphs.set(path, { status: 'loading', edges: [] });
    stats.fetches.fileGraph += 1;
    track(
      Promise.resolve().then(() => f.fileGraph(id)),
      (res) => { fileGraphs.set(path, { status: 'ready', edges: res?.edges ?? [] }); },
      () => { fileGraphs.set(path, { status: 'ready', edges: [] }); },
    );
  }

  // The change review reads once per base ref and only while its overlay is on.
  const baseOf = () => state.base ?? DEFAULT_BASE;
  function ensureChanges() {
    const base = baseOf();
    if (changeReads.has(base)) return;
    if (!isSafeRef(base)) { changeReads.set(base, { status: 'error', index: null, error: new Error('not a git ref the route accepts') }); return; }
    changeReads.set(base, { status: 'loading', index: null, error: null });
    stats.fetches.changes += 1;
    track(
      Promise.resolve().then(() => f.changes(repo.id, base)),
      (res) => { changeReads.set(base, { status: 'ready', index: indexChanges(res), error: null }); },
      (e) => { changeReads.set(base, { status: 'error', index: null, error: e }); },
    );
  }

  // Everything the open cards need and does not have yet. Runs on every state change; each read happens once.
  function ensureData() {
    if (state.open.has(REPO_ID) || state.overlays.has('changed')) ensureTree(); // next-change needs the tree even when the repo card is closed
    if (state.overlays.has('changed')) ensureChanges();
    for (const id of state.open) if (id.startsWith('f:')) ensureSymbols(id.slice(2));
    if (state.edges.size) {
      ensureFileIds();
      for (const id of state.open) if (id.startsWith('f:')) ensureFileGraph(id.slice(2));
    }
  }

  // ---- cards
  const cards = new Map(); // id → element (only for ids in the current model)
  const edgeEls = new Map(); // key → <path>
  let model = null;

  function glyph(n) {
    if (!n.expandable) return '';
    return n.expanded ? '▾' : '▸';
  }

  function chipNode(c, n) {
    const node = chip(c.label, { tone: c.tone, title: c.title });
    node.classList.add('wt-chip', `wt-chip-${c.key}`);
    if (c.trail) {
      node.setAttribute('role', 'button');
      node.setAttribute('tabindex', '0');
      node.setAttribute('aria-label', `${c.label}: open the trail for ${n.label}`);
      const go = (e) => { e.stopPropagation(); e.preventDefault(); openTrailFor(n.id); };
      node.addEventListener('click', go);
      node.addEventListener('keydown', (e) => { if (e.key === 'Enter' || e.key === ' ') go(e); });
    }
    return node;
  }

  function makeCard(n) {
    const title = el('h2', { class: 'mono wt-title', title: n.label }, n.label);
    const glyphEl = el('span', { class: 'wt-glyph', 'aria-hidden': 'true' });
    const chipRow = el('div', { class: 'ui-card-chips chip-row wt-chips' });
    const sub = el('div', { class: 'muted small wt-sub' });
    const last = el('div', { class: 'muted small wt-last' });
    const actions = el('div', { class: 'wt-actions' });
    const tick = el('button', { class: 'wt-tick wt-card-action', type: 'button', role: 'checkbox', 'aria-checked': 'false' }, '☐');
    tick.hidden = true;
    actions.hidden = true;
    const c = el('div', { class: `card ui-card ui-card-tile sg-node wt-card wt-${n.kind}`, 'data-id': n.id, 'data-kind': n.kind },
      el('div', { class: 'ui-card-head' }, el('div', { class: 'ui-card-title-row' }, glyphEl, title, tick), chipRow),
      sub, last, actions);
    c.__parts = { title, glyphEl, chipRow, sub, last, tick, actions };
    // The reviewed tick is a button (role=checkbox), not an <input>: a click on it must not open the card's trail.
    tick.addEventListener('click', (e) => { e.stopPropagation(); e.preventDefault(); if (c.__itemKey) tickItem(c.__itemKey); });
    // The canvas captures the pointer on pointerdown (to pan) and then retargets the click to itself; a control inside a
    // card keeps its own click by not letting that pointerdown reach the canvas.
    tick.addEventListener('pointerdown', (e) => e.stopPropagation());
    actions.addEventListener('pointerdown', (e) => e.stopPropagation());
    if (n.kind === 'more') {
      c.title = `${n.count} more left out: the tree shows at most ${cap} cards. Close something to see them, or use the List view for the full file list.`;
      return c;
    }
    c.setAttribute('role', 'button');
    c.setAttribute('tabindex', '0');
    c.__onActivate = () => activate(c.__node);
    c.addEventListener('click', (e) => { if (!e.target.closest('.wt-chip[role="button"]') && !e.target.closest('.wt-card-action')) c.__onActivate(); });
    c.addEventListener('keydown', (e) => {
      if (e.target !== c) return;
      if (e.key === 'Enter' || e.key === ' ') { e.preventDefault(); c.__onActivate(); }
    });
    return c;
  }

  function updateCard(c, n) {
    c.__node = n;
    const p = c.__parts;
    p.title.textContent = n.label;
    p.glyphEl.textContent = glyph(n);
    if (n.kind === 'more') { p.sub.textContent = ''; return; }
    if (n.expandable) c.setAttribute('aria-expanded', n.expanded ? 'true' : 'false');
    c.setAttribute('aria-label', `${n.kind} ${n.label}`);
    c.classList.toggle('wt-open', !!n.expanded);
    p.sub.textContent = n.status === 'loading' ? 'loading…' : n.status === 'error' ? `could not load: ${n.error?.message ?? n.error ?? 'error'}` : (n.subtitle ?? '');
    const review = reviewCtx;
    const chips = overlayChips(n, overlay, state.overlays, review).map((x) => chipNode(x, n));
    replace(p.chipRow, chips);
    p.chipRow.hidden = chips.length === 0;
    let line = state.overlays.has('work') && (n.kind === 'file' || n.kind === 'dir') ? lastRefLine(n, overlay) : null;
    // Change review: a changed symbol's size, its tick, and (for a changed card) the link out to the commit on the Git
    // page. No diff text, ever.
    const info = review ? symbolInfo(n, review) : null;
    const item = info?.item ?? null;
    const fileChange = review && n.kind === 'file' ? review.index.changedFiles.get(n.path) ?? null : null;
    if (item) line = `+${item.sym.linesAdded ?? 0} −${item.sym.linesRemoved ?? 0} lines`;
    p.last.textContent = line ?? '';
    p.last.hidden = !line;
    c.__itemKey = item?.key ?? null;
    p.tick.hidden = !item;
    if (item) {
      const on = reviewed?.has(item.key) ?? false;
      p.tick.textContent = on ? '☑' : '☐';
      p.tick.setAttribute('aria-checked', on ? 'true' : 'false');
      p.tick.setAttribute('aria-label', `Reviewed: ${item.label}`);
      p.tick.title = on ? 'Reviewed — click to clear' : 'Mark as reviewed (kept in this browser)';
      c.classList.toggle('wt-reviewed', on);
    } else c.classList.remove('wt-reviewed');
    c.classList.toggle('wt-changed', !!item);
    c.classList.toggle('wt-changed-added', item?.status === 'added');
    c.classList.toggle('wt-changed-modified', item?.status === 'modified');
    c.classList.toggle('wt-impacted', !!info?.impacted);
    c.classList.toggle('wt-current', n.id === currentCardId);
    const changedFile = item?.file ?? fileChange;
    const sha = changedFile ? newestCommit(changedFile) : null;
    const href = sha ? gitHref(sha) : null;
    replace(p.actions, href ? el('a', { class: 'wt-gitlink wt-card-action', href, title: 'Open this commit on the Git page' }, `commit ${sha.slice(0, 7)}`) : null);
    p.actions.hidden = !href;
  }

  function activate(n) {
    if (!n) return;
    if (n.kind === 'symbol') { openTrailFor(n.id); return; }
    toggle(n.id);
  }

  // ---- trail
  function closeTrail() {
    trail?.destroy();
    trail = null;
    replace(trailSlot);
    if (state.trail != null) { state.trail = null; onState(state); }
  }
  function showTrail(symbolId, titleText) {
    trail?.destroy();
    trail = makeTrail({
      root: { kind: 'symbol', id: String(symbolId) }, direction: 'why',
      title: titleText ? `Why does ${titleText} exist` : 'Why does this exist', onClose: closeTrail,
    });
    replace(trailSlot, trail.element);
  }
  // A symbol card opens its own trail. A file/dir card has none of its own (the route's root is a symbol), so a
  // file opens its most-linked symbol's.
  function openTrailFor(id) {
    const n = model?.nodes.get(id);
    if (!n) return;
    let sym = n.kind === 'symbol' ? n.sym : null;
    if (n.kind === 'file') {
      sym = trailSymbolFor(loaded.symbols.get(n.path)?.items);
      if (!state.open.has(n.id)) { state.open.add(n.id); ensureData(); }
      if (!sym) { wantTrailPath = loaded.symbols.get(n.path)?.status === 'loading' ? n.path : null; sync(); return; } // symbols not read yet (the trail follows them), or none linked: the file just opens
    }
    if (!sym) return;
    state.trail = String(sym.symbolId);
    showTrail(sym.symbolId, sym.name);
    sync();
  }

  // ---- state changes
  function toggle(id) {
    if (state.open.has(id)) {
      state.open.delete(id);
      // Closing a card closes everything beneath it: a re-open starts from the card, and the address stays honest.
      for (const o of [...state.open]) if (isBelow(o, id)) state.open.delete(o);
    } else {
      state.open.add(id);
    }
    sync();
  }
  function isBelow(candidate, ancestor) {
    let cur = model?.nodes.get(candidate);
    while (cur?.parentId != null) {
      if (cur.parentId === ancestor) return true;
      cur = model.nodes.get(cur.parentId);
    }
    return false;
  }
  function toggleOverlay(key) {
    if (state.overlays.has(key)) state.overlays.delete(key); else state.overlays.add(key);
    overlayButtons.get(key)?.setAttribute('aria-pressed', state.overlays.has(key) ? 'true' : 'false');
    if (key === 'changed' && state.overlays.has(key)) { state.base ??= DEFAULT_BASE; ensureData(); } // the one overlay with its own read
    onState(state);
    render(); // chips only: the overlay JSON is already here
  }
  function toggleEdge(kind) {
    if (state.edges.has(kind)) state.edges.delete(kind); else state.edges.add(kind);
    edgeButtons.get(kind)?.setAttribute('aria-pressed', state.edges.has(kind) ? 'true' : 'false');
    sync();
  }
  function sync() {
    ensureData();
    onState(state);
    render();
  }

  // ---- change review
  function activeReview() {
    if (!state.overlays.has('changed')) return null;
    const r = changeReads.get(baseOf());
    return r?.status === 'ready' ? r : null;
  }
  // Per render: the context the chips read, the reviewed store of the current base.
  function refreshReview() {
    const r = activeReview();
    const base = baseOf();
    if (r && (!reviewed || reviewedBase !== base)) { reviewed = reviewedStore(repo.id, base); reviewedBase = base; }
    reviewCtx = r ? { index: r.index, base, symbolsOf: (path) => loaded.symbols.get(path)?.items } : null;
    // "fold unchanged" asked for before the data was here (an address with fold=1): open the way once both are.
    if (reviewCtx && foldWanted && state.fold && loaded.tree?.status === 'ready') { foldWanted = false; openRelevant(); ensureData(); onState(state); }
  }
  // Fold drops every card that holds no change and no impacted caller (they leave the DOM); otherwise the changed
  // cards just come first, so the 300-card cap can never cut the one next-change is about to visit.
  function reviewHooks() {
    const review = reviewCtx;
    if (!review) return {};
    const { index } = review;
    const relevant = (d) => {
      if (d.kind === 'dir') return index.relevantDirs.has(d.path);
      if (d.kind === 'file') return index.relevantFiles.has(d.path);
      if (d.kind === 'symbol') {
        const info = index.matchFile(d.path, review.symbolsOf(d.path) ?? null).byCard.get(String(d.sym.symbolId));
        return !!(info?.item || info?.impacted);
      }
      return false;
    };
    return { rank: (d) => (relevant(d) ? 1 : 0), keep: state.fold ? relevant : null };
  }
  // Open the repo down to every changed / impacted file (their directories all, their symbols for the first
  // FOLD_FILE_LIMIT files: each is a read).
  function openRelevant() {
    const root = loaded.tree?.root;
    const r = activeReview();
    if (!root || !r) return;
    state.open.add(REPO_ID);
    let files = 0;
    for (const path of r.index.relevantFiles) {
      const chain = openChainFor(root, path);
      if (!chain) continue;
      const wantFile = files < FOLD_FILE_LIMIT;
      for (const id of chain) if (wantFile || !id.startsWith('f:')) state.open.add(id);
      if (wantFile) files += 1;
    }
  }
  // The route states every limit as a warning (a real repo easily gets a dozen): one folded notice, not a wall.
  function changeWarnings(index) {
    const list = index.warnings;
    if (!list.length) return null;
    const n = list.length;
    return notice('warning', el('details', { class: 'wt-change-notes' },
      el('summary', {}, `Changes: ${n} note${n === 1 ? '' : 's'} from the server about limits and caveats`),
      el('ul', {}, list.map((w) => el('li', {}, w)))));
  }
  function setBase(ref) {
    if (ref === baseOf()) return;
    state.base = ref;
    cursor = -1; currentCardId = null; pendingFocus = null; navNote = null;
    ensureChanges();
    onState(state);
    render();
    resetView();
  }
  function toggleFold() {
    state.fold = !state.fold;
    if (state.fold) { foldWanted = false; openRelevant(); }
    sync();
    resetView();
  }
  function tickItem(key) {
    if (!reviewed) return;
    reviewed.toggle(key);
    render();
  }
  // next / previous change: every changed symbol exactly once per lap (tree order), opening the tree down to it.
  function step(dir) {
    const r = activeReview();
    const items = r?.index.items ?? [];
    if (!items.length || loaded.tree?.status !== 'ready') return;
    cursor = cursor < 0 ? (dir > 0 ? 0 : items.length - 1) : (cursor + dir + items.length) % items.length;
    goTo(items[cursor]);
  }
  function goTo(item) {
    navNote = null;
    currentCardId = null;
    const chain = openChainFor(loaded.tree.root, item.path);
    if (!chain) { // the tree is the index list of files: a file the index has not seen yet has no card
      pendingFocus = null;
      navNote = `${item.label}: ${item.path} is not in the index yet, so it has no card`;
      sync();
      return;
    }
    for (const id of chain) state.open.add(id);
    pendingFocus = item.key;
    sync();
  }
  // Once the card of the pending change exists: mark it, bring it into view. A change whose symbol the index does not
  // hold yet lands on its file instead and says so.
  function settleFocus() {
    if (!pendingFocus) return;
    const r = activeReview();
    const item = r?.index.itemByKey.get(pendingFocus);
    if (!item) { pendingFocus = null; return; }
    const fileNode = model.nodes.get(fileId(item.path));
    const entry = loaded.symbols.get(item.path);
    if (!fileNode || !entry || entry.status === 'loading') return; // still on its way
    pendingFocus = null;
    let target = fileNode;
    if (entry.status === 'ready') {
      const cardId = r.index.matchFile(item.path, entry.items).cardOfItem.get(item);
      const node = cardId != null ? model.nodes.get(symbolCardId(cardId)) : null;
      if (node) target = node; else navNote = `${item.label} is not in the index yet: shown at ${item.path}`;
    } else navNote = `${item.path} could not be read: shown at its file`;
    currentCardId = target.id;
    followCurrent = true;
    for (const [id, c] of cards) c.classList.toggle('wt-current', id === currentCardId);
    centerOn(target);
    updateBar();
  }
  // bindPanZoom keeps its pan and zoom private, and its only way in is its own wheel gesture, which zooms about a
  // point. Zooming by f about P and back by 1/f about Q moves the drawing by (Q-P)(1-1/f): a pan, made of two wheels.
  const viewTransform = () => parseWorldTransform(world.style.transform);
  function panBy(dx, dy, zoom) {
    if (Math.abs(dx) < 1 && Math.abs(dy) < 1) return;
    const f = zoom * 0.5 >= 0.2 ? 0.5 : 2;
    const k = 1 - 1 / f;
    const rect = viewport.getBoundingClientRect();
    const px = rect.left + viewport.clientWidth / 2;
    const py = rect.top + viewport.clientHeight / 2;
    const wheel = (x, y, scale) => viewport.dispatchEvent(new WheelEvent('wheel', {
      deltaY: -Math.log(scale) / 0.0015, clientX: x, clientY: y, cancelable: true, bubbles: true,
    }));
    wheel(px, py, f);
    wheel(px + dx / k, py + dy / k, 1 / f);
  }
  function centerOn(n) {
    if (!(viewport.clientWidth > 0) || !n.el) return;
    const { panX, panY, zoom } = viewTransform();
    panBy(
      viewport.clientWidth / 2 - zoom * (n.x + (n.el.offsetWidth || 0) / 2) - panX,
      viewport.clientHeight / 2 - zoom * (n.y + (n.el.offsetHeight || 0) / 2) - panY, zoom);
  }
  // After the card set changes wholesale (fold, another base) the old pan may leave the new drawing off screen: top-left.
  function resetView() {
    if (!(viewport.clientWidth > 0)) return;
    const { panX, panY, zoom } = viewTransform();
    panBy(16 - panX, 16 - panY, zoom);
  }
  function updateBar() {
    const on = state.overlays.has('changed');
    changeBar.show(on);
    legendChanges.hidden = !on;
    if (!on) return;
    const base = baseOf();
    const read = changeReads.get(base);
    const r = activeReview();
    const items = r?.index.items ?? [];
    const options = recentRefs(overlay);
    const key = options.map((o) => o.value).join('|');
    if (key !== recentKey) { recentKey = key; changeBar.setRecent(options); }
    const cur = cursor >= 0 && items[cursor] ? items[cursor] : null;
    changeBar.update({
      base, status: read?.status ?? 'idle', error: read?.error,
      counts: r?.index.counts,
      reviewed: reviewed && r ? reviewed.countIn(items.map((i) => i.key)) : 0,
      total: items.length,
      folded: state.fold, hidden: model?.filtered ?? 0,
      canStep: !!r && items.length > 0 && loaded.tree?.status === 'ready',
      position: cur ? `change ${cursor + 1} of ${items.length}: ${cur.label}` : (items.length ? `${items.length} to review` : ''),
      note: navNote,
    });
  }

  // ---- drawing
  function edgeElement(key, cls, titleText) {
    let p = edgeEls.get(key);
    if (!p) {
      p = document.createElementNS(SVG_NS, 'path');
      const tip = document.createElementNS(SVG_NS, 'title');
      tip.textContent = titleText;
      p.append(tip);
      edgesSvg.append(p);
      edgeEls.set(key, p);
    }
    p.setAttribute('class', cls);
    return p;
  }

  // Impacted callers → the changed symbols they call, drawn whenever both cards are on screen (change review).
  function impactEdges() {
    const out = [];
    if (!reviewCtx) return out;
    const { index } = reviewCtx;
    for (const entry of index.impacted) {
      const symbols = loaded.symbols.get(entry.path)?.items;
      const callerCard = symbols ? index.matchFile(entry.path, symbols).cardOfImpacted.get(entry) : null;
      if (callerCard == null) continue;
      const a = symbolCardId(callerCard);
      if (!model.nodes.has(a)) continue;
      for (const item of index.itemsCalledBy(entry)) {
        const targetCard = index.matchFile(item.path, loaded.symbols.get(item.path)?.items).cardOfItem.get(item);
        const b = targetCard != null ? symbolCardId(targetCard) : null;
        if (b && a !== b && model.nodes.has(b)) out.push({ key: `i:${a}>${b}`, kind: 'impacted', a, b });
      }
    }
    return out;
  }

  function linkEdges() {
    const out = [];
    if (!state.edges.size) return out;
    for (const [path, g] of fileGraphs) {
      for (const e of g.edges) {
        if (!state.edges.has(e.kind)) continue;
        const a = symbolCardId(e.src);
        const b = symbolCardId(e.dst);
        if (a !== b && model.nodes.has(a) && model.nodes.has(b)) out.push({ key: `l:${e.kind}:${a}>${b}`, kind: e.kind, a, b, path });
      }
    }
    return out;
  }

  function render() {
    if (destroyed) return;
    const t0 = typeof performance !== 'undefined' ? performance.now() : Date.now();
    refreshReview();
    model = buildVisible({ repo, loaded, open: state.open, cap, ...reviewHooks() });
    const keep = new Set(model.nodes.keys());
    // Collapsed subtrees leave the DOM: a card not in the model is removed, never hidden.
    for (const [id, c] of cards) {
      if (keep.has(id)) continue;
      ro?.unobserve(c);
      c.remove();
      cards.delete(id);
    }
    for (const n of model.nodes.values()) {
      let c = cards.get(n.id);
      if (!c) {
        c = makeCard(n);
        cards.set(n.id, c);
        cardsLayer.append(c);
        ro?.observe(c);
      }
      n.el = c;
      updateCard(c, n);
    }
    layoutNow();
    stats.cards = model.shown;
    stats.hidden = model.hidden;
    stats.filtered = model.filtered;
    settleFocus();
    stats.renders += 1;
    stats.lastRenderMs = (typeof performance !== 'undefined' ? performance.now() : Date.now()) - t0;
    element.setAttribute('data-cards', String(model.shown));
    element.setAttribute('data-render-ms', stats.lastRenderMs.toFixed(2));
    countNote.textContent = `${model.shown} card${model.shown === 1 ? '' : 's'} · max ${cap}${model.hidden ? ` · ${model.hidden} not shown` : ''}`;
    warnSlot.replaceChildren(
      ...(overlayError ? [notice('warning', `The work overlay could not be read (${overlayError.message ?? overlayError}); the tree is shown without it.`)] : []),
      ...(fileIdsError ? [notice('warning', `Edges could not be read (${fileIdsError.message ?? fileIdsError}).`)] : []),
      ...((overlay?.warnings ?? []).map((w) => notice('warning', `Overlay: ${w}`))),
      ...(reviewCtx ? [changeWarnings(reviewCtx.index)].filter(Boolean) : []));
    updateBar();
    if (loaded.tree?.status === 'error') warnSlot.append(errorNotice(loaded.tree.error));
  }

  function layoutNow() {
    relayoutQueued = false;
    if (!model) return;
    const { width, height } = layoutLayers(model.nodes, model.rootIds, { columnGap: COLUMN_GAP, rowGap: ROW_GAP, rootGap: ROOT_GAP });
    const w = Math.max(1, Math.round(width));
    const h = Math.max(1, Math.round(height));
    edgesSvg.setAttribute('viewBox', `0 0 ${w} ${h}`);
    edgesSvg.setAttribute('width', String(w));
    edgesSvg.setAttribute('height', String(h));
    cardsLayer.style.width = `${w}px`;
    cardsLayer.style.height = `${h}px`;
    for (const n of model.nodes.values()) {
      n.el.style.left = `${n.x}px`;
      n.el.style.top = `${n.y}px`;
    }
    const liveEdges = new Set();
    for (const n of model.nodes.values()) {
      for (const cid of n.children) {
        const k = `t:${n.id}>${cid}`;
        liveEdges.add(k);
        const child = model.nodes.get(cid);
        edgeElement(k, child.kind === 'more' ? 'wt-edge wt-edge-tree wt-edge-more' : 'wt-edge wt-edge-tree', `${n.label} → ${child.label}`)
          .setAttribute('d', bezierPath(n.x + (n.el.offsetWidth || 0), n.y + (n.el.offsetHeight || 0) / 2, child.x, child.y + (child.el.offsetHeight || 0) / 2));
      }
    }
    for (const e of linkEdges()) {
      liveEdges.add(e.key);
      const a = model.nodes.get(e.a);
      const b = model.nodes.get(e.b);
      const aw = a.el.offsetWidth || 0;
      const x1 = a.x + aw;
      const y1 = a.y + (a.el.offsetHeight || 0) / 2;
      const x2 = b.x + (b.el.offsetWidth || 0);
      const y2 = b.y + (b.el.offsetHeight || 0) / 2;
      const bulge = 34; // same-column symbols: leave on the right, loop back in on the right
      const p = edgeElement(e.key, `wt-edge wt-edge-link wt-edge-${e.kind}`, `${a.label} ${e.kind} ${b.label}`);
      p.setAttribute('d', `M ${x1} ${y1} C ${x1 + bulge} ${y1}, ${x2 + bulge} ${y2}, ${x2} ${y2}`);
      const kind = EDGE_KINDS.find((k) => k.key === e.kind);
      if (kind?.dash) p.setAttribute('stroke-dasharray', kind.dash); else p.removeAttribute('stroke-dasharray');
    }
    for (const e of impactEdges()) {
      liveEdges.add(e.key);
      const a = model.nodes.get(e.a);
      const b = model.nodes.get(e.b);
      const aw = a.el.offsetWidth || 0;
      const bw = b.el.offsetWidth || 0;
      const ay = a.y + (a.el.offsetHeight || 0) / 2;
      const by = b.y + (b.el.offsetHeight || 0) / 2;
      const p = edgeElement(e.key, 'wt-edge wt-edge-link wt-edge-impacted', `impacted: ${a.label} calls ${b.label}`);
      if (a.x === b.x) { // the same column: leave on the right, loop back in on the right
        p.setAttribute('d', `M ${a.x + aw} ${ay} C ${a.x + aw + 34} ${ay}, ${b.x + bw + 34} ${by}, ${b.x + bw} ${by}`);
      } else if (a.x < b.x) p.setAttribute('d', bezierPath(a.x + aw, ay, b.x, by)); // the caller is to the left: right edge → left edge
      else p.setAttribute('d', bezierPath(a.x, ay, b.x + bw, by)); // to the right: left edge → right edge
    }
    for (const [k, p] of edgeEls) {
      if (!liveEdges.has(k)) { p.remove(); edgeEls.delete(k); }
    }
    fitOnce(w, h);
    // Cards measure themselves a frame after they appear and the columns re-flow: keep the card the last next/previous
    // landed on centred until the reader pans or zooms by hand (a trusted event; ours are synthetic).
    const cur = followCurrent && currentCardId ? model.nodes.get(currentCardId) : null;
    if (cur) centerOn(cur);
  }

  // Open fitted to the width when the drawing is wider than its frame (bindPanZoom keeps its pan/zoom private; the
  // one way in without touching it is its own wheel gesture, zooming toward the top-left corner).
  function fitOnce(w) {
    if (fitted || !(viewport.clientWidth > 0) || w <= viewport.clientWidth) return;
    fitted = true;
    const rect = viewport.getBoundingClientRect();
    const scale = Math.max(0.5, Math.min(1, (viewport.clientWidth - 16) / w));
    viewport.dispatchEvent(new WheelEvent('wheel', {
      deltaY: -Math.log(scale) / 0.0015, clientX: rect.left, clientY: rect.top, cancelable: true, bubbles: true,
    }));
  }

  function queueRelayout() {
    if (relayoutQueued || destroyed) return;
    relayoutQueued = true;
    requestAnimationFrame(() => { if (!destroyed && relayoutQueued) layoutNow(); });
  }
  if (typeof ResizeObserver !== 'undefined') ro = new ResizeObserver(queueRelayout);

  // ---- start
  if (state.trail) showTrail(state.trail, null);
  ensureData();
  render();

  return {
    element,
    state,
    stats,
    toggle, toggleOverlay, toggleEdge, openTrailFor, closeTrail,
    // change review
    setBase, nextChange: () => step(1), previousChange: () => step(-1), toggleFold, tick: tickItem,
    get review() { return reviewCtx; },
    get reviewed() { return reviewed; },
    get cursor() { return cursor; },
    get currentCardId() { return currentCardId; },
    get model() { return model; },
    get overlay() { return overlay; },
    // Resolves when no read is in flight (tests, and the browser scenarios' "settled" check).
    whenIdle() { return pending === 0 ? Promise.resolve() : new Promise((r) => idleWaiters.push(r)); },
    destroy() {
      destroyed = true;
      ro?.disconnect();
      ro = null;
      trail?.destroy();
      trail = null;
    },
  };
}
