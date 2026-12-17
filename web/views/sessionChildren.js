// SPDX-License-Identifier: AGPL-3.0-or-later
// The child agents of a session,
// next to its composer: a one-line chip strip (state dot, depth tick, report
// mark, question mark, counts, "+N") and an indented tree for the `children`
// panel. The strip is a bottom row that exists ONLY when the
// session has descendants; it shows chips + counts, and the panel an indented tree (the
// node-link graph comes later on a shared component — sessionGraph.js
// is NOT forked here). A badge only: nothing in this file ever opens a
// panel by itself.
//
// The pure half (orderChildren, countChildren, childrenBadge, childDepths,
// unseenReport) has no DOM and no storage. The DOM half (childStrip,
// childTree) takes already lineage-collapsed rows (collapseLineages in
// sessionTree.js, done by sessionView.js) and a seenMap for the report marks
// (web/ui/prefs.js; key kaarne.sessionView.reportSeen -> { sessionId: reportSeq }).
//
// CSP: no el(..., {style}) strings — every look is a class in style.css's
// CHILDREN-STRIP block.

import { el, replace } from '../dom.js';
import { seenMap } from '../ui/prefs.js';
import { buildSessionTree, sessionState } from './sessionTree.js';
import { stateWord, stateCountsText, emptyStateCounts, COUNT_WORDS } from '../ui/sessionStateWords.js'; // The one state -> word table

export const CHILD_REPORT_SEEN_KEY = 'kaarne.sessionView.reportSeen';
// Mirrors the CSS: the gap between chips and the room kept for the "+N" button.
export const CHIP_GAP_PX = 4;
export const PLUS_RESERVE_PX = 44;
export const TREE_ROW_LIMIT = 200;

// The one class a row/chip carries for its state (child-chip-state-<state>); the
// .child-chip-dot inside it takes its colour from style.css. The Cockpit tree
// (orchestratorBoard.js) uses this too, so both trees share one palette.
export const CHILD_STATE_CLASS_PREFIX = 'child-chip-state-';
export function childStateClass(row) {
  return CHILD_STATE_CLASS_PREFIX + sessionState(row);
}

function stampOf(row) {
  const n = Number(row?.reportSeq);
  return Number.isFinite(n) ? n : 0;
}

// A report the user has not looked at: reportSeq above the stored seen value
// (never seen = 0, so any filed report counts until the child is opened).
export function unseenReport(row, seenStamps) {
  const last = Number(seenStamps?.[row?.sessionId]);
  return stampOf(row) > (Number.isFinite(last) ? last : 0);
}

// Parked = a session the board still lists as running with no live process
// behind it (running + resumable): waiting for a resume, nothing to answer. (Not the
// state "idle" of sessionStateWords.js, an alive session that waits for its lead.)
function isParked(row) {
  return row.status === 'running' && !row.needsInput && Boolean(row.resumable);
}

function rankOf(row, seenStamps) {
  const state = sessionState(row);
  if (state === 'needs-you') return 0;
  if (state === 'working' && !isParked(row)) return 1;
  if (unseenReport(row, seenStamps)) return 2;
  if (isParked(row) || state === 'idle' || state === 'sleeping') return 3;
  return 4; // finished / killed
}

function newestKey(row) {
  return String(row.createdAt ?? row.updatedAt ?? '');
}

// needs-you -> working -> report unseen -> idle -> finished/killed, newest
// first inside each band. Pure: returns a new array.
export function orderChildren(rows, seenStamps = {}) {
  return [...rows]
    .map((row, i) => ({ row, i, rank: rankOf(row, seenStamps), key: newestKey(row) }))
    .sort((a, b) => (a.rank - b.rank) || b.key.localeCompare(a.key) || (a.i - b.i))
    .map((x) => x.row);
}

export function countChildren(rows) {
  const counts = { ...emptyStateCounts(), total: rows.length };
  for (const row of rows) counts[sessionState(row)] += 1;
  return counts;
}

