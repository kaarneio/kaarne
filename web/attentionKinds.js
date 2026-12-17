// SPDX-License-Identifier: AGPL-3.0-or-later
// WHO A ROW WAITS FOR, and WHICH SECTION IT BELONGS TO.
//
// Pure: no DOM, no import (neither a view nor the api). Every consumer (the list, the sections, the cards, the panel, the
// Overview, the other counts) reads this one file, so the rule is written and tested once. The rules:
//
//   - A session waits for whoever launched it. An agent under a lead waits for its lead; a session with no lead waits for
//     the user; an Ask AI chat (isQuick) waits for nobody. A session that carries a pending approval waits for the user.
//   - A question waits for the user when the user rules it (ruled_by 'user'); any other ruler (an org-chart node such as
//     a lane's Overseer) means an agent rules it.
//   - The panel starts in "only what needs me": the sections flagged hiddenWhenOnlyMe leave the list then.
//   - "Tasks started" is a quiet kind: listed, folded, muted, never counted.
//
// ITEM SHAPE (the rows the list holds and the sections draw)
//
// @typedef {Object} NeedsYouItem
// @property {string}  id         kind + the thing it is about, unique in the list ('question:<id>', 'needs-input:<sessionId>')
// @property {string}  kind       what made the row: 'question' | 'needs-input' | 'ping' | 'thread' | 'draft-plans' | 'failed-job'
//                                | 'stuck' | 'unacked' | 'killed' | 'report' | 'session-update' | 'task-started'
// @property {string}  section    the key of its section in SECTIONS (sectionOf(item))
// @property {'you'|'lead'|'agent'|'nobody'} waitsFor  who the row waits for (sessionWaitsFor / questionWaitsFor)
// @property {string}  title      the row's one line, clipped
// @property {string}  fullTitle  the same, unclipped (the card shows it in full)
// @property {string}  now        what stands now ("recommended B: ...", "report 2 to its lead", "idle")
// @property {string|null} at     ISO time that sorts the row and that it shows
// @property {{key: string, title: string}} lane  the lane it belongs to (laneOf): the depth-1 ancestor, or {key: 'own'}
// @property {string=} sessionId  the session it is about, when it is about one
// @property {string=} planId     its plan, when it has one
// @property {string=} taskId     its task, when it has one
// @property {number=} n           how many things the row stands for (the folded Ask AI row, "N draft plans"); 1 when absent

/** Who a row waits for. */
export const WAITS_FOR = Object.freeze({ you: 'you', lead: 'lead', agent: 'agent', nobody: 'nobody' });

/** The key of a root session's lane: the user's own sessions, under no lead. */
export const OWN_LANE = 'own';

const present = (v) => v !== undefined && v !== null && v !== '';

/**
 * Who a session row waits for.
 *  - 'you'    it carries a pendingApproval (only a person may allow it), or it has no parentSessionId and is not isQuick
 *  - 'lead'   it has a parentSessionId: it was launched by an agent and reports to it
 *  - 'nobody' it is an Ask AI chat (isQuick): always idle between two of the user's questions
 * @param {{pendingApproval?: any, parentSessionId?: string|null, isQuick?: boolean}} row
 * @returns {'you'|'lead'|'nobody'}
 */
export function sessionWaitsFor(row) {
  if (row?.pendingApproval) return WAITS_FOR.you;
  if (present(row?.parentSessionId)) return WAITS_FOR.lead;
  if (row?.isQuick) return WAITS_FOR.nobody;
  return WAITS_FOR.you;
}

/**
 * Whether a session row asks the user: it is idle (needsInput) AND it waits for the user (sessionWaitsFor 'you').
 * An ended session (status killed or exited) asks nobody.
 * The one rule behind every "needs you" count and flag of the dashboard: a session that waits for its lead, or an
 * Ask AI chat, is idle but asks the user nothing. needsInput alone only says "the composer may send now".
 * @param {{needsInput?: boolean, pendingApproval?: any, parentSessionId?: string|null, isQuick?: boolean}} row
 * @returns {boolean}
 */
