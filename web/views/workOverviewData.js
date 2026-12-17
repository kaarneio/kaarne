// SPDX-License-Identifier: AGPL-3.0-or-later
// The pure half of the Work overview (#/work):
// everything the page counts, buckets and writes out, with no DOM and no fetch,
// so web/workOverview.test.mjs covers it under plain node. views/workOverview.js
// draws what this returns.
//
// DAYS ARE LOCAL. "Finished today", the 14-day bars, the streak and the weekly
// pace all bucket a task's created_at / closed_at by the BROWSER'S calendar day
// (Date's local getters), not by UTC: a task closed at 23:30 local belongs to
// that evening whatever the server's clock says. "Finished" means status 'done'
// with a closed_at; a cancelled task has a closed_at too but was not finished.
// Day arithmetic goes through Date.UTC(y, m, d) of the LOCAL y/m/d, so a
// daylight-saving day of 23 or 25 hours is still one day.

import { stampMs } from '../ui/staleness.js';

const DAY_MS = 86400000;
const MONTHS = ['Jan', 'Feb', 'Mar', 'Apr', 'May', 'Jun', 'Jul', 'Aug', 'Sep', 'Oct', 'Nov', 'Dec'];

// --- local days --------------------------------------------------------------------

// The local calendar day of a timestamp as a day number (days since 1970-01-01
// of that local y/m/d), or NaN for a stamp that cannot be read.
export function localDayNumber(value) {
  const ms = value instanceof Date ? value.getTime() : stampMs(value);
  if (!Number.isFinite(ms)) return NaN;
  const d = new Date(ms);
  return Math.floor(Date.UTC(d.getFullYear(), d.getMonth(), d.getDate()) / DAY_MS);
}

// 'YYYY-MM-DD' of a day number (the file-name part).
export function dayKey(dayNumber) {
  return new Date(dayNumber * DAY_MS).toISOString().slice(0, 10);
}

const nowOf = (now) => (now == null ? Date.now() : (now instanceof Date ? now.getTime() : stampMs(now)));
const isFinished = (t) => t.status === 'done' && t.closed_at != null;
const isOpen = (t) => t.status === 'pending' || t.status === 'in_progress' || t.status === 'blocked';

// Tasks finished per local day number -> count.
function finishedByDay(tasks) {
  const map = new Map();
  for (const t of tasks ?? []) {
    if (!isFinished(t)) continue;
    const n = localDayNumber(t.closed_at);
    if (Number.isFinite(n)) map.set(n, (map.get(n) ?? 0) + 1);
  }
  return map;
}

// rhythmStats(tasks, now) -> { today, last7, streak }
//   today   finished on today's local day
//   last7   finished in the 7 local days ending today (today included)
//   streak  days in a row, ending today, with at least one finished task; a
//           day that is not over yet does not break it, so with nothing finished
//           today yet the run is counted back from yesterday.
export function rhythmStats(tasks, now = null) {
  const byDay = finishedByDay(tasks);
  const today = localDayNumber(new Date(nowOf(now)));
  let last7 = 0;
  for (let i = 0; i < 7; i += 1) last7 += byDay.get(today - i) ?? 0;
  let day = (byDay.get(today) ?? 0) > 0 ? today : today - 1;
  let streak = 0;
  while ((byDay.get(day) ?? 0) > 0) { streak += 1; day -= 1; }
  return { today: byDay.get(today) ?? 0, last7, streak };
}

// dailyAddedFinished(tasks, {now, days}) -> { labels, added, finished, totals }
// The last `days` local days, oldest first. added = created_at, finished =
// closed_at of a done task. labels are short dates; the last one reads 'today'.
export function dailyAddedFinished(tasks, { now = null, days = 14 } = {}) {
  const today = localDayNumber(new Date(nowOf(now)));
  const added = new Array(days).fill(0);
  const finished = new Array(days).fill(0);
  const slot = (n) => days - 1 - (today - n);
  for (const t of tasks ?? []) {
    const a = slot(localDayNumber(t.created_at));
    if (a >= 0 && a < days) added[a] += 1;
    if (isFinished(t)) {
      const f = slot(localDayNumber(t.closed_at));
      if (f >= 0 && f < days) finished[f] += 1;
    }
  }
  const labels = added.map((_, i) => {
    if (i === days - 1) return 'today';
    const d = new Date((today - (days - 1 - i)) * DAY_MS);
    return `${d.getUTCDate()} ${MONTHS[d.getUTCMonth()]}`;
  });
  const sum = (a) => a.reduce((x, y) => x + y, 0);
  return { labels, added, finished, totals: { added: sum(added), finished: sum(finished) } };
}

// --- where the tasks stand ---------------------------------------------------------