// "3 need you · 6 active · 2 idle · 18 done · 1 stopped" (a zero band is left out).
export function countsText(counts) {
  return stateCountsText(counts);
}

// The `children` toolbar badge: amber count of sessions that need you, plus how
// many reports are unseen. Decoration only.
export function childrenBadge(rows, seenStamps = {}) {
  const needs = rows.reduce((n, r) => n + (sessionState(r) === 'needs-you' ? 1 : 0), 0);
  const unseen = rows.reduce((n, r) => n + (unseenReport(r, seenStamps) ? 1 : 0), 0);
  if (needs > 0 && unseen > 0) return { tone: 'warning', label: `${needs} · ${unseen} new` };
  if (needs > 0) return { tone: 'warning', count: needs, label: COUNT_WORDS['needs-you'] };
  if (unseen > 0) return { tone: 'info', count: unseen, label: 'new reports' };
  return null;
}

// sessionId -> generation (0 = a direct child: its parent is the viewed
// session, or an earlier iteration of it, neither of which is in `rows`).
export function childDepths(rows) {
  const depths = new Map();
  const walk = (entries, depth) => {
    for (const e of entries) {
      depths.set(e.row.sessionId, depth);
      walk(e.children, depth + 1);
    }
  };
  walk(buildSessionTree(rows), 0);
  return depths;
}

// What a chip shows of a row; two polls with the same signature paint the same.
function signature(rows) {
  return rows.map((r) => [r.sessionId, r.parentSessionId, r.status, r.needsInput ? 1 : 0, r.resumable ? 1 : 0,
    r.reportSeq ?? 0, r.openQuestionCount ?? 0, r.title, r.role, r.createdAt].join('|')).join(';');
}

function childTitle(row) {
  return row.title || String(row.sessionId).slice(0, 8);
}

// "<role> — <title> — <state>" (the role is left out when the row has none).
export function childTooltip(row) {
  return [row.role, childTitle(row), stateWord(sessionState(row))].filter(Boolean).join(' — ');
}

function childHref(row) {
  return `#/orchestrator/${encodeURIComponent(row.sessionId)}`;
}

function accessibleName(row, unseen) {
  const parts = [childTooltip(row)];
  if (unseen) parts.push('new report');
  if (row.openQuestionCount > 0) parts.push(`${row.openQuestionCount} open question${row.openQuestionCount === 1 ? '' : 's'}`);
  return parts.join(', ');
}

function marks(row, unseen) {
  const out = [];
  if (unseen) out.push(el('span', { class: 'child-mark child-mark-report', title: 'New report', 'aria-hidden': 'true' }, '◆'));
  if (row.openQuestionCount > 0) {
    out.push(el('span', {
      class: 'child-mark child-mark-question', 'aria-hidden': 'true',
      title: `${row.openQuestionCount} open question${row.openQuestionCount === 1 ? '' : 's'}`,
    }, '?'));
  }
  return out;
}

// A plain click opens the child through onOpen (the view navigates); Ctrl /
// Cmd / middle click is left to app.js's own "open as a pinned tab" hook on
// any in-app <a href="#/...">, so these are real links.
function openHandler(row, onOpen, seen, repaint) {
  return (ev) => {
    if (ev.ctrlKey || ev.metaKey || ev.shiftKey || ev.altKey || (ev.button != null && ev.button !== 0)) return;
    ev.preventDefault?.();
    seen.markSeen(row.sessionId, stampOf(row));
    repaint?.();
    onOpen?.(row);
  };
}

// --- the strip -----------------------------------------------------------------