export function sessionNeedsYou(row) {
  // A session that has ended (killed or exited) asks nobody, whatever needsInput last said.
  if (row?.status === 'killed' || row?.status === 'exited') return false;
  return Boolean(row?.needsInput) && sessionWaitsFor(row) === WAITS_FOR.you;
}

/**
 * Who a question waits for: 'you' when the user rules it, else 'agent'.
 * A row without a ruled_by (an older daemon) is read as boardOrgGroups.js reads it: tier 3 never leaves the user.
 * @param {{ruled_by?: string|null, tier?: number}} q
 * @returns {'you'|'agent'}
 */
export function questionWaitsFor(q) {
  const ruler = q?.ruled_by;
  if (present(ruler)) return ruler === 'user' ? WAITS_FOR.you : WAITS_FOR.agent;
  return Number(q?.tier) === 3 ? WAITS_FOR.you : WAITS_FOR.agent;
}

// The marks are described, not drawn: shape (square | circle | outline | dashed), tone (amber = it waits for you, whatever the
// kind; blue; red; grey = nothing is asked) and glyph. The views map them to their own classes. Amber means "it waits for you".
const section = (s) => Object.freeze({ ...s, mark: Object.freeze(s.mark) });

/**
 * The sections, in the drawn order.
 *  key                the section's id
 *  label / short      its name in the list and on the kind's button of the filter bar
 *  mark               {shape, tone, glyph}
 *  counted            counts on the badge (the first four)
 *  hiddenWhenOnlyMe   leaves the list while "only what needs me" is on
 *  quietByDefault     starts quiet: folded, muted, not counted
 *  why                the one line in the section's header
 *  words              the noun of the foot line "N more need nothing from you: 1 for an agent to rule · ..."
 *  whyListed          the sentence "why it is listed" that ends the section's cards
 */
export const SECTIONS = Object.freeze([
  section({
    key: 'questions', label: 'Questions for you', short: 'Questions',
    mark: { shape: 'square', tone: 'amber', glyph: 'question' },
    counted: true, hiddenWhenOnlyMe: false, quietByDefault: false,
    why: 'a ruling only you can give', words: 'questions',
    whyListed: 'an open question that only you may rule (tier 3).',
  }),
  section({
    key: 'sessions', label: 'Sessions that ask you', short: 'Asks',
    mark: { shape: 'circle', tone: 'amber', glyph: 'terminal' },
    counted: true, hiddenWhenOnlyMe: false, quietByDefault: false,
    why: 'your own sessions, a permission, a ping', words: 'sessions',
    whyListed: 'nobody but you can give this session its next message: you launched it, or it waits for your permission.',
  }),
  section({
    key: 'messages', label: 'Messages', short: 'Messages',
    mark: { shape: 'square', tone: 'blue', glyph: 'mail' },
    counted: true, hiddenWhenOnlyMe: false, quietByDefault: false,
    why: 'unread threads written to you', words: 'messages',
    whyListed: 'an open thread with unread messages, written to you.',
  }),
  section({
    key: 'drafts', label: 'Draft plans', short: 'Drafts',
    mark: { shape: 'outline', tone: 'amber', glyph: 'plan' },
    counted: true, hiddenWhenOnlyMe: false, quietByDefault: false,
    why: 'promote or drop', words: 'draft plans',
    whyListed: 'a draft plan stays a draft until a person promotes it.',
  }),
  section({
    key: 'look', label: 'Worth a look', short: 'Look',
    mark: { shape: 'circle', tone: 'red', glyph: 'alert' },
    counted: false, hiddenWhenOnlyMe: false, quietByDefault: false,
    why: 'stuck, failed, killed: a lead acts first', words: 'worth a look',
    whyListed: 'nothing is asked of you yet; its lead or lane acts first.',
  }),
  section({
    key: 'agent-questions', label: 'Questions an agent rules', short: 'Agent rules',
    mark: { shape: 'dashed', tone: 'grey', glyph: 'question' },
    counted: false, hiddenWhenOnlyMe: true, quietByDefault: false,
    why: 'an org-chart node rules them, not you', words: 'for an agent to rule',
    whyListed: 'nothing is asked of you: the org chart gives this question to an agent. Take it over to make it yours (tier 3).',
  }),
  section({
    key: 'updates', label: 'Session updates', short: 'Updates',
    mark: { shape: 'outline', tone: 'grey', glyph: 'clock' },
    counted: false, hiddenWhenOnlyMe: true, quietByDefault: false,
    why: 'reported to their lead; nothing is asked of you', words: 'session updates',
    whyListed: 'nothing is asked of you: the session reported to its lead, or it is an Ask AI chat between two of your questions.',
  }),
  section({
    key: 'started', label: 'Tasks started', short: 'Started',
    mark: { shape: 'square', tone: 'blue', glyph: 'play' },
    counted: false, hiddenWhenOnlyMe: true, quietByDefault: true,
    why: 'an agent picked a task up', words: 'tasks started',
    whyListed: 'an announcement, nothing is asked: an agent picked this task up.',
  }),
]);

