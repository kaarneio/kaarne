// SPDX-License-Identifier: AGPL-3.0-or-later
// web/m/home.js — #/home, the phone landing page ("the day,
// stacked"): greeting and a quote, the line that says how much waits, "Needs a
// ruling or a reply" (three rows and "all N"), Inbox and Notifications as two tiles, the
// workspace strip as a sideways row of cards, "Going stale" (two rows and "all N").
//
// ONE-POLL RULE: this page starts no poll, no timer and
// no poller of its own. It draws from the same four reads the Inbox, Notifications, Questions
// and Plans modules already make, and it redraws from the shell's tick:
//   * ctx.onPollSettled(fn) runs fn right AFTER every module's poll() of that tick has
//     finished, so the reads below are answered from api.js's request cache (written by those
//     polls, ~10 s) and add no request to the tick. Only /api/work/plans — which no module
//     polls — is a real request, once per tick, while this page is open (as the Plans page does).
//   * On mount (a tab switch or a cold open) the page reads once, non-fresh: the cache when it
//     is warm, the network when it is not.
// Why not the modules' own state: inbox.js, notifications.js and questions.js keep it private
// and are not this lane's to change; the counts are computed with their exported helpers
// (totalUnread, unreadCount, openQuestions), so they agree with the tab badges by construction.
//
// SESSIONS: a Sessions panel under
// the wait line — "1 need you · 4 active · 3 ended", the asking sessions first, three rows,
// "all N" → #/sessions. The list is the sessions module's (m/sessions.js): this page WATCHES
// it (so that module's poll reads it on the tick, the one place it is polled) and reads it
// once, non-fresh, on mount; it starts no request of its own on the tick.
//
// What the device cannot read is NOT shown and NOT faked (allowlist): red build
// gates, the index numbers of the workspace strip and stale TASKS (/api/build-jobs,
// /api/freshness, /api/work/tasks). One plain sentence (OMITTED_TEXT) at the foot says so. A member's token is filtered to their
// memberships by the server, and their rows read "to read": rulings and replies are
// admin-only.
//
// Syntax: nothing newer than the rest of web/m (the Sailfish browser).

import { api } from '../api.js';
import { el, replace, fmtAgo } from '../dom.js';
import { loading } from '../ui/states.js';
import { staleItems, staleDaysPref, stampMs } from '../ui/staleness.js';
import { totalUnread } from '../views/inbox.js';
import { unreadCount as feedUnread, FEED_PATH } from './notifications.js';
import { openQuestions, QUESTIONS_PATH } from './questions.js';
import { messageFor, worstError } from './net.js';
import * as sessionsMod from './sessions.js';
import { COUNT_WORDS } from '../ui/sessionStateWords.js'; // The one state -> word table

export const PLANS_PATH = '/api/work/plans';
export const NEEDS_ROWS = 3;   // rows shown before "all N"
export const STALE_ROWS = 2;
export const OMITTED_TEXT = 'Red build gates, index state and stale tasks are not shown here: this phone cannot read them.';

const WEEKDAYS = ['Sunday', 'Monday', 'Tuesday', 'Wednesday', 'Thursday', 'Friday', 'Saturday'];
const MONTHS = ['January', 'February', 'March', 'April', 'May', 'June', 'July', 'August', 'September', 'October', 'November', 'December'];
const DAY_MS = 86400000;

// ---------------------------------------------------------------------------
// The greeting and the quote — a COPY of web/views/overview.js, which cannot be
// imported here (it pulls in the desktop's stores and views). web/m/home.test.mjs reads
// overview.js and fails if a band or a quote drifts apart.
// ---------------------------------------------------------------------------

// Bands: 05-12 morning, 12-17 afternoon, 17-22 evening, else night (local clock).
export function greetingBand(now) {
  const h = new Date(now).getHours();
  if (h >= 5 && h < 12) return 'morning';
  if (h >= 12 && h < 17) return 'afternoon';
  if (h >= 17 && h < 22) return 'evening';
  return 'night';
}

export function greetingText(now, label) {
  return `Good ${greetingBand(now)}, ${label}`;
}

export const QUOTES = [
  { text: 'Well begun is half done.', by: 'Aristotle' },
  { text: 'What we do every day matters more than what we do once in a while.', by: 'Gretchen Rubin' },
  { text: 'The secret of getting ahead is getting started.', by: 'Mark Twain' },
  { text: 'It always seems impossible until it is done.', by: 'Nelson Mandela' },
  { text: 'Small deeds done are better than great deeds planned.', by: 'Peter Marshall' },
  { text: 'Slow is smooth, and smooth is fast.', by: 'a saying' },
];