// childStrip({ rows, onOpen, onExpand?, seen?, getAvailableWidth?, getChipWidth? })
//   -> { node, update(rows), relayout(), destroy() }
// One chip per descendant, never wrapping: all chips are laid out, measured
// against the room the chip area has (a ResizeObserver re-runs that on every
// size change), and only the ones that fit stay, followed by "+N". The counts
// and the "+N" button call onExpand (the view expands the children panel).
// getAvailableWidth / getChipWidth are the measurement seams (tests); by
// default the chip area's clientWidth and each chip's offsetWidth.
export function childStrip({
  rows = [], onOpen = null, onExpand = null, seen = seenMap(CHILD_REPORT_SEEN_KEY),
  getAvailableWidth = (area) => area.clientWidth, getChipWidth = (chip) => chip.offsetWidth,
} = {}) {
  let current = rows;
  let rovingId = null;
  let destroyed = false;
  let lastSignature = signature(rows);

  const countsBtn = el('button', { class: 'child-strip-counts', type: 'button', title: 'Show the child agents as a tree' });
  const area = el('div', { class: 'child-strip-chips', role: 'toolbar', 'aria-label': 'Child agents' });
  const moreBtn = el('button', { class: 'child-strip-more', type: 'button', title: 'Show all child agents as a tree' });
  moreBtn.hidden = true;
  const node = el('div', { class: 'child-strip' }, countsBtn, area, moreBtn);
  countsBtn.addEventListener('click', () => onExpand?.());
  moreBtn.addEventListener('click', () => onExpand?.());

  let chips = []; // { id, node }

  function setRoving(id) {
    rovingId = id;
    for (const c of chips) c.node.setAttribute('tabindex', c.id === id ? '0' : '-1');
  }
  function focusAt(i) {
    const c = chips[((i % chips.length) + chips.length) % chips.length];
    if (!c) return;
    setRoving(c.id);
    c.node.focus();
  }

  function chipNode(row, depth, stamps) {
    const unseen = unseenReport(row, stamps);
    const state = sessionState(row);
    const a = el('a', {
      class: `child-chip ${childStateClass(row)}`, href: childHref(row), tabindex: '-1',
      title: childTooltip(row), 'aria-label': accessibleName(row, unseen), 'data-session-id': row.sessionId,
    },
    el('span', { class: `child-chip-tick child-chip-tick-${Math.min(depth, 4)}`, 'data-depth': String(depth), 'aria-hidden': 'true' }),
    el('span', { class: 'child-chip-dot', 'aria-hidden': 'true' }),
    ...marks(row, unseen));
    a.addEventListener('click', openHandler(row, onOpen, seen, () => paint()));
    a.addEventListener('focus', () => setRoving(row.sessionId));
    a.addEventListener('keydown', (e) => {
      const i = chips.findIndex((c) => c.id === row.sessionId);
      if (e.key === 'ArrowRight') { e.preventDefault?.(); focusAt(i + 1); }
      else if (e.key === 'ArrowLeft') { e.preventDefault?.(); focusAt(i - 1); }
      else if (e.key === 'Home') { e.preventDefault?.(); focusAt(0); }
      else if (e.key === 'End') { e.preventDefault?.(); focusAt(chips.length - 1); }
    });
    return a;
  }

  function fit(all) {
    const avail = getAvailableWidth(area);
    // No room information yet (not laid out): show everything rather than "+N" of nothing.
    if (!(avail > 0)) return all.length;
    let used = 0;
    let n = 0;
    for (let i = 0; i < all.length; i++) {
      used += getChipWidth(all[i].node) + CHIP_GAP_PX;
      const reserve = i + 1 < all.length ? PLUS_RESERVE_PX : 0;
      if (used + reserve > avail) break;
      n = i + 1;
    }
    return n;
  }

  function paint() {
    if (destroyed) return;
    const stamps = seen.load();
    const depths = childDepths(current);
    const ordered = orderChildren(current, stamps);
    const all = ordered.map((row) => ({ id: row.sessionId, node: chipNode(row, depths.get(row.sessionId) ?? 0, stamps) }));
    // A repaint rebuilds the chips: keep keyboard focus on the same child.
    const focusedId = chips.find((c) => c.node === document.activeElement)?.id ?? null;
    replace(area, all.map((c) => c.node)); // measured in place, then trimmed
    const shown = fit(all);
    for (let i = shown; i < all.length; i++) all[i].node.remove();
    chips = all.slice(0, shown);
    if (chips.length) {
      setRoving(chips.some((c) => c.id === rovingId) ? rovingId : chips[0].id);
      if (focusedId) chips.find((c) => c.id === focusedId)?.node.focus();
    }
    const hidden = all.length - shown;
    moreBtn.hidden = hidden <= 0;
    moreBtn.textContent = hidden > 0 ? `+${hidden}` : '';
    const counts = countChildren(current);
    countsBtn.textContent = countsText(counts) || `${counts.total} child agent${counts.total === 1 ? '' : 's'}`;
    node.dataset.total = String(counts.total);
  }

  let observer = null;
  if (typeof ResizeObserver !== 'undefined') {
    observer = new ResizeObserver(() => paint());
    observer.observe(node);
  }
  paint();

  return {
    node,
    // Called on every poll: an unchanged answer repaints nothing.
    update(next) {
      const sig = signature(next);
      current = next;
      if (sig === lastSignature) return;
      lastSignature = sig;
      paint();
    },
    relayout: paint,
    destroy() {
      destroyed = true;
      observer?.disconnect();
      observer = null;
    },
  };
}

