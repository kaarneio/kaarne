// SPDX-License-Identifier: AGPL-3.0-or-later
// The ONE inbox-threads feed of the page.
//
// The rule: one
// place polls a feed, every consumer subscribes, and the polls of different
// feeds are not fired on one tick. GET /api/inbox?user=<slug> is not read
// by each consumer on its own (the rail Inbox tenant, the board's Needs-you
// feed, the Inbox page, the unread total on every navigation). This module
// OWNS that request; its consumers send none:
//
//   - the rail's Inbox tenant (views/inboxTenant.js): the open panel's list, the
//     rail badge, "a new unread message opens the section", and the sidebar's
//     unread total (through that tenant's unreadChanged hook);
//   - the board's Needs-you feed (views/boardAttention.js);
//   - the Inbox page's thread list (views/inbox.js).
//
// Built like buildJobsStore.js (subscribe / one timer / one visibility handler /
// coalesced refresh), with its OWN timer: it imports nothing from the other
// stores and is not tied to their ticks.
//
//   - every pollMs (INBOX_POLL_MS = 11 s) while the document is visible AND at
//     least one subscriber exists, plus one catch-up request when the document
//     becomes visible again;
//   - no subscriber, or a hidden document: no timer and no request;
//   - the first subscriber starts it with one request; a subscriber that joins a
//     loaded store is given the snapshot held, at once, with no request;
//   - when the last subscriber leaves the timer stops and the threads are
//     dropped (a feed nobody reads goes stale; the next first subscriber asks
//     afresh);
//   - refresh(): the immediate read for after a reply / mark-read / resolve —
//     one request, every subscriber is told; an overlapping one is coalesced
//     into a single follow-up;
//   - every answer is delivered to every subscriber (they diff for themselves);
//     a failed request keeps the last threads and sets `error`;
//   - no request without a signed-in user (the user getter is set once by the
//     app: useUser(() => state.me)); the timer keeps running and the first
//     answer comes with the first tick after sign-in.
//
// Why 11 s: the other feeds run at 4 s / 15 s (sessionStore, adaptive), 5 s
// (build jobs), 15 s (notifications) and 30 s (board questions). 11 is coprime
// with every one of those, so the inbox request lines up with none of them
// except once in 11 minutes or more; and a message the user is waiting for is
// the most latency-sensitive of the slow feeds, so it is a little faster than
// notifications' 15 s.
//
// The SAME answer carries the additive `channels` array
// (every channel of my workspaces: joined + unread / mentionUnread on the joined
// ones) — no second request, no second timer. A subscriber's snapshot is
// { threads, channels, loaded, error }. handleEvent(kind) is the seam for the
// change-signal stream: a 'channel' (or 'inbox') signal is one coalesced
// refresh(), the instant refresh of the feed; nothing here opens a stream.
//
// createInboxStore({ http, timers, doc, pollMs, getMe }) is for tests; the app
// uses the one shared instance, `inboxStore`.

import { api } from './api.js';

export const INBOX_POLL_MS = 11000;

export function createInboxStore({ http, timers, doc, pollMs = INBOX_POLL_MS, getMe } = {}) {
  // Resolved at use, not at creation (see buildJobsStore.js).
  const H = () => http ?? api;
  const T = () => timers ?? globalThis;
  const D = () => (doc !== undefined ? doc : globalThis.document);

  const state = { threads: [], channels: [], loaded: false, error: false };
  const subscribers = new Set();
  let meGetter = typeof getMe === 'function' ? getMe : null;
  let answered = false; // at least one answer (an error included) has arrived
  let interval = null;
  let busy = false;
  let again = false;
  let boundDoc = null;

  const hidden = () => Boolean(D()?.hidden);
  const snapshot = () => ({ threads: state.threads, channels: state.channels, loaded: state.loaded, error: state.error });

  function notify() {
    const snap = snapshot();
    for (const fn of [...subscribers]) {
      try { fn(snap); } catch { /* one consumer's bug must not starve the others */ }
    }
  }

  async function refresh() {
    if (subscribers.size === 0 || hidden()) return;
    const slug = meGetter?.()?.slug;
    if (!slug) return;
    if (busy) { again = true; return; }
    busy = true;
    try {
      const res = await H().get(`/api/inbox?user=${encodeURIComponent(slug)}`, { fresh: true });
      state.threads = Array.isArray(res?.threads) ? res.threads : [];
      state.channels = Array.isArray(res?.channels) ? res.channels : []; // absent on an older server
      state.loaded = true;
      state.error = false;
    } catch {
      state.error = true; // the last threads stay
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

  // A change signal from an event stream: a channel (or inbox) change is one
  // refresh now instead of at the next tick. Other kinds are not ours.
  function handleEvent(kind) {
    if (kind === 'channel' || kind === 'inbox') return refresh();
    return undefined;
  }

  // fn({ threads, channels, loaded, error }) -> unsubscribe. Subscribing the same
  // function twice is one subscriber.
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
      state.threads = [];
      state.channels = [];
      state.loaded = false;
      state.error = false;
      answered = false;
    }
  }

  // Who the inbox is read for. The first getter given wins, so the app's own
  // (inboxTenant.init) is never replaced by a view's.
  function useUser(fn) {
    if (!meGetter && typeof fn === 'function') meGetter = fn;
  }

  return {
    subscribe,
    refresh,
    useUser,
    handleEvent,
    getThreads: () => state.threads,
    getChannels: () => state.channels,
    snapshot,
    // Test seams: nothing in the app reads these.
    _subscriberCount: () => subscribers.size,
    _hasTimer: () => interval != null,
  };
}

// The one instance the app uses.
export const inboxStore = createInboxStore();