export function dayOfYear(now) {
  const d = new Date(now);
  return Math.floor((Date.UTC(d.getFullYear(), d.getMonth(), d.getDate()) - Date.UTC(d.getFullYear(), 0, 0)) / DAY_MS);
}

export function quoteFor(now) {
  return QUOTES[dayOfYear(now) % QUOTES.length];
}

// "Wednesday 8 October · 09:12"
export function dateline(now) {
  const d = new Date(now);
  const hh = String(d.getHours()).padStart(2, '0');
  const mm = String(d.getMinutes()).padStart(2, '0');
  return `${WEEKDAYS[d.getDay()]} ${d.getDate()} ${MONTHS[d.getMonth()]} · ${hh}:${mm}`;
}

// "6 things wait for you across 3 workspaces"
export function waitText(waiting, workspaces) {
  const what = waiting === 0 ? 'nothing waits for you' : `${waiting} thing${waiting === 1 ? '' : 's'} wait${waiting === 1 ? 's' : ''} for you`;
  if (workspaces > 1) return `${what} across ${workspaces} workspaces`;
  return what;
}

// ---------------------------------------------------------------------------
// Deriving the lists (pure — tested from fixtures)
// ---------------------------------------------------------------------------

const KIND_LABEL = { question: 'Question', thread: 'Message', draft: 'Draft plan' };
export const kindLabel = (kind, isAdmin) => (isAdmin ? KIND_LABEL[kind] : `${KIND_LABEL[kind]} · to read`);

function quoteText(s) {
  const t = String(s ?? '').replace(/\s+/g, ' ').trim();
  return t ? `“${t}”` : 'A new message';
}

// What waits for the person: each item once, newest first —
//   open questions (GET /api/work/questions), threads with unread messages
//   (GET /api/inbox?user=) and draft plans (GET /api/work/plans).
// A feed that has not loaded (null) contributes nothing. Row: {kind, id, title, who,
// workspace, at, unread, href}.
export function deriveNeeds({ questions = null, threads = null, plans = null } = {}) {
  const rows = [];
  for (const q of openQuestions(questions)) {
    rows.push({
      kind: 'question', id: String(q.question_id), title: q.title ?? '',
      who: q.plan_id ? 'a plan asks' : 'asked the team', workspace: q.workspace_id ?? '',
      at: q.updated_at ?? q.created_at ?? null, unread: 0, href: `#/questions/${encodeURIComponent(q.question_id)}`,
    });
  }
  for (const t of threads ?? []) {
    if (!(t.unreadCount > 0)) continue;
    rows.push({
      kind: 'thread', id: String(t.threadId), title: quoteText(t.lastMessageText),
      who: t.senderRole || t.senderTitle || 'an agent', workspace: t.workspaceSlug ?? '',
      at: t.lastActivityAt ?? null, unread: t.unreadCount, href: `#/inbox/${encodeURIComponent(t.threadId)}`,
    });
  }
  for (const p of plans ?? []) {
    if (p.status !== 'draft') continue;
    const total = p.task_counts?.total ?? 0;
    rows.push({
      kind: 'draft', id: String(p.plan_id), title: p.title ?? '',
      who: `${total} task${total === 1 ? '' : 's'} · waits for a yes`, workspace: p.workspace_id ?? '',
      at: p.updated_at ?? p.created_at ?? null, unread: 0, href: `#/plans/${encodeURIComponent(p.plan_id)}`,
    });
  }
  const t = (r) => { const ms = stampMs(r.at); return Number.isNaN(ms) ? 0 : ms; };
  rows.sort((a, b) => t(b) - t(a) || a.kind.localeCompare(b.kind) || a.id.localeCompare(b.id));
  return rows;
}

// "2 questions · 1 message · 1 draft plan"
export function countPhrase(rows) {
  const n = (k) => rows.filter((r) => r.kind === k).length;
  const parts = [];
  const put = (c, one, many) => { if (c) parts.push(`${c} ${c === 1 ? one : many}`); };
  put(n('question'), 'question', 'questions');
  put(n('thread'), 'message', 'messages');
  put(n('draft'), 'draft plan', 'draft plans');
  return parts.length ? parts.join(' · ') : 'nothing waiting';
}

