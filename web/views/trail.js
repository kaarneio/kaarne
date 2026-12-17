// SPDX-License-Identifier: AGPL-3.0-or-later
// web/views/trail.js — the provenance trail: "why does
// this code exist", drawn as kit cards over SVG edges, one column per kind of
// node:  symbol → commits → work → questions → rulings → results
// Opened from a wiki symbol row (wiki.js); state lives in the hash.
//
// The data is GET /api/provenance/trail?symbol=<id> for "why", and
// ?question=|memory=|task=|plan=<id>&direction=caused for the forward trail
// "what did this cause". Its shape is the TRAIL CONTRACT, and
// web/mock/provenance_trail__<id>.json is its
// specification: { root:{kind,id}, direction, nodes:[{id,kind,title,subtitle,
// status,href,stale}], edges:[{src,dst,kind,basis,source}], truncated:{kind:n},
// warnings:[…] }. The view is deliberately tolerant — every field but a node's id
// and kind may be missing, an unknown kind lands in the work column, an unknown
// basis is drawn as the least trusted one (heuristic), a bad `truncated` or
// `warnings` is ignored — so a route that grows or shrinks fields never blanks
// the page.
//
// Bounded by construction: at most HARD_CAP cards on screen
// (the root and its nearest neighbours win), whatever the server sent; what is
// left out is counted per kind into a "+N more" card in that kind's column, on
// top of the server's own `truncated` counts.
//
// buildTrailModel / columnOf / edgeStyle / nodeAction are pure (no DOM) and are
// what web/trail.test.mjs covers; createTrail() is the DOM half.

import { api } from '../api.js';
import { navigateHash } from '../ui/tabRoute.js'; // A pinned tab's own route
import { el, replace, notice, copyNotice } from '../dom.js';
import { card } from '../ui/card.js';
import { headedPanel } from '../ui/page.js';
import { chip } from '../ui/chips.js';
import { loading, emptyState, errorNotice } from '../ui/states.js';
import { bezierPath, layoutLayers, bindPanZoom, graphCanvas } from '../ui/graph.js';

const SVG_NS = 'http://www.w3.org/2000/svg';

export const HARD_CAP = 80; // node cards, not counting the "+N more" cards

// --- columns -------------------------------------------------------------------

// Left to right. A kind not listed lands in the work column: it is somebody's
// task-shaped thing until proven otherwise, and it must never drop out.
export const COLUMNS = [
  { key: 'symbol', label: 'Symbol', kinds: ['symbol', 'file', 'directory', 'repo'] },
  { key: 'commit', label: 'Commits', kinds: ['commit'] },
  { key: 'work', label: 'Work', kinds: ['goal', 'plan', 'task', 'session'] },
  { key: 'question', label: 'Questions', kinds: ['question'] },
  { key: 'ruling', label: 'Rulings', kinds: ['ruling', 'memory'] },
  { key: 'result', label: 'Results', kinds: ['build', 'gate', 'report', 'result'] },
];
const WORK_COLUMN = 2;

// The forward trail: ruling → tasks → sessions → commits → code now → results. The
// root always sits in the first column whatever its kind (a task or a plan heads its own trail); the
// first column's label follows the root's kind (ROOT_LABELS). An unknown kind lands in the tasks column.
export const CAUSED_COLUMNS = [
  { key: 'ruling', label: 'Question / ruling', kinds: ['question', 'ruling', 'memory'] },
  { key: 'task', label: 'Tasks', kinds: ['goal', 'plan', 'task'] },
  { key: 'session', label: 'Sessions', kinds: ['session'] },
  { key: 'commit', label: 'Commits', kinds: ['commit'] },
  { key: 'code', label: 'Code now', kinds: ['symbol', 'file', 'directory', 'repo'] },
  { key: 'result', label: 'Results', kinds: ['build', 'gate', 'report', 'result'] },
];
const CAUSED_WORK_COLUMN = 1;
const ROOT_LABELS = { question: 'Question / ruling', ruling: 'Question / ruling', memory: 'Question / ruling', task: 'Task', plan: 'Plan' };