const SECTION_BY_KEY = new Map(SECTIONS.map((s) => [s.key, s]));

/** The section object for a key, or null. */
export function sectionByKey(key) { return SECTION_BY_KEY.get(key) ?? null; }

/**
 * The key of the section an item belongs to, from its kind and who it waits for; null for a kind this file does not know.
 *  question                       -> 'questions' (waitsFor you) | 'agent-questions' (an agent rules it)
 *  needs-input                    -> 'sessions' (waitsFor you) | 'updates' (its lead, or nobody: an Ask AI chat)
 *  ping                           -> 'sessions'
 *  thread                         -> 'messages'
 *  draft-plans                    -> 'drafts'
 *  failed-job, stuck, unacked, killed -> 'look'
 *  report (a new report), session-update -> 'updates'
 *  task-started                   -> 'started'
 * @param {{kind?: string, waitsFor?: string}} item
 * @returns {string|null}
 */
export function sectionOf(item) {
  switch (item?.kind) {
    case 'question': return item.waitsFor === WAITS_FOR.you ? 'questions' : 'agent-questions';
    case 'needs-input': return item.waitsFor === WAITS_FOR.you ? 'sessions' : 'updates';
    case 'ping': return 'sessions';
    case 'thread': return 'messages';
    case 'draft-plans': return 'drafts';
    case 'failed-job':
    case 'stuck':
    case 'unacked':
    case 'killed': return 'look';
    case 'report':
    case 'session-update': return 'updates';
    case 'task-started': return 'started';
    default: return null;
  }
}

function byIdGet(byId, id) {
  if (!byId) return undefined;
  return typeof byId.get === 'function' ? byId.get(id) : byId[id];
}

// The depth-1 ancestor-or-self of a row (the lane lead under the Chief), or null for a root session. A lead that is not in the
// list ends the walk at the highest known ancestor; a corrupt (cyclic) chain ends it as a root. Same walk as boardAttention.js.
function laneLead(row, byId) {
  if (!row || !present(row.parentSessionId)) return null;
  let node = row;
  for (let hops = 0; hops < 64; hops += 1) {
    const parent = byIdGet(byId, node.parentSessionId);
    if (!parent) return node;
    if (!present(parent.parentSessionId)) return node;
    node = parent;
  }
  return null;
}

/**
 * The lane a row belongs to: the sessionId of its depth-1 ancestor (itself when it is depth 1), 'own' for a root session.
 * @param {{sessionId?: string, parentSessionId?: string|null}} row
 * @param {Map<string, object>|Record<string, object>} byId the rows by sessionId
 * @returns {string}
 */
export function laneKey(row, byId) {
  const lead = laneLead(row, byId);
  return lead?.sessionId ?? OWN_LANE;
}

/**
 * The lane as the item carries it: {key, title}. The title is the lead's own title (its sessionId when it has none);
 * 'your own sessions' for 'own'.
 * @returns {{key: string, title: string}}
 */
export function laneOf(row, byId) {
  const lead = laneLead(row, byId);
  if (!lead) return { key: OWN_LANE, title: 'your own sessions' };
  return { key: lead.sessionId, title: lead.title || lead.sessionId };
}
