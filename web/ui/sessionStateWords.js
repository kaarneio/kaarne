// SPDX-License-Identifier: AGPL-3.0-or-later
// web/ui/sessionStateWords.js — the ONE state -> word -> colour mapping of a session row.
//
// Every view that prints a session state word or picks a state class (the cards, the graph, the cockpit tree, the lanes, the
// bar, the Sessions page, the phone pages, the attention list) imports it from here. A view that carries its own word table
// fails web/sessionStateWords.test.mjs. DOM-free; the only import is the one-rule module attentionKinds.js.
//
// The table:
//   running, in a turn                              working  "active"    --state-working (blue)
//   sleeping (armed wait / sleep)                   sleeping "sleeping"  --state-provider (the violet of the codex chip)
//   alive between turns, it waits for its LEAD      idle     "idle"      quiet neutral, never counted as needing the user
//   alive between turns, no lead (the user's own), a pending permission                  needs-you "needs you"  yellow
//   status killed (stopped by a lead, the user or the daemon)     stopped "stopped"  red
//   exited by itself, exit code 0 or not captured   done     "done"      green
//   exited by itself with a non-zero exit code      failed   "failed"    red (a heuristic: the row serves no report outcome)
// The state KEY is also the CSS class suffix (card--state-<key>, lane-dot-<key>, data-state="<key>", var(--state-<key>)); the
// key 'working' keeps its name for the class family, its word is "active".
import { sessionNeedsYou } from '../attentionKinds.js';

/** @typedef {'needs-you'|'working'|'idle'|'sleeping'|'stopped'|'failed'|'done'} SessionStateKey */

/** The state keys in the order a count line and a legend list them. */
export const STATE_KEYS = Object.freeze(['needs-you', 'working', 'idle', 'sleeping', 'done', 'stopped', 'failed']);

/** key -> the word every view prints. */
export const STATE_WORDS = Object.freeze({
  'needs-you': 'needs you',
  working: 'active',
  idle: 'idle',
  sleeping: 'sleeping',
  stopped: 'stopped',
  failed: 'failed',
  done: 'done',
});

/** key -> chip / badge tone (chips.js TONE_CLASS, badge()). 'provider' is the violet. */
export const STATE_TONES = Object.freeze({
  'needs-you': 'warning',
  working: 'info',
  idle: 'neutral',
  sleeping: 'provider',
  stopped: 'critical',
  failed: 'critical',
  done: 'good',
});

/** The count word of a key ("3 need you"): only the first differs from the state word. */
export const COUNT_WORDS = Object.freeze({ ...STATE_WORDS, 'needs-you': 'need you' });

/**
 * The keys of a LIVE session: alive and not asleep, whether it is in a turn (active), between turns (idle) or asking
 * the user (needs you). The Sessions page tile and the side menu count these; the count's own word is LIVE_WORD ("live"), because
 * "active" is the word of one key of the three. A sleeper is alive too but is counted as sleeping, not live.
 */
export const LIVE_KEYS = Object.freeze(['needs-you', 'working', 'idle']);

/** The word of the live count ("3 of 7 sessions listed" under "Live"). Not a state word: it is the sum of three. */
export const LIVE_WORD = 'live';

/** Word of a state key; an unknown key reads as itself. */
export function stateWord(key) {
  return Object.hasOwn(STATE_WORDS, key) ? STATE_WORDS[key] : String(key ?? '');
}

/** Tone of a state key; an unknown key reads neutral. */
export function stateTone(key) {
  return Object.hasOwn(STATE_TONES, key) ? STATE_TONES[key] : 'neutral';
}

/** The tone of a session row's chip. */
export function sessionStateTone(row) {
  return stateTone(sessionStateKey(row));
}

const hasExitError = (row) => {
  const code = row?.exitCode;
  return typeof code === 'number' && Number.isFinite(code) && code !== 0;
};

/** Whether the row is a sleeper (status sleeping, or the legacy running + sleptAt). */
export function isSleeping(row) {
  return row?.status === 'sleeping' || (row?.status === 'running' && Boolean(row?.sleptAt));
}

/**
 * The state key of a session row. Status first: killed is "stopped" whatever its exitCode says; only an `exited` row with a
 * non-zero exit code is "failed" (a heuristic: a null code reads "done"). A live row is a sleeper, else asks the user
 * (sessionNeedsYou: idle AND waiting for the user, or a pending permission), else idle (between two turns, waiting for its
 * lead or an Ask AI chat), else working.
 * @param {object} row
 * @returns {SessionStateKey}
 */
export function sessionStateKey(row) {
  const status = row?.status;
  if (status === 'killed') return 'stopped';
  if (status === 'exited') return hasExitError(row) ? 'failed' : 'done';
  if (status === 'running' || status === 'sleeping') {
    if (isSleeping(row)) return 'sleeping';
    if (sessionNeedsYou(row) || row.pendingApproval) return 'needs-you';
    if (row.needsInput) return 'idle';
    return 'working';
  }
  return 'done'; // any other status: the row has ended
}

/**
 * @param {object} row
 * @returns {{key: SessionStateKey, word: string, tone: string}}
 */
export function sessionStateOf(row) {
  const key = sessionStateKey(row);
  return { key, word: STATE_WORDS[key], tone: STATE_TONES[key] };
}

/** The word of a session row. */
export function sessionStateWord(row) {
  return STATE_WORDS[sessionStateKey(row)];
}

/** Whether a session row is live (its key is one of LIVE_KEYS). */
export function sessionIsLive(row) {
  return LIVE_KEYS.includes(sessionStateKey(row));
}

/** An empty count map of every state key. */
export function emptyStateCounts() {
  return Object.fromEntries(STATE_KEYS.map((k) => [k, 0]));
}

/**
 * "3 need you · 6 active · 2 idle · 18 done · 1 stopped" (a zero is left out).
 * @param {Record<string, number>} counts - by state key
 */
export function stateCountsText(counts) {
  return STATE_KEYS.filter((k) => counts?.[k] > 0).map((k) => `${counts[k]} ${COUNT_WORDS[k]}`).join(' · ');
}
