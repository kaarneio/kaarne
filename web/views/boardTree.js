// SPDX-License-Identifier: AGPL-3.0-or-later
// The Cockpit's Sessions panel body: the
// session tree with a picked row. Pure model + one DOM builder, no mount (the
// board mounts it and adds the CSS), and NO import of panels.js, panelLayout.js or
// orchestratorBoard.js: the row renderer is INJECTED, so the board hands in its
// own row (Resume, Delete, Delete iteration, Delete lineage, the lineage chain —
// they live on these rows only) and this module never needs to know them.
//
// treeOrder(rows) -> [{ row, depth }]
//   One workspace section's rows, lineage-collapsed (sessionTree.js's
//   collapseLineages: a rotated lead is ONE row, its workers re-parented onto
//   the head), then depth-first (buildSessionTree's roots/children order, which is
//   arrival order) with each row's depth. A row whose parent is not in the set is a
//   root (depth 0). Rows that already went through collapseLineages (the board
//   collapses before sectionsByWorkspace) keep the `lineage` chain they carry —
//   collapsing a head alone must not wipe its predecessors.
//
// boardTree({ sections, seen, picked, onPick, renderRow, onOpen? }) -> { element, ids, update, destroy }
//   sections  — sectionsByWorkspace's output, in the order given (the
//               caller decides; a workspace that needs input is first).
//   seen      — the board's sessionId -> updatedAt map (unread dots).
//   picked    — the picked sessionId (or null).
//   onPick(id)— a click on a row (outside its links/buttons) or Up / Down. Never
//               navigates. The tree marks the row at once (optimistic), the caller
//               may then call update({ picked }) with its own, authoritative value.
//   renderRow(node, row, { depth, picked, seen }) — fills `node` (an empty
//               div.board-tree-row this module owns) with the row's content. Called
//               again, on the SAME node, every update(): it must be an idempotent
//               patch (replace(node, …)), like orchestratorBoard's updateSessionRow.
//               The default draws the title link (#/orchestrator/:id; ctrl/cmd-click
//               pins a tab as everywhere) + sessionBadges(row, seen).
//   onOpen(id)— Enter on the picked row. Default: location.hash = #/orchestrator/:id.
//   update({ sections?, seen?, picked? }) — patch in place; an omitted key keeps its
//               last value. Sections and rows are reconciled by key (dom.js's
//               reconcileChildren) — a row node lives as long as its session does.
//
// Keyboard (the tree element is a role=tree with tabindex 0): ArrowDown / ArrowUp
// move the pick through the rows in the order drawn (across sections; Down with
// nothing picked picks the first), Enter opens the picked session. Keys typed in a
// field inside the tree (a filter box) or on a link/button are left alone.
//
// CSP: no style strings. Indent is the CSS custom property --tree-depth set through
// the CSSOM (plus data-depth for a plain attribute rule); the stylesheet's rules do the padding.
//
// GROUPS (the Cockpit's "Release → stage" grouping). update({ groups, train }): `groups` is
// boardGroups.groupByRelease's output (null/absent = the sections above, exactly as before; a
// non-null `groups` is drawn INSTEAD of the sections). A release is a node with its header (version
// chip, title, lifecycle badge, plans x/y, release gate strip), the train line (`train` = the gate
// panel's own summary text, handed in by the board — this module never polls) under the open release,
// the fold line for passed stages, then its stage nodes (header + rows, rows indented by their depth
// WITHIN the group). The pick, the click and the keyboard work on the rows across groups in the order
// drawn. boardGroups imports treeOrder from here, so this file must not import boardGroups: every
// header's data arrives precomputed on the group.
//
// ORG GROUPS (the Cockpit's "Org chart" grouping, ORG-M2-2 Fig A). update({ orgGroups, sections }): `orgGroups` is
// boardOrgGroups.groupByOrg's output (null / absent / [] = the sections above, exactly as before). One block per (workspace,
// chart): the chart line, the user band, then the chart's nodes in chart order — each a header (orgGroupHead.js) indented by
// its depth in the chart, its rows FLAT under it (a row is drawn one step in from its node, whatever its place in the
// delegation tree) with a "↑ lead" chip naming the session that launched it, Unassigned last. `sections` then carries the
// workspace order and the rows NO chart draws: for each section, the chart blocks of its workspace come first, then the
// section itself when it still has rows (a workspace no chart governs keeps today's section). A node nobody
// sits on keeps its header; a node with rows folds on its chevron (per tree instance, not stored) and a folded
// node's rows are not drawn, so the pick, Up / Down and ids() skip them. `groups` (release → stage) wins when both are given:
// the two groupings are exclusive. Like boardGroups, boardOrgGroups imports treeOrder from here: this file must
// not import it. onOrgChart(chartGroup) is called on a click of a chart line's Organisation link; onFold() after a fold.
//
// Class names (the stylesheet adds the rules): board-tree, board-tree-empty, board-tree-section,
// board-tree-section-head, board-tree-section-name, board-tree-section-count,
// board-tree-rows, board-tree-row, board-tree-row-picked, board-tree-row-title.

