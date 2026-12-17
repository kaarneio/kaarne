// SPDX-License-Identifier: AGPL-3.0-or-later
// web/m/sessions.js — #/sessions, the phone's read-only session list.
//
// What it reads: GET /api/agent-sessions?workspace=all (allowlist row 13). The server narrows
// `all` to the device member's own workspaces (an admin's phone sees every workspace) and
// answers 404 for a workspace slug outside them. Row metadata only: no transcript, no events,
// nothing to send, stop, interrupt or resume.
//
// ONE-POLL RULE. This module is the ONE place the list is polled. Its
// poll() runs on the shell's tick but fetches only while someone watches the list: the Home
// page's Sessions panel or this page (watch()). Off those pages it costs nothing. Home reads
// the module's state (snapshot()) and starts no request of its own beyond a non-fresh read on
// mount; the session page (session.js) uses the same state for its parents' titles.
//
// Shared with home.js and session.js: phoneState, STATE_WORD, deriveSessions, summaryText,
// activityText, sessionHref, sessionRowNode. The state, its word and its colour are the desktop board's own
// (ui/sessionStateWords.js, imported): needs you / active / idle / sleeping / stopped / failed / done.
//
// Syntax: nothing newer than the rest of web/m (the Sailfish browser).

import { api } from '../api.js';
import { el, replace, fmtAgo, fmtDuration } from '../dom.js';
import { emptyState, loading, errorNotice } from '../ui/states.js';
import { sessionState } from '../views/sessionTree.js';
import { STATE_WORDS, stateWord, emptyStateCounts, stateCountsText } from '../ui/sessionStateWords.js';
import { keepPlace } from './net.js';

// Quick chats included (the phone's own Ask AI chats sit with the rest);
// lineage heads only (the route's default, one row per rotated session, as the board).
export const LIST_PATH = '/api/agent-sessions?workspace=all&includeQuick=1&limit=100';
export const PANEL_ROWS = 3;            // rows on the Home panel before "all N"
export const ENDED_WINDOW_MS = 86400000; // "ended" = closed in the last 24 hours

// ---------------------------------------------------------------------------
// Pure helpers (tested)
// ---------------------------------------------------------------------------

// The state key of a row (the shared one: needs-you / working / idle / sleeping / stopped / failed / done) and the CSS
// suffix of its dot (.m-home-dot-*) and badge (.m-home-badge-*).
export const STATE_WORD = STATE_WORDS;
export const DOT_TONE = { 'needs-you': 'needs', working: 'working', idle: 'idle', sleeping: 'sleeping', stopped: 'failed', failed: 'failed', done: 'done' };
const ENDED_STATES = ['stopped', 'failed', 'done'];

export function phoneState(row) {
  return sessionState(row ?? {});
}

export const shortId = (id) => String(id ?? '').slice(0, 8);
export const sessionHref = (id) => `#/sessions/${encodeURIComponent(id)}`;
export const titleOf = (row) => row?.title || row?.role || `Session ${shortId(row?.sessionId)}`;

function stamp(iso) {
  const ms = Date.parse(iso ?? '');
  return Number.isNaN(ms) ? 0 : ms;
}
const endedAt = (row) => row.closedAt ?? row.updatedAt ?? null;

// {asks (needs you), working (alive: active, idle, sleeping), ended (stopped, failed, done)}: each newest activity first; ended keeps the last 24 hours only.
export function deriveSessions(rows, now = Date.now()) {
  const out = { asks: [], working: [], ended: [] };
  for (const row of rows ?? []) {
    const s = phoneState(row);
    if (s === 'needs-you') out.asks.push(row);
    else if (!ENDED_STATES.includes(s)) out.working.push(row); // active, idle, sleeping: alive
    else if (now - stamp(endedAt(row)) <= ENDED_WINDOW_MS) out.ended.push(row);
  }
  const newest = (a, b) => stamp(b.updatedAt) - stamp(a.updatedAt) || String(a.sessionId).localeCompare(String(b.sessionId));
  out.asks.sort(newest);
  out.working.sort(newest);
  out.ended.sort((a, b) => stamp(endedAt(b)) - stamp(endedAt(a)) || String(a.sessionId).localeCompare(String(b.sessionId)));
  return out;
}