// The two oldest-first stale rows come from plans and questions only (tasks need a route the
// device does not have), with the phone's own links.
export function deriveStale({ plans = null, questions = null } = {}, { days, now }) {
  const byId = new Map((plans ?? []).map((p) => [String(p.plan_id), p]));
  return staleItems({ plans: plans ?? [], questions: questions ?? [] }, { days, now }).map((s) => ({
    ...s,
    label: s.kind === 'question' ? 'question' : (byId.get(s.id)?.status === 'draft' ? 'draft plan' : 'plan'),
    href: s.kind === 'question' ? `#/questions/${encodeURIComponent(s.id)}` : `#/plans/${encodeURIComponent(s.id)}`,
  }));
}

// One card per workspace the device may see: how many things wait there, how many active plans.
export function deriveStrip(me, needs, plans) {
  return (me?.workspaces ?? []).map((w) => ({
    slug: w.slug,
    name: w.label || w.slug,
    waiting: needs.filter((r) => r.workspace === w.slug).length,
    activePlans: (plans ?? []).filter((p) => p.status === 'active' && p.workspace_id === w.slug).length,
  }));
}

// ---------------------------------------------------------------------------
// Drawing
// ---------------------------------------------------------------------------

const badge = (text, tone) => el('span', { class: `m-home-badge${tone ? ` m-home-badge-${tone}` : ''}` }, text);
const wsChip = (name) => el('span', { class: 'm-home-chip' }, name);
const dot = (tone) => el('span', { class: `m-home-dot m-home-dot-${tone}`, 'aria-hidden': 'true' });
const chev = () => el('span', { class: 'm-home-chev', 'aria-hidden': 'true' }, '›');

function panel({ title, summary, count, body, foot }) {
  return el('section', { class: 'm-home-panel' },
    el('div', { class: 'm-home-panel-head' },
      el('h2', { class: 'm-home-panel-title' }, title),
      el('span', { class: 'm-home-panel-sum' }, summary || ''),
      count ? el('span', { class: 'm-home-count' }, String(count)) : null),
    el('div', { class: 'm-home-panel-body' }, body),
    foot);
}

// The Sessions panel: null while the list has not answered yet.
function sessionsPanel(snap, { isAdmin, wsName, now }) {
  if (snap.rows === null && !snap.error) return null;
  if (snap.rows === null) {
    return panel({ title: 'Sessions', summary: '', body: el('p', { class: 'm-home-empty' }, 'Could not load the sessions. Trying again with the next refresh.') });
  }
  const groups = sessionsMod.deriveSessions(snap.rows, now);
  const total = groups.asks.length + groups.working.length + groups.ended.length;
  const rows = sessionsMod.panelRows(groups);
  return el('div', { class: 'm-home-sessions' }, panel({
    title: 'Sessions',
    summary: sessionsMod.summaryText(groups),
    count: groups.asks.length ? `${groups.asks.length} ${COUNT_WORDS['needs-you']}` : null,
    body: rows.length ? rows.map((r) => sessionsMod.sessionRowNode(r, { isAdmin, wsName })) : el('p', { class: 'm-home-empty' }, 'No session is running, asking or ended today.'),
    foot: el('a', { class: 'm-home-more', href: '#/sessions' }, `all ${total}`, chev()),
  }));
}

function needRow(r, wsName, isAdmin) {
  return el('a', { class: 'm-home-row', href: r.href, dataset: { kind: r.kind } },
    dot(r.kind === 'draft' ? 'warn' : 'needs'),
    el('span', { class: 'm-home-row-main' },
      el('span', { class: `m-home-row-title${r.unread ? ' m-home-unread' : ''}` }, r.title),
      el('span', { class: 'm-home-row-meta' },
        r.workspace ? wsChip(wsName(r.workspace)) : null,
        el('span', {}, r.who),
        r.unread ? badge(`${r.unread} unread`, 'needs') : null)),
    el('span', { class: 'm-home-row-right' },
      badge(kindLabel(r.kind, isAdmin), r.kind === 'draft' ? 'warn' : 'needs'),
      el('span', { class: 'm-home-age' }, r.at ? fmtAgo(r.at) : '')));
}

function staleRow(s, wsName) {
  return el('a', { class: 'm-home-row', href: s.href },
    badge(`${s.ageDays} d`, 'warn'),
    el('span', { class: 'm-home-row-main' },
      el('span', { class: 'm-home-row-title' }, s.title),
      el('span', { class: 'm-home-row-meta' }, badge(s.label), s.workspace ? wsChip(wsName(s.workspace)) : null)),
    chev());
}