export const columnsFor = (direction) => (direction === 'caused' ? CAUSED_COLUMNS : COLUMNS);

export function columnOf(kind, direction = 'why') {
  const i = columnsFor(direction).findIndex((c) => c.kinds.includes(kind));
  return i === -1 ? (direction === 'caused' ? CAUSED_WORK_COLUMN : WORK_COLUMN) : i;
}

// --- edge styles ----------------------------------------------------------------

// The honesty stamp: a stored edge is a row, a derived edge is
// computed from git or from ids in text, a heuristic edge is a guess. Drawn solid,
// dashed, dotted — a shape difference, so it survives both themes and colour
// blindness. `dash` is the SVG stroke-dasharray; `round` draws the dots as dots.
export const EDGE_STYLES = {
  stored: { basis: 'stored', label: 'stored', hint: 'a row says so', dash: null, round: false },
  derived: { basis: 'derived', label: 'derived', hint: 'computed from git or ids in text', dash: '8 5', round: false },
  heuristic: { basis: 'heuristic', label: 'heuristic', hint: 'a guess', dash: '1.5 5', round: true },
};

export function edgeStyle(basis) {
  return EDGE_STYLES[basis] ?? EDGE_STYLES.heuristic; // never claim more certainty than the server did
}

// --- the model ------------------------------------------------------------------

const str = (v) => (typeof v === 'string' && v.length ? v : null);
const count = (v) => (Number.isFinite(Number(v)) && Number(v) > 0 ? Math.floor(Number(v)) : 0);

export function stripKind(id, kind) {
  return id.startsWith(`${kind}:`) ? id.slice(kind.length + 1) : id;
}

// The forward trail's drawing is tall (a plan's ten tasks, its commits, every file they touched), and the
// layout stacks a card's children one band after another in the order given. Two arrangements keep the
// answer in view (otherwise the first screenful is just the
// plan card, the ten tasks 3,500px lower and the ruling at the very bottom):
//  - a ruling that sits beside the question (the 'ruled' edge, same column) takes over the question's
//    children, so the ruling comes straight under the question and everything it caused hangs off it;
//  - a card's children are stacked smallest subtree first, so the tasks (leaves) come before the plan whose
//    commits and files fill the rest of the height.
function arrangeCausedBands(nodes, edges, parentOf, rootNode) {
  const root = rootNode && nodes.get(rootNode.id);
  if (root && root.kind !== 'ruling') {
    const ruledId = edges.find((e) => e.kind === 'ruled' && (e.src === root.id || e.dst === root.id));
    const ruling = ruledId && nodes.get(ruledId.src === root.id ? ruledId.dst : ruledId.src);
    if (ruling && ruling.kind === 'ruling' && ruling.rawColumn === root.rawColumn && !parentOf.has(ruling.id)) {
      for (const cid of root.children) { parentOf.set(cid, ruling.id); ruling.children.push(cid); }
      root.children = [];
    }
  }
  const size = new Map();
  const sizeOf = (id) => {
    if (!size.has(id)) size.set(id, 1 + nodes.get(id).children.reduce((sum, cid) => sum + sizeOf(cid), 0));
    return size.get(id);
  };
  for (const n of nodes.values()) n.children = n.children.map((cid, i) => ({ cid, i, s: sizeOf(cid) }))
    .sort((a, b) => a.s - b.s || a.i - b.i).map((x) => x.cid);
}