// "1 need you · 3 active · 1 idle · 3 ended"
export function summaryText(groups) {
  const counts = emptyStateCounts();
  for (const row of [...groups.asks, ...groups.working]) counts[phoneState(row)] += 1;
  const live = stateCountsText(counts);
  return [live, `${groups.ended.length} ended`].filter(Boolean).join(' · ');
}

// The Home panel's rows: the asking sessions first, then the newest activity.
export function panelRows(groups, n = PANEL_ROWS) {
  return [...groups.asks, ...groups.working, ...groups.ended].slice(0, n);
}

// The one-line "what is it doing" phrase of a row.
export function activityText(row, { isAdmin = false } = {}) {
  const s = phoneState(row);
  if (s === 'needs-you') return isAdmin ? 'answer on the desktop' : 'an admin answers on the desktop';
  if (ENDED_STATES.includes(s)) return `${stateWord(s)} ${fmtAgo(endedAt(row))}`;
  const call = row.lastToolCall;
  if (call && !call.endedAt && row.inToolForSec != null && call.name) return `in ${call.name} · ${fmtDuration(row.inToolForSec)}`;
  if (row.waiting && row.waiting.since) return `waiting since ${fmtAgo(row.waiting.since)}`;
  const turns = Number(row.turnCount) || 0;
  const calls = Number(row.toolCallCount) || 0;
  return `${turns} turn${turns === 1 ? '' : 's'} · ${calls} tool call${calls === 1 ? '' : 's'}`;
}

// ---------------------------------------------------------------------------
// Drawing (shared with home.js)
// ---------------------------------------------------------------------------

const dot = (tone) => el('span', { class: `m-home-dot m-home-dot-${tone}`, 'aria-hidden': 'true' });
const badge = (text, tone) => el('span', { class: `m-home-badge${tone ? ` m-home-badge-${tone}` : ''}` }, text);
const BADGE_TONE = { 'needs-you': 'needs', working: 'working', idle: 'idle', sleeping: 'sleeping', stopped: 'failed', failed: 'failed', done: 'good' };

// One session as a 48 px row link to #/sessions/:id. wsName(slug) → the workspace's label.
export function sessionRowNode(row, { isAdmin = false, wsName = (s) => s } = {}) {
  const s = phoneState(row);
  const iteration = Number(row.rotationIteration) > 1 ? el('span', { class: 'm-home-badge' }, `iteration ${row.rotationIteration}`) : null;
  return el('a', { class: 'm-home-row m-ses-row', href: sessionHref(row.sessionId), dataset: { session: row.sessionId, state: s } },
    dot(DOT_TONE[s]),
    el('span', { class: 'm-home-row-main' },
      el('span', { class: `m-home-row-title${s === 'needs-you' ? ' m-home-unread' : ''}` }, titleOf(row)),
      el('span', { class: 'm-home-row-meta' },
        row.role ? badge(row.role) : null,
        row.workspaceSlug ? el('span', { class: 'm-home-chip' }, wsName(row.workspaceSlug)) : null,
        iteration,
        el('span', {}, activityText(row, { isAdmin })))),
    el('span', { class: 'm-home-row-right' },
      badge(STATE_WORD[s], BADGE_TONE[s]),
      el('span', { class: 'm-home-age' }, fmtAgo(row.updatedAt))));
}

// ---------------------------------------------------------------------------
// The module's state and its one poll
// ---------------------------------------------------------------------------

const state = { rows: null, error: null, listeners: new Set() };

export function resetForTests() {
  state.rows = null;
  state.error = null;
  state.listeners.clear();
}

export const snapshot = () => ({ rows: state.rows, error: state.error });
export const findRow = (id) => (state.rows ?? []).find((r) => r.sessionId === id) ?? null;

function notify() {
  for (const fn of [...state.listeners]) {
    try { fn(); } catch { /* one listener must not stop the others */ }
  }
}