// --- the tree --------------------------------------------------------------------

// childTree({ rows, onOpen, seen?, limit? }) -> a node. Indented by
// generation, each level ordered like the strip, with the same marks; the
// first `limit` rows (200) and a "show all" button for the rest. The panel
// body that holds it scrolls (the tree has its own bounded scroll region).
export function childTree({ rows = [], onOpen = null, seen = seenMap(CHILD_REPORT_SEEN_KEY), limit = TREE_ROW_LIMIT } = {}) {
  const root = el('div', { class: 'child-tree' });
  let showAll = false;

  function paint() {
    const stamps = seen.load();
    const flat = [];
    const walk = (entries, depth) => {
      const rowsHere = orderChildren(entries.map((e) => e.row), stamps);
      const byId = new Map(entries.map((e) => [e.row.sessionId, e]));
      for (const row of rowsHere) {
        flat.push({ row, depth });
        walk(byId.get(row.sessionId).children, depth + 1);
      }
    };
    walk(buildSessionTree(rows), 0);
    if (flat.length === 0) { replace(root, el('p', { class: 'muted' }, 'No child agents.')); return; }
    const shown = showAll ? flat : flat.slice(0, limit);
    const list = el('ul', { class: 'child-tree-list', role: 'tree', 'aria-label': 'Child agents' }, shown.map(({ row, depth }) => {
      const unseen = unseenReport(row, stamps);
      const state = sessionState(row);
      const link = el('a', {
        class: `child-tree-row ${childStateClass(row)}`, href: childHref(row),
        title: childTooltip(row), 'aria-label': accessibleName(row, unseen),
      },
      el('span', { class: 'child-chip-dot', 'aria-hidden': 'true' }),
      el('span', { class: 'child-tree-title' }, childTitle(row)),
      row.role ? el('span', { class: 'child-tree-role muted' }, row.role) : null,
      el('span', { class: 'child-tree-state muted' }, stateWord(state)),
      ...marks(row, unseen));
      link.addEventListener('click', openHandler(row, onOpen, seen, paint));
      return el('li', {
        class: `child-tree-item child-tree-depth-${Math.min(depth, 6)}`, role: 'treeitem',
        'aria-level': String(depth + 1), 'data-depth': String(depth), 'data-session-id': row.sessionId,
      }, link);
    }));
    replace(root, list,
      flat.length > shown.length
        ? el('button', {
          class: 'btn btn-small child-tree-showall', type: 'button',
          onclick: () => { showAll = true; paint(); },
        }, `Show all ${flat.length}`)
        : null);
  }

  paint();
  root.update = (next) => { rows = next; paint(); };
  return root;
}
