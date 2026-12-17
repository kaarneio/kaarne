// SPDX-License-Identifier: AGPL-3.0-or-later
// The ONE jobs feed of the page: index / ingest / embed runs (source "task") and
// the phased migration jobs (source "runner"), read from GET /api/jobs/list and GET /api/jobs/:id (Mcp/JobRoutes.cpp).
// Build jobs are NOT here: they keep their board (buildJobsStore.js, #/orchestrator).
//
// Live: the daemon's /api/events stream carries a "job" event (an id only, never content) whenever a job row moves.
// This store reads that stream and, on an event, refetches the list (and the detail of a job somebody watches). A task
// run's progress moves with no row change, so while a job is running the list is also re-read on a short timer. Where the
// stream cannot be had (a daemon without it, a proxy that buffers, no ReadableStream) the same timer is the whole feed.
//
// Same shape as buildJobsStore.js / healthStore.js: subscribe / snapshot / one visibility handler; the stream and the
// timers exist only while somebody listens and the page is visible; the last subscriber leaving drops the held data.
//
// createJobsStore({ http, open, timers, doc, ... }) is for tests; the app uses the one shared instance, `jobsStore`.

import { api } from './api.js';
import { createSseParser, openEventStream } from './m/net.js';

export const JOBS_LIMIT = 50;
export const JOBS_BUSY_MS = 3000; // list re-read while a job is running (progress has no event)
export const JOBS_IDLE_MS = 60000; // the safety re-read while the stream is live and nothing runs
export const JOBS_POLL_MS = 10000; // no stream: the whole feed
export const JOBS_RETRY_MS = 5000; // the stream dropped: reopen after this

// --- vocabulary (pure) ------------------------------------------------------------------------------------------------

// The job table's statuses (Storage/JobStore.cpp is_job_status): dry_run, awaiting_confirmation, prepared, running,
// interrupted, failed, done, undone, cancelled.
export const STATUS_LABELS = {
  dry_run: 'dry run',
  awaiting_confirmation: 'awaiting confirmation',
  prepared: 'prepared',
  running: 'running',
  interrupted: 'interrupted',
  failed: 'failed',
  done: 'done',
  undone: 'undone',
  cancelled: 'cancelled',
};

// What the top-bar chip counts and the page lists first: a job that is not over.
export const ACTIVE_STATUSES = ['dry_run', 'awaiting_confirmation', 'prepared', 'running', 'interrupted'];

export const statusLabel = (status) => STATUS_LABELS[status] ?? String(status ?? '—');

// A runner job that failed can be resumed, so it is still "open"; a failed task row is over.
export function isActive(job) {
  if (!job) return false;
  if (ACTIVE_STATUSES.includes(job.status)) return true;
  return job.source === 'runner' && job.status === 'failed';
}

// A job that waits for a person: a report to confirm, or a stopped run to resume.
export function needsYou(job) {
  if (!job || job.source !== 'runner') return false;
  return job.status === 'awaiting_confirmation' || job.status === 'prepared' || job.status === 'interrupted' || job.status === 'failed';
}

export const activeJobs = (jobs) => (Array.isArray(jobs) ? jobs.filter(isActive) : []);

// -> 'good' | 'warning' | 'critical' | 'info' | 'neutral' (the badge tones of dom.js)
export function statusTone(job) {
  switch (job?.status) {
    case 'running': return 'info';
    case 'done': return (job.warningCount ?? 0) > 0 ? 'warning' : 'good';
    case 'failed': return 'critical';
    case 'interrupted': case 'awaiting_confirmation': case 'prepared': return 'warning';
    default: return 'neutral';
  }
}

// "completed_with_warnings" is the registry's word for a run that finished but warned.
export function outcomeLabel(job) {
  if (!job) return '—';
  if (job.status === 'done') {
    if ((job.errorCount ?? 0) > 0) return 'done with errors';
    if ((job.warningCount ?? 0) > 0) return 'done with warnings';
  }
  return statusLabel(job.status);
}

// The confirm box: the typed text must be the expected count, exactly (digits, no sign, no fraction).
export function countMatches(text, expectedCount) {
  if (!Number.isInteger(expectedCount)) return false;
  const t = String(text ?? '').trim();
  return /^\d+$/.test(t) && Number(t) === expectedCount;
}

