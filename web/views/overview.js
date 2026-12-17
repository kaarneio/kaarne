// SPDX-License-Identifier: AGPL-3.0-or-later
// #/overview, the PERSONAL LANDING of the
// signed-in principal. Every item shows once
// above the fold (Threads and Notifications are the folded full lists); a scope chip
// + a workspace chip on each row; the machine panel is admin only;
// People shows last seen "not recorded"; a fixed quote list is picked by the day.
//
// The page is built in the live kit's own classes (overviewParts.js, style.css
// block OVERVIEW-PAGE). Top to bottom:
//   header, two lines: the greeting, the scope, what waits, the day · the line of the day ·
//   the one-glance strip (Wait for you, Worth a look, Live, Finished today, Going quiet) ·
//   the section buttons ·
//   sections, one column in this order (two stacks from a 1900 px window, as the Configure pages): Needs you · The day · Threads
//   (folded) · Notifications (folded) · Going stale · Workspaces · The machine (admin) · People (admin) · Added and finished (folded) ·
//   Recent activity (folded). Every section is a panel: a header bar, then ONE box whose first row is the tools row (the hint).
// Needs you is the rail panel's list at page width, drawn by overviewNeeds.js from
// attentionStore's snapshot with the rail's own per-browser choices; the page's own derivation (needsFrom, through createAttentionFeed) stays
// for the tiles, the Workspaces table and the header chip.
//
// ONE-POLL RULE: this page starts no feed of its own. It READS what the app already
// polls — sessionStore (sessions), buildJobsStore (the one build-jobs feed: subscribe
// only, no request is made here), boardAttention's createAttentionFeed (the inbox
// threads are a subscription to the one inbox feed, inboxStore.js — no request of
// its own; open questions every 30 s — the same cadence the board runs; its own jobs
// fallback is switched off with setJobs, so there is no second build-jobs poll).
// Everything else is ONE fetch per render. No interval timer is created in this file.
//
// Everything on the page that comes from an agent (titles, messages) goes through
// el()/textContent: nothing here writes markup.
//
// Pure helpers are exported (greeting*, quoteFor, dayGroups, ...) and covered by
// web/landing.test.mjs; runningFigures is covered by
// web/overviewSessionsTile.test.mjs.

import { api, friendlyMessage } from '../api.js';
import { el, replace, notice, fmtCount, fmtAgo, fmtBytes, fmtDuration } from '../dom.js';
import { glance } from '../ui/glance.js';
import { panelPage, PAGE_WIDE_FROM_PX, PAGE_STACKS_MIN_PX } from '../ui/page.js';
import { scopeChip, ALL_SCOPE } from '../ui/scopeChip.js';
import { storedScope } from '../ui/scope.js';
import { bars } from '../ui/chart.js';
import { chip } from '../ui/chips.js';
import { emptyState } from '../ui/states.js';
import { staleItems, isSnoozed, clearSnoozes, staleDaysPref, stampMs, SNOOZE_DAYS } from '../ui/staleness.js';
import { pref, seenMap, readKey, writeKey } from '../ui/prefs.js';
import * as sessionStore from '../sessionStore.js';
import { buildJobsStore } from '../buildJobsStore.js';
import { sessionState } from './sessionTree.js';
import { liveSessions, ownSessions, LIVE_LABEL } from './liveSessions.js'; // the one Live count and its word, shared with the Sessions page tile
import { deriveAttention, createAttentionFeed, KIND_LABEL } from './boardAttention.js';
import { roleCounts } from './boardGlance.js';
import { CHILD_REPORT_SEEN_KEY } from './sessionChildren.js';
import { describeDatabase } from './statusDatabase.js';
import { versionName } from '../buildInfo.js';
import { rhythmStats, dailyAddedFinished, localDayNumber } from './workOverviewData.js';
import { paintSet, mountPage } from './workPagePanels.js';
import { createOverviewNeeds, PANEL_ID, PANEL_TITLE } from './overviewNeeds.js';
import {
  box, noteLine, moreBar, smallButton, smallLink, needRow, stateChip, kChip, staleRow, table, timelineEntry, foldList, dayFold, whenText, clockText, shortDate, splitTitle,
} from './overviewParts.js';

const enc = encodeURIComponent;
const DAY_MS = 86400000;
const MONTHS = ['January', 'February', 'March', 'April', 'May', 'June', 'July', 'August', 'September', 'October', 'November', 'December'];
const MONTHS_SHORT = MONTHS.map((m) => m.slice(0, 3));
const WEEKDAYS = ['Sunday', 'Monday', 'Tuesday', 'Wednesday', 'Thursday', 'Friday', 'Saturday'];
// The board's own stamp of "the user has looked at the build jobs" (views/boardGate.js GATE_SEEN_KEY);
// read-only here, so a failed gate the user already saw does not wait for them again.
const GATE_SEEN_KEY = 'kaarne.orchestratorBoard.gateSeen';
// The rail's seen-state for the notifications feed (views/notificationsTenant.js SEEN_KEY, same format).
const NOTIFICATIONS_SEEN_KEY = 'kaarne.notifications.seen';
const DAY_LIST_LIMIT = 4; // titles listed per category line before "+N more"
const STALE_CAP = 5; // rows of "Going stale" drawn before "show N more" (the drawing: "5 of 19 shown")
const MACHINE_LIVE_MS = 15 * 60000; // a machine seen within this long ago gets the green dot
const DAYS_BACK = 7;
// The two stacks stay side by side down to a page 700 px wide (the kit's default is 820).
const LANDING_NARROW_BELOW_PX = 700;

export const PANEL_ICONS = {
  needs: 'help', day: 'history', stale: 'warning', inbox: 'mail', notifications: 'notifications', machine: 'terminal', people: 'person',
  added: 'clipboard', recent: 'hub', ws: 'folder',
};

// --- the greeting ------------------------------------------------------------------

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

// The one line under the greeting: a short fixed list, picked by the day
// of the year, so the same line stays all day and changes at local midnight.
// later: from the database or a local model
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

// The header chips of the drawing's first line: what waits, and the day (the viewer's own clock).
export function waitText(waiting) {
  return waiting === 0 ? 'nothing waits for you' : `${waiting} wait${waiting === 1 ? 's' : ''} for you`;
}

export function dateChipText(now) {
  const d = new Date(now);
  return `${WEEKDAYS[d.getDay()]} ${d.getDate()} ${MONTHS[d.getMonth()]} · ${String(d.getHours()).padStart(2, '0')}:${String(d.getMinutes()).padStart(2, '0')}`;
}

// What the "Wait for you" tile says it is made of: "7 questions · 6 draft plans · 2 threads".
const NEED_NOUN = {
  'needs-input': ['session needs you', 'sessions need you'], question: ['question', 'questions'], 'draft-plan': ['draft plan', 'draft plans'],
  thread: ['thread', 'threads'], 'failed-job': ['failed job', 'failed jobs'],
};
const NEED_ORDER = Object.keys(NEED_NOUN);
export function needBreakdown(items) {
  const counts = new Map();
  for (const i of items) counts.set(i.kind, (counts.get(i.kind) ?? 0) + 1);
  const rank = (k) => (NEED_ORDER.includes(k) ? NEED_ORDER.indexOf(k) : NEED_ORDER.length);
  return [...counts].sort((a, b) => rank(a[0]) - rank(b[0]))
    .map(([k, n]) => { const w = NEED_NOUN[k] ?? [KIND_LABEL[k] ?? k, KIND_LABEL[k] ?? k]; return `${n} ${n === 1 ? w[0] : w[1]}`; }).join(' · ');
}

