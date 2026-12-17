// SPDX-License-Identifier: AGPL-3.0-or-later
// web/m/session.js — #/sessions/:id, one session on the phone, read only, at the
// card depth: the row is granted, not the transcript.
//
// What it reads: GET /api/agent-sessions/:id (device allowlist, VisibleSession): an
// admin's phone reads any session, a member's phone a session of one of their workspaces;
// anything else answers 404 — drawn as "not visible from this phone" (a session id of another
// workspace and one that does not exist look the same, on purpose).
//
// Top to bottom: the head (title, state word and what it is doing, chips), "Asks you" when it
// waits for an answer, the latest report's filed tasks and evidence paths, four tiles (turns,
// tool calls, files touched, context), where it sits (the work item → its plan page, the
// delegation chain — titles from the list module's state where it has them), one sentence for
// the transcript ("on the desktop"), and the read-only foot.
//
// Polls: GET /:id on the shell's tick (ctx.onPoll, 15 s off the Inbox and Questions tabs);
// one non-fresh list read on mount when the list module has no rows yet (the parents' titles).
// Nothing to send, stop, interrupt or resume here.
//
// Syntax: nothing newer than the rest of web/m (the Sailfish browser).

import { api } from '../api.js';
import { el, replace, fmtAgo, fmtDuration, fmtCount } from '../dom.js';
import { loading, errorNotice } from '../ui/states.js';
import { keepPlace } from './net.js';
import * as sessions from './sessions.js';
import { stateWord } from '../ui/sessionStateWords.js'; // The one state -> word table

export const NOT_VISIBLE_TEXT = 'This session is not visible from this phone, or it no longer exists.';
export const TRANSCRIPT_TEXT = 'On the desktop. The phone reads the session row only — nothing an agent wrote or ran is shown here.';
export const READ_ONLY_TEXT = 'Read only. Refreshes every 15 s. Nothing to send, stop, interrupt or resume from the phone.';
const MAX_CHAIN = 6;

// ---------------------------------------------------------------------------
// Pure helpers (tested)
// ---------------------------------------------------------------------------

// "idle 3 min" / "in Bash for 2m" / "ended 2 hours ago" — the head's state line after the word.
export function stateDetail(row) {
  const s = sessions.phoneState(row);
  if (s === 'stopped' || s === 'failed' || s === 'done') return `${stateWord(s)} ${fmtAgo(row.closedAt ?? row.updatedAt)}`;
  const call = row.lastToolCall;
  if (row.status === 'running' && call && !call.endedAt && row.inToolForSec != null && call.name) {
    return `in ${call.name} for ${fmtDuration(row.inToolForSec)}`;
  }
  return `last activity ${fmtAgo(row.updatedAt)}`;
}

// Where the work item link goes: a plan has a page on the phone; a task opens its plan
// (tasks are not readable on their own); a question opens the question.
export function originLink(origin) {
  if (!origin) return null;
  const kind = origin.kind ?? '';
  const words = { plan: 'plan', task: 'task', question: 'question' };
  const text = `${words[kind] ?? kind} · ${origin.title || sessions.shortId(origin.id)}`;
  let href = null;
  if (kind === 'plan' && origin.id) href = `#/plans/${encodeURIComponent(origin.id)}`;
  else if (kind === 'task' && origin.planId) href = `#/plans/${encodeURIComponent(origin.planId)}`;
  else if (kind === 'question' && origin.id) href = `#/questions/${encodeURIComponent(origin.id)}`;
  return { text, href };
}

// The delegation chain, root first, ending at the session itself: [{id, title, known}].
// Titles come from the rows the phone can read (the list); an unknown parent shows its id.
export function delegationChain(row, rowsById) {
  const chain = [];
  const seen = new Set([row.sessionId]);
  let parent = row.parentSessionId ?? null;
  while (parent && !seen.has(parent) && chain.length < MAX_CHAIN) {
    seen.add(parent);
    const known = rowsById.get(parent) ?? null;
    chain.unshift({ id: parent, title: known ? sessions.titleOf(known) : `Session ${sessions.shortId(parent)}`, known: Boolean(known) });
    parent = known ? (known.parentSessionId ?? null) : null;
  }
  return chain;
}