// raw → { nodes: Map<id, node>, rootIds, edges, more:[{kind,count}], columns:[{index,label}],
//         warnings, shown, total }
// node = { id, kind, title, subtitle, status, href, stale, column (dense), rawColumn, children:[id] }
// A "+N more" card is a node too ({kind:'more', moreKind, count}) so the layout treats it like any card.
export function buildTrailModel(raw, { cap = HARD_CAP } = {}) {
  const data = raw && typeof raw === 'object' ? raw : {};
  const direction = data.direction === 'caused' ? 'caused' : 'why';
  const cols = columnsFor(direction);
  const seen = new Set();
  const all = [];
  for (const n of Array.isArray(data.nodes) ? data.nodes : []) {
    if (!n || typeof n !== 'object' || !str(n.id) || !str(n.kind) || seen.has(n.id)) continue;
    seen.add(n.id);
    all.push(n);
  }
  const rootRef = data.root && typeof data.root === 'object' ? data.root : null;
  // The root names a node by (kind, id), but the two do not always spell it as the node does: the forward
  // trail from a ruling says {kind:'ruling', id:<memory id>} while the node is 'memory:<id>'.
  const rootIdSpellings = rootRef ? [rootRef.id, `${rootRef.kind}:${rootRef.id}`, ...(rootRef.kind === 'ruling' || rootRef.kind === 'memory' ? [`memory:${rootRef.id}`] : [])] : [];
  let rootNode = rootRef ? all.find((n) => rootIdSpellings.includes(n.id) && (n.kind === rootRef.kind || (rootRef.kind === 'memory' && n.kind === 'ruling') || (rootRef.kind === 'ruling' && n.kind === 'memory'))) : null;
  if (!rootNode && all.length) rootNode = all[0]; // a trail always hangs off something
  const edgesAll = (Array.isArray(data.edges) ? data.edges : [])
    .filter((e) => e && str(e.src) && str(e.dst) && seen.has(e.src) && seen.has(e.dst) && e.src !== e.dst);

  // A node's raw column; the forward trail's root is always the first column, whatever its kind.
  const rawColOf = (n) => (direction === 'caused' && rootNode && n.id === rootNode.id ? 0 : columnOf(n.kind, direction));

  // Cap: the root, then breadth-first over the edges (nearest first), then the rest in the order sent.
  const adj = new Map(all.map((n) => [n.id, []]));
  for (const e of edgesAll) { adj.get(e.src).push(e.dst); adj.get(e.dst).push(e.src); }
  const order = [];
  const queued = new Set();
  const bfs = (startId) => {
    const queue = [startId];
    queued.add(startId);
    while (queue.length) {
      const id = queue.shift();
      order.push(id);
      for (const next of adj.get(id)) if (!queued.has(next)) { queued.add(next); queue.push(next); }
    }
  };
  if (rootNode) bfs(rootNode.id);
  for (const n of all) if (!queued.has(n.id)) bfs(n.id);
  const limit = Math.max(1, cap);
  const keptIds = new Set(order.slice(0, limit));
  const kept = all.filter((n) => keptIds.has(n.id));

  // "+N more" per kind: the server's count plus what the cap just dropped.
  const moreByKind = new Map();
  const truncated = data.truncated && typeof data.truncated === 'object' && !Array.isArray(data.truncated) ? data.truncated : {};
  for (const [kind, n] of Object.entries(truncated)) if (count(n)) moreByKind.set(kind, count(n));
  for (const n of all) if (!keptIds.has(n.id)) moreByKind.set(n.kind, (moreByKind.get(n.kind) ?? 0) + 1);
  const more = [...moreByKind.entries()]
    .map(([kind, n]) => ({ kind, count: n }))
    .sort((a, b) => columnOf(a.kind, direction) - columnOf(b.kind, direction) || (a.kind < b.kind ? -1 : 1));

  // Dense columns: only those with a card in them, so an empty "Rulings" column costs no width.
  const usedRaw = new Set([...kept.map(rawColOf), ...more.map((m) => columnOf(m.kind, direction))]);
  const rawColumns = [...usedRaw].sort((a, b) => a - b);
  const dense = new Map(rawColumns.map((c, i) => [c, i]));
  const columns = rawColumns.map((c, i) => ({ index: i, label: direction === 'caused' && c === 0 && rootNode ? (ROOT_LABELS[rootNode.kind] ?? cols[0].label) : cols[c].label }));

  const nodes = new Map();
  for (const n of kept) {
    const rawColumn = rawColOf(n);
    nodes.set(n.id, {
      id: n.id, kind: n.kind,
      title: str(n.title) ?? stripKind(n.id, n.kind),
      subtitle: str(n.subtitle), status: str(n.status), href: str(n.href), stale: n.stale === true,
      repo: n.repo ?? null, path: str(n.path),
      column: dense.get(rawColumn), rawColumn, children: [],
    });
  }
  const edges = edgesAll.filter((e) => nodes.has(e.src) && nodes.has(e.dst))
    .map((e) => ({ src: e.src, dst: e.dst, kind: str(e.kind) ?? 'related', basis: edgeStyle(e.basis).basis, source: str(e.source) }));

  // Layout tree: a node hangs under its nearest neighbour in an EARLIER column (acyclic by construction);
  // one with none starts its own band (the root first, a same-column caller below it).
  const parentOf = new Map();
  for (const n of nodes.values()) {
    let best = null;
    for (const nid of adj.get(n.id)) {
      const m = nodes.get(nid);
      if (m && m.rawColumn < n.rawColumn && (!best || m.rawColumn > best.rawColumn)) best = m;
    }
    if (best) { parentOf.set(n.id, best.id); best.children.push(n.id); }
  }
  if (direction === 'caused') arrangeCausedBands(nodes, edges, parentOf, rootNode);
  const rootIds = [];
  if (rootNode && !parentOf.has(rootNode.id)) rootIds.push(rootNode.id);
  for (const n of kept) if (!parentOf.has(n.id) && n.id !== rootNode?.id) rootIds.push(n.id);

  for (const m of more) {
    const rawColumn = columnOf(m.kind, direction);
    const id = `more:${m.kind}`;
    const peers = kept.filter((n) => rawColOf(n) === rawColumn);
    const lastPeer = peers.length ? peers[peers.length - 1] : null;
    const parentId = lastPeer ? parentOf.get(lastPeer.id) : (rootNode && rawColOf(rootNode) < rawColumn ? rootNode.id : null);
    nodes.set(id, {
      id, kind: 'more', moreKind: m.kind, count: m.count, title: `+${m.count} more`, subtitle: null, status: null, href: null, stale: false,
      column: dense.get(rawColumn), rawColumn, children: [],
    });
    if (parentId) nodes.get(parentId).children.push(id);
    else rootIds.push(id);
  }

  const warnings = (Array.isArray(data.warnings) ? data.warnings : []).filter((w) => typeof w === 'string' && w.length);
  return { nodes, rootIds, edges, more, columns, direction, warnings, shown: kept.length, total: all.length, rootId: rootNode?.id ?? null };
}