// One read of the list. fresh: the poll's network read; otherwise api.js's request cache
// answers when it is warm (what Home does on mount and after the tick).
export async function read(ctx, { fresh = false } = {}) {
  try {
    const res = await api.get(LIST_PATH, { fresh });
    state.rows = Array.isArray(res) ? res : [];
    state.error = null;
  } catch (e) {
    state.error = e;
    notify();
    throw e;
  }
  notify();
  return state.rows;
}

// Someone shows the list: while at least one watcher is registered, poll() reads it.
export function watch(fn) {
  state.listeners.add(fn);
  return () => state.listeners.delete(fn);
}

// The shell's tick. Nothing to do while nobody watches the list.
export async function poll(ctx) {
  if (!ctx.me || state.listeners.size === 0) return;
  await read(ctx, { fresh: true });
}

// ---------------------------------------------------------------------------
// #/sessions
// ---------------------------------------------------------------------------

export const FILTERS = [
  { key: 'all', label: 'All' },
  { key: 'asks', label: 'Needs you' }, // The group of the sessions in state needs-you
  { key: 'working', label: 'Alive' }, // active, idle and sleeping
  { key: 'ended', label: 'Ended' },
];
const GROUP_TITLE = { asks: 'Needs you', working: 'Alive', ended: 'Ended today' };
let filter = 'all'; // kept while the page is left and opened again

export function render(container, ctx) {
  const isAdmin = Boolean(ctx.me?.isAdmin);
  const wsName = (slug) => (ctx.me?.workspaces ?? []).filter((w) => w.slug === slug).map((w) => w.label || w.slug)[0] || slug;
  const clock = () => (typeof ctx.now === 'function' ? ctx.now() : Date.now());
  let shown = null;

  function chip(f, groups) {
    const n = f.key === 'all' ? groups.asks.length + groups.working.length + groups.ended.length : groups[f.key].length;
    return el('button', {
      class: `m-ses-chip${filter === f.key ? ' m-ses-chip-on' : ''}`, type: 'button',
      'aria-pressed': filter === f.key ? 'true' : 'false', dataset: { filter: f.key },
      onclick: () => { filter = f.key; draw(true); },
    }, f.label, el('span', { class: 'm-ses-chip-n' }, String(n)));
  }

  function draw(force) {
    const snap = snapshot();
    const sig = JSON.stringify([snap.rows, snap.error ? String(snap.error.message ?? snap.error) : null, filter, isAdmin]);
    if (force !== true && sig === shown) return;
    shown = sig;
    keepPlace(ctx, () => {
      if (snap.rows === null) {
        replace(container, snap.error ? errorNotice(snap.error) : loading('Loading sessions…'));
        return;
      }
      const groups = deriveSessions(snap.rows, clock());
      const keys = filter === 'all' ? ['asks', 'working', 'ended'] : [filter];
      const sections = keys.filter((k) => groups[k].length).map((k) => el('section', { class: 'm-ses-group', dataset: { group: k } },
        el('h2', { class: 'm-ses-group-title' }, GROUP_TITLE[k], el('span', { class: 'm-ses-group-n' }, String(groups[k].length))),
        el('div', { class: 'm-ses-group-body' }, groups[k].map((r) => sessionRowNode(r, { isAdmin, wsName })))));
      replace(container, el('div', { class: 'm-ses' },
        el('p', { class: 'm-ses-sum' }, summaryText(groups)),
        el('div', { class: 'm-ses-chips', role: 'group', 'aria-label': 'Show' }, FILTERS.map((f) => chip(f, groups))),
        snap.error ? el('p', { class: 'm-home-failed', role: 'status' }, 'Could not refresh the list. Trying again with the next refresh.') : null,
        sections.length ? sections : emptyState({ icon: 'hub', text: filter === 'all' ? 'No session is running, asking or ended today.' : 'Nothing in this group.' }),
        el('p', { class: 'm-ses-foot' },
          isAdmin ? 'Every workspace. ' : 'The sessions of your workspaces. ',
          'Read only: nothing to send, stop or resume from the phone.')));
    });
  }

  const unwatch = watch(() => draw(false));
  replace(container, loading('Loading sessions…'));
  read(ctx).catch((e) => { draw(false); ctx.report(e); });
  return () => { unwatch(); };
}