// The donut's segments, in the order of the legend. Cancelled tasks are not work
// standing anywhere, so they are left out (cancelledCount says how many). A deferred task is parked on purpose:
// not standing work either, counted apart by deferredCount.
export function statusSegments(tasks) {
  const count = (s) => (tasks ?? []).filter((t) => t.status === s).length;
  return [
    { label: 'Done', value: count('done'), tone: 'done' },
    { label: 'In progress', value: count('in_progress'), tone: 'working' },
    { label: 'Pending', value: count('pending'), tone: 'muted' },
    { label: 'Blocked', value: count('blocked'), tone: 'failed' },
  ];
}

export const cancelledCount = (tasks) => (tasks ?? []).filter((t) => t.status === 'cancelled').length;
export const deferredCount = (tasks) => (tasks ?? []).filter((t) => t.status === 'deferred').length;

// --- pace, plan by plan ------------------------------------------------------------

// paceByPlan(tasks, plans, {now, weeks, limit}) -> rows, busiest first:
//   { planId, title, status, weekly[weeks] (oldest first, the last week ends
//     today), finished (in the window), left (open tasks), quietDays (null
//     unless nothing finished in the last two weeks: days since the last finish) }
// A plan is listed when it finished something in the window, or it still has open
// tasks and has finished something before (so a plan that stalled stays visible).
export function paceByPlan(tasks, plans, { now = null, weeks = 8, limit = 10 } = {}) {
  const today = localDayNumber(new Date(nowOf(now)));
  const byId = new Map((plans ?? []).map((p) => [p.plan_id, p]));
  const acc = new Map();
  const rowOf = (planId) => {
    if (!acc.has(planId)) acc.set(planId, { weekly: new Array(weeks).fill(0), left: 0, lastDay: -Infinity });
    return acc.get(planId);
  };
  for (const t of tasks ?? []) {
    if (!t.plan_id || !byId.has(t.plan_id)) continue;
    const r = rowOf(t.plan_id);
    if (isOpen(t)) r.left += 1;
    if (!isFinished(t)) continue;
    const n = localDayNumber(t.closed_at);
    if (!Number.isFinite(n)) continue;
    r.lastDay = Math.max(r.lastDay, n);
    const week = weeks - 1 - Math.floor(Math.max(0, today - n) / 7);
    if (week >= 0 && week < weeks) r.weekly[week] += 1;
  }
  const rows = [];
  for (const [planId, r] of acc) {
    const finished = r.weekly.reduce((a, b) => a + b, 0);
    const everFinished = Number.isFinite(r.lastDay);
    if (!(finished > 0 || (r.left > 0 && everFinished))) continue;
    const plan = byId.get(planId);
    const recent = r.weekly[weeks - 1] + r.weekly[weeks - 2];
    rows.push({
      planId, title: plan.title ?? planId, status: plan.status, weekly: r.weekly, finished, left: r.left,
      lastDay: r.lastDay,
      quietDays: recent === 0 && everFinished ? Math.max(0, today - r.lastDay) : null,
    });
  }
  rows.sort((a, b) => b.finished - a.finished || b.lastDay - a.lastDay || a.title.localeCompare(b.title));
  return rows.slice(0, limit);
}

// --- the ledger panel and its export -----------------------------------------------

const RETIRED = new Set(['superseded', 'abandoned']);
const STATUS_BAND = { active: 0, draft: 1, done: 2, superseded: 3, abandoned: 4 };
const arr = (v) => (Array.isArray(v) ? v : []);

// The plans the ledger panel and the export list: everything still in play —
// active and draft plans, and any other non-retired plan that has something
// left. Within a status band a plan with an open question comes first (the old
// ledger page's own order).
export function ledgerPlans(ledger) {
  const keep = arr(ledger?.plans).filter((p) => !RETIRED.has(p.status)
    && (p.status === 'active' || p.status === 'draft' || arr(p.open_tasks).length > 0 || arr(p.open_questions).length > 0));
  return keep.sort((a, b) => ((STATUS_BAND[a.status] ?? 99) - (STATUS_BAND[b.status] ?? 99))
    || (arr(b.open_questions).length > 0) - (arr(a.open_questions).length > 0));
}

// The one-line summary of the panel header.
export function ledgerSummary(ledger) {
  const plans = ledgerPlans(ledger);
  const open = plans.reduce((n, p) => n + arr(p.open_tasks).length, 0);
  const plural = (n, one) => `${n} ${one}${n === 1 ? '' : 's'}`;
  return [
    plural(plans.filter((p) => p.status === 'active').length, 'active plan'),
    plural(open, 'open task'),
    `${arr(ledger?.punch_list).length} shared between plans`,
    `${arr(ledger?.todos).length} with no plan`,
  ].join(' · ');
}

// The card state of a plan in the ledger: waiting for a human -> needs-you, a
// blocked task -> failed, otherwise by the plan's own status.
export function ledgerPlanState(plan) {
  if (arr(plan.open_questions).length > 0) return 'needs-you';
  if (arr(plan.open_tasks).some((t) => t.status === 'blocked')) return 'failed';
  if (plan.status === 'active') return 'working';
  if (plan.status === 'done') return 'done';
  return 'idle';
}