// --- the store ----------------------------------------------------------------------------------------------------------

export function createJobsStore({
  http, open, timers, doc,
  limit = JOBS_LIMIT, busyMs = JOBS_BUSY_MS, idleMs = JOBS_IDLE_MS, pollMs = JOBS_POLL_MS, retryMs = JOBS_RETRY_MS,
  makeDecoder = () => new TextDecoder(),
} = {}) {
  const H = () => http ?? api;
  const T = () => timers ?? globalThis;
  const D = () => (doc !== undefined ? doc : globalThis.document);
  const O = () => open ?? openEventStream;

  const state = { jobs: [], hasMore: false, loaded: false, error: false, stream: 'idle' };
  const details = new Map(); // id -> the full job (params, report)
  const watched = new Map(); // id -> count of watchers
  const subscribers = new Set();
  let answered = false;
  let timer = null;
  let busy = false;
  let again = false;
  let boundDoc = null;
  let aborter = null;
  let run = 0;

  const hidden = () => Boolean(D()?.hidden);
  const snapshot = () => ({ jobs: state.jobs, hasMore: state.hasMore, loaded: state.loaded, error: state.error, stream: state.stream });

  function notify() {
    const snap = snapshot();
    for (const fn of [...subscribers]) {
      try { fn(snap); } catch { /* one consumer's bug must not starve the others */ }
    }
  }

  async function refresh() {
    if (subscribers.size === 0 || hidden()) return;
    if (busy) { again = true; return; }
    busy = true;
    try {
      const res = await H().get(`/api/jobs/list?limit=${limit}`, { fresh: true });
      state.jobs = Array.isArray(res?.jobs) ? res.jobs : [];
      state.hasMore = Boolean(res?.hasMore);
      state.loaded = true;
      state.error = false;
      // a watched detail moves with its row
      for (const id of watched.keys()) {
        const row = state.jobs.find((j) => j.id === id);
        const held = details.get(id);
        if (row && (!held || held.updatedAt !== row.updatedAt || held.status !== row.status)) await loadDetail(id, { quiet: true });
      }
    } catch {
      state.error = true; // the last list stays
    } finally {
      busy = false;
    }
    answered = true;
    if (subscribers.size > 0) notify();
    arm();
    if (again) { again = false; refresh(); }
  }

  async function loadDetail(id, { quiet = false } = {}) {
    try {
      const res = await H().get(`/api/jobs/${encodeURIComponent(id)}`, { fresh: true });
      if (res?.job) {
        details.set(id, res.job);
        if (!quiet && subscribers.size > 0) notify();
      }
      return res?.job ?? null;
    } catch (e) {
      if (e?.status === 404) { details.delete(id); if (!quiet && subscribers.size > 0) notify(); }
      return null;
    }
  }

  // --- timer: one, re-armed after every list answer ---------------------------------------------------------------
  function anyRunning() { return state.jobs.some((j) => j.status === 'running'); }
  function nextDelay() {
    if (anyRunning()) return busyMs;
    return state.stream === 'live' ? idleMs : pollMs;
  }
  function arm() {
    disarm();
    if (subscribers.size === 0 || hidden()) return;
    timer = T().setTimeout(() => { timer = null; refresh(); }, nextDelay());
    timer?.unref?.();
  }
  function disarm() {
    if (timer != null) { T().clearTimeout(timer); timer = null; }
  }

  // --- the stream -----------------------------------------------------------------------------------------------------
  function setStream(next) {
    if (state.stream === next) return;
    state.stream = next;
    if (subscribers.size > 0) notify();
  }

  function closeStream() {
    run += 1;
    const a = aborter;
    aborter = null;
    if (a) { try { a.abort(); } catch { /* ignore */ } }
  }

  let retryTimer = null;
  function retryLater() {
    if (retryTimer != null) T().clearTimeout(retryTimer);
    retryTimer = T().setTimeout(() => { retryTimer = null; connect(); }, retryMs);
    retryTimer?.unref?.();
  }

  async function connect() {
    if (subscribers.size === 0 || hidden() || aborter) return;
    const id = ++run;
    const ac = typeof AbortController === 'function' ? new AbortController() : null;
    aborter = ac ?? { abort() {} };
    state.stream = 'connecting';
    let res;
    try {
      res = await O()({ signal: ac?.signal });
    } catch {
      if (id === run) { aborter = null; setStream('poll'); retryLater(); arm(); }
      return;
    }
    if (id !== run) return;
    if (!res || res.status !== 200 || !res.body || typeof res.body.getReader !== 'function') {
      aborter = null;
      // 4xx: this daemon has no stream; 5xx / 503 busy: try again later. Either way the timer carries the feed.
      setStream('poll');
      if (!res || res.status >= 500 || res.status === 429) retryLater();
      arm();
      return;
    }
    const reader = res.body.getReader();
    const parser = createSseParser();
    const decoder = makeDecoder();
    setStream('live');
    arm();
    try {
      for (;;) {
        const { done, value } = await reader.read();
        if (id !== run) return;
        if (done) break;
        const text = typeof value === 'string' ? value : decoder.decode(value, { stream: true });
        let moved = false;
        for (const ev of parser.push(text)) {
          if (ev.comment) continue;
          if (ev.event === 'job') moved = true;
        }
        if (moved) refresh();
      }
    } catch { /* a dropped stream: fall through to the retry */ }
    if (id !== run) return;
    aborter = null;
    setStream('poll');
    retryLater();
    arm();
  }

  // --- visibility, subscribers ----------------------------------------------------------------------------------------
  function onVisibility() {
    if (hidden()) { closeStream(); aborter = null; disarm(); setStream('idle'); return; }
    refresh();
    connect();
  }
  function bindVisibility() {
    const d = D();
    if (boundDoc || !d?.addEventListener) return;
    d.addEventListener('visibilitychange', onVisibility);
    boundDoc = d;
  }
  function unbindVisibility() {
    if (!boundDoc) return;
    boundDoc.removeEventListener?.('visibilitychange', onVisibility);
    boundDoc = null;
  }

  function subscribe(fn) {
    if (typeof fn !== 'function') return () => {};
    if (subscribers.has(fn)) return () => unsubscribe(fn);
    const first = subscribers.size === 0;
    subscribers.add(fn);
    if (answered) {
      try { fn(snapshot()); } catch { /* see notify() */ }
    }
    if (first) {
      bindVisibility();
      if (!busy) refresh();
      connect();
    }
    return () => unsubscribe(fn);
  }

  function unsubscribe(fn) {
    if (!subscribers.delete(fn)) return;
    if (subscribers.size === 0) {
      closeStream();
      aborter = null;
      disarm();
      if (retryTimer != null) { T().clearTimeout(retryTimer); retryTimer = null; }
      unbindVisibility();
      state.jobs = [];
      state.hasMore = false;
      state.loaded = false;
      state.error = false;
      state.stream = 'idle';
      answered = false;
      details.clear();
    }
  }

  // The page watches one job's detail: it is loaded now and re-read whenever that job's row moves.
  function watch(id) {
    watched.set(id, (watched.get(id) ?? 0) + 1);
    loadDetail(id);
    return () => {
      const n = (watched.get(id) ?? 1) - 1;
      if (n <= 0) watched.delete(id); else watched.set(id, n);
    };
  }

  // POST /api/jobs/:id/(cancel|confirm|resume). -> { ok, accepted, job, message }. A refusal (409) is an answer, not an
  // exception: the page shows its sentence and the job as it stands (re-read, since the error body is not kept).
  async function act(id, action, body) {
    try {
      const res = await H().post(`/api/jobs/${encodeURIComponent(id)}/${action}`, body);
      if (res?.job) details.set(id, res.job);
      await refresh();
      if (subscribers.size > 0) notify();
      return { ok: true, accepted: res?.accepted !== false, job: res?.job ?? null, message: '' };
    } catch (e) {
      const job = await loadDetail(id, { quiet: true });
      await refresh();
      if (subscribers.size > 0) notify();
      return { ok: false, accepted: false, job, status: e?.status ?? 0, message: e?.message ?? 'The request failed.' };
    }
  }

  return {
    subscribe,
    refresh,
    watch,
    loadDetail,
    act,
    snapshot,
    getJobs: () => state.jobs,
    getDetail: (id) => details.get(id) ?? null,
    // Test seams: nothing in the app reads these.
    _subscriberCount: () => subscribers.size,
    _hasTimer: () => timer != null,
    _streamState: () => state.stream,
  };
}

// The one instance the app uses.
export const jobsStore = createJobsStore();