// The newest task closed on the viewer's today, as a time stamp in ms (0: none).
export function newestClosedToday(tasks, now = Date.now()) {
  const today = localDayNumber(new Date(now));
  let newest = 0;
  for (const t of tasks ?? []) {
    if (t.status !== 'done' || !t.closed_at || localDayNumber(t.closed_at) !== today) continue;
    newest = Math.max(newest, msOf(t.closed_at));
  }
  return newest;
}

// --- one event shape for the folded "Recent activity" ---------------------------------
// { ts, iconName, title, meta, href }. `ts` missing/null rows are dropped before sort.
// A client-side merge of existing endpoints, no /api/overview aggregate.

function memoryEvents(rows) {
  return rows.map((m) => ({
    ts: m.createdAt, iconName: 'history', title: m.title,
    meta: `${m.scope} memory`, href: '#/search?tab=memories',
  }));
}

function sessionEvents(rows) {
  return rows.map((s) => ({
    ts: s.createdAt, iconName: 'person', title: s.title,
    meta: 'session touched', href: `#/sessions/${enc(s.id)}`,
  }));
}

function planEvents(rows) {
  const events = [];
  for (const p of rows) {
    const href = `#/work/plans/${enc(p.plan_id)}`;
    events.push({ ts: p.created_at, iconName: 'flag', title: p.title, meta: 'plan added', href });
    if (p.updated_at && p.updated_at !== p.created_at) {
      events.push({ ts: p.updated_at, iconName: 'flag', title: p.title, meta: 'plan moved', href });
    }
  }
  return events;
}

function taskEvents(rows) {
  const events = [];
  for (const t of rows) {
    const href = t.plan_id ? `#/work/plans/${enc(t.plan_id)}` : '#/work/tasks';
    events.push({ ts: t.created_at, iconName: 'check', title: t.title, meta: 'task added', href });
    if (t.closed_at) {
      events.push({
        ts: t.closed_at, iconName: 'check', title: t.title,
        meta: t.status === 'cancelled' ? 'task cancelled' : t.status === 'deferred' ? 'task deferred' : 'task done', href,
      });
    }
  }
  return events;
}

function questionEvents(rows) {
  const events = [];
  for (const q of rows) {
    const href = q.plan_id ? `#/work/plans/${enc(q.plan_id)}` : '#/work/questions';
    events.push({ ts: q.created_at, iconName: 'help', title: q.title, meta: 'question posed', href });
    if (q.answered_at) {
      events.push({
        ts: q.answered_at, iconName: 'help', title: q.title,
        meta: q.status === 'withdrawn' ? 'question withdrawn' : 'question ruled', href,
      });
    }
  }
  return events;
}

const FEED_LIMIT = 30;

function buildFeed(sources) {
  return [
    ...memoryEvents(sources.memories),
    ...sessionEvents(sources.sessions),
    ...planEvents(sources.plans),
    ...taskEvents(sources.tasks),
    ...questionEvents(sources.questions),
  ]
    .filter((e) => e.ts)
    .sort((a, b) => (a.ts < b.ts ? 1 : -1))
    .slice(0, FEED_LIMIT);
}

// --- "The day" ---------------------------------------------------------------------

const DAY_CATS = [
  { key: 'finished', one: 'task finished', many: 'tasks finished' },
  { key: 'plans', one: 'plan added', many: 'plans added' },
  { key: 'rulings', one: 'ruling by you', many: 'rulings by you' },
  { key: 'added', one: 'task added', many: 'tasks added' },
  { key: 'memories', one: 'memory written', many: 'memories written' },
];

function dayLabel(dayNumber, today) {
  const delta = today - dayNumber;
  const d = new Date(dayNumber * DAY_MS);
  const date = `${WEEKDAYS[d.getUTCDay()].slice(0, 3)} ${d.getUTCDate()} ${MONTHS_SHORT[d.getUTCMonth()]}`;
  const name = delta === 0 ? 'Today' : delta === 1 ? 'Yesterday' : WEEKDAYS[d.getUTCDay()];
  return { name, date };
}

// dayGroups({tasks, plans, questions, memories, meSlug, now, days}) -> [{ day, name, date, cats }]
// newest day first, grouped by the BROWSER'S local day. A category line is
// { key, count, text, items: [{ title, workspace, href }] }. Today is always listed;
// an older day only when something happened. A ruling is a question this principal
// answered (answered_by === meSlug); a withdrawn question is not a ruling.
export function dayGroups({
  tasks = [], plans = [], questions = [], memories = [], meSlug = null, now = Date.now(), days = DAYS_BACK,
} = {}) {
  const today = localDayNumber(new Date(now));
  const lowest = today - days + 1;
  const byDay = new Map();
  const put = (stamp, key, item) => {
    const n = localDayNumber(stamp);
    if (!Number.isFinite(n) || n < lowest || n > today) return;
    if (!byDay.has(n)) byDay.set(n, {});
    const cats = byDay.get(n);
    (cats[key] ??= []).push({ ...item, at: msOf(stamp) });
  };
  const taskHref = (t) => (t.plan_id ? `#/work/plans/${enc(t.plan_id)}` : '#/work/tasks');
  for (const t of tasks) {
    if (t.status === 'done' && t.closed_at) put(t.closed_at, 'finished', { title: t.title, workspace: t.workspace_id ?? '', href: taskHref(t) });
    put(t.created_at, 'added', { title: t.title, workspace: t.workspace_id ?? '', href: taskHref(t) });
  }
  for (const p of plans) put(p.created_at, 'plans', { title: p.title, workspace: p.workspace_id ?? '', href: `#/work/plans/${enc(p.plan_id)}` });
  for (const q of questions) {
    if (meSlug && q.answered_by === meSlug && q.answered_at && q.status !== 'withdrawn') {
      put(q.answered_at, 'rulings', { title: q.title, workspace: q.workspace_id ?? '', href: q.plan_id ? `#/work/plans/${enc(q.plan_id)}` : '#/work/questions' });
    }
  }
  for (const m of memories) put(m.createdAt, 'memories', { title: m.title, workspace: m.workspace ?? '', href: '#/search?tab=memories' });

  if (!byDay.has(today)) byDay.set(today, {});
  return [...byDay.keys()].sort((a, b) => b - a).map((n) => {
    const cats = byDay.get(n);
    return {
      day: n,
      ...dayLabel(n, today),
      cats: DAY_CATS.filter((c) => cats[c.key]?.length).map((c) => ({
        key: c.key, count: cats[c.key].length, text: `${cats[c.key].length} ${cats[c.key].length === 1 ? c.one : c.many}`, items: cats[c.key],
      })),
    };
  });
}