import { el, replace, reconcileChildren, badge } from '../dom.js';
import { navigateHash } from '../ui/tabRoute.js'; // A pinned tab's own route
import { buildSessionTree, collapseLineages } from './sessionTree.js';
import { sessionStateOf } from '../ui/sessionStateWords.js'; // The one state -> word table
import { sessionBadges } from './sessionBadges.js';
import { sessionNeedsYou } from '../attentionKinds.js'; // The one "needs you" rule for a session
import { stageTitle } from './releaseParts.js'; // a stored "&amp;" in a stage title reads as "&"
import { orgGroupHead, orgChartLine, orgUserBand } from './orgGroupHead.js'; // The one chart-node header

// --- pure ---------------------------------------------------------------------

export function treeOrder(rows) {
  const input = Array.isArray(rows) ? rows : [];
  const prior = new Map(input.filter((r) => r.lineage).map((r) => [r.sessionId, r.lineage]));
  const collapsed = collapseLineages(input).map((r) => {
    const had = prior.get(r.sessionId);
    return had && (!r.lineage || had.predecessors.length > r.lineage.predecessors.length) ? { ...r, lineage: had } : r;
  });
  const out = [];
  const walk = (entries, depth) => {
    for (const entry of entries) {
      out.push({ row: entry.row, depth });
      walk(entry.children, depth + 1);
    }
  };
  walk(buildSessionTree(collapsed), 0);
  return out;
}

const sectionKey = (s) => s.workspaceId ?? s.workspaceSlug ?? 'unknown';
const secFoldKey = (s) => `sec:${sectionKey(s)}`; // A workspace group's fold key (the org nodes' keys never start so)
const openHref = (id) => `#/orchestrator/${encodeURIComponent(id)}`;

// --- DOM ----------------------------------------------------------------------

function defaultRenderRow(node, row, { seen }) {
  replace(node,
    el('a', { class: 'board-tree-row-title', href: openHref(row.sessionId) }, row.title || row.sessionId),
    ...sessionBadges(row, seen));
}

// Under the card system a row carries no bar, so a failed session's state is
// its dot AND a word — a "stopped" / "failed" badge right after its title, whatever renderRow drew (renderRow repaints the
// whole row each update, so this runs after it, once per paint).
export const FAILED_BADGE_CLASS = 'board-tree-row-failed';
// A renderRow that draws the state word in a cell with this class (the board's one-line row) gets no second word.
export const STATE_CELL_CLASS = 'orch-tree-state';
// The title cell of the board's one-line row (title, chips); the org chips go into it, not into the row's grid.
export const TITLE_CELL_CLASS = 'orch-tree-t';
function markFailed(node, row) {
  const st = sessionStateOf(row); // A killed session says "stopped", one that exited on an error "failed"
  if (st.key !== 'stopped' && st.key !== 'failed') return;
  if (node.querySelector?.(`.${STATE_CELL_CLASS}`)) return; // The row draws its state word in a column of its own
  const title = node.querySelector?.('.board-tree-row-title');
  const parent = title?.parentNode;
  if (!parent) return;
  const next = title.nextSibling;
  if (next && String(next.className ?? '').split(' ').includes(FAILED_BADGE_CLASS)) return;
  parent.insertBefore(el('span', { class: FAILED_BADGE_CLASS }, badge('critical', st.word)), next);
}

