// SPDX-License-Identifier: AGPL-3.0-or-later
// How the Orchestrator board shows a
// STALE session: one the daemon flagged `stale: true` (+ `staleReason`) on its
// /api/agent-sessions row — finished (exited/killed), closed more than N hours
// ago, not a held branch, not a head with a live successor. The rule lives in
// the daemon; this file only decides how a flagged row is DRAWN.
//
// A stale row is not drawn like a live one: it leaves the board's graph / lanes /
// tree and sits in a collapsed "N stale" group under the lead that spawned it —
// grey, one line each, and NO live affordance (no send, interrupt, stop, resume,
// delete, no needs-input / unread badge). The one way out is the link to the
// Sessions-maintenance section (Settings -> Instance), which lists them and
// purges behind a confirm.
//
//   partitionStale(rows)            -> { live, stale }            (pure)
//   staleGroupsByLead(stale, rows)  -> [{ leadId, leadTitle, rows }]  (pure)
//   staleSessionsView({ isAdmin })  -> { element, update, destroy }   (DOM)
//
// No timer of its own: the board's one session feed (sessionStore.js) repaints it.
//
// Class names: orch-stale, orch-stale-head, orch-stale-group, orch-stale-toggle,
// orch-stale-rows, orch-stale-row, orch-stale-maintain.

import { el, replace } from '../dom.js';
import { sessionStateOf } from '../ui/sessionStateWords.js'; // The one state -> word table
import { clockWords } from './sessionBadges.js'; // The row's last change as a clock time, as the tree's rows say it

// A stale row has ended: its state word (stopped / failed / done) and tone come from the one mapping (staleRow below).

export const isStale = (row) => row?.stale === true;

const parentOf = (row) => row.parentSessionId ?? row.spawnedBySessionId ?? null;

/**
 * Split board rows into the live ones and the stale ones. A stale-flagged row
 * that is still the ancestor of a row that is NOT stale stays with the live
 * rows, so a live worker never loses the lead above it.
 */
export function partitionStale(rows) {
  const list = Array.isArray(rows) ? rows : [];
  const byId = new Map(list.map((r) => [r.sessionId, r]));
  const keep = new Set();
  for (const r of list) {
    if (isStale(r)) continue;
    // Walk up: every stale ancestor of a live row stays live (guard against cycles).
    const seen = new Set([r.sessionId]);
    for (let p = byId.get(parentOf(r)); p && !seen.has(p.sessionId); p = byId.get(parentOf(p))) {
      seen.add(p.sessionId);
      if (isStale(p)) keep.add(p.sessionId);
    }
  }
  const live = [];
  const stale = [];
  for (const r of list) (isStale(r) && !keep.has(r.sessionId) ? stale : live).push(r);
  return { live, stale };
}

/**
 * Group stale rows per lead: the nearest ancestor that is NOT itself in the
 * stale set (a stale worker of a stale Overseer of the live Chief is one of the
 * Chief's). `allRows` is every row on screen (for the lead's title). A row with
 * no lead on the board goes in the leadless group (leadId null), listed last.
 * Groups keep first-appearance order, rows keep arrival order.
 */
export function staleGroupsByLead(stale, allRows) {
  const staleList = Array.isArray(stale) ? stale : [];
  const staleIds = new Set(staleList.map((r) => r.sessionId));
  const byId = new Map((Array.isArray(allRows) ? allRows : []).map((r) => [r.sessionId, r]));
  for (const r of staleList) byId.set(r.sessionId, r);
  const groups = new Map();
  for (const r of staleList) {
    const seen = new Set([r.sessionId]);
    let lead = parentOf(r);
    while (lead && staleIds.has(lead) && !seen.has(lead)) {
      seen.add(lead);
      lead = parentOf(byId.get(lead));
    }
    const leadRow = lead && !staleIds.has(lead) ? byId.get(lead) : null;
    const key = leadRow ? leadRow.sessionId : null;
    if (!groups.has(key)) {
      groups.set(key, { leadId: key, leadTitle: leadRow ? (leadRow.title || leadRow.sessionId) : null, rows: [] });
    }
    groups.get(key).rows.push(r);
  }
  const out = [...groups.values()];
  return out.sort((a, b) => (a.leadId === null) - (b.leadId === null));
}

// --- DOM ------------------------------------------------------------------------

// Which groups are open, by lead id ('' = the leadless group). Module state, like
// orchestratorBoard's expandedLineages: an open group stays open across polls.
const expanded = new Set();
const groupKey = (g) => g.leadId ?? '';