// Rulings per principal in the last 7 local days (the People panel).
export function rulingsThisWeek(questions, slug, now = Date.now()) {
  const today = localDayNumber(new Date(now));
  let n = 0;
  for (const q of questions ?? []) {
    if (q.answered_by !== slug || !q.answered_at || q.status === 'withdrawn') continue;
    const day = localDayNumber(q.answered_at);
    if (Number.isFinite(day) && day <= today && day > today - DAYS_BACK) n += 1;
  }
  return n;
}

// --- running sessions ------------------------------------------------

// The "Live" tile is the LIVE AGENT SESSIONS, counted from the same shared feed
// (sessionStore.js: one poll, many readers; this tile only subscribes, it never polls) by the one function the Sessions page tile
// calls too (liveSessions.js): needs you + active + idle, quick chats left out, a rotated lineage once. Stored sittings (memory
// kind session) keep their own page, #/sessions. The tile links to the Orchestrator page.
export function runningFigures(rowsIn) {
  const live = liveSessions(rowsIn);
  return { running: live.length, needsYou: live.filter((r) => sessionState(r) === 'needs-you').length, total: ownSessions(rowsIn).length };
}

// The detail line names the live sessions by role ("10 Ask AI · 8 Verifier · 2 no role"), the board glance's own count
// (boardGlance.js roleCounts), over the same rows runningFigures() counts.
export function runningRoles(rowsIn) {
  return roleCounts(liveSessions(rowsIn)).map(({ role, n }) => `${n} ${role || 'no role'}`);
}

// --- the rail's notifications, as the page reads them ----------------------------------
// Same item shape and seen-state as views/notificationsTenant.js (not importable: it
// registers into the right rail on load).

const notifKey = (item) => `${item.kind}:${item.id}`;

function notifSeen() {
  try { return JSON.parse(readKey(NOTIFICATIONS_SEEN_KEY) ?? '{}'); } catch { return {}; }
}

function notifUnread(items) {
  const seen = notifSeen();
  return items.filter((i) => !seen[notifKey(i)]).length;
}

function markNotifSeen(item) {
  const seen = notifSeen();
  seen[notifKey(item)] = item.createdAt;
  try { writeKey(NOTIFICATIONS_SEEN_KEY, JSON.stringify(seen)); } catch { /* the seen mark just does not stick */ }
}

function notifHref(item) {
  if (item.kind === 'plan') return `#/work/plans/${enc(item.id)}`;
  if (item.kind === 'notify') return `#/orchestrator/${enc(item.sessionId)}`;
  return item.planId ? `#/work/plans/${enc(item.planId)}` : '#/work/questions';
}

const NOTIF_KIND = { plan: 'draft plan', watch: 'watch fired', notify: 'needs you' };

// --- the needs list ------------------------------------------------------------------

function msOf(stamp) {
  const v = stampMs(stamp);
  return Number.isNaN(v) ? 0 : v;
}

const clip = (text, n = 110) => {
  const s = String(text ?? '').replace(/\s+/g, ' ').trim();
  return s.length > n ? `${s.slice(0, n - 1)}…` : s;
};

// needsFrom({ rows, jobs, threads, questions, plans, ... }) -> { items, lookRest }
// The to-do list: everything that waits for a human, every item ONCE —
// boardAttention's `needs` (sessions asking, open questions, unread threads) plus
// the failed gates of its `look` tier plus draft plans waiting for a yes. What is
// left of `look` (stuck, unacked, killed, new report) is `lookRest`: only a count
// here (the "Worth a look" tile), listed on the Orchestrator board.
export function needsFrom({
  rows = [], jobs = [], threads = [], questions = [], plans = [], reportSeen = {}, jobsSeenAt = null, planTitles = {}, now = Date.now(),
} = {}) {
  const result = deriveAttention({ rows, jobs, threads, questions, reportSeen, jobsSeenAt, planTitles, now });
  const rowById = new Map(rows.map((r) => [r.sessionId, r]));
  const threadById = new Map(threads.map((t) => [t.threadId, t]));
  const planById = new Map(plans.map((p) => [p.plan_id, p]));
  const openQuestions = questions.filter((q) => q?.status === 'open');
  const workspaceOf = (item) => {
    if (item.kind === 'thread') return threadById.get(item.open?.thread)?.workspaceSlug ?? '';
    if (item.kind === 'question') {
      const q = openQuestions.find((x) => (x.updated_at ?? x.created_at) === item.at && (x.plan_id ?? null) === (item.planId ?? null));
      return q?.workspace_id ?? planById.get(item.planId)?.workspace_id ?? '';
    }
    if (item.sessionId) return rowById.get(item.sessionId)?.workspaceSlug ?? '';
    return '';
  };
  const items = [
    ...result.needs,
    ...result.look.filter((i) => i.kind === 'failed-job'),
  ].map((i) => ({ ...i, workspace: workspaceOf(i) }));
  for (const p of plans) {
    if (p.status !== 'draft') continue;
    const total = p.task_counts?.total ?? 0;
    items.push({
      kind: 'draft-plan', tone: 'warning', title: clip(p.title) || p.plan_id,
      who: `${total} task${total === 1 ? '' : 's'}`, at: p.created_at, href: `#/work/plans/${enc(p.plan_id)}`, planId: p.plan_id, workspace: p.workspace_id ?? '',
    });
  }
  items.sort((a, b) => msOf(b.at) - msOf(a.at));
  return { items, lookRest: result.look.filter((i) => i.kind !== 'failed-job') };
}

// The scope chip of the Needs you header says the scope the list is cut to (attentionStore reads the stored scope):
// 'All workspaces', one workspace, or one repo of it. The panels the page derives itself stay on ALL_SCOPE (panelScope()).
export function listScope(s) {
  if (s?.kind === 'workspace') return { kind: 'workspace', label: s.ws };
  if (s?.kind === 'repo') return { kind: 'repo', label: `${s.ws} / ${s.repo}` };
  return ALL_SCOPE;
}

// --- row drawing -----------------------------------------------------------------------

function wsChip(slug, labels) {
  if (!slug) return null;
  const c = chip(labels.get(slug) ?? slug, { tone: 'neutral', dot: false, title: slug });
  c.classList.add('landing-ws');
  return c;
}

// --- the machine ---------------------------------------------------------------------

function pluralize(n, one, many = `${one}s`) { return `${fmtCount(n)} ${n === 1 ? one : many}`; }

export function programText(status) {
  const v = status?.version ?? {};
  return [
    `kaarne ${versionName(v) ?? '—'}`,
    v.commit ? `commit ${v.commit}${v.dirty ? ' (dirty)' : ''}` : null,
    status?.uptimeSeconds != null ? `running ${fmtDuration(status.uptimeSeconds)}` : null,
    status?.pid != null ? `pid ${status.pid}` : null,
    status?.bind ? `serving at ${status.bind}` : null,
  ].filter(Boolean).join(' · ');
}

