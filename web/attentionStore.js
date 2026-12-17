// SPDX-License-Identifier: AGPL-3.0-or-later
// One "what waits for you" list, kept on every page.
//
// deriveAttention (views/boardAttention.js) turns sessions, jobs, threads, questions
// and draft plans into { needs, look, more } (every item says its section, waitsFor, now and lane; `more` holds the
// started tasks and the agents that reported and work on; it is cut to the scope like the rest). The board derives its own copy only while it
// is open. This store derives ONE copy for the app's lifetime, from feeds that already
// run on every page:
//
//   sessions   sessionStore.js            (its own poll, run by the bar)
//   threads    inboxStore.js              (its own poll)
//   jobs       buildJobsStore.js          (its own poll)
//   questions  questionsStore.js          (its own poll; the rows kept beside the count)
//   plans      notificationsTenant.js     subscribeItems(): the draft plans are its 'plan' items
//   pings      notificationsTenant.js     subscribeItems(): a session(action="notify") ping is its 'notify' item
//
// A ping is one more kind of "Waiting for you": kind 'ping', id `ping:<notification id>`. The
// board's deriveAttention (boardAttention.js) does not know it; the store adds it to `needs` after the derivation,
// newest first, cut to the scope like a draft plan; it says its section ('sessions'), waitsFor ('you'), now and lane too. Without a ping the result is deriveAttention's own, untouched.
//
// It has no timer and no poll of its own. Its one request is GET /api/work/plans, once,
// when a question names a plan (the titles, as the board's feed does in plans()); a
// failed read is retried on the next change, the same rule boardAttention.js uses.
//
// subscribe(fn) -> unsubscribe. fn({ needs, look, more }) is told at once, and again after
// every change in any input. The first subscriber attaches the feeds; they stay
// attached for the app's lifetime. The inputs are cut to `scope` (ui/scope.js) before
// the derivation, so the result is deriveAttention over the cut inputs. scopeChanged()
// re-derives when the scope moves.

import { api } from './api.js';
import * as sessionStoreModule from './sessionStore.js';
import { inboxStore } from './inboxStore.js';
import { buildJobsStore } from './buildJobsStore.js';
import { questionsStore } from './questionsStore.js';
import { deriveAttention, STARTED_SEEN_KEY } from './views/boardAttention.js';
import { WAITS_FOR, sectionOf, laneOf } from './attentionKinds.js';
import { CHILD_REPORT_SEEN_KEY } from './views/sessionChildren.js';
import { seenMap, pref } from './ui/prefs.js';
import { storedScope, scopeWorkspace } from './ui/scope.js';
import { inScopeWorkspace, rowInScope } from './ui/scopeRows.js';

// The gate panel's seen stamp (views/boardGate.js owns GATE_SEEN_KEY; it is repeated here
// because importing boardGate.js would load the whole render chain into this store).
// attentionStore.test.mjs holds the two equal.
export const GATE_SEEN_KEY = 'kaarne.orchestratorBoard.gateSeen';

// The per-browser "seen" stamps the board reads (boardAttention's feed does the same).
// A stored ping (the feed's 'notify' item) as one attention item. Its title is the ping's message; `notificationId`,
// `workspaceSlug`, `sessionId` and `notificationKind` are what the card's acts need (dismiss, Rotate now).
export function pingItem(n) {
  const text = String(n?.message || n?.title || '').replace(/\s+/g, ' ').trim();
  return {
    id: `ping:${n.id}`, kind: 'ping', tone: 'warning',
    title: text.length > 110 ? `${text.slice(0, 109)}…` : (text || 'Needs you'),
    fullTitle: text || 'Needs you',
    who: n.workspaceSlug ?? '',
    at: n.createdAt ?? null,
    href: n.sessionId ? `#/orchestrator/${encodeURIComponent(n.sessionId)}` : '#/orchestrator',
    sessionId: n.sessionId || undefined,
    section: sectionOf({ kind: 'ping', waitsFor: WAITS_FOR.you }), waitsFor: WAITS_FOR.you,
    now: `ping${n.notificationKind ? ` · ${n.notificationKind}` : ''}`,
    lane: laneOf(null, null),
    notificationId: n.id, notificationKind: n.notificationKind ?? '', workspaceSlug: n.workspaceSlug ?? null,
  };
}

