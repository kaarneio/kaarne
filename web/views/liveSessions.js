// SPDX-License-Identifier: AGPL-3.0-or-later
// web/views/liveSessions.js — NYS-W11c: the ONE count of "Live" sessions, shared by the Overview tile (views/overview.js) and the
// Sessions page tile (views/orchestratorSessions.js), so one word never sits on two numbers
// ("the Overview tile counts like the Sessions page: no quick chats; rotated sessions counted as one on BOTH pages").
//
// A session is live when its state key is one of LIVE_KEYS (sessionStateWords.js: needs you, active, idle). Quick chats (isQuick)
// are left out; a rotated lineage (predecessors and head, all in the rows) counts once, as its head (sessionTree.js
// collapseLineages). Only the rows given decide: no lineage fetch and no pending-lineage deferral, so the same rows give the same
// number on every page.
//
// Why a module of its own: sessionTree.js imports sessionStateWords.js, so the function cannot live in sessionStateWords.js
// without an import cycle; both consumers are views, and views/ is where sessionTree.js is.

import { collapseLineages } from './sessionTree.js';
import { sessionStateKey, LIVE_KEYS, LIVE_WORD } from '../ui/sessionStateWords.js';

/** The tile's word, from the state-words table (never typed in a view): "Live". */
export const LIVE_LABEL = LIVE_WORD[0].toUpperCase() + LIVE_WORD.slice(1);

/** The own sessions of a row list: quick chats left out, a rotated lineage collapsed to its head. */
export function ownSessions(rows) {
  return collapseLineages((Array.isArray(rows) ? rows : []).filter((r) => r && !r.isQuick));
}

/** The live sessions of a row list (the rows behind the "Live" number). */
export function liveSessions(rows) {
  return ownSessions(rows).filter((r) => LIVE_KEYS.includes(sessionStateKey(r)));
}