function databaseText(status) {
  const d = status?.database;
  if (!d) return 'not available';
  const v = status?.version ?? {};
  // Read by type: SQLite keeps size / pages / journal mode; a server backend shows size and the engine.
  return [
    ...describeDatabase(status).overviewParts,
    v.schema != null ? `schema ${v.schema}` : null,
    v.migrationsPending ? 'migrations pending' : 'no migration pending',
  ].filter(Boolean).join(' · ');
}

function rowsText(status) {
  const r = status?.rowCounts;
  if (!r) return 'not available';
  const parts = [];
  const add = (n, one, many) => { if (n != null) parts.push(pluralize(n, one, many)); };
  add(r.repo, 'repo');
  add(r.file, 'file');
  add(r.symbol_current, 'symbol');
  add(r.edge_current, 'edge');
  add(r.memory, 'memory', 'memories');
  add(r.workspace, 'workspace');
  add(r.principal, 'person', 'people');
  return parts.join(' · ');
}

function embeddingText(status) {
  const e = status?.embedding;
  if (!e) return 'not available';
  if (!e.configured) return 'off';
  return ['on', e.model ?? null, e.dimensions ? `${e.dimensions} dimensions` : null, e.baseUrl ?? null].filter(Boolean).join(' · ');
}

function indexingText(jobs) {
  if (!Array.isArray(jobs)) return 'not available';
  if (!jobs.length) return 'nothing';
  return jobs.map((j) => `${j.kind ?? 'job'}${j.repo ? ` on ${j.repo}` : ''}${j.progress != null ? ` · ${Math.round(j.progress * 100)}%` : ''}`).join(' · ');
}

// The test gate: the live job (running, else the head of the queue) of the shared
// build-jobs feed; with none running, the newest finished test run.
export function gateText(jobs) {
  const list = (Array.isArray(jobs) ? jobs : []).filter((j) => j?.action === 'test' || j?.action === 'all');
  const live = list.find((j) => j.status === 'running') ?? list.find((j) => j.status === 'queued');
  if (live) {
    const parts = [live.status];
    if (live.phase) {
      parts.push(live.casesTotal ? `${live.phase} ${fmtCount(live.casesDone ?? 0)} of ${fmtCount(live.casesTotal)} cases` : live.phase);
    }
    if (live.phaseEtaSec != null && live.status === 'running') parts.push(`about ${Math.max(1, Math.round(live.phaseEtaSec / 60))} min left`);
    if (live.headSha) parts.push(`head ${live.headSha}`);
    if (live.runner) parts.push(`runner ${live.runner}`);
    return parts.join(' · ');
  }
  const last = list.find((j) => j.finishedAt);
  if (!last) return 'idle · no run on record';
  return `idle · last run ${last.verdict ?? last.status} ${fmtAgo(last.finishedAt)}`;
}

// One line per registered machine with its status dot (mock 83-8 landing C): green when it was seen within
// MACHINE_LIVE_MS of the page's clock, grey when it was seen longer ago or never.
export function machineTone(runner, now = Date.now()) {
  const seen = runner?.lastSeenAt ? msOf(runner.lastSeenAt) : 0;
  return seen && now - seen <= MACHINE_LIVE_MS ? 'good' : 'neutral';
}

function machinesNode(runners, now) {
  if (!Array.isArray(runners)) return 'not available';
  const live = runners.filter((r) => !r.revokedAt);
  if (!live.length) return 'none registered';
  return el('ul', { class: 'landing-machines' }, live.map((r) => {
    const text = r.lastSeenAt ? `seen ${fmtAgo(r.lastSeenAt)}` : 'never seen';
    return el('li', { class: 'landing-machine', 'data-machine': r.runnerId ?? r.label },
      el('span', { class: 'landing-machine-dot', 'data-tone': machineTone(r, now), role: 'img', title: text, 'aria-label': text }),
      el('b', {}, r.label), el('span', { class: 'muted' }, ` (${text})`));
  }));
}

// The machine panel's header badge, as the mock's green "ok": the status route answered and no migration waits.
export function machineBadge(status) {
  if (!status) return { tone: 'neutral', label: 'unavailable' };
  if (status.version?.migrationsPending) return { tone: 'warning', label: 'migration pending' };
  return { tone: 'good', label: 'ok' };
}

function foldersText(worktrees) {
  const rows = Array.isArray(worktrees?.worktrees) ? worktrees.worktrees : null;
  if (!rows) return 'not available';
  const bytes = rows.reduce((n, w) => n + (Number(w.diskBytes) || 0), 0);
  return `${pluralize(rows.length, 'checkout')} · ${fmtBytes(bytes)} on disk`;
}

function deniedText(status) {
  const n = status?.denied?.lastMinute;
  return n == null ? 'not available' : `${pluralize(n, 'request')} this minute`;
}

// --- people ----------------------------------------------------------------------------

function roleOf(p) {
  if (p.isAdmin) return 'admin';
  const ms = p.memberships ?? [];
  return ms.length && ms.every((m) => !m.canWrite) ? 'read only' : 'member';
}

// --- the page ----------------------------------------------------------------------------