const STATUS_WORD = { pending: 'pending', in_progress: 'in progress', blocked: 'blocked', done: 'done', cancelled: 'cancelled', deferred: 'deferred' };
export const statusWord = (s) => STATUS_WORD[s] ?? String(s ?? '');

// A markdown line must stay one line, and a title may carry any character.
const oneLine = (s) => String(s ?? '').replace(/\s+/g, ' ').trim();

// ledgerMarkdown(ledger, {now, workspace}) -> the Markdown the header's Export
// button downloads and copies, built from the same feed the panel draws.
export function ledgerMarkdown(ledger, { now = null, workspace = null } = {}) {
  const ws = workspace ?? ledger?.workspace_id ?? '';
  const titleById = new Map(arr(ledger?.plans).map((p) => [p.plan_id, p.title]));
  const stamp = new Date(nowOf(now)).toISOString();
  const out = [`# Work ledger${ws ? ` — ${oneLine(ws)}` : ''}`, ''];
  out.push(`Generated ${oneLine(ledger?.generated_at ?? stamp)} · exported ${stamp}`, '', `${ledgerSummary(ledger)}.`, '');

  out.push('## What is left, plan by plan', '');
  const plans = ledgerPlans(ledger);
  if (!plans.length) out.push('Nothing in play.', '');
  for (const p of plans) {
    const progress = p.tasks_total > 0 ? `${p.tasks_done ?? 0}/${p.tasks_total} done` : 'not decomposed';
    out.push(`### ${oneLine(p.title)} (${p.status}, ${progress})`, '');
    if (p.doc_path) out.push(`Doc: ${oneLine(p.doc_path)}`, '');
    const open = arr(p.open_tasks);
    const questions = arr(p.open_questions);
    for (const t of open) out.push(`- [ ] ${oneLine(t.title)} (${statusWord(t.status)})`);
    for (const q of questions) out.push(`- ? ${oneLine(q.title)} (awaiting a ruling)`);
    if (!open.length && !questions.length) out.push(p.tasks_total > 0 ? 'Nothing left — closed out.' : 'Nothing recorded yet.');
    out.push('');
  }

  out.push('## Shared between plans', '');
  const shared = arr(ledger?.punch_list);
  if (!shared.length) out.push('No cross-plan gaps recorded.');
  for (const t of shared) {
    const where = arr(t.plan_ids).map((id) => oneLine(titleById.get(id) ?? id)).join(', ');
    out.push(`- [ ] ${oneLine(t.title)} (${statusWord(t.status)})${where ? ` — plans: ${where}` : ''}`);
  }
  out.push('', '## Todos (tasks with no plan)', '');
  const todos = arr(ledger?.todos);
  if (!todos.length) out.push('No open todos.');
  for (const t of todos) out.push(`- [ ] ${oneLine(t.title)} (${statusWord(t.status)})`);
  out.push('', '## Open questions to the team', '');
  const loose = arr(ledger?.open_loose_questions);
  if (!loose.length) out.push('None — nothing awaits a team ruling.');
  for (const q of loose) out.push(`- ? ${oneLine(q.title)}`);
  out.push('', '## Recently closed', '');
  const closed = arr(ledger?.recently_closed);
  if (!closed.length) out.push('Nothing closed recently.');
  for (const t of closed) {
    const plan = t.plan_id ? ` — ${oneLine(titleById.get(t.plan_id) ?? t.plan_id)}` : '';
    const note = t.close_note ? ` — ${oneLine(t.close_note)}` : '';
    out.push(`- [x] ${oneLine(t.title)}${plan} (${oneLine(t.closed_at ?? '')})${note}`);
  }
  out.push('');
  return out.join('\n');
}

// The file name of the download: work-ledger-<workspace>-<local date>.md
export function ledgerFilename({ workspace = null, now = null } = {}) {
  const day = dayKey(localDayNumber(new Date(nowOf(now))));
  const slug = String(workspace ?? '').toLowerCase().replace(/[^a-z0-9-]+/g, '-').replace(/^-+|-+$/g, '');
  return `work-ledger${slug ? `-${slug}` : ''}-${day}.md`;
}

// --- the ledger panel's address ----------------------------------------------------

// '#/work/ledger' (the old page) redirects to '#/work?ledger=open': the Work
// overview with its ledger panel open. app.js's route table sends the old
// address to a view that does exactly that; the overview reads the flag here.
export const LEDGER_OPEN_HASH = '#/work?ledger=open';
export function wantsLedgerOpen(hash) {
  const q = String(hash ?? '').split('?')[1] ?? '';
  return new URLSearchParams(q).get('ledger') === 'open';
}