// What a row gains under a chart node (never in the sections / release groupings: `entry` is the org model's).
// The row no longer sits under its lead, so a "↑ lead" chip names it; a session the chart does not own says why it is
// here; and the title — one line that ends in "…" — carries its full text. renderRow repaints the row each update, so
// this runs after it, once per paint.
export const LEAD_CHIP_CLASS = 'board-tree-row-lead';
export const ORG_NOTE_CLASS = 'board-tree-row-org-note';
const PRE_CHART_NOTE = 'from before the chart';
const PRE_CHART_TITLE = 'Launched before the chart: the launch gate counts it on this node';
function markOrgEntry(node, row, entry, leadTitle) {
  if (!entry) return;
  const title = node.querySelector?.('.board-tree-row-title');
  if (title && !title.getAttribute?.('title')) title.setAttribute?.('title', row.title || row.sessionId);
  const cell = node.querySelector?.(`.${TITLE_CELL_CLASS}`) ?? null;
  const line = cell ?? node.querySelector?.('.orch-tree-line') ?? node;
  for (const cls of [LEAD_CHIP_CLASS, ORG_NOTE_CLASS]) for (const old of node.querySelectorAll?.(`.${cls}`) ?? []) old.remove?.();
  const age = cell ? null : (line.querySelector?.('.orch-tree-age') ?? null);
  const before = age && age.parentNode === line ? age : null;
  if (entry.leadId) {
    const lead = leadTitle(entry.leadId);
    line.insertBefore(el('span', { class: LEAD_CHIP_CLASS, title: `Launched by ${lead}` }, `↑ ${lead}`), before);
  }
  const why = entry.reason ?? (entry.bound === false ? PRE_CHART_NOTE : null);
  if (why) line.insertBefore(el('span', { class: `${ORG_NOTE_CLASS} muted`, title: entry.reason ?? PRE_CHART_TITLE }, why), before);
}

const orgNodesOf = (g) => (g.unassigned ? [...g.nodes, g.unassigned] : g.nodes);

// True when `target` is (inside) a link, button or field below `root`: such a click
// belongs to that control, not to the row's pick.
function insideControl(target, root) {
  for (let n = target; n && n !== root; n = n.parentNode) {
    const tag = n.tagName;
    if (tag === 'A' || tag === 'BUTTON' || tag === 'INPUT' || tag === 'SELECT' || tag === 'TEXTAREA') return true;
  }
  return false;
}

const sessionWord = (n) => `${n} session${n === 1 ? '' : 's'}`;
const lifecycleWord = (g) => g.goal?.lifecycle ?? (g.release?.status === 'current' ? 'open' : g.release?.status ?? '');

// One gate strip: a square per gate (tone ok | man | bad | wait), the label ("3/7") after it.
function gateStripNode(strip, label) {
  if (!strip?.total) return null;
  return el('span', { class: 'board-gate-strip', role: 'img', 'aria-label': `${label ?? 'gate'} ${strip.done} of ${strip.total}` },
    label ? el('span', { class: 'board-gate-strip-label' }, label) : null,
    el('span', { class: 'board-gate-squares' },
      ...strip.squares.map((q) => el('span', { class: `board-gate-sq board-gate-sq-${q.tone}`, title: q.title }))),
    el('span', { class: 'board-gate-strip-count muted' }, `${strip.done}/${strip.total}`));
}