export async function render(container, ctx) {
  const clock = typeof ctx.now === 'function' ? ctx.now : Date.now;
  const now = clock();
  const me = ctx.state?.me ?? await api.get('/api/me').catch(() => null);
  const slug = me?.slug ?? '';
  const label = me?.label || slug || 'there';
  const isAdmin = Boolean(me?.isAdmin);
  const workspaces = Array.isArray(me?.workspaces) ? me.workspaces : [];
  const labels = new Map(workspaces.map((w) => [w.slug, w.label ?? w.slug]));

  const admin = isAdmin
    ? Promise.all([
      api.get('/api/status').catch(() => null),
      api.get('/api/runners').catch(() => null),
      api.get('/api/principals').catch(() => null),
      api.get('/api/jobs').catch(() => null),
      api.get('/api/agent-sessions/worktrees').catch(() => null),
    ])
    : Promise.resolve([null, null, null, null, null]);
  const [memories, sessionMemories, plans, tasks, questions, notifRes, freshness, adminData] = await Promise.all([
    api.get('/api/memories').catch(() => []),
    api.get('/api/memories?kind=session').catch(() => []),
    api.get('/api/work/plans').catch(() => []),
    api.get('/api/work/tasks').catch(() => []),
    api.get('/api/work/questions').catch(() => []),
    api.get('/api/workspaces/all/notifications').catch(() => null),
    Promise.all(workspaces.map((w) => api.get(`/api/freshness?workspace=${enc(w.slug)}`).catch(() => null))),
    admin,
  ]);
  const [status, runners, principals, indexJobs, worktrees] = adminData;
  const notifications = Array.isArray(notifRes?.notifications) ? notifRes.notifications : [];
  const freshBySlug = new Map(workspaces.map((w, i) => [w.slug, freshness[i]]));
  const planTitles = Object.fromEntries(plans.map((p) => [p.plan_id, p.title]));

  // --- live inputs: all shared feeds ---------------------------------------------------
  const live = { rows: [], jobs: [] };
  const feed = createAttentionFeed({ api, getMe: () => me, onChange: () => repaintLive() });
  feed.state.questions = questions.filter((q) => q.status === 'open');
  feed.state.planTitles = planTitles;

  const rhythm = () => rhythmStats(tasks, now);
  const staleData = { tasks, plans, questions };
  const staleThreshold = staleDaysPref.get();
  const staleNow = () => staleItems(staleData, { days: staleThreshold, now }).filter((it) => !isSnoozed(localStorage, it, now));

  function attention() {
    const rows = live.rows.filter((r) => !r.isQuick && !r.stale);
    return needsFrom({
      rows, jobs: live.jobs, threads: feed.state.threads, questions: feed.state.questions, plans,
      reportSeen: seenMap(CHILD_REPORT_SEEN_KEY).load(), jobsSeenAt: pref(GATE_SEEN_KEY).get() ?? null,
      planTitles: feed.state.planTitles, now,
    });
  }

  const paints = paintSet();
  // The panels' own header chip: the one chip builder, the all-workspaces scope.
  const panelScope = () => scopeChip(ALL_SCOPE);
  const asWsChip = (slug) => wsChip(slug, labels);
  const days = (n) => `${n} day${n === 1 ? '' : 's'}`;

  // --- the one-glance strip (five tiles) --------------------------------------
  // "Wait for you" takes its tile over (warn) while something waits; "Finished today" is the rhythm tile that stayed (the week and the
  // streak became the chip of The day). A tile that ends in an arrow acts: → opens the page, ↓ opens the section below and goes to it.
  const glanceHost = el('div', { class: 'landing-glance' });
  const fig = {
    wait: { n: 0, detail: 'nothing is waiting' },
    look: { n: 0, detail: 'nothing else on the board' },
    run: { n: 0, detail: '' },
    today: { n: 0, detail: '' },
    quiet: { n: 0, detail: '' },
  };
  function showSection(id) {
    page.layout.set(id, 'expanded');
    page.element.querySelector(`section.panel[data-panel-id="${id}"]`)?.scrollIntoView?.({ block: 'start' });
  }
  function paintGlance() {
    replace(glanceHost, glance([
      { key: 'wait', label: 'Wait for you', value: fmtCount(fig.wait.n), detail: fig.wait.detail, tone: fig.wait.n ? 'warn' : '', onClick: fig.wait.n ? () => showSection(PANEL_ID) : null },
      { key: 'look', label: 'Worth a look', value: fmtCount(fig.look.n), detail: `${fig.look.detail} →`, href: '#/orchestrator' },
      { key: 'running', label: LIVE_LABEL, value: fmtCount(fig.run.n), detail: `${fig.run.detail} →`, href: '#/orchestrator' },
      { key: 'today', label: 'Finished today', value: fmtCount(fig.today.n), of: fig.today.n === 1 ? 'task' : 'tasks', detail: fig.today.detail, onClick: () => showSection('day') },
      { key: 'quiet', label: 'Going quiet', value: fmtCount(fig.quiet.n), detail: fig.quiet.detail, onClick: () => showSection('stale') },
    ], { label: 'At a glance' }));
  }

  function paintStatic() {
    const r = rhythm();
    fig.today.n = r.today;
    const newest = newestClosedToday(tasks, now);
    fig.today.detail = `closed since midnight, your time${newest ? ` · newest ${whenText(newest, now)}` : ''} ↓`;
    const stale = staleNow();
    fig.quiet.n = stale.length;
    const mix = ['plan', 'task', 'question'].map((k) => [k, stale.filter((i) => i.kind === k).length]).filter(([, n]) => n)
      .map(([k, n]) => `${n} ${k}${n === 1 ? '' : 's'}`).join(', ');
    fig.quiet.detail = `untouched for ${days(staleThreshold)} or more${mix ? ` · ${mix}` : ''} ↓`;
    paintGlance();
  }

  // --- panels ---------------------------------------------------------------------------
  // The Needs you section is the rail panel's list at page width (overviewNeeds.js): it draws itself into its panel body.
  // ctx.needsDeps is the test's seam (its own store and questions store, as ctx.now is its clock): the app passes nothing.
  // Each row names its workspace (the chip the page's other lists draw), the header says the scope.
  const needsScopeSlot = el('span', { class: 'needs-scope' });
  let needsScopeLabel = null;
  const needs = createOverviewNeeds({ workspaceChip: asWsChip, ...(ctx.needsDeps ?? {}), onView: (v) => paintNeedsHeader(v) });

  // The day: a day is a fold, its entries a timeline (a ruling is a line of its own, the rest of a kind is folded under its
  // newest). Today and yesterday start open.
  const DAY_TONE = { finished: 'merge', rulings: 'rule', plans: 'state', added: 'state', memories: 'ghost' };
  const DAYS_OPEN = 2;
  function dayEntry(c, it, kind, kindClass, fold) {
    return timelineEntry({ tone: DAY_TONE[c.key] ?? '', when: clockText(it.at), kind, kindClass, head: it.title, href: it.href, fold, ws: it.workspace ? asWsChip(it.workspace) : null });
  }
  function dayNode(g, open) {
    const summary = `${g.date} · ${g.cats.length ? g.cats.map((c) => c.text).join(' · ') : 'nothing recorded yet'}`;
    const entries = [];
    for (const c of g.cats) {
      const items = [...c.items].sort((a, b) => b.at - a.at);
      if (c.key === 'rulings') {
        for (const it of items) entries.push(dayEntry(c, it, 'ruling by you', 'k-ruling', null));
      } else {
        entries.push(dayEntry(c, items[0], c.text, '', foldList(items.slice(1).map((it) => ({ when: clockText(it.at), text: it.title })))));
      }
    }
    return dayFold({ day: g.day, name: g.name, summary, open, entries });
  }

  function paintDay(body) {
    const groups = dayGroups({ tasks, plans, questions, memories, meSlug: slug, now });
    const r = rhythm();
    replace(body, box('the last 7 days, newest first · a day is your calendar day',
      [kChip(`${fmtCount(r.last7)} tasks in 7 days · streak ${days(r.streak)}`)],
      el('div', { class: 'ovm-days' }, groups.map((g, i) => dayNode(g, i < DAYS_OPEN)))));
  }

  // "Added and finished" and "Recent activity" are panels of their own in the right stack (mock 83-8 landing C),
  // collapsed to start with: a collapsed panel draws nothing until it is first opened, so neither is above the fold
  // (a question listed under Needs is not listed twice).
  const added14 = dailyAddedFinished(tasks, { now, days: 14 });
  function paintAdded(body) {
    const d = added14;
    replace(body, box('tasks per day, the last 14 days · a day is your calendar day', [],
      bars({
        series: [{ label: 'Added', values: d.added, tone: 'cat1' }, { label: 'Finished', values: d.finished, tone: 'done' }],
        labels: d.labels, label: 'Tasks added and finished per day', period: 'in the last 14 days',
      }),
      noteLine('ⓘ', `14 days: ${pluralize(d.totals.added, 'task')} added, ${d.totals.finished} finished. Hover a bar for its day.`)));
  }

  const RECENT_TONE = (meta) => (/ruled|ruling/.test(meta) ? 'rule' : /done/.test(meta) ? 'merge' : /memory/.test(meta) ? 'ghost' : '');
  const feedRows = buildFeed({ memories, sessions: sessionMemories, plans, tasks, questions });
  function paintRecent(body) {
    replace(body, box('the 30 newest across plans, tasks, questions, memories and sittings', [],
      feedRows.length
        ? el('ul', { class: 'ppr-tl ovm-recent' }, feedRows.map((e) => timelineEntry({
          tone: RECENT_TONE(e.meta), when: whenText(msOf(e.ts), now), kind: e.meta, head: e.title, href: e.href,
        })))
        : el('p', { class: 'muted' }, 'Nothing recorded yet.')));
  }

  // --- Going stale: rows of age | title | kind · state | last touched; a row opens into its card (the facts, Ask AI, Snooze) -------------
  let showAllStale = false;
  const staleById = {
    task: new Map(tasks.map((t) => [String(t.task_id), t])),
    plan: new Map(plans.map((p) => [String(p.plan_id), p])),
    question: new Map(questions.map((q) => [String(q.question_id), q])),
  };
  function staleDetail(item) {
    const row = staleById[item.kind]?.get(item.id);
    if (!row) return '';
    if (item.kind === 'plan') {
      const c = row.task_counts ?? {};
      return `${c.done ?? 0} of ${c.total ?? 0} done · ${row.status === 'active' ? 'still active' : row.status}`;
    }
    if (item.kind === 'task') return [String(row.status ?? '').replace('_', ' '), planTitles[row.plan_id] ?? null].filter(Boolean).join(' · ');
    return 'open question';
  }
  async function askStale(mention, errorSlot, opts) {
    try {
      const { askAI } = await import('./quickChat.js');
      await askAI(mention, errorSlot, opts);
    } catch (e) {
      if (errorSlot) replace(errorSlot, notice('critical', friendlyMessage(e)));
    }
  }
  function paintStale(body) {
    body.classList.add('landing-stale');
    const storage = ctx.storage ?? localStorage;
    const items = staleItems(staleData, { days: staleThreshold, now });
    const visible = items.filter((it) => !isSnoozed(storage, it, now));
    const snoozed = items.length - visible.length;
    const shown = showAllStale ? visible : visible.slice(0, STALE_CAP);
    const rows = shown.map((it) => staleRow(it, {
      detail: staleDetail(it), touchedMs: msOf(staleById[it.kind]?.get(it.id)?.updated_at) || NaN, now, storage,
      onAsk: ctx.onAsk ?? askStale, onSnoozed: () => paints.repaint('stale'), wsChip: it.workspace ? asWsChip(it.workspace) : null,
    }).element);
    const more = visible.length > STALE_CAP
      ? moreBar(smallButton(showAllStale ? 'show fewer' : `show ${visible.length - STALE_CAP} more`, () => { showAllStale = !showAllStale; paints.repaint('stale'); }, { class: 'ppr-btn stale-more-btn', 'aria-expanded': String(showAllStale) }),
        `${shown.length} of ${visible.length} shown · the list in its two groups is on `, el('a', { href: '#/work' }, 'Work'))
      : null;
    replace(body, box(`nothing touched for ${days(staleThreshold)} or more · oldest first · for people only`, [],
      visible.length ? el('div', { class: 'ovm-list' }, rows) : emptyState({ icon: 'check', text: `Nothing older than ${days(staleThreshold)} — nice.` }),
      more,
      snoozed
        ? el('div', { class: 'ovm-note stale-snoozed-note' }, el('span', { class: 'ovm-note-g', 'aria-hidden': 'true' }, 'ⓘ'),
          el('span', {}, `${snoozed} snoozed for ${SNOOZE_DAYS} days (this browser only) · `, smallButton('Show again', () => { clearSnoozes(storage); paints.repaint('stale'); })))
        : null));
  }

  function inboxCounts() {
    const threads = feed.state.threads;
    const unread = threads.reduce((n, t) => n + (t.unreadCount || 0), 0);
    return {
      unread,
      unreadThreads: threads.filter((t) => t.unreadCount > 0).length,
      open: threads.filter((t) => t.state === 'open').length,
      resolved: threads.filter((t) => t.state !== 'open').length,
      total: threads.length,
    };
  }

  function paintInbox(body) {
    const threads = [...feed.state.threads].sort((a, b) => ((b.unreadCount > 0) - (a.unreadCount > 0))
      || (msOf(b.lastActivityAt) - msOf(a.lastActivityAt)));
    const c = inboxCounts();
    replace(body, box(`${c.unread} unread · ${c.resolved} resolved · the whole list, the unread ones are also above`,
      [smallLink('Open the Threads page', '#/inbox')],
      threads.length
        ? threads.map((t) => {
          const text = clip(t.lastMessageText) || 'Message thread';
          const resolved = t.state !== 'open';
          const unread = t.unreadCount > 0;
          return needRow({
            title: t.senderRole || 'Thread', rest: ` — ${text}`, line: t.senderTitle || '', kind: 'thread',
            cell: unread ? stateChip(`${t.unreadCount} unread`, { tone: 'warn', dot: true }) : stateChip(resolved ? 'resolved' : 'open'),
            when: whenText(msOf(t.lastActivityAt), now), href: `#/inbox/${enc(t.threadId)}`, state: unread ? 'blocked' : resolved ? 'done' : '',
            unread, wsChip: t.workspaceSlug ? asWsChip(t.workspaceSlug) : null,
          });
        })
        : emptyState({ icon: 'mail', text: 'No messages yet — an agent’s message(to="user", …) lands here.' })));
  }

  // Notifications: the new ones first; the seen ones stay behind "show N seen" (the seen mark is this browser's).
  let showSeenNotifs = false;
  function paintNotifications(body) {
    const seen = notifSeen();
    const fresh = notifications.filter((n) => !seen[notifKey(n)]);
    const old = notifications.filter((n) => seen[notifKey(n)]);
    const list = showSeenNotifs ? [...fresh, ...old] : fresh;
    const row = (n) => {
      const unread = !seen[notifKey(n)];
      const { name, rest } = splitTitle(clip(n.title) || '(untitled)');
      return needRow({
        title: name, rest, line: unread ? 'new' : '', kind: n.kind, cell: n.kind === 'plan' ? stateChip(NOTIF_KIND.plan, { dot: 'warn' }) : stateChip(NOTIF_KIND[n.kind] ?? 'question', { tone: 'warn', dot: true }),
        when: whenText(msOf(n.createdAt), now), href: notifHref(n), state: unread ? 'blocked' : '', unread, notify: true,
        wsChip: n.workspaceSlug ? asWsChip(n.workspaceSlug) : null,
        onClick: () => { markNotifSeen(n); repaintNotifications(); },
      });
    };
    replace(body, box('derived from open questions and draft plans · “seen” is kept in this browser only',
      [fresh.length ? kChip(`${fresh.length} new`, { tone: 'warn', dot: true }) : null],
      list.length ? list.map(row) : emptyState({ icon: 'check', text: notifications.length ? 'Nothing new.' : 'No open questions or draft plans right now.' }),
      old.length
        ? moreBar(smallButton(showSeenNotifs ? 'hide seen' : `show ${old.length} seen`, () => { showSeenNotifs = !showSeenNotifs; paints.repaint('notifications'); }),
          `${list.length} of ${notifications.length} shown · new first`)
        : null));
  }

  // --- The machine, People, Workspaces: tables (the drawing's k-table) -----------------------------------------------------------
  const machineBody = { gate: null };
  function paintMachine(body) {
    machineBody.gate = el('span', { class: 'landing-gate' }, gateText(live.jobs));
    const line = (label, node) => ({ cells: [{ text: label, cls: 'sub' }, { node, cls: 'nm' }] });
    replace(body, box('admin only · program, database, test gate', [smallLink('Server status', '#/status', '#/status')],
      table({
        label: 'The machine',
        rows: [
          line('Program', status ? programText(status) : 'not available'),
          line('Database', databaseText(status)),
          line('Rows', rowsText(status)),
          line('Embeddings', embeddingText(status)),
          line('Indexing now', el('span', {}, indexingText(indexJobs), ' ', el('a', { class: 'jobs-page-link', href: '#/jobs' }, 'Jobs →'))),
          line('Test gate', machineBody.gate),
          line('Machines', machinesNode(runners, now)),
          line('Work folders', foldersText(worktrees)),
          line('Turned away', deniedText(status)),
        ],
      }),
      noteLine('ⓘ', 'CPU, memory and disk are not drawn: the server does not record them.')));
  }

  const peopleRows = () => (Array.isArray(principals) ? principals : []).filter((p) => !p.revokedAt);
  function paintPeople(body) {
    const rows = peopleRows();
    replace(body, box('admin only · rulings are counted from the questions each person answered', [],
      rows.length
        ? table({
          label: 'People',
          head: [{ text: 'Person' }, { text: 'Role' }, { text: 'Workspaces', opt: true }, { text: 'Rulings, 7 days', num: true }, { text: 'Last seen' }],
          rows: rows.map((p) => ({
            attrs: { class: 'landing-person', 'data-slug': p.slug },
            cells: [
              { node: el('b', { class: 'landing-person-name' }, p.label ?? p.slug) },
              { node: kChip(roleOf(p)) },
              { text: (p.memberships ?? []).map((m) => labels.get(m.workspace) ?? m.workspace).join(', ') || 'no workspace', cls: 'nm sub opt' },
              { text: String(rulingsThisWeek(questions, p.slug, now)), cls: 'num' },
              { text: 'not recorded', cls: 'sub landing-lastseen' },
            ],
          })),
        })
        : emptyState({ icon: 'person', text: 'People are not available.' }),
      noteLine('ⓘ', `${rows.length === 1 ? 'One person' : `${rows.length} people`} on this server. The server does not record when someone was last here.`)));
  }

  // Workspaces: what waits, what runs and how fresh the index is, per workspace (the strip of cards the page had, now the drawing's table).
  const wsData = { items: [], rows: [] };
  function wsFigures() {
    return workspaces.map((w) => {
      const wait = wsData.items.filter((i) => i.workspace === w.slug).length;
      const sessions = runningFigures(wsData.rows.filter((r) => r.workspaceSlug === w.slug)).running;
      const active = plans.filter((p) => p.workspace_id === w.slug && p.status === 'active').length;
      const t = freshBySlug.get(w.slug)?.totals;
      const behind = t ? (t.changedCount ?? 0) + (t.missingCount ?? 0) : null;
      const index = behind == null ? 'index unknown' : behind === 0 ? 'index fresh' : `${pluralize(behind, 'file')} behind`;
      return { w, wait, sessions, active, behind, index, tone: behind == null ? 'neutral' : behind === 0 ? 'good' : 'warning' };
    });
  }
  function paintWorkspaces(body) {
    const figs = wsFigures();
    replace(body, box('what waits, what runs and how fresh the index is, per workspace', [],
      figs.length
        ? table({
          label: 'Workspaces',
          head: [{ text: 'Workspace' }, { text: 'Wait', num: true }, { text: 'Sessions', num: true }, { text: 'Active plans', num: true, opt: true }, { text: 'Index' }],
          rows: figs.map((f) => ({
            href: `#/workspaces/${enc(f.w.slug)}`, attrs: { 'data-workspace': f.w.slug, 'data-state': f.wait > 0 ? 'needs-you' : f.sessions > 0 ? 'working' : 'idle' },
            cells: [
              { node: el('a', { class: 'ovm-wsname', href: `#/workspaces/${enc(f.w.slug)}` }, el('b', {}, f.w.label ?? f.w.slug)), cls: 'nm' },
              { node: f.wait > 0 ? kChip(String(f.wait), { tone: 'warn' }) : String(f.wait), cls: 'num' },
              { text: String(f.sessions), cls: 'num' },
              { text: String(f.active), cls: 'num opt' },
              { node: el('span', { class: 'landing-wscard-index' }, el('span', { class: 'ovm-dot landing-wscard-dot', 'data-tone': f.tone, role: 'img', title: f.index, 'aria-label': f.index }), f.index) },
            ],
          })),
        })
        : emptyState({ icon: 'hub', text: 'No workspace yet.' })));
  }

  const panels = [
    paints.def(PANEL_ID, PANEL_TITLE, (body) => needs.paint(body), { icon: PANEL_ICONS.needs, actions: needsScopeSlot }),
    paints.def('day', 'The day', paintDay, { icon: PANEL_ICONS.day, actions: panelScope() }),
    paints.def('inbox', 'Threads', paintInbox, { icon: PANEL_ICONS.inbox }),
    paints.def('notifications', 'Notifications', paintNotifications, { icon: PANEL_ICONS.notifications }),
    paints.def('stale', 'Going stale', paintStale, { icon: PANEL_ICONS.stale, actions: panelScope() }),
    paints.def('ws', 'Workspaces', paintWorkspaces, { icon: PANEL_ICONS.ws }),
  ];
  if (isAdmin) {
    panels.push(
      paints.def('machine', 'The machine', paintMachine, { icon: PANEL_ICONS.machine }),
      paints.def('people', 'People', paintPeople, { icon: PANEL_ICONS.people }));
  }
  panels.push(
    paints.def('added', 'Added and finished', paintAdded, { icon: PANEL_ICONS.added, actions: panelScope() }),
    paints.def('recent', 'Recent activity', paintRecent, { icon: PANEL_ICONS.recent }));

  const quote = quoteFor(now);
  const page = panelPage({
    ctx,
    key: 'overview',
    header: { crumbs: [{ label: 'Overview' }], title: greetingText(now, label), sub: `“${quote.text}” — ${quote.by}` },
    panels,
    defaults: { inbox: 'collapsed', notifications: 'collapsed', added: 'collapsed', recent: 'collapsed' },
    // The drawing's packing (its .k-layout): ONE column in the panels' own order — Needs you, The day, Threads, Notifications, then
    // Going stale, Workspaces, The machine, People, Added and finished, Recent activity — until the window is 1900 px wide and the page 1200;
    // from there a main stack (the first four) and a side stack, 1.35 : 1 (the Configure pages' rule, ui-stacks-main-side).
    columns: { detail: ['stale', 'ws', 'machine', 'people', 'added', 'recent'], from: PAGE_WIDE_FROM_PX, minWidth: PAGE_STACKS_MIN_PX },
    narrowBelow: LANDING_NARROW_BELOW_PX,
    v2: true,
  });
  page.element.classList.add('landing', 'ui-stacks-main-side');
  // The header's first line: the greeting, the scope, what waits, the day (the kit's chip row); its second line is the line of the day.
  const titleRow = page.element.querySelector('.page-title-row');
  const waitChipSlot = el('span', { class: 'ovm-wait-slot' });
  const dateChip = kChip(dateChipText(now), { title: 'now, your time' });
  dateChip.classList.add('landing-date');
  titleRow.append(waitChipSlot, dateChip);
  page.element.querySelector('.page-sub').classList.add('landing-quote');
  const bar = page.element.querySelector('.ui-panel-page-bar');
  page.element.insertBefore(glanceHost, bar);

  // The Needs you header: the summary follows the filters ("18 wait for you · 64 do not"); the number sits on the toolbar's button
  // only (no count badge beside the title; the style hides the header's own slot).
  function paintNeedsHeader(v) {
    const scope = listScope(ctx.needsScope ? ctx.needsScope() : storedScope());
    if (scope.label !== needsScopeLabel) { needsScopeLabel = scope.label; replace(needsScopeSlot, scopeChip(scope)); }
    page.setSummary(PANEL_ID, needs.summary());
    page.setBadge(PANEL_ID, v.badge ? { tone: 'warning', count: v.badge, label: 'waiting' } : null);
  }

  page.setSummary('day', 'last 7 days, newest first');
  page.setSummary('stale', `untouched for ${days(staleThreshold)} or more`);
  page.setSummary('added', `14 days: ${pluralize(added14.totals.added, 'task')} added, ${added14.totals.finished} finished`);
  page.setSummary('recent', `${feedRows.length} newest across plans, tasks, questions, memories and sessions`);
  if (isAdmin) {
    page.setBadge('machine', machineBadge(status));
    page.setSummary('machine', `${machineBadge(status).label} · ${programText(status).split(' · ').slice(0, 3).join(' · ')}`);
    page.setSummary('people', `${pluralize(peopleRows().length, 'person', 'people')} · ${pluralize(peopleRows().reduce((n, p) => n + rulingsThisWeek(questions, p.slug, now), 0), 'ruling')} in 7 days`);
  }

  function repaintNotifications() {
    const unread = notifUnread(notifications);
    page.setSummary('notifications', `${unread} new · seen-state kept in this browser`);
    page.setBadge('notifications', unread ? { tone: 'warning', count: unread, label: 'new' } : null);
    paints.repaint('notifications');
  }

  let lastWsSig = null;
  function paintWsSummary(items, rows) {
    wsData.items = items;
    wsData.rows = rows;
    const figs = wsFigures();
    const sessionsAll = figs.reduce((n, f) => n + f.sessions, 0);
    const behind = figs.filter((f) => f.behind > 0);
    const lagging = behind.length === 1 ? `${pluralize(behind[0].behind, 'file')} behind in ${behind[0].w.label ?? behind[0].w.slug}` : behind.length ? `${behind.length} workspaces behind` : 'every index fresh';
    page.setBadge('ws', behind.length ? { tone: 'warning', count: behind.length, label: 'behind' } : null);
    page.setSummary('ws', `${pluralize(figs.length, 'workspace')} · ${pluralize(sessionsAll, 'session')} · ${lagging}`);
    const sig = JSON.stringify(figs.map((f) => [f.w.slug, f.wait, f.sessions, f.active, f.index]));
    if (sig !== lastWsSig) { lastWsSig = sig; paints.repaint('ws'); }
  }

  let lastNeedsSig = null;
  function repaintLive() {
    const rows = live.rows;
    const { items, lookRest } = attention();
    fig.wait.n = items.length;
    const oldest = items.length ? msOf(items[items.length - 1].at) : 0;
    fig.wait.detail = items.length ? `${needBreakdown(items)}${oldest ? ` · oldest ${shortDate(oldest)}` : ''} ↓` : 'nothing is waiting';
    const kinds = new Map();
    for (const i of lookRest) kinds.set(i.kind, (kinds.get(i.kind) ?? 0) + 1);
    fig.look.n = lookRest.length;
    fig.look.detail = lookRest.length
      ? [...kinds].map(([k, n]) => `${n} ${KIND_LABEL[k] ?? k}`).join(' · ')
      : 'nothing else on the board';
    const f = runningFigures(rows);
    fig.run.n = f.running;
    fig.run.detail = [`${f.needsYou} need${f.needsYou === 1 ? 's' : ''} you`, ...runningRoles(rows)].join(' · ');
    paintGlance();
    waitChipSlot.replaceChildren(kChip(waitText(items.length), { tone: items.length ? 'warn' : 'good', dot: true }));
    const counts = inboxCounts();
    page.setSummary('inbox', `${counts.unread} unread in ${pluralize(counts.unreadThreads, 'thread')} · ${counts.resolved} resolved`);
    page.setBadge('inbox', counts.unread ? { tone: 'warning', count: counts.unread, label: 'unread' } : null);
    const sig = JSON.stringify([items.map((i) => [i.kind, i.title, i.at, i.workspace]), feed.state.threads.map((t) => [t.threadId, t.unreadCount, t.state, t.lastActivityAt])]);
    paintWsSummary(items, rows);
    if (sig !== lastNeedsSig) {
      lastNeedsSig = sig;
      paints.repaint('inbox');
    }
    if (machineBody.gate && paints.isMounted('machine')) machineBody.gate.textContent = gateText(live.jobs);
  }

  paintStatic();
  const staleCount = staleNow().length;
  if (staleCount) page.setBadge('stale', { tone: 'warning', count: staleCount, label: 'stale' });
  repaintNotifications();
  repaintLive();

  if (!memories.length && !sessionMemories.length && !plans.length && !tasks.length) {
    page.element.insertBefore(notice('info', 'This looks like a fresh instance — nothing indexed, remembered or planned yet.'), bar);
  }

  // The shared feeds: subscribe only. buildJobsStore owns the build-jobs request (one request
  // stream for the whole page, whoever listens); sessionStore owns the session list.
  feed.setJobs([]); // jobs come from the store below; the feed makes no build-jobs request of its own
  const offJobs = buildJobsStore.subscribe((snap) => {
    live.jobs = snap.jobs ?? [];
    feed.setJobs(live.jobs);
  });
  const offSessions = sessionStore.subscribe((rows) => { live.rows = rows; repaintLive(); });
  feed.start();
  needs.start(); // the one list of the rail, read here too: a snapshot of attentionStore, no request of its own

  return mountPage(container, page, () => { needs.stop(); offSessions(); offJobs(); feed.stop(); });
}