// The workspace an item is about, for the Overview's row chip. A session's row, a question's
// workspace_id, a thread's workspaceSlug, a ping's own slug; a failed job through its session; the draft-plans item (one row for
// all) names its workspace only when every plan is in the same one. '' when nothing says (a job of no session).
export function workspaceOfItem(item, { rows = [], questions = [], threads = [] } = {}) {
  if (!item) return '';
  if (item.workspaceSlug) return item.workspaceSlug;
  const id = String(item.id ?? '');
  if (item.kind === 'question') return questions.find((q) => `question:${q?.question_id}` === id)?.workspace_id ?? '';
  if (item.kind === 'thread') return threads.find((t) => `thread:${t?.threadId}` === id)?.workspaceSlug ?? '';
  if (item.kind === 'draft-plans') {
    const slugs = new Set((item.plans ?? []).map((p) => p?.workspaceSlug).filter(Boolean));
    return slugs.size === 1 ? [...slugs][0] : '';
  }
  if (item.sessionId) return rows.find((r) => r?.sessionId === item.sessionId)?.workspaceSlug ?? '';
  return '';
}

function newestFirst(a, b) {
  const x = Date.parse(a.at ?? '');
  const y = Date.parse(b.at ?? '');
  if (Number.isNaN(x) && Number.isNaN(y)) return 0;
  if (Number.isNaN(x)) return 1;
  if (Number.isNaN(y)) return -1;
  return y - x;
}

const defaultSeen = {
  reportSeen: () => seenMap(CHILD_REPORT_SEEN_KEY).load(),
  startedSeen: () => seenMap(STARTED_SEEN_KEY).load(),
  jobsSeenAt: () => pref(GATE_SEEN_KEY).get(),
};

