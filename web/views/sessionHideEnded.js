// SPDX-License-Identifier: AGPL-3.0-or-later
// The one small toggle of the Orchestrator graph and the
// cockpit that leaves the ended sessions (status killed or exited) out of both. Both views read ONE feed
// (sessionStore.js), so the whole change is this pure filter, called once by orchestratorBoard.js's renderRows() after
// partitionStale; nothing on the daemon changes.
//
//   hideEnded(rows) -> { shown, hidden, dimmed }
//     shown   rows to draw, in the order given. A row kept only because a descendant is kept comes back as a COPY
//             carrying `endedDim: true` (the cards draw it dimmed); no other row is touched.
//     hidden  the ended rows left out (their cards, their edges, their share of every count follow from this).
//     dimmed  Set of the session ids that were kept only for a descendant.
//
// An ended row stays while it still holds something the user must see: it is drawn yellow, "needs you" (needsInput), it has an open question (openQuestionCount > 0), a message not acted on
// (messageNotActedOn), or a kept row below it. The ancestors of every kept row stay too, so a
// session never loses its parent in the tree (the same walk as sessionStale.js's partitionStale, cycle-guarded).
// The "N hidden" figure counts the rows the board has LOADED (the feed's limit), not every ended session on the daemon.
//
//   loadHideEnded() / saveHideEnded(on)   the per-browser choice (localStorage), shared by the graph and the cockpit.
import { readKey, writeKey } from '../ui/prefs.js';

export const HIDE_ENDED_KEY = 'kaarne.orchestratorBoard.hideEnded';

export const isEnded = (row) => row?.status === 'killed' || row?.status === 'exited';

const parentOf = (row) => row.parentSessionId ?? row.spawnedBySessionId ?? null;

/** Does an ended row still hold something the user must see? */
export const holdsSomething = (row) => Boolean(row?.needsInput) || Number(row?.openQuestionCount) > 0 || Boolean(row?.messageNotActedOn);

export function hideEnded(rows) {
  const list = Array.isArray(rows) ? rows : [];
  const byId = new Map(list.map((r) => [r.sessionId, r]));
  const kept = new Set(); // ended rows that stay, for their own sake
  for (const r of list) if (!isEnded(r) || holdsSomething(r)) kept.add(r.sessionId);
  const dimmed = new Set();
  for (const r of list) {
    if (!kept.has(r.sessionId)) continue;
    const seen = new Set([r.sessionId]);
    for (let p = byId.get(parentOf(r)); p && !seen.has(p.sessionId); p = byId.get(parentOf(p))) {
      seen.add(p.sessionId);
      if (!kept.has(p.sessionId)) dimmed.add(p.sessionId);
    }
  }
  const shown = [];
  const hidden = [];
  for (const r of list) {
    if (dimmed.has(r.sessionId)) shown.push({ ...r, endedDim: true });
    else if (kept.has(r.sessionId)) shown.push(r);
    else hidden.push(r);
  }
  return { shown, hidden, dimmed };
}

export function loadHideEnded() {
  try { return readKey(HIDE_ENDED_KEY) === '1'; } catch { return false; }
}

export function saveHideEnded(on) {
  try { writeKey(HIDE_ENDED_KEY, on ? '1' : '0'); } catch { /* storage full/disabled -- the choice lasts for this page view */ }
}

/** The toggle's words: the label, and the title that says what the number counts. */
export function hideEndedWords(on, hiddenCount) {
  const label = on ? (hiddenCount > 0 ? `Ended hidden · ${hiddenCount}` : 'Ended hidden') : 'Hide ended';
  const title = on
    ? `${hiddenCount} ended (killed or exited) session${hiddenCount === 1 ? ' is' : 's are'} left out of the Graph and the Cockpit. `
      + 'A session that needs you (yellow), has an open question, a message not acted on, or a live session below it stays (dimmed when it stays only for the one below). '
      + 'The number counts the sessions this board has loaded, not every ended session on the daemon. Click to show them again.'
    : 'Leave the killed and exited sessions out of the Graph and the Cockpit (kept in this browser). A session that needs you (yellow), has an open question, a message not acted on or a live session below it stays.';
  return { label, title };
}
