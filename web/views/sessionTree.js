// SPDX-License-Identifier: AGPL-3.0-or-later
// web/views/sessionTree.js — one client-side model of the lead/worker delegation
// relationship, derived purely from each row's own parentSessionId (falling
// back to spawnedBySessionId — the same field under an older name, kept for
// any row shape that predates parentSessionId;
// AgentSessionJson.cpp's own field, already present on every
// /api/agent-sessions row). Extracted out of sessionGraph.js's own
// buildTree(), which computed this exact
// roots/childrenOf shape inline just for its own column-0/column-1 layout —
// pulled out here so a second consumer (orchestratorBar.js's compact
// bottom bar) groups sessions the SAME way rather than
// hand-rolling a second, possibly-drifting version of "what's a lead,
// what's a worker, what's standalone." sessionGraph.js now imports and
// calls this instead of computing its own.
//
// Deliberately NOT workspace-aware — orchestratorBoard.js's own
// sectionsByWorkspace already owns that axis and composes with this one:
// callers section rows by workspace FIRST (sectionsByWorkspace), then call
// buildSessionTree() on each section's own `rows`. A worker is always born
// into the same workspace as its lead, so a tree never
// needs to span sections anyway — the two grouping axes are orthogonal,
// not competing conventions.
//
// There is no depth-2
// cap here (a row whose own parent is ITSELF a
// worker is not demoted to a stray root): the binary
// can_delegate gate is replaced by a real per-profile depth walk (up to 5), so a
// worker launching its own worker is a normal, supported shape, not a
// violation to defend against. This function is fully recursive —
// `children` nests to whatever depth the data actually has, not capped at
// one generation. Every consumer (sessionGraph.js, orchestratorBar.js)
// walks that nesting instead of assuming exactly
// one flat level of workers.

import { sessionStateKey } from '../ui/sessionStateWords.js'; // the one state mapping (it uses sessionNeedsYou)

/**
 * @param {Array<object>} rows - flat agent-session rows (one workspace's
 *   worth, or any other flat set — this function doesn't care which).
 * @returns {Array<{row: object, children: object[]}>} one entry per
 *   top-level lead OR standalone session (no resolvable parent in `rows`),
 *   in the same relative order `rows` arrived in. Each entry's own
 *   `children` is an array of entries in the SAME shape, recursively, to
 *   whatever depth `rows` actually has — `[]` at any level means "no
 *   workers under this one," not "capped here."
 */
export function buildSessionTree(rows) {
  const byId = new Map(rows.map((r) => [r.sessionId, r]));

  function parentIdOf(row) {
    return row.parentSessionId ?? row.spawnedBySessionId ?? null;
  }

  // A parent link that doesn't resolve to a row in THIS set (cross-
  // workspace, or the parent simply isn't in the fetched page) makes `row`
  // parentless here — same "degrade to an extra root" fallback the old
  // depth cap used, just no longer triggered by ordinary multi-generation
  // delegation. Also guards against a cyclic chain (should never happen
  // server-side — Storage::compute_session_ancestry is cycle-safe by
  // construction — but a client-side walk over possibly-stale/hand-edited
  // mock data has no such guarantee, and an infinite loop here would hang
  // the whole dashboard tab): walking upward from the candidate parent, if
  // `row` itself is ever seen again, treat `row` as parentless rather than
  // looping forever.
  function parentOf(row) {
    const parentId = parentIdOf(row);
    if (!parentId) return null;
    const parent = byId.get(parentId);
    if (!parent) return null;
    const seen = new Set([row.sessionId]);
    let cursor = parent;
    while (cursor) {
      if (seen.has(cursor.sessionId)) return null; // cycle — bail, treat as root
      seen.add(cursor.sessionId);
      const nextId = parentIdOf(cursor);
      cursor = nextId ? byId.get(nextId) : null;
    }
    return parent;
  }

  const childrenOf = new Map(); // parent sessionId -> child rows, arrival order
  for (const row of rows) {
    const parent = parentOf(row);
    if (!parent) continue;
    if (!childrenOf.has(parent.sessionId)) childrenOf.set(parent.sessionId, []);
    childrenOf.get(parent.sessionId).push(row);
  }

  function buildEntry(row) {
    const children = childrenOf.get(row.sessionId) ?? [];
    return { row, children: children.map(buildEntry) };
  }

  const entries = [];
  for (const row of rows) {
    if (parentOf(row)) continue; // it's someone's child, not its own top-level entry
    entries.push(buildEntry(row));
  }
  return entries;
}

// The row -> board state key, shared by the node-link graph, the child-agent
// strip/tree, the lanes and the bar. The mapping itself lives in ui/sessionStateWords.js (needs-you / working /
// idle / sleeping / done / stopped / failed, and the word each prints); this is the name the views already import.
export function sessionState(row) {
  return sessionStateKey(row);
}

// --- one card per LINEAGE -----------------------------------------------------------------
//
// A rotated session is a CHAIN of rows (iteration 1 -> 2 -> ... -> head) that
// the user thinks of as ONE session. GET /api/agent-sessions defaults to
// headsOnly=true for the dashboard poll, so the predecessors are normally not
// in `rows` at all — but a delegation child's parentSessionId still names
// whichever iteration spawned it, i.e. very often a HIDDEN predecessor. A
// plain buildSessionTree() over the raw rows would therefore turn every such
// child into a depth-0 orphan. collapseLineages() runs BEFORE
// buildSessionTree()/groupsFor()/sectionsByWorkspace():
//   - one entry per lineage: the HEAD row (a shallow copy), carrying
//     `lineage = { lineageId, iteration, predecessors, memberIds }` so the
//     renderers can draw the "iteration N" chip and the expandable chain;
//   - every row whose parent is ANY member of a lineage is re-parented onto
//     that lineage's head, so the whole delegation tree hangs under the head
//     card regardless of which iteration spawned it;
//   - a head with no parent of its own inherits its earliest iteration's
//     parent (the lineage as a whole was delegated once, by one lead).
// Pure: returns new row objects where it changes anything, never mutates.

