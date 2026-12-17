// SPDX-License-Identifier: AGPL-3.0-or-later
// The rotated-predecessor rows the
// board/bar collapse needs but the dashboard poll deliberately does not carry.
//
// sessionStore.js's poll is headsOnly=true: a rotated session shows up as
// its HEAD only, one row per lineage. But a delegation child's
// parentSessionId still names whichever iteration spawned it — often a hidden
// predecessor — and the "iteration N" card expands to the chain. Both need the
// predecessors, so for every rotated head we see, this module fetches that ONE
// lineage (`GET /api/agent-sessions?lineage=<id>`, bounded server-side to 50
// members, oldest first) and caches it keyed by lineageId. A lineage only
// changes when its head changes, so the cache entry is refetched exactly when
// the polled head's sessionId differs from the one the entry was fetched for —
// not on every poll tick.
//
// Not folded into sessionStore.js: that file's contract is "the ONE shared
// list fetch"; this is a second, on-demand, per-lineage read with its own
// pending state (collapseLineages defers unresolvable children while it is
// non-empty, so a child never flashes as a depth-0 orphan).

import { api } from './api.js';

const RETRY_AFTER_FAILURE_MS = 30000;

export function createLineageCache(fetchLineage) {
  const entries = new Map(); // lineageId -> { headId, rows, failedAt }
  const inflight = new Set(); // lineageIds with a fetch in the air
  const listeners = new Set();

  function notify() {
    for (const fn of [...listeners]) fn();
  }

  function isRotatedHead(row) {
    return Boolean(row.lineageId)
      && !row.rotatedToSessionId
      && (Boolean(row.rotatedFromSessionId) || (row.rotationIteration ?? 0) > 1);
  }

  // Call with every poll's rows. Starts a fetch for each rotated head whose
  // lineage is not cached for THIS head yet; returns nothing (listen via
  // onChange for completion).
  function sync(rows, now = Date.now()) {
    for (const row of rows) {
      if (!isRotatedHead(row)) continue;
      const id = row.lineageId;
      const entry = entries.get(id);
      if (entry && entry.headId === row.sessionId && !entry.failedAt) continue;
      if (inflight.has(id)) continue;
      if (entry?.headId === row.sessionId && entry.failedAt && now - entry.failedAt < RETRY_AFTER_FAILURE_MS) continue;
      inflight.add(id);
      let started;
      try { started = Promise.resolve(fetchLineage(id)); } catch (e) { started = Promise.reject(e); }
      started
        .then((members) => {
          entries.set(id, { headId: row.sessionId, rows: Array.isArray(members) ? members : [], failedAt: 0 });
        })
        .catch(() => {
          // Keep any stale rows (a still-valid superset of the chain);
          // only note the failure so we back off instead of hammering.
          entries.set(id, { headId: row.sessionId, rows: entry?.rows ?? [], failedAt: Date.now() });
        })
        .finally(() => {
          inflight.delete(id);
          notify();
        });
    }
  }

  function rows() {
    const out = [];
    for (const entry of entries.values()) out.push(...entry.rows);
    return out;
  }

  // Lineages with a fetch in flight (the Set itself — read-only for callers).
  function pending() {
    return inflight;
  }

  function onChange(fn) {
    listeners.add(fn);
    return () => listeners.delete(fn);
  }

  // A delete changed a lineage WITHOUT changing its head (a middle/oldest
  // iteration went away, or the whole lineage did) — drop its entry so the next
  // sync() refetches it instead of showing the removed iteration until the head
  // rotates again.
  function forget(lineageId) {
    if (entries.delete(lineageId)) notify();
  }

  return { sync, rows, pending, onChange, forget };
}

const shared = createLineageCache(
  (lineageId) => api.get(`/api/agent-sessions?workspace=all&includeQuick=1&lineage=${encodeURIComponent(lineageId)}`, { fresh: true }));

export const syncLineages = shared.sync;
export const lineageRows = shared.rows;
export const pendingLineages = shared.pending;
export const onLineagesChanged = shared.onChange;
export const forgetLineage = shared.forget;