// A symbol or file node links to its wiki page, so the forward trail ("what did this cause") and the
// backward one ("why does this exist") connect. The server's own hash route wins; otherwise a node
// carrying `repo` and `path`, or a file node whose id is `file:<repoId>:<path>`. null when none of those
// names a repo (a symbol's subtitle is not an address).
export function wikiHref(node) {
  if (!node || (node.kind !== 'symbol' && node.kind !== 'file')) return null;
  if (node.href && node.href.startsWith('#/')) return node.href;
  const href = (repo, path) => `#/wiki?repo=${encodeURIComponent(repo)}&path=${encodeURIComponent(path)}`;
  if (node.repo != null && str(node.path)) return href(node.repo, node.path);
  const m = node.kind === 'file' ? /^file:(\d+):(.+)$/.exec(node.id) : null;
  return m ? href(m[1], m[2]) : null;
}

// What a click on a card does: { type:'href', href } | { type:'copy', text } | null.
// A server-sent hash route wins; otherwise by kind: plan → its page, task → its plan,
// session → the session, commit → copy the sha, memory/ruling → the Memories tab, question → its plan.
export function nodeAction(node, edges = []) {
  if (!node || node.kind === 'more') return null;
  if (node.href && node.href.startsWith('#/')) return { type: 'href', href: node.href };
  const bare = stripKind(node.id, node.kind);
  const planOf = (relKinds) => {
    const e = edges.find((x) => (x.src === node.id || x.dst === node.id) && relKinds.includes(x.kind));
    const otherId = e ? (e.src === node.id ? e.dst : e.src) : null;
    return otherId && otherId.startsWith('plan:') ? otherId.slice(5) : null;
  };
  switch (node.kind) {
    case 'plan': return { type: 'href', href: `#/work/plans/${encodeURIComponent(bare)}` };
    case 'task': {
      const plan = planOf(['in']);
      return { type: 'href', href: plan ? `#/work/plans/${encodeURIComponent(plan)}` : '#/work/tasks' };
    }
    case 'session': return { type: 'href', href: `#/orchestrator/${encodeURIComponent(bare)}` };
    case 'commit': return { type: 'copy', text: bare };
    case 'memory':
    case 'ruling': return { type: 'href', href: '#/search?tab=memories' };
    case 'question': {
      const plan = planOf(['asked_on']);
      return { type: 'href', href: plan ? `#/work/plans/${encodeURIComponent(plan)}` : '#/work/questions' };
    }
    case 'symbol':
    case 'file': {
      const href = wikiHref(node);
      return href ? { type: 'href', href } : null;
    }
    default: return null;
  }
}

