// SPDX-License-Identifier: AGPL-3.0-or-later
// The page's ONE daemon-health feed.
//
// The daemon's hang watchdog now publishes its verdict (stalled periodic
// threads, slow-io spans past escalation, leads over their context threshold
// with no successor) in the `health` section of GET /api/version — public,
// DB-free, process-local. This module OWNS the request for it (the polling
// rule: one place polls a feed, many consumers read it): the
// shell banner (healthBanner.js) subscribes, and any later consumer (the
// Orchestrator board, the phone page) subscribes here instead of asking for the
// route itself.
//
// Built exactly like buildJobsStore.js (subscribe / snapshot / one timer / one
// visibility handler), with its OWN interval — no common tick fires it together
// with the other feeds:
//   - every pollMs (15 s, HEALTH_POLL_MS) while the document is visible AND at
//     least one subscriber exists, with one catch-up request when the document
//     becomes visible again;
//   - no subscriber, or a hidden document: no timer and no request;
//   - the first subscriber starts it with one request; a subscriber that joins a
//     loaded store is given the held answer at once, with no request;
//   - the last subscriber leaving stops the timer and drops the answer;
//   - an overlapping refresh is coalesced into one follow-up;
//   - a failed request keeps the last answer and sets `error`; an older daemon
//     whose /api/version has no `health` leaves `health` null (= nothing to show).
//
// createHealthStore({ http, timers, doc, pollMs }) is for tests; the app uses the
// one shared instance, `healthStore`.

import { api } from './api.js';

export const HEALTH_POLL_MS = 15000;

export function createHealthStore({ http, timers, doc, pollMs = HEALTH_POLL_MS } = {}) {
  // Resolved at use, not at creation (the shared instance is built at module load).
  const H = () => http ?? api;
  const T = () => timers ?? globalThis;
  const D = () => (doc !== undefined ? doc : globalThis.document);

  const state = { health: null, version: null, loaded: false, error: false };
  const subscribers = new Set();
  let answered = false;
  let interval = null;
  let busy = false;
  let again = false;
  let boundDoc = null;

  const hidden = () => Boolean(D()?.hidden);
  const snapshot = () => ({ health: state.health, version: state.version, loaded: state.loaded, error: state.error });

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
      const res = await H().get('/api/version', { fresh: true });
      state.health = res && typeof res.health === 'object' && res.health !== null ? res.health : null;
      // The whole answer rides along for versionNotice.js (commit, startedAt, web.fingerprint, api.version).
      state.version = res && typeof res === 'object' ? res : null;
      state.loaded = true;
      state.error = false;
    } catch {
      state.error = true; // the last answer stays
    } finally {
      busy = false;
    }
    answered = true;
    if (subscribers.size > 0) notify();
    if (again) { again = false; refresh(); }
  }

  function syncTimer() {
    const want = subscribers.size > 0 && !hidden();
    if (want && !interval) {
      interval = T().setInterval(refresh, pollMs);
      interval?.unref?.(); // node (tests) only: a page's idle poll must not hold a process open; a browser's numeric id has no unref
    }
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

  // fn({ health, version, loaded, error }) -> unsubscribe. The same function twice is one subscriber.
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
      if (!busy) refresh();
    }
    return () => unsubscribe(fn);
  }

  function unsubscribe(fn) {
    if (!subscribers.delete(fn)) return;
    if (subscribers.size === 0) {
      syncTimer();
      unbindVisibility();
      state.health = null;
      state.version = null;
      state.loaded = false;
      state.error = false;
      answered = false;
    }
  }

  return {
    subscribe,
    refresh,
    getHealth: () => state.health,
    snapshot,
    // Test seams: nothing in the app reads these.
    _subscriberCount: () => subscribers.size,
    _hasTimer: () => interval !== null,
  };
}

export const healthStore = createHealthStore();