export function contextText(row) {
  const n = row?.usage?.contextTokens;
  if (n == null) return null;
  return n >= 1000 ? `${Math.round(n / 1000)}k` : String(n);
}

// ---------------------------------------------------------------------------
// Drawing
// ---------------------------------------------------------------------------

const dot = (tone) => el('span', { class: `m-home-dot m-home-dot-${tone}`, 'aria-hidden': 'true' });
const chip = (text, cls = 'm-home-badge') => el('span', { class: cls }, text);

function card(title, ...children) {
  return el('section', { class: 'm-ses-card' }, title ? el('h2', { class: 'm-ses-card-title' }, title) : null, ...children);
}

function tile(label, value, note) {
  return el('div', { class: 'm-ses-tile' },
    el('span', { class: 'm-ses-tile-label' }, label),
    el('span', { class: 'm-ses-tile-n' }, value),
    note ? el('span', { class: 'm-ses-tile-note' }, note) : null);
}

export function buildPage(row, { isAdmin = false, wsName = (s) => s, rowsById = new Map() } = {}) {
  const s = sessions.phoneState(row);
  const nodes = [];

  // --- head
  const modelText = row.model ? `${row.model}${row.effort ? ` · ${row.effort}` : ''}` : null;
  nodes.push(el('section', { class: `m-ses-head${s === 'needs-you' ? ' m-ses-head-needs' : ''}` },
    el('h2', { class: 'm-ses-title' }, sessions.titleOf(row)),
    el('div', { class: 'm-ses-state' }, dot(sessions.DOT_TONE[s]),
      el('b', { class: 'm-ses-state-word' }, sessions.STATE_WORD[s]),
      el('span', { class: 'm-ses-state-detail' }, `· ${stateDetail(row)}`)),
    el('div', { class: 'm-home-row-meta m-ses-chips-line' },
      row.role ? chip(row.role) : null,
      row.workspaceSlug ? chip(wsName(row.workspaceSlug), 'm-home-chip') : null,
      row.repo?.repoKey ? chip(row.repo.repoKey) : null,
      Number(row.rotationIteration) > 1 ? chip(`iteration ${row.rotationIteration}`) : null,
      modelText ? chip(modelText) : null)));

  // --- asks you
  if (s === 'needs-you') {
    const n = Number(row.openQuestionCount) || 0;
    nodes.push(el('section', { class: 'm-ses-card m-ses-asks', role: 'status' },
      el('h2', { class: 'm-ses-card-title' }, 'Asks you',
        n ? el('span', { class: 'm-home-badge m-home-badge-needs m-ses-asks-n' }, `${n} open question${n === 1 ? '' : 's'}`) : null),
      el('p', {}, 'It waits for an answer. A question it filed is on the Questions tab; otherwise ',
        isAdmin ? 'answer it on the desktop.' : 'an admin answers it on the desktop.'),
      el('a', { class: 'm-home-more', href: '#/questions' }, 'Questions', el('span', { class: 'm-home-chev', 'aria-hidden': 'true' }, '›'))));
  }

  // --- last report (the row carries the latest report's filed task ids and evidence paths)
  const filed = Array.isArray(row.filed) ? row.filed : [];
  const evidence = Array.isArray(row.evidence) ? row.evidence : [];
  if (filed.length || evidence.length) {
    nodes.push(card('Last report',
      filed.length ? el('div', { class: 'm-ses-kv' }, el('span', { class: 'm-ses-k' }, `Filed ${filed.length} task${filed.length === 1 ? '' : 's'}`),
        el('ul', { class: 'm-ses-list' }, filed.map((id) => el('li', {}, sessions.shortId(id))))) : null,
      evidence.length ? el('div', { class: 'm-ses-kv' }, el('span', { class: 'm-ses-k' }, 'Evidence'),
        el('ul', { class: 'm-ses-list m-ses-paths' }, evidence.map((p) => el('li', {}, String(p))))) : null));
  }

  // --- four tiles
  const call = row.lastToolCall;
  const inTool = row.status === 'running' && call && !call.endedAt && row.inToolForSec != null && call.name
    ? `in ${call.name} for ${fmtDuration(row.inToolForSec)}` : 'none running';
  const ctxText = contextText(row);
  nodes.push(el('div', { class: 'm-ses-tiles' },
    el('div', { class: 'm-ses-tiles-row' },
      tile('Turns', row.turnCount == null ? '—' : fmtCount(row.turnCount)),
      tile('Tool calls', row.toolCallCount == null ? '—' : fmtCount(row.toolCallCount), inTool)),
    el('div', { class: 'm-ses-tiles-row' },
      tile('Files touched', row.filesTouched == null ? '—' : fmtCount(row.filesTouched)),
      tile('Context', ctxText == null ? '—' : ctxText, ctxText == null ? null : 'tokens'))));

  // --- where it sits
  const origin = originLink(row.origin);
  const chain = delegationChain(row, rowsById);
  const crumbs = [];
  for (const hop of chain) {
    crumbs.push(el('a', { class: 'm-ses-hop', href: sessions.sessionHref(hop.id) }, hop.title), el('span', { class: 'm-ses-sep', 'aria-hidden': 'true' }, ' › '));
  }
  crumbs.push(el('span', { class: 'm-ses-hop m-ses-hop-self' }, 'this session'));
  nodes.push(card('Where it sits',
    el('p', { class: 'm-ses-origin' }, origin
      ? (origin.href ? el('a', { href: origin.href }, origin.text) : origin.text)
      : (row.isQuick ? 'A quick chat — no work item.' : 'No work item.')),
    el('p', { class: 'm-ses-chain' }, crumbs)));

  // --- transcript, and the read-only foot
  nodes.push(card('Transcript', el('p', { class: 'm-ses-muted' }, TRANSCRIPT_TEXT)));
  nodes.push(el('p', { class: 'm-ses-foot' }, READ_ONLY_TEXT));
  return el('div', { class: 'm-ses m-ses-page', dataset: { session: row.sessionId } }, nodes);
}