// --- the DOM half ---------------------------------------------------------------

const COLUMN_GAP = 44;
const ROW_GAP = 12;
const ROOT_GAP = 26;
const HEADER_H = 26; // the column-label strip above the cards
const FIT_FLOOR = 0.55; // opening zoom never goes below this: past it the text is unreadable, so the right-hand columns are panned to
const VIEW_MIN_H = 200;
const VIEW_MAX_H = 560;
const VIEW_MAX_H_CAUSED = 760; // the forward trail is taller (tasks, commits, files); a bigger frame shows more of it open

const STATUS_TONE = {
  done: 'good', green: 'good', answered: 'good', passed: 'good', ruled: 'good',
  failed: 'critical', red: 'critical', blocked: 'critical', cancelled: 'neutral',
  in_progress: 'warning', pending: 'neutral', open: 'warning',
};

function nodeCard(n, action) {
  if (n.kind === 'more') {
    const c = card({ variant: 'tile', title: n.title, body: el('span', { class: 'muted small' }, `${n.moreKind} not shown`) });
    c.classList.add('tr-more');
    c.title = `${n.count} more ${n.moreKind} node${n.count === 1 ? '' : 's'} left out of this trail (the server's limit or the ${HARD_CAP}-card cap)`;
    return c;
  }
  const kindChip = chip(n.kind, { dot: false });
  kindChip.classList.add('tr-kind');
  const chips = [kindChip];
  if (n.status) chips.push(chip(n.status.replace(/_/g, ' '), { tone: STATUS_TONE[n.status] ?? 'neutral' }));
  if (n.stale) chips.push(chip('stale', { tone: 'warning', title: 'This item has not moved in a while' }));
  const c = card({
    variant: 'tile',
    title: el('span', { title: n.title }, n.title),
    chips,
    body: n.subtitle ? el('span', { class: 'muted small tr-sub' }, n.subtitle) : null,
  });
  c.classList.add(`tr-node-${n.kind}`);
  if (action) {
    c.tabIndex = 0;
    c.setAttribute('role', 'button');
    c.setAttribute('aria-label', `${n.kind}: ${n.title}${action.type === 'copy' ? ' (copy sha)' : ''}`);
    c.title = action.type === 'copy' ? 'Copy the commit sha' : 'Open';
    c.__onActivate = () => {
      if (action.type === 'href') { navigateHash(action.href); return; }
      const flash = (text) => { kindChip.textContent = text; setTimeout(() => { kindChip.textContent = n.kind; }, 1200); };
      Promise.resolve()
        .then(() => navigator.clipboard.writeText(action.text))
        .then(() => { flash('copied'); copyNotice('Commit sha copied.', 'success'); }, () => { flash('copy failed'); copyNotice('Could not copy the sha.', 'warning'); }); // UX-NOTICES
    };
    c.addEventListener('click', (e) => {
      if (e.target.closest('a, button')) return;
      c.__onActivate();
    });
    c.addEventListener('keydown', (e) => {
      if (e.key === 'Enter' || e.key === ' ') { e.preventDefault(); c.__onActivate(); }
    });
  }
  return c;
}