function tile({ label, n, unit, note, href, needs }) {
  return el('a', { class: `m-home-tile${needs ? ' m-home-tile-needs' : ''}`, href },
    el('span', { class: 'm-home-tile-label' }, label),
    el('span', { class: 'm-home-tile-n' }, String(n), unit ? ` ${unit}` : ''),
    el('span', { class: 'm-home-tile-note' }, note));
}

function stripCard(w, ctx) {
  return el('a', {
    class: `m-home-wcard${w.waiting ? ' m-home-wcard-needs' : ''}`,
    href: '#/plans',
    dataset: { workspace: w.slug },
    onclick: () => { ctx.setWorkspace(w.slug); },
  },
    el('span', { class: 'm-home-wcard-top' },
      el('b', { class: 'm-home-wcard-name' }, w.name),
      w.waiting ? badge(`${w.waiting} wait`, 'needs') : badge('nothing waits', 'good')),
    el('span', { class: 'm-home-wcard-line' }, dot('working'), `${w.activePlans} active plan${w.activePlans === 1 ? '' : 's'}`));
}

const FEEDS = [
  { key: 'questions', label: 'questions', path: () => QUESTIONS_PATH, pick: (r) => (Array.isArray(r) ? r : []) },
  { key: 'threads', label: 'messages', path: (ctx) => `/api/inbox?user=${encodeURIComponent(ctx.me.slug)}`, pick: (r) => r?.threads ?? [] },
  { key: 'feed', label: 'notifications', path: () => FEED_PATH, pick: (r) => r?.notifications ?? [] },
  { key: 'plans', label: 'plans', path: () => PLANS_PATH, pick: (r) => (Array.isArray(r) ? r : []) },
];

function errorBox(err, retry) {
  return el('div', { class: 'notice notice-critical m-load-error', role: 'alert' },
    el('p', {}, messageFor(err)),
    retry ? el('button', { class: 'btn', type: 'button', onclick: retry }, 'Try again') : null);
}