export function boardTree({ sections = [], seen = {}, picked = null, onPick = () => {}, renderRow = defaultRenderRow, onOpen = null, groups = null, train = '', orgGroups = null, onOrgChart = null, onFold = null, scroller = null } = {}) {
  const state = { sections, seen, picked, groups, train, orgGroups };
  const folded = new Set(); // The chart nodes (NodeGroup.key) the user folded in this tree
  const empty = el('p', { class: 'board-tree-empty muted' }, 'No sessions.');
  // .surf = the Sessions panel's one leaf card (rows inside, never a card) under the card system.
  const element = el('div', { class: 'board-tree surf', role: 'tree', tabindex: '0', 'aria-label': 'Sessions' });

  function visibleIds() {
    const ids = [];
    if (state.groups) {
      for (const g of state.groups) for (const sg of g.stages) for (const e of sg.entries) ids.push(e.row.sessionId);
      return ids;
    }
    if (state.orgGroups?.length) {
      for (const item of orgItems()) {
        if (item.sec) { if (!folded.has(secFoldKey(item.sec))) for (const { row } of treeOrder(item.sec.rows)) ids.push(row.sessionId); continue; }
        for (const n of orgNodesOf(item.org)) if (!folded.has(n.key)) for (const e of n.entries) ids.push(e.row.sessionId);
      }
      return ids;
    }
    for (const sec of state.sections) if (!folded.has(secFoldKey(sec))) for (const { row } of treeOrder(sec.rows)) ids.push(row.sessionId);
    return ids;
  }

  function mark(node, id) {
    const on = id === state.picked;
    node.classList.toggle('board-tree-row-picked', on);
    node.setAttribute('aria-selected', on ? 'true' : 'false');
  }

  function pick(id) {
    if (!id) return;
    state.picked = id;
    paintPicked();
    onPick(id);
  }

  function paintPicked() {
    for (const node of element.querySelectorAll('.board-tree-row')) mark(node, node.dataset.sessionId);
    followPick();
  }

  // THE SCROLL. The list scrolls inside its own scroller (the board's .orch-list; this element when none is given).
  // It goes to the picked row when the pick CHANGES or the picked row MOVES in the list (its rows above changed: Group by, the
  // filter, Hide ended, quick chats, a fold) — never on a repaint that moves nothing, so a hand scroll keeps its place over a
  // poll, and nothing here ever picks (a wheel or a drag of the scroll bar changes scrollTop only).
  // Only the scroller's scrollTop is written: Element.scrollIntoView would scroll every scrolling ancestor, the page too.
  let followed = null; // the signature last revealed: picked id + the ids drawn above it
  function followPick() {
    if (!state.picked) { followed = null; return; }
    const ids = visibleIds();
    const at = ids.indexOf(state.picked);
    const sig = `${state.picked}\n${at === -1 ? '-' : ids.slice(0, at).join('\n')}`;
    if (sig === followed) return;
    if (at === -1) { followed = sig; return; } // not drawn (filtered out, a folded node): nothing to go to
    if (revealPicked()) followed = sig; // not laid out yet (a hidden panel, before the first layout): try again next paint
  }
  function revealPicked() {
    const sc = (typeof scroller === 'function' ? scroller() : scroller) ?? element;
    const node = [...element.querySelectorAll('.board-tree-row')].find((n) => n.dataset.sessionId === state.picked);
    if (!node || !sc?.getBoundingClientRect || !node.getBoundingClientRect) return false;
    if (!(sc.clientHeight > 0)) return false;
    const box = sc.getBoundingClientRect();
    const r = node.getBoundingClientRect();
    // the row's own line (a chain opened under it may be taller than the list: its first line is what is shown)
    const line = node.firstElementChild?.getBoundingClientRect?.() ?? r;
    const top = r.top;
    const bottom = Math.min(r.bottom, top + Math.max(line.height, 1));
    const pad = 4;
    if (top < box.top + pad) sc.scrollTop -= (box.top + pad) - top;
    else if (bottom > box.bottom - pad) sc.scrollTop += Math.min(bottom - (box.bottom - pad), top - (box.top + pad));
    return true;
  }

  // reconcileChildren calls create() ONLY for a new key (never update() on it too), so
  // each create ends with its own update.
  function createRow(item) {
    const { row } = item;
    const node = el('div', { class: 'board-tree-row', role: 'treeitem' });
    node.dataset.sessionId = row.sessionId;
    node.addEventListener('click', (ev) => {
      if (insideControl(ev.target, node)) return; // the title link opens the session; a button does its own thing
      pick(node.dataset.sessionId);
    });
    updateRow(node, item);
    return node;
  }

  function updateRow(node, { row, depth, entry }) {
    node.dataset.depth = String(depth);
    node.setAttribute('aria-level', String(depth + 1));
    node.style?.setProperty?.('--tree-depth', String(depth));
    mark(node, row.sessionId);
    renderRow(node, row, { depth, picked: row.sessionId === state.picked, seen: state.seen });
    markFailed(node, row);
    node.classList.toggle('board-tree-row-ended-dim', Boolean(row.endedDim)); // Kept only for a live row below it
    markOrgEntry(node, row, entry, leadTitle);
  }

  // A workspace's group line (the kit's group look: the fold glyph, the state dot, the name, the count, why the rows
  // stand as they do). A click or Enter / Space on it folds the group (per tree instance, not stored); a folded group draws no
  // rows, so the pick, Up / Down and ids() skip them.
  function createSection(sec) {
    const rows = el('div', { class: 'board-tree-rows', role: 'group' });
    const head = el('div', { class: 'board-tree-section-head', role: 'button', tabindex: '0', 'aria-expanded': 'true' },
      el('span', { class: 'board-tree-section-dot', 'aria-hidden': 'true' }),
      el('span', { class: 'board-tree-section-name' }), el('span', { class: 'board-tree-section-count muted' }),
      el('span', { class: 'board-tree-section-why muted' }, 'the delegation tree · a rotated lead is one row · ended sessions stay until "Hide ended"'));
    const node = el('section', { class: 'board-tree-section' }, head, rows);
    const fold = () => toggleFold(node.__foldKey);
    head.addEventListener('click', fold);
    head.addEventListener('keydown', (ev) => {
      if (ev.key !== 'Enter' && ev.key !== ' ') return;
      ev.preventDefault();
      ev.stopPropagation(); // Enter on the group line folds it; it does not open the picked session
      fold();
    });
    node.__rows = rows;
    updateSection(node, sec);
    return node;
  }

  function updateSection(node, sec) {
    const entries = treeOrder(sec.rows);
    const waiting = entries.filter((e) => sessionNeedsYou(e.row)).length;
    node.__foldKey = secFoldKey(sec);
    const isFolded = folded.has(node.__foldKey);
    node.classList.toggle('board-tree-section-folded', isFolded);
    node.dataset.need = waiting ? 'yes' : 'no';
    node.querySelector('.board-tree-section-head').setAttribute('aria-expanded', isFolded ? 'false' : 'true');
    node.querySelector('.board-tree-section-name').textContent = sec.workspaceSlug ?? 'unknown';
    node.querySelector('.board-tree-section-count').textContent =
      `${entries.length} session${entries.length === 1 ? '' : 's'}${waiting ? ` · ${waiting} need you` : ''}`;
    reconcileChildren(node.__rows, isFolded ? [] : entries, (e) => e.row.sessionId, { create: createRow, update: updateRow });
  }

  // --- groups (release -> stage) -------------------------------------------------------------
  function createRelease(g) {
    const stages = el('div', { class: 'board-tree-stages', role: 'group' });
    const node = el('section', { class: 'board-tree-release' },
      el('div', { class: 'board-tree-release-head' }), el('div', { class: 'board-tree-train', hidden: true }),
      el('div', { class: 'board-tree-fold', hidden: true }), stages);
    node.__stages = stages;
    updateRelease(node, g);
    return node;
  }

  function updateRelease(node, g) {
    const rel = g.release;
    const head = node.querySelector('.board-tree-release-head');
    node.classList.toggle('board-tree-release-none', !rel);
    if (!rel) {
      replace(head, el('span', { class: 'board-tree-release-title' }, 'No release'),
        el('span', { class: 'muted board-tree-group-count' }, `${sessionWord(g.count)} — their plan is bound to no goal`));
    } else {
      replace(head,
        rel.tag ? el('span', { class: 'board-version-chip mono', title: 'the release tag' }, rel.tag) : null,
        el('span', { class: 'board-tree-release-title' }, rel.title),
        badge('neutral', lifecycleWord(g)),
        g.plans ? el('span', { class: 'muted board-tree-group-count' }, `${g.plans.done}/${g.plans.total} plans`) : null,
        gateStripNode(g.strip, 'release gate'),
        el('span', { class: 'muted board-tree-group-count' }, sessionWord(g.count)));
    }
    // The train is today's gate panel, one row under the release it merges into (the open one).
    const trainNode = node.querySelector('.board-tree-train');
    const showTrain = Boolean(rel) && lifecycleWord(g) === 'open' && Boolean(state.train);
    trainNode.hidden = !showTrain;
    replace(trainNode, showTrain ? [el('b', {}, 'Train'), el('span', { class: 'board-tree-train-text' }, state.train)] : []);
    const fold = node.querySelector('.board-tree-fold');
    fold.hidden = !g.foldedText;
    replace(fold, g.foldedText
      ? [el('span', { class: 'muted' }, g.foldedText), el('span', { class: 'muted board-tree-group-count' }, `${g.foldedChanges} changes`)]
      : []);
    reconcileChildren(node.__stages, g.stages, (sg) => sg.key, {
      create: (sg) => createStage(sg, g),
      update: (n, sg) => updateStage(n, sg, g),
    });
  }

  function createStage(sg, g) {
    const rows = el('div', { class: 'board-tree-rows', role: 'group' });
    const node = el('div', { class: 'board-tree-stage' },
      el('div', { class: 'board-tree-stage-head' }), el('div', { class: 'board-tree-group-notice', hidden: true }), rows);
    node.__rows = rows;
    updateStage(node, sg, g);
    return node;
  }

  function updateStage(node, sg, g) {
    const st = sg.stage;
    const n = sg.entries.length;
    const status = st?.status ?? null;
    node.dataset.kind = sg.kind;
    node.classList.toggle('board-tree-stage-locked', status === 'planned');
    node.classList.toggle('board-tree-stage-passed', Boolean(sg.passed));
    node.classList.toggle('board-tree-stage-needs', Boolean(sg.idle));
    const head = node.querySelector('.board-tree-stage-head');
    const notice = node.querySelector('.board-tree-group-notice');
    head.hidden = sg.kind === 'level' && !g.release; // the No-release group is one flat list: no "Release level" header over it
    if (sg.kind === 'level') {
      replace(head, el('span', { class: 'board-tree-stage-num mono' }, '—'), el('span', { class: 'board-tree-stage-title' }, 'Release level'),
        el('span', { class: 'muted board-tree-group-count' }, sessionWord(n)));
    } else {
      let statusNode;
      if (status === 'planned') statusNode = badge('neutral', `locked — opens with ${g.release?.tag ?? 'its release'}`);
      else if (sg.passed) statusNode = badge('warning', 'passed — a session still sits here');
      else if (sg.gate?.total) statusNode = badge(sg.gate.done < sg.gate.total ? 'warning' : 'good', `gate open ${sg.gate.done}/${sg.gate.total}`);
      else statusNode = status ? badge('neutral', status) : null;
      replace(head,
        el('span', { class: 'board-tree-stage-num mono', title: sg.kind === 'lane' ? 'a lane (runs beside the numbered stages)' : `stage ${st.ordinal}` }, sg.kind === 'lane' ? '∥' : String(st.ordinal)),
        el('span', { class: 'board-tree-stage-title' }, stageTitle(st)),
        statusNode,
        sg.passed || status === 'planned' ? null : gateStripNode(sg.gate),
        el('span', { class: 'muted board-tree-group-count' }, sessionWord(n)));
    }
    let text = '';
    if (sg.idle) text = `Nothing in flight here. ${sg.activePlans} active plan${sg.activePlans === 1 ? ' has' : 's have'} no session on ${sg.activePlans === 1 ? 'it' : 'them'} — the gate stays open until a lane picks them up or the owner closes them.`;
    else if (status === 'planned' && n) text = 'A lane in a locked stage may implement, but its change cannot land until the stage opens.';
    notice.hidden = !text;
    notice.classList.toggle('board-tree-group-notice-needs', Boolean(sg.idle));
    notice.textContent = text;
    reconcileChildren(node.__rows, sg.entries, (e) => e.row.sessionId, { create: createRow, update: updateRow });
  }

  // --- org groups (chart -> node) -------------------------------------------------------------
  // What is drawn, in order: per section, its workspace's chart blocks, then the section when rows are left in it.
  function orgItems() {
    const byWs = new Map();
    for (const g of state.orgGroups ?? []) byWs.set(g.workspaceSlug, [...(byWs.get(g.workspaceSlug) ?? []), g]);
    const out = [];
    const placed = new Set();
    const place = (slug) => {
      if (placed.has(slug)) return;
      placed.add(slug);
      for (const g of byWs.get(slug) ?? []) out.push({ key: `org:${g.key}`, org: g });
    };
    for (const sec of state.sections) {
      place(sec.workspaceSlug);
      if (sec.rows.length) out.push({ key: sectionKey(sec), sec });
    }
    for (const slug of byWs.keys()) place(slug); // a chart block whose workspace has no section entry
    return out;
  }

  // The title of a row's lead: the lead is on screen (the model says so), in a chart block or in a section.
  let leadTitles = new Map();
  const leadTitle = (id) => leadTitles.get(id) || id;
  function indexLeadTitles() {
    leadTitles = new Map();
    for (const g of state.orgGroups ?? []) for (const n of orgNodesOf(g)) for (const e of n.entries) leadTitles.set(e.row.sessionId, e.row.title);
    for (const sec of state.sections) for (const r of sec.rows) leadTitles.set(r.sessionId, r.title);
  }

  function toggleFold(key) {
    if (folded.has(key)) folded.delete(key); else folded.add(key);
    paint();
    onFold?.();
  }

  // A line that is rebuilt only when what it prints changed (a poll that changed nothing keeps the node, its focus and
  // its tooltip).
  function paintWhenChanged(slot, signature, build) {
    if (slot.__sig === signature) return;
    slot.__sig = signature;
    replace(slot, build());
  }

  function createOrgChart(g) {
    const chart = el('div', { class: 'board-tree-org-chart' });
    const user = el('div', { class: 'board-tree-org-user' });
    const nodes = el('div', { class: 'board-tree-org-nodes', role: 'group' });
    const node = el('section', { class: 'board-tree-org' }, chart, user, nodes);
    Object.assign(node, { __chart: chart, __user: user, __nodes: nodes });
    updateOrgChart(node, g);
    return node;
  }

  function updateOrgChart(node, g) {
    node.dataset.chart = g.chart?.name ?? '';
    node.dataset.workspace = g.workspaceSlug ?? '';
    node.setAttribute('aria-label', `${g.workspaceSlug ?? ''} — ${g.chart?.name ?? 'org chart'}`);
    paintWhenChanged(node.__chart, JSON.stringify([g.workspaceSlug, g.chart?.name, g.chart?.latestRevision, g.document?.enforcement ?? g.chart?.enforcement, g.count]),
      () => orgChartLine(g, { onOpen: onOrgChart }));
    node.__user.hidden = !g.user;
    paintWhenChanged(node.__user, JSON.stringify(g.user ?? null), () => orgUserBand(g) ?? []);
    const titles = new Map((g.document?.nodes ?? []).map((n) => [n.id, n.title || n.id]));
    const titleOf = (id) => titles.get(id) ?? (id === g.user?.id ? (g.user.principal || id) : id);
    reconcileChildren(node.__nodes, orgNodesOf(g), (n) => n.key, {
      create: (n) => createOrgNode(n, titleOf),
      update: (elm, n) => updateOrgNode(elm, n, titleOf),
    });
  }

  function createOrgNode(n, titleOf) {
    const head = el('div', { class: 'board-tree-org-head' });
    const rows = el('div', { class: 'board-tree-rows', role: 'group' });
    const node = el('div', { class: 'board-tree-org-node' }, head, rows);
    Object.assign(node, { __head: head, __rows: rows });
    updateOrgNode(node, n, titleOf);
    return node;
  }

  function updateOrgNode(node, n, titleOf) {
    const isFolded = folded.has(n.key) && !n.empty;
    const needs = n.entries.filter((e) => sessionNeedsYou(e.row)).length;
    node.dataset.node = n.node ? n.node.id : 'unassigned';
    node.dataset.depth = String(n.depth);
    node.style?.setProperty?.('--org-depth', String(n.depth));
    node.classList.toggle('board-tree-org-unassigned', !n.node);
    node.classList.toggle('board-tree-org-empty', n.empty);
    node.classList.toggle('board-tree-org-folded', isFolded);
    paintWhenChanged(node.__head,
      JSON.stringify([n.node, n.counts, n.slots, n.budget, n.over, n.entries.length, isFolded, needs, n.node ? [titleOf(n.node.reportsTo), titleOf(n.node.launchNeedsOkFrom)] : null]),
      () => orgGroupHead(n, { folded: isFolded, needs, titleOf, onToggle: n.empty ? null : () => toggleFold(n.key) }));
    // Rows flat under the node: one step in from the node's own depth in the chart.
    const drawn = isFolded ? [] : n.entries.map((e) => ({ row: e.row, depth: n.depth + 1, entry: e }));
    reconcileChildren(node.__rows, drawn, (e) => e.row.sessionId, { create: createRow, update: updateRow });
  }

  function paint() {
    paintBody();
    followPick();
  }

  function paintBody() {
    if (state.groups) {
      reconcileChildren(element, state.groups, (g) => `rel:${g.key}`, { create: createRelease, update: updateRelease });
      if (state.groups.length === 0) element.append(empty);
      else empty.remove();
      return;
    }
    if (state.orgGroups?.length) {
      indexLeadTitles();
      const items = orgItems();
      reconcileChildren(element, items, (it) => it.key, {
        create: (it) => (it.org ? createOrgChart(it.org) : createSection(it.sec)),
        update: (n, it) => (it.org ? updateOrgChart(n, it.org) : updateSection(n, it.sec)),
      });
      if (items.length === 0) element.append(empty);
      else empty.remove();
      return;
    }
    reconcileChildren(element, state.sections, sectionKey, { create: createSection, update: updateSection });
    // The empty line is not keyed (no data-rkey), so reconcile leaves it where it is;
    // keep it as the single child when there is nothing to draw.
    if (state.sections.length === 0) element.append(empty);
    else empty.remove();
  }

  function onKeydown(ev) {
    const tag = ev.target?.tagName;
    if (tag === 'INPUT' || tag === 'TEXTAREA' || tag === 'SELECT') return;
    if (ev.key === 'ArrowDown' || ev.key === 'ArrowUp') {
      const ids = visibleIds();
      if (!ids.length) return;
      ev.preventDefault();
      const at = ids.indexOf(state.picked);
      const next = ev.key === 'ArrowDown'
        ? ids[at === -1 ? 0 : Math.min(at + 1, ids.length - 1)]
        : ids[at === -1 ? ids.length - 1 : Math.max(at - 1, 0)];
      if (next !== state.picked) pick(next);
    } else if (ev.key === 'Enter' && state.picked && tag !== 'A' && tag !== 'BUTTON') {
      ev.preventDefault();
      if (onOpen) onOpen(state.picked);
      else navigateHash(openHref(state.picked));
    }
  }
  element.addEventListener('keydown', onKeydown);

  paint();

  return {
    element,
    /** The sessionIds drawn, in the order drawn (what Up / Down walk). */
    ids: visibleIds,
    update(next = {}) {
      if ('sections' in next) state.sections = next.sections ?? [];
      if ('seen' in next) state.seen = next.seen ?? {};
      if ('picked' in next) state.picked = next.picked ?? null;
      if ('groups' in next) state.groups = next.groups ?? null;
      if ('train' in next) state.train = next.train ?? '';
      if ('orgGroups' in next) state.orgGroups = next.orgGroups ?? null;
      paint();
    },
    destroy() {
      element.removeEventListener('keydown', onKeydown);
      element.replaceChildren?.();
    },
  };
}