function applyEdgeStyle(path, basis) {
  const s = edgeStyle(basis);
  path.setAttribute('stroke-dasharray', s.dash ?? 'none');
  path.setAttribute('stroke-linecap', s.round ? 'round' : 'butt');
  path.setAttribute('class', `sg-edge tr-edge tr-edge-${s.basis}`);
}

function legend() {
  const sample = (basis) => {
    const svg = document.createElementNS(SVG_NS, 'svg');
    svg.setAttribute('width', '44');
    svg.setAttribute('height', '10');
    svg.setAttribute('aria-hidden', 'true');
    const line = document.createElementNS(SVG_NS, 'path');
    line.setAttribute('d', 'M 2 5 L 42 5');
    applyEdgeStyle(line, basis);
    svg.append(line);
    return svg;
  };
  return el('div', { class: 'tr-legend small muted', role: 'group', 'aria-label': 'Edge legend' },
    Object.values(EDGE_STYLES).map((s) => el('span', { class: 'tr-legend-item', title: s.hint }, sample(s.basis), `${s.label} · ${s.hint}`)));
}

// The ONE place the trail's request address is built, so the web and the route cannot drift (the web must send ?symbol=, not
// root_kind/root_id). The route takes ONE root
// parameter whose NAME is the root's kind: "why" has only `symbol=`, no direction; the forward trail
// is `question=` | `memory=` | `task=` | `plan=` with `direction=caused`. A "ruling" is a memory.
export const CAUSED_ROOT_PARAMS = { question: 'question', memory: 'memory', ruling: 'memory', task: 'task', plan: 'plan' };

export function trailUrl(root, direction = 'why') {
  if (direction === 'caused') {
    const param = CAUSED_ROOT_PARAMS[root?.kind];
    if (!param) throw new Error(`No forward trail from a ${root?.kind ?? 'missing'} root: it starts at a question, memory, task or plan.`);
    return `/api/provenance/trail?${param}=${encodeURIComponent(root.id)}&direction=caused`;
  }
  if (root?.kind !== 'symbol') throw new Error(`No backward trail from a ${root?.kind ?? 'missing'} root: it starts at a symbol.`);
  return `/api/provenance/trail?symbol=${encodeURIComponent(root.id)}`;
}

