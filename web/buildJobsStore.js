// SPDX-License-Identifier: AGPL-3.0-or-later
// The ONE build-jobs feed of the page.
//
// Polling rule: GET /api/build-jobs
// is never polled twice at the same time — one place polls, many
// consumers read. This module OWNS that request. Its consumers subscribe and send no
// request for the job list themselves: the Sessions line's gate text
// (orchestratorBar.js, on every page), the board's gate panel
// (views/boardGate.js) and the bar's Gate panel.
//
// Built like sessionStore.js (subscribe / a getter / one timer / one visibility
// handler), with its OWN timer and interval: it imports nothing from
// sessionStore.js and is not tied to that store's tick (the polling rule:
// each feed keeps its own interval, and no common tick fires them together).
//
//   - every pollMs (5 s, GATE_POLL_MS) while the document is visible AND at
//     least one subscriber exists, with one catch-up request when the document
//     becomes visible again;
//   - no subscriber, or a hidden document: no timer and no request;
//   - the first subscriber starts it with one request; a subscriber that joins a
//     loaded store is given the list held, at once, with no request;
//   - when the last subscriber leaves, the timer stops and the list is dropped:
//     a list nobody reads goes stale, and the next first subscriber asks afresh
//     (on a page the bar is always subscribed, so the board's panel always
//     joins a loaded store);
//   - an overlapping refresh is coalesced into one follow-up;
//   - a failed request keeps the last list and sets `error`.
//
// createBuildJobsStore({ http, timers, doc, pollMs }) is for tests; the app
// uses the one shared instance, `buildJobsStore`.

import { api } from './api.js';

export const GATE_POLL_MS = 5000;
export const GATE_JOBS_LIMIT = 50;

export function createBuildJobsStore({ http, timers, doc, pollMs = GATE_POLL_MS } = {}) {
  // Resolved at use, not at creation: the shared instance is built when this
  // module loads, before a test (or a late document) is in place.
  const H = () => http ?? api;
  const T = () => timers ?? globalThis;
  const D = () => (doc !== undefined ? doc : globalThis.document);

  const state = { jobs: [], loaded: false, error: false };
  const subscribers = new Set();
  let answered = false; // at least one answer (an error included) has arrived
  let interval = null;
  let busy = false;
  let again = false;
  let boundDoc = null;

  const hidden = () => Boolean(D()?.hidden);
  const snapshot = () => ({ jobs: state.jobs, loaded: state.loaded, error: state.error });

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
      const http = H();
      const res = await http.get(`/api/build-jobs?limit=${GATE_JOBS_LIMIT}`, { fresh: true });
      state.jobs = Array.isArray(res?.jobs) ? res.jobs : [];
      state.loaded = true;
      state.error = false;
    } catch {
      state.error = true; // the last list stays
    } finally {
      busy = false;
    }
    answered = true;
    if (subscribers.size > 0) notify();
    if (again) { again = false; refresh(); }
  }

  // The timer exists only while someone listens and the page is visible.
  function syncTimer() {
    const want = subscribers.size > 0 && !hidden();
    if (want && !interval) interval = T().setInterval(refresh, pollMs);
    if (!want && interval) { T().clearInterval(interval); interval = null; }
  }

  function onVisibility() {
    syncTimer();
    if (!hidden()) refresh();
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

  // fn({ jobs, loaded, error }) -> unsubscribe. Subscribing the same function
  // twice is one subscriber.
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
      syncTimer();
      if (!busy) refresh(); // the first answer (an answer in flight is waited for)
    }
    return () => unsubscribe(fn);
  }

  function unsubscribe(fn) {
    if (!subscribers.delete(fn)) return;
    if (subscribers.size === 0) {
      syncTimer();
      unbindVisibility();
      state.jobs = [];
      state.loaded = false;
      state.error = false;
      answered = false;
    }
  }

  return {
    subscribe,
    refresh,
    getJobs: () => state.jobs,
    snapshot,
    // Test seams: nothing in the app reads these.
    _subscriberCount: () => subscribers.size,
    _hasTimer: () => interval != null,
  };
}

// The one instance the app uses.
export const buildJobsStore = createBuildJobsStore();
