// SPDX-License-Identifier: AGPL-3.0-or-later
// The single shared
// GET /api/agent-sessions?workspace=all poll, owned in one place instead of
// orchestratorBar.js and views/orchestratorBoard.js each doing their own
// thing: the bar polled every 15s with a whole-list JSON.stringify diff
// (orchestratorBar.js's old POLL_MS/poll()), the board fetched once on
// mount and never again. Two independent fetches, two independent staleness
// windows, and — the actual bug — the bar's poll
// firing app.js's paintShellFromTabs() on every change, which rebuilds the
// ENTIRE shell (sidebar, content bar, tabs, bottom chrome) just to reflect
// one row's status ticking over.
//
// Shared polling store now, an
// SSE list stream is later work — this file is deliberately just poll+diff+
// subscribe, no transport upgrade attempted here.
//
// Widened fetch, still ONE endpoint/shape: includeQuick=1 is always requested so every consumer
// can filter client-side from one superset — orchestratorBoard.js's
// existing "Show quick-chat sessions" toggle needs that superset some of
// the time, orchestratorBar.js never wants quick sessions at all; neither
// needs a SECOND request to get their own answer, they just filter what
// this module already fetched. See BOTH consumers' own row-filtering for
// where that split happens — this module hands back everything.
//
// Cadence: ~4s while at least one subscriber marked itself `active` (the
// board does, while mounted — see subscribe()'s own doc) OR at least one
// row is currently `running` (the case someone's actually waiting on),
// 15s otherwise. Paused entirely while document.hidden — a backgrounded
// tab has no reason to hit the API on any cadence — and resumed with an
// immediate poll (not a stale wait) the instant it's visible again, same
// "never show stale data longer than necessary" rule orchestratorBar.js's
// old init() already established.
//
// Per-row change detection: sessionId plus
// the four fields any consumer's rendering actually depends on —
// updatedAt/status/needsInput/openQuestionCount (+ pendingApproval). Nothing in this app edits
// a row's OTHER fields (title/repo/origin) in place once launched, so this
// is a safe, cheap fingerprint rather than a full deep-equal per row.

import { api } from './api.js';

const ACTIVE_POLL_MS = 4000;
const IDLE_POLL_MS = 15000;

let rows = [];
let fingerprints = new Map(); // sessionId -> fingerprint string, for diffing
let subscribers = new Map(); // fn -> { active: boolean }
let timer = null;
let inFlight = null;
let fetched = false;
let visibilityBound = false;

// A Codex row's pendingApproval (count + first request id) is
// part of what the cards draw, so a change in it must reach the consumers.
function pendingApprovalKey(row) {
  const pa = row.pendingApproval;
  return pa && typeof pa === 'object' ? `${pa.count ?? ''}:${pa.requests?.[0]?.requestId ?? ''}` : '';
}

function fingerprint(row) {
  return `${row.updatedAt ?? ''}|${row.status ?? ''}|${row.needsInput ? 1 : 0}|${row.openQuestionCount ?? 0}|${pendingApprovalKey(row)}`;
}

function diffRows(nextRows) {
  const nextFingerprints = new Map(nextRows.map((r) => [r.sessionId, fingerprint(r)]));
  const added = [];
  const changed = [];
  for (const row of nextRows) {
    const prev = fingerprints.get(row.sessionId);
    if (prev === undefined) added.push(row);
    else if (prev !== nextFingerprints.get(row.sessionId)) changed.push(row);
  }
  const removed = [];
  for (const sessionId of fingerprints.keys()) {
    if (!nextFingerprints.has(sessionId)) removed.push(sessionId);
  }
  return { added, changed, removed, fingerprints: nextFingerprints };
}

function anyRunning() {
  return rows.some((r) => r.status === 'running');
}

function anyActiveSubscriber() {
  for (const opts of subscribers.values()) if (opts.active) return true;
  return false;
}

function intervalMs() {
  return anyActiveSubscriber() || anyRunning() ? ACTIVE_POLL_MS : IDLE_POLL_MS;
}

function notify(diff, force) {
  if (!force && !diff.added.length && !diff.changed.length && !diff.removed.length) return;
  for (const fn of subscribers.keys()) fn(rows, diff);
}

