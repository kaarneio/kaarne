// SPDX-License-Identifier: AGPL-3.0-or-later
// The board's delete choices for a
// session that rotated (a CHAIN of rows iteration 1 -> 2 -> ... -> head that
// the board shows as ONE card, collapseLineages in views/sessionTree.js).
//
//   "Delete iteration" — one row: DELETE /api/agent-sessions/:id. The other
//       iterations stay; the server splices the chain and keeps the deleted
//       row's delegation children attached.
//   "Delete lineage"   — every iteration, oldest first:
//       DELETE /api/agent-sessions/:id?lineage=1. The server refuses (409,
//       nothing deleted) while any iteration or any of their descendants is
//       still running, so a running card is STOPPED first (stop on a lineage
//       is stop-the-HEAD: only the head can be running, and POST .../stop on
//       it cascades its delegation subtree).
//
// Pure helpers (no DOM, no fetch) so the confirm wording and the request
// shape are unit-testable (lineageDelete.test.mjs); views/orchestratorBoard.js
// wires them to the buttons.

/** A card that stands for a rotation chain (same predicate as the iteration chip). */
export function isLineageCard(row) {
  const lineage = row?.lineage;
  if (!lineage) return false;
  return (lineage.iteration ?? 0) > 1 || (lineage.predecessors?.length ?? 0) > 0;
}

/** 'lineage' only for an explicit whole-lineage request on a real chain; everything else is one row. */
export function normalizeScope(row, scope) {
  return scope === 'lineage' && (isLineageCard(row) || Boolean(row?.lineageId)) ? 'lineage' : 'iteration';
}

/** The DELETE path for one row, or for its whole lineage. */
export function deletePath(sessionId, scope) {
  const base = `/api/agent-sessions/${encodeURIComponent(sessionId)}`;
  return scope === 'lineage' ? `${base}?lineage=1` : base;
}

/** The lineage-listing path the board uses to count a chain exactly before it asks to purge it. */
export function lineageListPath(lineageId) {
  return `/api/agent-sessions?workspace=all&includeQuick=1&lineage=${encodeURIComponent(lineageId)}`;
}

/**
 * How many transcripts a whole-lineage delete purges: the server's exact member
 * list when we have it (a spliced chain can have fewer rows than its head's
 * iteration number), else the ids the collapsed card already knows.
 */
export function lineageIterationCount(row, fetchedMembers) {
  if (Array.isArray(fetchedMembers) && fetchedMembers.length) return fetchedMembers.length;
  const known = row?.lineage?.memberIds?.length ?? 0;
  return Math.max(known, 1);
}

/**
 * The confirm() text. `iterationCount` is the number of rows (= transcripts)
 * a lineage delete removes; `liveDescendantCount` the running sub-sessions
 * the stop-first cascade will end.
 */
export function deleteConfirmMessage({ scope, label, running, liveDescendantCount = 0, iterationCount = 1, iteration = null }) {
  if (scope === 'lineage') {
    const n = iterationCount;
    const purge = `This permanently removes all ${n} iteration${n === 1 ? '' : 's'} of this session and purges ${n} transcript${n === 1 ? '' : 's'}.`;
    if (running && liveDescendantCount > 0) {
      return `Delete the whole lineage of "${label}"? It is still running: this stops it and its ${liveDescendantCount} running descendant session(s) `
        + `first (deepest-first), then removes the lineage. ${purge} The descendant sessions stay on the board, stopped.`;
    }
    if (running) {
      return `Delete the whole lineage of "${label}"? It is still running: this stops it first. ${purge}`;
    }
    return `Delete the whole lineage of "${label}"? ${purge}`;
  }
  const which = iteration != null ? `iteration ${iteration} of "${label}"` : `"${label}"`;
  const isChain = iteration != null;
  if (running && liveDescendantCount > 0) {
    return `Stop "${label}" and its ${liveDescendantCount} running descendant session(s)? This stops the `
      + `whole subtree first (deepest-first), then removes ${isChain ? which : `"${label}"`} from the board. The descendant sessions `
      + `stay on the board, stopped.`;
  }
  if (isChain) {
    return `Delete ${which}? This purges 1 transcript permanently; the other iterations stay and the chain is joined up around it.`
      + (running ? ' It is still running — this stops it first.' : '');
  }
  return running
    ? `Delete "${label}"? It's still running — this stops it first, then removes it from the board.`
    : `Delete "${label}"? This removes it from the board permanently.`;
}

/**
 * Should the board POST .../stop on the card before the DELETE? A lineage
 * delete always needs a stopped head (the server refuses a running iteration);
 * a single-row delete only does so to stop live descendants first (the DELETE
 * itself kills a running row).
 */
export function needsStopFirst({ scope, running, liveDescendantCount = 0 }) {
  if (!running) return false;
  return scope === 'lineage' || liveDescendantCount > 0;
}

/** Ids to drop from the local snapshot after a successful delete. */
export function idsRemovedBy(row, scope) {
  if (scope === 'lineage') return new Set(row?.lineage?.memberIds ?? [row.sessionId]);
  return new Set([row.sessionId]);
}

/**
 * The notice for a DELETE the server answered with an error. A 409 is
 * the server's own refusal (the row is running, its worktree holds unmerged commits, a
 * descendant is running): the row stays, and the notice says so and carries the
 * server's reason (`message` = friendlyMessage(e), the server-authored text) — it
 * is a refusal, not a malfunction. Any other error is shown as it is.
 * The board never passes `force`: nothing here offers it.
 */
export function deleteErrorNotice(e, label, message) {
  if (e?.status === 409) return `Not deleted — "${label}" stays: ${message}`;
  return message;
}