export function render(container, ctx) {
  const data = { questions: null, threads: null, feed: null, plans: null };
  let failed = [];       // feeds whose last read failed
  let lastError = null;
  let disposed = false;
  let expanded = false;  // "all N" on the Needs list
  let shown = null;      // signature of what is on screen
  let stripScroll = 0;
  const strip = { node: null };

  const isAdmin = Boolean(ctx.me?.isAdmin);
  const clock = () => (typeof ctx.now === 'function' ? ctx.now() : Date.now());

  async function load() {
    const results = await Promise.all(FEEDS.map((f) =>
      api.get(f.path(ctx)).then((r) => ({ f, ok: true, value: f.pick(r) }), (e) => ({ f, ok: false, error: e }))));
    failed = [];
    const errors = [];
    for (const r of results) {
      if (r.ok) data[r.f.key] = r.value;
      else { failed.push(r.f); errors.push(r.error); }
    }
    lastError = worstError(errors);
    if (!disposed) paint();
    return lastError;
  }

  function paint() {
    const now = clock();
    const loaded = FEEDS.some((f) => data[f.key] !== null);
    const ses = sessionsMod.snapshot();
    const sig = JSON.stringify([data, failed.map((f) => f.key), expanded, dateline(now), ctx.me?.label, ctx.me?.workspaces, ses.rows, ses.error ? 1 : 0]);
    if (sig === shown) return;
    shown = sig;
    ctx.preserve(() => {
      if (strip.node) stripScroll = strip.node.scrollLeft;
      strip.node = null;
      if (!loaded) {
        replace(container, failed.length ? errorBox(lastError, () => { shown = null; replace(container, loading('Loading…')); load().then((e) => { if (e) ctx.report(e); }); }) : loading('Loading…'));
        return;
      }
      replace(container, build(now));
      if (strip.node) strip.node.scrollLeft = stripScroll;
    });
  }

  function build(now) {
    const me = ctx.me;
    const wsName = (slug) => (me?.workspaces ?? []).filter((w) => w.slug === slug).map((w) => w.label || w.slug)[0] || slug;
    const needs = deriveNeeds(data);
    const wsCount = (me?.workspaces ?? []).length;
    const quote = quoteFor(now);
    const nodes = [];

    nodes.push(el('div', { class: 'm-home-greet' },
      el('h2', { class: 'm-home-hello' }, greetingText(now, me?.label || me?.slug || '')),
      el('div', { class: 'm-home-when' }, dateline(now)),
      el('blockquote', { class: 'm-home-quote' }, `“${quote.text}” `, el('cite', {}, `— ${quote.by}`))));

    if (failed.length) {
      nodes.push(el('p', { class: 'm-home-failed', role: 'status' },
        `Could not load ${failed.map((f) => f.label).join(', ')}. Trying again with the next refresh.`));
    }

    const needsKnown = data.questions !== null || data.threads !== null || data.plans !== null;
    if (needsKnown) nodes.push(el('div', { class: 'm-home-wait' }, dot(needs.length ? 'needs' : 'done'), waitText(needs.length, wsCount)));
    nodes.push(sessionsPanel(sessionsMod.snapshot(), { isAdmin, wsName, now }));
    if (needsKnown) {
      const shownRows = expanded ? needs : needs.slice(0, NEEDS_ROWS);
      nodes.push(panel({
        title: 'Needs a ruling or a reply',
        summary: countPhrase(needs),
        count: needs.length,
        body: shownRows.length ? shownRows.map((r) => needRow(r, wsName, isAdmin)) : el('p', { class: 'm-home-empty' }, 'Nothing is waiting for you.'),
        foot: needs.length > NEEDS_ROWS
          ? el('button', {
            class: 'm-home-more', type: 'button', 'aria-expanded': expanded ? 'true' : 'false',
            onclick: () => { expanded = !expanded; paint(); },
          }, expanded ? 'Show fewer' : `all ${needs.length}`, chev())
          : (isAdmin || !needs.length ? null : el('p', { class: 'm-home-foot' }, 'You can read these here; rulings and replies need an admin account.')),
      }));
    }

    // Inbox and Notifications as two tiles — the counts the tab badges carry, from the same helpers.
    const threads = data.threads;
    const unread = threads ? totalUnread(threads) : null;
    const withUnread = threads ? threads.filter((t) => t.unreadCount > 0).length : 0;
    const open = threads ? threads.filter((t) => t.state === 'open').length : 0;
    const fresh = data.feed ? feedUnread(data.feed) : null;
    nodes.push(el('div', { class: 'm-home-tiles' },
      tile({
        label: 'Threads', n: unread === null ? '—' : unread, unit: 'unread', href: '#/inbox', needs: unread > 0,
        note: unread === null ? 'not loaded' : (unread > 0 ? `in ${withUnread} thread${withUnread === 1 ? '' : 's'} · ${open} open` : `${open} open thread${open === 1 ? '' : 's'}, nothing new`),
      }),
      tile({
        label: 'Notifications', n: fresh === null ? '—' : fresh, unit: 'new', href: '#/feed', needs: fresh > 0,
        note: fresh === null ? 'not loaded' : `${data.feed.length} in the feed`,
      })));

    const cards = deriveStrip(me, needs, data.plans);
    if (cards.length) {
      strip.node = el('div', { class: 'm-home-strip-wrap' }, el('div', { class: 'm-home-strip' }, cards.map((w) => stripCard(w, ctx))));
      nodes.push(strip.node);
    }

    if (data.plans !== null || data.questions !== null) {
      const days = staleDaysPref.get();
      const stale = deriveStale(data, { days, now });
      nodes.push(panel({
        title: 'Going stale',
        summary: `untouched ${days} days or more`,
        count: stale.length,
        body: stale.length ? stale.slice(0, STALE_ROWS).map((s) => staleRow(s, wsName)) : el('p', { class: 'm-home-empty' }, 'Nothing has gone stale.'),
        foot: stale.length > STALE_ROWS
          ? el('a', { class: 'm-home-more', href: '#/plans' }, `all ${stale.length}`, chev())
          : null,
      }));
    }

    nodes.push(el('p', { class: 'm-home-omitted' }, OMITTED_TEXT));
    return el('div', { class: 'm-home' }, nodes);
  }

  // The shell's tick, after every module's poll: the reads are cache hits by now.
  const unsubscribe = ctx.onPollSettled(async () => {
    const err = await load();
    if (err) throw err; // the shell classifies it (offline, 401, ...)
  });
  // The session list: watched (the sessions module polls it while Home is open), read once now.
  const unwatch = sessionsMod.watch(() => { if (!disposed) paint(); });
  replace(container, loading('Loading…'));
  load().then((err) => { if (err) ctx.report(err); });
  sessionsMod.read(ctx).catch(() => { /* drawn as a line in the panel; the tick reports it */ });
  return () => { disposed = true; unsubscribe(); unwatch(); };
}