async function fetchOnce() {
  if (inFlight) return inFlight;
  // api.js's new ~10s TTL read cache would otherwise serve
  // a stale snapshot back to this poll's own ACTIVE_POLL_MS (4s) cadence,
  // silently defeating the adaptive-cadence responsiveness this store
  // was built for. `fresh: true` only skips the CACHE READ, not the
  // in-flight de-dup — a concurrent caller asking for this same URL while
  // this fetch is already in the air still joins it rather than firing a
  // second one.
  // This poll must not ask for EVERY session
  // ever recorded (no bound at all), which is exactly what lets the board
  // grow into an O(all-time session count) server-side cost as the
  // instance's history grows. This module only ever renders/diffs the
  // newest rows anyway (fingerprinting is keyed by sessionId, and nothing
  // here needs a session that scrolled off the board's own view to still
  // come back on every poll) — `limit=200`, newest-updated-first (the
  // route's own existing ORDER BY), is the bounded recent window every
  // consumer (board + bar) actually needs. See ApiRoutes.cpp's own GET
  // /api/agent-sessions comment for the route-side half of this fix.
  inFlight = api.get('/api/agent-sessions?workspace=all&includeQuick=1&limit=200', { fresh: true })
    .then((next) => {
      const wasFetched = fetched;
      const diff = diffRows(next);
      rows = next;
      fingerprints = diff.fingerprints;
      fetched = true;
      // The very first successful fetch always notifies, even when it
      // happens to return the same (possibly empty) set diffRows started
      // from — otherwise a genuinely-empty result ("no sessions anywhere")
      // would never call a fresh subscriber back at all, since diffRows
      // has nothing to report changed against an equally-empty baseline.
      notify(diff, !wasFetched);
    })
    .catch(() => {
      // Transient failure — keep serving the last good snapshot rather than
      // flashing consumers empty over one bad poll (orchestratorBar.js's
      // old poll() established this; same contract here, just shared).
    })
    .finally(() => { inFlight = null; });
  return inFlight;
}

function scheduleNext() {
  clearTimeout(timer);
  timer = null;
  if (subscribers.size === 0) return; // nobody listening — nothing to keep alive for
  timer = setTimeout(tick, intervalMs());
}

async function tick() {
  if (!document.hidden) await fetchOnce();
  scheduleNext();
}

function ensureVisibilityHandler() {
  if (visibilityBound) return;
  visibilityBound = true;
  document.addEventListener('visibilitychange', () => {
    if (document.hidden || subscribers.size === 0) return;
    // Resume immediately rather than waiting out whatever was left on the
    // paused timer — same as orchestratorBar.js's old init() wiring.
    clearTimeout(timer);
    timer = null;
    fetchOnce().then(scheduleNext);
  });
}

// The only way in. fn(rows, diff) fires once with the latest known
// snapshot as soon as it's available (immediately, if a fetch has already
// landed; otherwise as soon as the in-flight/newly-triggered fetch
// resolves) — every added row on that first call, since this subscriber
// has never seen any of them — and again on every later poll that actually
// changed something (diff.added/changed/removed, keyed by sessionId;
// `removed` is an array of sessionIds, the others are full row objects).
//
// `active: true` (views/orchestratorBoard.js sets this while mounted) is
// the "board visible" half of the adaptive-cadence rule; leave it false
// (orchestratorBar.js does) for a consumer that just wants to stay current
// without itself justifying the faster cadence.
//
// Returns an unsubscribe function — the other half of the router-teardown
// fix (app.js's route() now calls a view's returned teardown on next
// navigation): a view that never calls this back is exactly the leak.
// When the last subscriber unsubscribes, polling
// stops outright rather than idling forever for no one.
export function subscribe(fn, { active = false } = {}) {
  ensureVisibilityHandler();
  subscribers.set(fn, { active });
  if (fetched) fn(rows, { added: rows, changed: [], removed: [] });
  if (!timer && !inFlight) fetchOnce().then(scheduleNext);
  return function unsubscribe() {
    subscribers.delete(fn);
    if (subscribers.size === 0) {
      clearTimeout(timer);
      timer = null;
    }
  };
}

// The latest known snapshot, synchronously — [] before the first fetch
// lands. Consumers that need an initial paint without waiting a tick
// normally just render from subscribe()'s own first callback instead; this
// exists for the rare read-only glance that doesn't want to subscribe at
// all (see orchestratorBar.js's needsAttention() helpers, called outside
// the subscription callback).
export function getRows() {
  return rows;
}

// Test/debug seam only — the check that navigating
// away from the board actually calls its teardown (verified via a spy)
// needs a way to see the subscriber count from outside. Nothing in the app
// itself reads this.
export function _debugSubscriberCount() {
  return subscribers.size;
}