// ---------------------------------------------------------------------------
// The view contract
// ---------------------------------------------------------------------------

export function render(container, ctx) {
  const id = ctx.route.params.id;
  const path = `/api/agent-sessions/${encodeURIComponent(id)}`;
  const isAdmin = Boolean(ctx.me?.isAdmin);
  const wsName = (slug) => (ctx.me?.workspaces ?? []).filter((w) => w.slug === slug).map((w) => w.label || w.slug)[0] || slug;
  let disposed = false;
  let row = null;
  let gone = false;
  let shown = null;

  function rowsById() {
    return new Map((sessions.snapshot().rows ?? []).map((r) => [r.sessionId, r]));
  }

  function draw() {
    if (disposed || !row) return;
    const byId = rowsById();
    const sig = JSON.stringify([row, delegationChain(row, byId)]);
    if (sig === shown) return;
    shown = sig;
    ctx.setTitle(row.role || 'Session');
    keepPlace(ctx, () => replace(container, buildPage(row, { isAdmin, wsName, rowsById: byId })));
  }

  async function refresh(fresh) {
    if (gone) return;
    let next;
    try {
      next = await api.get(path, { fresh });
    } catch (e) {
      if (disposed) return;
      if (e && e.status === 404) {
        gone = true;
        row = null;
        ctx.setTitle('Session');
        replace(container, el('div', { class: 'm-ses' }, el('p', { class: 'notice notice-warning m-ses-gone', role: 'status' }, NOT_VISIBLE_TEXT),
          el('a', { class: 'm-home-more', href: '#/sessions' }, 'All sessions', el('span', { class: 'm-home-chev', 'aria-hidden': 'true' }, '›'))));
        return;
      }
      if (!row) replace(container, errorNotice(e));
      throw e;
    }
    if (disposed) return;
    row = next;
    draw();
  }

  replace(container, loading('Loading the session…'));
  refresh(true).catch((e) => ctx.report(e));
  // The parents' titles: one read of the list when nobody has read it yet (non-fresh).
  if (sessions.snapshot().rows === null) sessions.read(ctx).then(draw, () => {});
  const off = ctx.onPoll(() => refresh(true));
  return () => { disposed = true; off(); };
}