export function createAttentionStore({
  http, sources = {}, scope = () => storedScope(), seen = defaultSeen, now = () => Date.now(),
} = {}) {
  const H = () => http ?? api;
  const src = {
    sessions: sources.sessions ?? sessionStoreModule,
    inbox: sources.inbox ?? inboxStore,
    jobs: sources.jobs ?? buildJobsStore,
    questions: sources.questions ?? questionsStore,
  };

  const state = { rows: [], threads: [], jobs: [], questions: [], drafts: [], pings: [], planTitles: {} };
  const subscribers = new Set();
  let attached = false;
  let plansLoaded = false;
  let version = 0;
  let last = { needs: [], look: [], more: [] };

  // The derivation over the inputs as they stand, cut to the scope the way the board cuts
  // them (orchestratorBoard.js repaintAttention), on the fields the routes really serve:
  // session rows on workspaceSlug (+ repo.repoKey), stale rows left out; a question on
  // workspace_id (work_question_row_json); a build job carries no workspace at all, so
  // under a workspace or repo scope it is kept only when its sessionId is one of the rows
  // kept here (an operator job, with no session, then drops out); threads and draft plans
  // on workspaceSlug.
  function derive() {
    const s = scope();
    const rows = state.rows.filter((r) => r && !r.stale && rowInScope(s, r));
    const rowIds = new Set(rows.map((r) => r.sessionId));
    const derived = deriveAttention({
      rows,
      jobs: scopeWorkspace(s) ? state.jobs.filter((j) => rowIds.has(j?.sessionId)) : state.jobs,
      threads: state.threads.filter((t) => inScopeWorkspace(s, t?.workspaceSlug)),
      questions: state.questions.filter((q) => inScopeWorkspace(s, q?.workspace_id)),
      draftPlans: state.drafts.filter((p) => inScopeWorkspace(s, p?.workspaceSlug)),
      reportSeen: seen.reportSeen(),
      startedSeen: seen.startedSeen?.() ?? {},
      jobsSeenAt: seen.jobsSeenAt(),
      planTitles: state.planTitles,
      now: now(),
    });
    // A ping's lane is its session's, when the session is listed (the rows as they stand, before the scope cut).
    const allById = new Map(state.rows.map((r) => [r?.sessionId, r]));
    const pings = state.pings
      .filter((p) => inScopeWorkspace(s, p.workspaceSlug))
      .map((p) => (p.sessionId && allById.has(p.sessionId) ? { ...p, lane: laneOf(allById.get(p.sessionId), allById) } : p));
    return pings.length ? { ...derived, needs: [...derived.needs, ...pings].sort(newestFirst) } : derived;
  }

  function emit() {
    version += 1;
    last = derive();
    for (const fn of [...subscribers]) {
      try { fn(last); } catch { /* one consumer's bug must not starve the others */ }
    }
  }

  async function plans() {
    if (plansLoaded) return;
    plansLoaded = true; // one attempt at a time; a failure re-arms below
    try {
      const list = await H().get('/api/work/plans');
      const titles = {};
      for (const p of Array.isArray(list) ? list : []) if (p?.plan_id) titles[p.plan_id] = p.title;
      state.planTitles = titles;
      emit();
    } catch { plansLoaded = false; }
  }

  const onSessions = (rows) => { state.rows = Array.isArray(rows) ? rows : []; emit(); };
  const onThreads = (snap) => {
    if (!snap?.loaded) return;
    state.threads = Array.isArray(snap.threads) ? snap.threads : [];
    emit();
  };
  const onJobs = (snap) => {
    if (!snap?.loaded) return;
    state.jobs = Array.isArray(snap.jobs) ? snap.jobs : [];
    emit();
  };
  const onQuestions = (snap) => {
    if (!snap?.loaded) return;
    state.questions = Array.isArray(snap.rows) ? snap.rows : [];
    emit();
    if (!plansLoaded && state.questions.some((q) => q?.plan_id)) plans();
  };
  const onItems = (items) => {
    state.drafts = (Array.isArray(items) ? items : [])
      .filter((i) => i?.kind === 'plan')
      .map((i) => ({ plan_id: i.id, title: i.title, created_at: i.createdAt, workspaceSlug: i.workspaceSlug }));
    state.pings = (Array.isArray(items) ? items : []).filter((i) => i?.kind === 'notify').map(pingItem);
    emit();
  };

  function attach() {
    if (attached) return;
    attached = true;
    src.sessions.subscribe(onSessions);
    src.inbox.subscribe(onThreads);
    src.jobs.subscribe(onJobs);
    src.questions.subscribe(onQuestions);
    // The notification feed is loaded on demand: notificationsTenant.js pulls in the rail's
    // whole render chain, which only a page can run. A test injects its own source instead.
    if (sources.notifications) sources.notifications.subscribe(onItems);
    else import('./views/notificationsTenant.js').then((m) => m.subscribeItems(onItems)).catch(() => {});
  }

  // fn({ needs, look, more }) -> unsubscribe. A subscriber is told at once: the result held
  // now, or, on the first subscription, the result of the feeds' first answers.
  function subscribe(fn) {
    if (typeof fn !== 'function') return () => {};
    subscribers.add(fn);
    const before = version;
    attach();
    if (version === before) fn(last);
    return () => { subscribers.delete(fn); };
  }

  return {
    subscribe,
    scopeChanged: emit,
    // The workspace an item of the snapshot is about (the snapshot itself stays deriveAttention's own, field for field).
    workspaceOf: (item) => workspaceOfItem(item, state),
    snapshot: () => last,
    _subscriberCount: () => subscribers.size,
    _attached: () => attached,
  };
}

export const attentionStore = createAttentionStore();