// A stale row in the look of the tree's one-line row (the same six cells, style.css): the
// title, its state word, its role, why it is stale (the daemon's staleReason, in the "now" cell), when it closed — and an empty
// action cell: a stale row has no live affordance.
const CHIP_TONE = { warning: 'warn', info: 'work', provider: 'prov', critical: 'crit', good: 'good', neutral: '' };
function staleRow(row) {
  const st = sessionStateOf({ status: 'exited', ...row });
  const tone = CHIP_TONE[st.tone] ?? '';
  const at = row.closedAt ?? row.updatedAt ?? null;
  return el('div', { class: 'orch-stale-row', 'data-session-id': row.sessionId, 'data-state': st.key, title: row.title || row.sessionId },
    el('span', { class: 'orch-tree-t' },
      el('a', { class: 'orch-stale-title', href: `#/orchestrator/${encodeURIComponent(row.sessionId)}` }, row.title || row.sessionId)),
    el('span', { class: 'orch-tree-st' },
      el('span', { class: `ppr-chip orch-tree-state${tone ? ` ${tone}` : ''}`, 'data-state': st.key },
        el('span', { class: `ppr-dot${tone ? ` ${tone}` : ''}`, 'aria-hidden': 'true' }), st.word)),
    el('span', { class: 'orch-tree-role' }, row.role ? el('span', { class: 'ppr-chip' }, row.role) : el('span', { class: 'muted' }, '—')),
    el('span', { class: 'orch-tree-now muted orch-stale-reason' }, row.staleReason ?? ''),
    el('span', { class: 'orch-tree-age muted', title: at ?? '' }, clockWords(at)),
    el('span', { class: 'orch-tree-actions' }));
}

/**
 * The board's stale block. update(rows, { allRows, focusWorkspace, focusRepo,
 * needle, matches }) repaints it from the board's own latest rows; rows outside
 * the scope (the workspace, and under a repo scope the repo) or not matching the
 * text filter are left out, exactly as live rows are. Returns { element, update, destroy }; element is empty when there is
 * nothing stale.
 */
export function staleSessionsView({ isAdmin = false } = {}) {
  const element = el('section', { class: 'orch-stale', 'aria-label': 'Stale sessions', hidden: true });
  let last = { stale: [], opts: {} };
  let signature = null;

  function groupNode(g) {
    const open = expanded.has(groupKey(g));
    const n = g.rows.length;
    const title = g.leadId ? `under ${g.leadTitle}` : 'with no lead on the board';
    const toggle = el('button', {
      class: 'orch-stale-toggle', type: 'button', 'aria-expanded': open ? 'true' : 'false',
      'data-lead': groupKey(g),
      onclick: () => {
        if (expanded.has(groupKey(g))) expanded.delete(groupKey(g)); else expanded.add(groupKey(g));
        signature = null;
        paint();
      },
    }, `${open ? '▾' : '▸'} ${n} stale ${title}`);
    return el('div', { class: 'orch-stale-group' + (open ? ' open' : '') },
      toggle,
      open ? el('div', { class: 'orch-stale-rows' }, ...g.rows.map(staleRow)) : null);
  }

  function paint() {
    const { stale, opts } = last;
    const needle = (opts.needle ?? '').trim().toLowerCase();
    const shown = stale.filter((r) => (!opts.focusWorkspace || !r.workspaceSlug || r.workspaceSlug === opts.focusWorkspace)
      && (!opts.focusRepo || r.repo?.repoKey === opts.focusRepo)
      && (!needle || (opts.matches ? opts.matches(r, needle) : true)));
    const groups = staleGroupsByLead(shown, opts.allRows ?? []);
    const sig = JSON.stringify(groups.map((g) => [g.leadId, g.leadTitle, expanded.has(groupKey(g)), g.rows.map((r) => [r.sessionId, r.title, r.closedAt, r.staleReason])]));
    if (sig === signature) return;
    signature = sig;
    element.hidden = shown.length === 0;
    if (!shown.length) { replace(element); return; }
    replace(element,
      el('div', { class: 'orch-stale-head' },
        el('h3', {}, `Stale sessions (${shown.length})`),
        el('span', { class: 'muted orch-stale-why' }, 'Finished a while ago — kept out of the board above.'),
        el('span', { class: 'orch-stale-sp' }),
        isAdmin ? el('a', { class: 'orch-stale-maintain btn btn-small', href: '#/settings' }, 'Clean up in Settings →') : null),
      ...groups.map(groupNode));
  }

  return {
    element,
    update(stale, opts = {}) { last = { stale: Array.isArray(stale) ? stale : [], opts }; paint(); },
    /** Re-apply the view's filter inputs (the board's text filter) without new rows. */
    refilter(patch = {}) { last = { ...last, opts: { ...last.opts, ...patch } }; paint(); },
    destroy() { replace(element); },
  };
}