function lineageKeyOf(row) {
  if (row.lineageId) return row.lineageId;
  // A row naming a predecessor without a lineage id still starts a chain.
  return row.rotatedFromSessionId ? `~${row.sessionId}` : null;
}

function parentIdOfRow(row) {
  return row.parentSessionId ?? row.spawnedBySessionId ?? null;
}

/**
 * @param {Array<object>} rows - the polled rows (normally heads only).
 * @param {Array<object>} [lineageRows] - extra rows (rotated predecessors)
 *   fetched via GET /api/agent-sessions?lineage=<id>; may include rows that
 *   are also in `rows` (the polled copy wins).
 * @param {{pendingLineages?: Set<string>|null}} [opts] - while any lineage
 *   fetch is still in flight, a row whose parent id is not resolvable yet
 *   might be a child of a not-yet-known predecessor: it is deferred (left
 *   out of this render, shown on the next one) instead of being drawn as a
 *   depth-0 orphan for a moment.
 * @returns {Array<object>} rows, one per lineage (the head), in the order
 *   the heads first appeared in `rows`.
 */
export function collapseLineages(rows, lineageRows = [], { pendingLineages = null } = {}) {
  const polledIds = new Set(rows.map((r) => r.sessionId));
  const lineages = new Map(); // key -> Map(sessionId -> row)
  function addMember(row, preferExisting) {
    const key = lineageKeyOf(row);
    if (!key) return;
    if (!lineages.has(key)) lineages.set(key, new Map());
    const members = lineages.get(key);
    if (preferExisting && members.has(row.sessionId)) return;
    members.set(row.sessionId, row);
  }
  for (const row of rows) addMember(row, false);
  for (const row of lineageRows) addMember(row, true);

  // Resolve each lineage's head and every member's alias -> head id.
  const headOf = new Map(); // key -> head row
  const aliasToHead = new Map(); // member sessionId -> head sessionId
  for (const [key, members] of lineages) {
    const ordered = [...members.values()].sort((a, b) => (a.rotationIteration ?? 0) - (b.rotationIteration ?? 0));
    // Newest iteration wins (a stale cached predecessor may still claim
    // rotatedToSessionId=null); ties prefer a polled row.
    let head = ordered[ordered.length - 1];
    for (const m of ordered) {
      if ((m.rotationIteration ?? 0) === (head.rotationIteration ?? 0) && polledIds.has(m.sessionId)) head = m;
    }
    if (!polledIds.has(head.sessionId)) continue; // head not on this page: nothing to hang a card on
    headOf.set(key, head);
    for (const id of members.keys()) aliasToHead.set(id, head.sessionId);
    // Immediate predecessor is known from the head row alone, no fetch needed.
    if (head.rotatedFromSessionId && !aliasToHead.has(head.rotatedFromSessionId)) {
      aliasToHead.set(head.rotatedFromSessionId, head.sessionId);
    }
  }

  const headIds = new Set([...headOf.values()].map((h) => h.sessionId));
  function resolveParent(selfId, parentId) {
    if (!parentId) return null;
    const target = aliasToHead.get(parentId) ?? parentId;
    return target === selfId ? null : target;
  }

  const out = [];
  for (const row of rows) {
    const key = lineageKeyOf(row);
    if (key && headOf.has(key) && !headIds.has(row.sessionId)) continue; // a non-head member: folded into its head's card
    if (key && headOf.has(key)) {
      const members = [...lineages.get(key).values()].sort((a, b) => (a.rotationIteration ?? 0) - (b.rotationIteration ?? 0));
      const predecessors = members.filter((m) => m.sessionId !== row.sessionId);
      let rawParent = parentIdOfRow(row);
      for (let i = predecessors.length - 1; !rawParent && i >= 0; i--) rawParent = parentIdOfRow(predecessors[i]);
      const parentId = resolveParent(row.sessionId, rawParent);
      const memberIds = new Set(members.map((m) => m.sessionId));
      const knownLen = predecessors.length + 1;
      out.push({
        ...row,
        parentSessionId: parentId,
        spawnedBySessionId: parentId,
        lineage: {
          lineageId: row.lineageId ?? null,
          iteration: row.rotationIteration ?? knownLen,
          predecessors,
          // The head's own id first, then every predecessor id: lets a caller
          // act on "every iteration of this card" (e.g. a live-descendant probe).
          memberIds: [row.sessionId, ...[...memberIds].filter((id) => id !== row.sessionId)],
        },
      });
      continue;
    }
    const rawParent = parentIdOfRow(row);
    const parentId = resolveParent(row.sessionId, rawParent);
    out.push(parentId === rawParent ? row : { ...row, parentSessionId: parentId, spawnedBySessionId: parentId });
  }

  if (pendingLineages && pendingLineages.size > 0) {
    // Fixpoint: a deferred row's own children must wait with it, otherwise
    // they would surface as orphans instead.
    let kept = out;
    for (;;) {
      const present = new Set(kept.map((r) => r.sessionId));
      const next = kept.filter((r) => {
        const p = parentIdOfRow(r);
        return !p || present.has(p);
      });
      if (next.length === kept.length) return next;
      kept = next;
    }
  }
  return out;
}