// createTrail({root:{kind,id}, direction:'why'|'caused'}) → { element, destroy }. `title` and `onClose` are optional
// (the wiki passes both); `fetchTrail` is a test seam.
export function createTrail({ root, direction = 'why', title = null, onClose = null, fetchTrail = (r, d) => api.get(trailUrl(r, d)) } = {}) {
  let destroyed = false;
  let ro = null;
  const hint = el('span', { class: 'hint' });
  const body = el('div', { class: 'tr-body' }, loading('Tracing…'));
  const closeBtn = onClose ? el('button', { class: 'btn btn-small', type: 'button', onclick: onClose }, 'Close') : null;
  // The title, its node count and the Close button are the header above the trail; the canvas is the body and is
  // its own frame (box: false), as before.
  const panel = headedPanel({
    title: title ?? (direction === 'caused' ? 'What did this cause' : 'Why does this exist'), summary: hint,
    actions: closeBtn ? [closeBtn] : null, body, box: false, className: 'tr-root',
  });
  const element = panel.element;
  element.setAttribute('data-trail-root', `${root.kind}:${root.id}`);

  function render(raw) {
    const model = buildTrailModel(raw);
    if (!model.nodes.size) {
      replace(body, ...model.warnings.map((w) => notice('warning', w)), emptyState({ text: direction === 'caused' ? 'Nothing is recorded as caused by this yet: no task, commit or code points back at it.' : 'No trail found: nothing in git or the work board points at this yet.' }));
      return;
    }
    hint.textContent = `${model.shown} of ${model.total} node${model.total === 1 ? '' : 's'}`;

    const { viewport, world, edgesSvg, cardsLayer } = graphCanvas();
    viewport.classList.add('tr-viewport');
    viewport.setAttribute('role', 'group');
    viewport.setAttribute('aria-label', 'Provenance trail');
    bindPanZoom(viewport, world);

    const headers = model.columns.map((c) => el('div', { class: 'tr-col-head' }, c.label));
    cardsLayer.append(...headers);
    for (const n of model.nodes.values()) {
      n.el = nodeCard(n, nodeAction(n, model.edges));
      n.el.classList.add('sg-node', 'tr-node');
      n.el.setAttribute('data-node-id', n.id); // the agent-queries rail finds a card by it (agentQueriesTenant.js)
      n.el.setAttribute('data-kind', n.kind);
      cardsLayer.append(n.el);
    }
    const edgePaths = model.edges.map((e) => {
      const path = document.createElementNS(SVG_NS, 'path');
      applyEdgeStyle(path, e.basis);
      const tip = document.createElementNS(SVG_NS, 'title');
      tip.textContent = `${e.kind} · ${e.basis}${e.source ? ` · ${e.source}` : ''}`;
      path.append(tip);
      edgesSvg.append(path);
      return { e, path };
    });

    replace(body,
      ...model.warnings.map((w) => notice('warning', w)),
      legend(),
      el('p', { class: 'muted sg-caption' }, 'Drag to pan, scroll or pinch to zoom · click a card to open it.'),
      viewport);

    let fitted = false;
    let fitScale = 1;
    function relayout() {
      if (destroyed) return;
      const { width, height } = layoutLayers(model.nodes, model.rootIds, { columnGap: COLUMN_GAP, rowGap: ROW_GAP, rootGap: ROOT_GAP });
      const w = Math.max(1, Math.round(width));
      const h = Math.max(1, Math.round(height)) + HEADER_H;
      const maxH = model.direction === 'caused' ? VIEW_MAX_H_CAUSED : VIEW_MAX_H;
      edgesSvg.setAttribute('viewBox', `0 0 ${w} ${h}`);
      edgesSvg.setAttribute('width', String(w));
      edgesSvg.setAttribute('height', String(h));
      cardsLayer.style.width = `${w}px`;
      cardsLayer.style.height = `${h}px`;
      const colX = new Map();
      for (const n of model.nodes.values()) {
        n.el.style.left = `${n.x}px`;
        n.el.style.top = `${n.y + HEADER_H}px`;
        colX.set(n.column, n.x);
      }
      model.columns.forEach((c, i) => { headers[i].style.left = `${colX.get(c.index) ?? 0}px`; });
      for (const { e, path } of edgePaths) {
        const a = model.nodes.get(e.src);
        const b = model.nodes.get(e.dst);
        let d;
        if (a.column === b.column) { // same column (a caller): bottom-centre of the upper card to top-centre of the lower
          const [up, low] = a.y <= b.y ? [a, b] : [b, a];
          const x = up.x + (up.el.offsetWidth || 0) / 2;
          const y1 = up.y + HEADER_H + (up.el.offsetHeight || 0);
          const y2 = low.y + HEADER_H;
          const ym = y1 + (y2 - y1) / 2;
          d = `M ${x} ${y1} C ${x} ${ym}, ${x} ${ym}, ${x} ${y2}`;
        } else { // left card's right-middle to right card's left-middle
          const [l, r] = a.column < b.column ? [a, b] : [b, a];
          d = bezierPath(l.x + (l.el.offsetWidth || 0), l.y + HEADER_H + (l.el.offsetHeight || 0) / 2, r.x, r.y + HEADER_H + (r.el.offsetHeight || 0) / 2);
        }
        path.setAttribute('d', d);
      }
      // The frame follows the drawing's height (at its opening zoom) up to a cap, so a short trail
      // does not sit in a screenful of empty grid.
      viewport.style.height = `${Math.round(Math.min(maxH, Math.max(VIEW_MIN_H, h * fitScale + 24)))}px`;
      // Open fitted to the width when the drawing is wider than its frame. bindPanZoom keeps its pan/zoom
      // private, so the one way in without touching it is its own wheel gesture, zooming toward the corner.
      // A tall drawing (a symbol with many callers, each its own band) is fitted to the frame's height too.
      if (!fitted && viewport.clientWidth > 0 && (w > viewport.clientWidth || h > maxH - 24)) {
        fitted = true;
        const rect = viewport.getBoundingClientRect();
        const scale = Math.max(FIT_FLOOR, Math.min(1, (viewport.clientWidth - 16) / w, (maxH - 24) / h));
        fitScale = scale;
        viewport.dispatchEvent(new WheelEvent('wheel', {
          deltaY: -Math.log(scale) / 0.0015, clientX: rect.left, clientY: rect.top, cancelable: true, bubbles: true,
        }));
      }
    }
    relayout();
    if (typeof ResizeObserver !== 'undefined') {
      ro = new ResizeObserver(() => relayout());
      for (const n of model.nodes.values()) ro.observe(n.el);
    }
  }

  // A fetchTrail that throws before returning a promise (an unsupported root) is an error card, never a crash.
  let pendingTrail;
  try { pendingTrail = Promise.resolve(fetchTrail(root, direction)); } catch (err) { pendingTrail = Promise.reject(err); }
  pendingTrail.then(
    (raw) => { if (!destroyed) render(raw); },
    (err) => { if (!destroyed) replace(body, errorNotice(err)); },
  );

  return {
    element,
    destroy() {
      destroyed = true;
      ro?.disconnect();
      ro = null;
    },
  };
}

// The "What did this cause" action every forward-trail mount shares: a button that opens
// createTrail({direction:'caused'}) in its own slot and closes it again (the pressed state is the toggle).
// The caller puts `button` where its actions live and `slot` where the card may grow; destroy() is for a
// view that repaints. `subject` (a title) names the trail's heading; `make` is a test seam.
export function causedToggle({ root, subject = null, label = 'What did this cause', make = createTrail } = {}) {
  let open = null;
  const slot = el('div', { class: 'tr-slot' });
  const button = el('button', {
    class: 'btn btn-small tr-action', type: 'button', 'aria-pressed': 'false',
    title: 'Follow this forward: the tasks, sessions, commits and code it led to',
    onclick: (e) => { e.stopPropagation(); toggle(); },
  }, label);
  function close() {
    open?.destroy();
    open = null;
    replace(slot);
    button.setAttribute('aria-pressed', 'false');
  }
  function toggle() {
    if (open) { close(); return; }
    open = make({ root, direction: 'caused', title: subject ? `What did “${subject}” cause` : null, onClose: close });
    replace(slot, open.element);
    button.setAttribute('aria-pressed', 'true');
  }
  return { button, slot, toggle, destroy: () => { open?.destroy(); open = null; } };
}
