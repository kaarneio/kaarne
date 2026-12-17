// SPDX-License-Identifier: AGPL-3.0-or-later
// The open-question count of the sidebar's
// Work badge, as a live feed instead of a per-navigation read.
//
// Before: app.js read GET /api/work/questions?status=open only when route() ran, so
// a question raised while the user stayed on one page never reached the badge until
// the next navigation or a reload. Plans and Tasks wear no badge, so the open-question
// count is the only Work count there is to keep live.
//
// Built like inboxStore.js / buildJobsStore.js (subscribe / one timer / one
// visibility handler / coalesced refresh), with its own timer:
//
//   - every pollMs (QUESTIONS_POLL_MS = 30 s, the cadence the board's Needs-you feed
//     already reads the same route at) while the document is visible AND at least one
//     subscriber exists, plus one catch-up read when the document becomes visible;
//   - no subscriber or a hidden document: no timer and no request;
//   - the first subscriber starts it with one request; a later one is handed the
//     snapshot at once;
//   - refresh(): the immediate read (route() calls it per navigation, as before); an
//     overlapping one is coalesced into one follow-up;
//   - handleEvent(kind): the seam for a change-signal stream — a 'question' or 'work'
//     signal is one refresh now. Nothing here opens a stream;
//   - a failed read keeps the last count and tells nobody.
//
// A subscriber receives { count, rows, loaded }; it is told after every answer.
// rows is the answer itself (the open questions as the route served them): a
// consumer that needs the items (attentionStore.js) reads the same single request
// the count comes from, so no second request is ever made for them.

import { api } from './api.js';

export const QUESTIONS_POLL_MS = 30000;

export function createQuestionsStore({ http, timers, doc, pollMs = QUESTIONS_POLL_MS } = {}) {
  const H = () => http ?? api;
  const T = () => timers ?? globalThis;
  const D = () => (doc !== undefined ? doc : globalThis.document);

  const state = { count: 0, rows: [], loaded: false };
  const subscribers = new Set();
  let interval = null;
  let busy = false;
  let again = false;
  let boundDoc = null;

  const hidden = () => Boolean(D()?.hidden);
  const snapshot = () => ({ count: state.count, rows: state.rows, loaded: state.loaded });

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
    let ok = false;
    try {
      const rows = await H().get('/api/work/questions?status=open', { fresh: true });
      if (Array.isArray(rows)) { state.count = rows.length; state.rows = rows; state.loaded = true; ok = true; }
    } catch { /* keep the last count */ } finally {
      busy = false;
    }
    if (ok && subscribers.size > 0) notify();
    if (again) { again = false; refresh(); }
  }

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

  function handleEvent(kind) {
    if (kind === 'question' || kind === 'work') return refresh();
    return undefined;
  }

  // fn({ count, loaded }) -> unsubscribe. Subscribing the same function twice is one subscriber.
  function subscribe(fn) {
    if (typeof fn !== 'function') return () => {};
    if (subscribers.has(fn)) return () => unsubscribe(fn);
    const first = subscribers.size === 0;
    subscribers.add(fn);
    if (state.loaded) {
      try { fn(snapshot()); } catch { /* see notify() */ }
    }
    if (first) {
      bindVisibility();
      syncTimer();
      if (!busy) refresh();
    }
    return () => unsubscribe(fn);
  }

  function unsubscribe(fn) {
    if (!subscribers.delete(fn)) return;
    if (subscribers.size === 0) {
      syncTimer();
      unbindVisibility();
      state.count = 0;
      state.rows = [];
      state.loaded = false;
    }
  }

  return {
    subscribe,
    refresh,
    handleEvent,
    snapshot,
    _subscriberCount: () => subscribers.size,
    _hasTimer: () => interval != null,
  };
}

export const questionsStore = createQuestionsStore();
