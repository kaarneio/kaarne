// SPDX-License-Identifier: AGPL-3.0-or-later
// The board's "Needs you" panel: one list of
// everything that is waiting for the user, one of what is worth a look.
// Every item is ONE row under two group lines
// that fold, and a row OPENS IN PLACE into a card (its facts; Peek; Open session, Open the thread or, for a question, its text
// and options and "Rule it" as a link to where it is ruled). The links open the existing surfaces (a session, a plan, the Inbox
// rail section); nothing is answered or ruled here (the board leads, it does not rule). The same module is mounted in all three
// board modes (Graph, Cockpit, Lanes), so it knows nothing about
// the panel kit or a layout: it imports neither ui/panelLayout.js nor
// ui/panels.js (a test reads this file's imports to hold that line). The
// mount decorates its panel through the host's setBadge/setSummary, which
// orchestratorBoard.js feeds from attentionBadge()/attentionSummary() below.
//
// Three halves:
//   deriveAttention(...)  pure   rows/jobs/threads/questions -> { needs, look, more }
//                                (every item also says its section, waitsFor, now and lane; `more` holds what
//                                the board's two lists do not: a started task, an agent that reported and works on)
//   attentionPanel(...)   DOM    the two headed lists
//   createAttentionFeed() I/O    the inbox threads come from inboxStore.js (a
//                                subscriber: no request of its own);
//                                GET /api/work/questions?status=open
//                                every 30 s, plans once; no request while
//                                document.hidden (the sessionStore.js rule).
//                                Given a `questionsStore` the feed reads no questions itself:
//                                it subscribes to that one shared read, so the
//                                board and the rail's panel make ONE request
//                                per 30 s between them.

import { el } from '../dom.js';
import { stateWord, stateTone, sessionStateKey } from '../ui/sessionStateWords.js'; // The one state -> word table
import { chip } from '../ui/chips.js';
import { navigateHash } from '../ui/tabRoute.js';
import { unseenReport } from './sessionChildren.js';
import { isQuestionNotice } from './questionNotice.js';
import { inboxStore as sharedInboxStore } from '../inboxStore.js';
import { NOTIFY_ATTR } from '../ui/notifyTab.js'; // The row's anchor is a notification target
import {
  WAITS_FOR, sectionOf, sessionWaitsFor, sessionNeedsYou, questionWaitsFor, laneOf as laneInfoOf,
} from '../attentionKinds.js'; // who a row waits for, which section it belongs to, which lane

export const KILLED_WINDOW_MS = 24 * 60 * 60 * 1000;
export const QUESTIONS_POLL_MS = 30000;
export const JOBS_LIMIT = 50;
// The per-browser "seen" map of started tasks (sessionId -> stamp). The reader marks a task seen; deriveAttention
// then leaves it out of `more`. Nothing here writes it.
export const STARTED_SEEN_KEY = 'kaarne.attention.startedSeen';
const TITLE_MAX = 110;

// What each kind says it is, in the row's own chip.
export const KIND_LABEL = {
  'needs-input': stateWord('needs-you'),
  question: 'open question',
  thread: 'message',
  'failed-job': 'failed job',
  stuck: 'stuck?',
  unacked: 'message not acted on',
  killed: stateWord('stopped'), // A killed session reads "stopped"
  report: 'new report',
};

function ms(stamp) {
  if (stamp == null || stamp === '') return NaN;
  return Date.parse(stamp);
}

function clip(text) {
  const s = String(text ?? '').replace(/\s+/g, ' ').trim();
  return s.length > TITLE_MAX ? `${s.slice(0, TITLE_MAX - 1)}…` : s;
}

// The text uncut, whitespace folded as clip() folds it: a question's and a thread's `fullTitle` (the
// rail card shows the title in full). The board draws `title` only.
function unclipped(text) {
  return String(text ?? '').replace(/\s+/g, ' ').trim();
}

function sessionHref(sessionId) {
  return `#/orchestrator/${encodeURIComponent(sessionId)}`;
}

function planHref(planId) {
  return planId ? `#/work/plans/${encodeURIComponent(planId)}` : '#/work/questions';
}

// The plan a session row belongs to: a task row carries origin.planId, a plan
// row (an Overseer) carries the plan itself as its origin.
function planOf(row) {
  const o = row?.origin;
  if (!o) return null;
  return o.planId ?? (o.kind === 'plan' ? o.id : null) ?? null;
}

// The depth-1 ancestor-or-self of a row (the lane lead under the Chief), or
// null when the row is itself the root. Cycle-safe (a corrupt chain stops).
function laneOf(row, byId) {
  if (!row?.parentSessionId) return null;
  let node = row;
  for (let hops = 0; hops < 64; hops += 1) {
    const parent = byId.get(node.parentSessionId);
    if (!parent) return node; // the lead is not in the list: the highest known ancestor is the lane
    if (!parent.parentSessionId) return node;
    node = parent;
  }
  return null;
}

// role + lane name when the row has a lead ("Implementer · Overseer P — plan
// 82 board build"); a lane lead itself only says its role (its title IS the
// lane); a root session only its role.
function whoOf(row, byId) {
  const lane = laneOf(row, byId);
  const laneName = lane && lane.sessionId !== row.sessionId ? (lane.title || lane.sessionId) : null;
  return [row.role, laneName].filter(Boolean).join(' · ');
}

// Every item carries an id of its own: kind + the thing it is about. The
// same session can be in two tiers (needs-input and stuck), so the kind is
// part of the id. The attentionStore (attentionStore.js) keys its rows by it.
function sessionItem(kind, tone, row, byId, at, now) {
  return {
    id: `${kind}:${row.sessionId}`,
    kind, tone, title: row.title || row.sessionId, who: whoOf(row, byId), at,
    href: sessionHref(row.sessionId), sessionId: row.sessionId, planId: planOf(row),
    state: sessionStateKey(row), // The state chip of the opened card
    ...annotation(kind, sessionWaitsFor(row), now, laneInfoOf(row, byId)),
  };
}

// --- section, waitsFor, now, lane -------------------------------------------------------------------------

// The four fields every item carries. `section` follows from the kind and who the item waits for (attentionKinds.js).
function annotation(kind, waitsFor, now, lane) {
  return { section: sectionOf({ kind, waitsFor }), waitsFor, now, lane };
}

// What a lead is called in a row's second cell: "the Chief" for the Chief, the lead's title otherwise, "lead <id8>" when the
// lead is not in the list or has no title.
function leadTitle(row, byId) {
  const lead = byId.get(row?.parentSessionId);
  if (!lead) return row?.parentSessionId ? `lead ${String(row.parentSessionId).slice(0, 8)}` : '';
  if (lead.role === 'Chief') return 'the Chief';
  return lead.title || `lead ${String(lead.sessionId).slice(0, 8)}`;
}

// "report 2 → <lead> · idle" for an agent that reported and waits for its lead; "· working again" when it runs on (no
// needsInput). Without a report: "idle · waits for <lead>".
function reportNow(row, byId) {
  const n = Number(row?.reportSeq);
  const lead = leadTitle(row, byId);
  const state = row?.needsInput ? 'idle' : 'working again';
  if (n > 0 && lead) return `report ${n} → ${lead} · ${state}`;
  return lead ? `${state} · waits for ${lead}` : state;
}

// The second cell of a needs-input row: whom the session waits for.
function needsInputNow(row, byId) {
  if (row.pendingApproval) return 'waits for your permission';
  const waitsFor = sessionWaitsFor(row);
  if (waitsFor === WAITS_FOR.lead) return reportNow(row, byId);
  if (waitsFor === WAITS_FOR.nobody) return 'Ask AI chat · idle';
  return 'your own session · idle';
}

// A question's second cell: the recommended option ("recommended B: words") and the proposals that wait; a question an agent
// rules says who rules it.
function questionNow(q, waitsFor) {
  if (waitsFor !== WAITS_FOR.you) return `${q.ruled_by ?? 'an agent'} rules it${q.tier != null ? ` · tier ${q.tier}` : ''}`;
  const n = Array.isArray(q.proposals) ? q.proposals.length : 0;
  const count = n ? `${n} proposal${n === 1 ? '' : 's'}` : '';
  const opt = (Array.isArray(q.options) ? q.options : []).find((o) => o?.recommended);
  if (!opt) return count || 'no proposal yet';
  const label = unclipped(opt.label);
  const m = /^(\S{1,3})\s+[—–-]\s+(.*)$/.exec(label);
  return `recommended${m ? ` ${m[1]}: ${m[2]}` : `: ${label}`}${count ? ` · ${count}` : ''}`;
}

// What an opened question card reads: the question's text, its options, the tier and who rules it. Read-only.
function questionDetail(q) {
  const options = (Array.isArray(q.options) ? q.options : []).map((o, i) => ({
    label: unclipped(o?.label) || `Option ${i + 1}`, body: String(o?.body ?? '').trim(), recommended: Boolean(o?.recommended),
  }));
  return { body: String(q.body ?? '').trim(), options, tier: q.tier ?? null, ruledBy: q.ruled_by ?? null };
}

// The lead of a plan is the lane its questions belong to: the session whose origin is that plan.
function planLeads(list) {
  const out = new Map();
  for (const r of list) if (r?.origin?.kind === 'plan' && r.origin.id && !out.has(r.origin.id)) out.set(r.origin.id, r);
  return out;
}

// The daemon's "Question router" thread, one per tier-3 question, is no item (the question is the row). The rule has ONE
// definition, views/questionNotice.js; the Threads list folds the same threads with it.

// The draft plans as one item: "N draft plans" in Waiting for
// you, holding the plans. Newest plan's stamp sorts it. Nothing when none.
function draftPlansItem(plans, lane) {
  const list = plans.filter((p) => p?.plan_id);
  if (list.length === 0) return null;
  const n = list.length;
  const stamps = list.map((p) => ms(p.created_at)).filter((x) => !Number.isNaN(x));
  const at = stamps.length ? new Date(Math.max(...stamps)).toISOString() : null;
  return {
    id: 'draft-plans', kind: 'draft-plans', tone: 'warning',
    title: `${n} draft plan${n === 1 ? '' : 's'}`, who: '', at,
    href: '#/work/plans', plans: list,
    ...annotation('draft-plans', WAITS_FOR.you, 'only a person promotes a plan', lane),
  };
}

function byNewest(a, b) {
  const x = ms(a.at);
  const y = ms(b.at);
  if (Number.isNaN(x) && Number.isNaN(y)) return 0;
  if (Number.isNaN(x)) return 1;
  if (Number.isNaN(y)) return -1;
  return y - x;
}

// Pure. `reportSeen` is sessionChildren's CHILD_REPORT_SEEN map, `jobsSeenAt`
// the finishedAt stamp stored when the user last had the build jobs in front of
// them (null = never: a failed job counts until a stamp exists — buildBadge's
// rule, sessionActivity.js). `planTitles` (planId -> title) and `now` are
// optional. `draftPlans` (the plans in draft, rows of { plan_id, title,
// created_at }) is optional: without it the result is exactly as before.
// Every item also says its `section`, `waitsFor`, `now` (the row's second cell) and `lane`; `startedSeen`
// (sessionId -> stamp, STARTED_SEEN_KEY) holds the started tasks the reader has seen. `needs` and `look` keep their members
// and order (the board reads them) except that a daemon question notice thread is no item: the question is the row, and
// that a session that waits for its lead or nobody and a question an agent rules are in `more`, not `needs`. `more`
// holds those, a started task (a running session whose origin is a task, until it ends or is marked seen) and an agent under a lead
// that reported and works on (reportSeq above 0, no needsInput) when `look` does not hold it as a new report.
export function deriveAttention({
  rows = [], jobs = [], threads = [], questions = [], reportSeen = {}, jobsSeenAt = null,
  planTitles = {}, draftPlans = [], startedSeen = {}, now = Date.now(),
} = {}) {
  const list = Array.isArray(rows) ? rows : [];
  const byId = new Map(list.map((r) => [r.sessionId, r]));
  const own = laneInfoOf(null, byId);
  const leads = planLeads(list);
  const needs = [];
  const look = [];
  const more = [];

  for (const row of list) {
    // An idle session that waits for its lead (or an Ask AI chat) asks the user nothing: `more`, not `needs`.
    if (row.needsInput) (sessionNeedsYou(row) ? needs : more).push(sessionItem('needs-input', 'warning', row, byId, row.updatedAt, needsInputNow(row, byId)));
  }
  for (const q of Array.isArray(questions) ? questions : []) {
    if (q?.status !== 'open') continue;
    const waitsFor = questionWaitsFor(q);
    const lead = q.plan_id ? leads.get(q.plan_id) : null;
    // A question an agent rules asks the user nothing either.
    (waitsFor === WAITS_FOR.you ? needs : more).push({
      id: `question:${q.question_id}`,
      kind: 'question', tone: 'warning', title: clip(q.title) || q.question_id,
      fullTitle: unclipped(q.title) || q.question_id,
      who: q.plan_id ? (planTitles?.[q.plan_id] ?? q.plan_id) : '',
      at: q.updated_at ?? q.created_at, href: planHref(q.plan_id), planId: q.plan_id ?? null,
      question: questionDetail(q), // What the opened card reads (its text and options)
      ...annotation('question', waitsFor, questionNow(q, waitsFor), lead ? laneInfoOf(lead, byId) : own),
    });
  }
  for (const t of Array.isArray(threads) ? threads : []) {
    if (t?.state !== 'open' || !(t.unreadCount > 0)) continue;
    if (isQuestionNotice(t)) continue;
    const who = [t.senderRole, t.senderTitle].filter(Boolean).join(' · ') || (t.senderDeleted ? 'a deleted session' : '');
    const origin = t.originSessionId ? byId.get(t.originSessionId) : null;
    needs.push({
      id: `thread:${t.threadId}`,
      kind: 'thread', tone: 'warning', title: clip(t.lastMessageText) || 'Message thread', who,
      fullTitle: unclipped(t.lastMessageText) || 'Message thread',
      at: t.lastActivityAt, href: '#/inbox', open: { thread: t.threadId },
      sessionId: t.originSessionId ?? undefined, planId: t.origin?.planId ?? undefined,
      ...annotation('thread', WAITS_FOR.you, `${t.unreadCount} unread`, origin ? laneInfoOf(origin, byId) : own),
    });
  }

  const drafts = draftPlansItem(Array.isArray(draftPlans) ? draftPlans : [], own);
  if (drafts) needs.push(drafts);

  const seenMs = ms(jobsSeenAt);
  const jobList = Array.isArray(jobs) ? jobs : [];
  for (let i = 0; i < jobList.length; i += 1) {
    const j = jobList[i];
    if (j?.status !== 'failed') continue;
    const finished = ms(j.finishedAt);
    if (!(Number.isNaN(seenMs) || (!Number.isNaN(finished) && finished > seenMs))) continue;
    const owner = byId.get(j.sessionId);
    look.push({
      id: `failed-job:${j.jobId ?? `#${i}`}`,
      kind: 'failed-job', tone: 'critical',
      title: `${j.action ?? 'job'} failed${j.verdict ? ` (${j.verdict})` : ''}`,
      who: owner ? whoOf(owner, byId) : '',
      at: j.finishedAt, href: j.sessionId ? sessionHref(j.sessionId) : '#/orchestrator',
      sessionId: j.sessionId ?? undefined, planId: owner ? planOf(owner) : undefined,
      ...(owner ? { state: sessionStateKey(owner) } : {}),
      ...annotation('failed-job', owner ? sessionWaitsFor(owner) : WAITS_FOR.you, 'failed job · finished after you last looked', owner ? laneInfoOf(owner, byId) : own),
    });
  }
  for (const row of list) {
    if (row.stuckHint) look.push(sessionItem('stuck', 'warning', row, byId, row.updatedAt, typeof row.stuckHint === 'string' ? `stuck? ${row.stuckHint}` : 'stuck?'));
    if (row.messageNotActedOn) look.push(sessionItem('unacked', 'warning', row, byId, row.updatedAt, 'message not acted on'));
    if (row.status === 'killed') {
      const at = ms(row.updatedAt);
      if (!Number.isNaN(at) && now - at <= KILLED_WINDOW_MS) look.push(sessionItem('killed', 'critical', row, byId, row.updatedAt, stateWord('stopped')));
    }
    const unseen = unseenReport(row, reportSeen);
    if (unseen) look.push(sessionItem('report', 'info', row, byId, row.updatedAt, reportNow(row, byId)));

    // `more`: what neither list holds.
    if (row.status === 'running' && !row.isQuick && row.origin?.kind === 'task' && !startedSeen?.[row.sessionId]) {
      const planId = planOf(row);
      const lead = byId.get(row.parentSessionId);
      more.push({
        id: `task-started:${row.sessionId}`,
        kind: 'task-started', tone: 'info', title: row.origin.title || row.title || row.sessionId, who: row.role ?? '',
        at: row.createdAt ?? row.updatedAt, href: sessionHref(row.sessionId), sessionId: row.sessionId, planId,
        taskId: row.origin.id ?? undefined,
        ...annotation('task-started', WAITS_FOR.nobody,
          `${planId ? (planTitles?.[planId] ?? planId) : 'no plan'} · ${lead ? (lead.title || leadTitle(row, byId)) : 'your own session'}`,
          laneInfoOf(row, byId)),
      });
    }
    if (!unseen && row.parentSessionId && Number(row.reportSeq) > 0 && !row.needsInput && row.status === 'running') {
      more.push(sessionItem('session-update', 'info', row, byId, row.updatedAt, reportNow(row, byId)));
    }
  }

  needs.sort(byNewest);
  look.sort(byNewest);
  more.sort(byNewest);
  return { needs, look, more };
}

export function attentionBadge(result) {
  const n = result?.needs?.length ?? 0;
  return n > 0 ? { tone: 'warning', count: n } : null;
}

export function attentionSummary(result) {
  const n = result?.needs?.length ?? 0;
  const l = result?.look?.length ?? 0;
  if (n === 0 && l === 0) return 'nothing waiting';
  return `${n} waiting for you · ${l} worth a look`;
}

// --- DOM ---------------------------------------------------------------------

const EMPTY_LINE = {
  needs: 'Nothing is waiting for you.',
  look: 'Nothing else worth a look.',
};

// The two group lines, as the drawing's: what the group holds, in the words of the row's own chip.
const TIERS = {
  needs: { heading: 'Waiting for you', kinds: ['needs-input', 'question', 'thread'] },
  look: { heading: 'Worth a look', kinds: ['failed-job', 'stuck', 'unacked', 'killed', 'report'] },
};
const kindWord = (kind) => KIND_LABEL[kind] ?? (kind === 'draft-plans' ? 'draft plans' : kind);
const whyOf = (id) => TIERS[id].kinds.map(kindWord).join(' · ');

// The reader's choices on the panel: the rows that are open and the groups that are folded. A repaint (the derivation changed)
// builds the panel again, so the choices live outside it: one pair for the board's card, one for the bare lists of the lanes
// (a caller may pass its own `ui`). Kept for the page's life, never stored.
const sharedUi = { board: { open: new Set(), folded: new Set() }, lane: { open: new Set(), folded: new Set() } };

const cardIdOf = (item) => `attn-card-${String(item.id ?? 'x').replace(/[^\w-]+/g, '-')}`;

// The drawing prints a time as the clock when it is today, else the day and the clock ("Mon D HH:MM"); the title holds it in full.
function whenWords(at, now = Date.now()) {
  const t = ms(at);
  if (Number.isNaN(t)) return { text: '', title: '' };
  const d = new Date(t);
  const today = new Date(now);
  const pad = (n) => String(n).padStart(2, '0');
  const clock = `${pad(d.getHours())}:${pad(d.getMinutes())}`;
  const sameDay = d.getFullYear() === today.getFullYear() && d.getMonth() === today.getMonth() && d.getDate() === today.getDate();
  const text = sameDay ? clock : `${d.toLocaleDateString(undefined, { day: 'numeric', month: 'short' })} ${clock}`;
  return { text, title: d.toLocaleString() };
}

// The bold lead and the muted rest of a title ("Names: which way?"): the text up to the first colon when that is short, else
// the whole title is the lead. The two parts together are the title, character for character.
function titleCut(text) {
  const s = String(text ?? '');
  const i = s.indexOf(': ');
  return i > 0 && i < 60 ? [s.slice(0, i + 1), s.slice(i + 1)] : [s, ''];
}

// "Peek": picks the session on the board and brings its Peek card into view (?pick=, the board's own pick). The board answers the
// event `kaarne:board-pick` by picking and scrolling (it cancels the event to say so). A board that does not listen yet leaves the
// event alone and the pick goes through the address, as a link to #/orchestrator?pick=<id> would.
export const BOARD_PICK_EVENT = 'kaarne:board-pick';

export function pickHash(sessionId, hash = globalThis.location?.hash ?? '') {
  const [path, query = ''] = String(hash).split('?');
  const params = path === '#/orchestrator' ? new URLSearchParams(query) : new URLSearchParams();
  params.set('pick', sessionId);
  return `#/orchestrator?${params}`;
}

function peekSession(sessionId, from) {
  const detail = { sessionId };
  const ev = typeof CustomEvent === 'function'
    ? new CustomEvent(BOARD_PICK_EVENT, { bubbles: true, cancelable: true, detail })
    : Object.assign(new Event(BOARD_PICK_EVENT, { bubbles: true, cancelable: true }), { detail });
  from.dispatchEvent(ev);
  if (ev.defaultPrevented) return;
  const target = pickHash(sessionId);
  if (globalThis.location?.hash === target) {
    globalThis.document?.querySelector?.('[data-panel-id="peek"]')?.scrollIntoView?.({ block: 'start', behavior: 'smooth' });
  } else navigateHash(target);
}

const fact = (label, value) => el('div', { class: 'attn-fact' }, el('span', { class: 'attn-k' }, label), el('div', { class: 'attn-v' }, value));

// A link of the card. It opens as a notification target (a new dashboard tab, Settings -> Me) except where the rail takes it.
function cardLink(text, href, { primary = false, notify = true, onclick = null, label = null } = {}) {
  const attrs = { class: `btn btn-small attn-act${primary ? ' btn-primary' : ''}`, href, title: label };
  if (notify) attrs[NOTIFY_ATTR] = '1';
  if (onclick) attrs.onclick = onclick;
  return el('a', attrs, text);
}

// The card a row opens into: the head (a chevron that closes it, the title, what the session is in, Peek, the link), then the title
// in full, the facts and, for a question, its text and options. Everything is a link or a reading: nothing is sent from here.
function cardNode(item, { openThread, railAvailable, now, close }) {
  const [lead, rest] = titleCut(item.title);
  const when = whenWords(item.at, now);
  const bodyId = `${cardIdOf(item)}-body`;
  const chev = el('button', {
    class: 'attn-chev', type: 'button', 'aria-expanded': 'true', 'aria-controls': bodyId,
    'aria-label': `Collapse ${item.title}`, title: 'Collapse this card',
  }, el('span', { 'aria-hidden': 'true' }, '▸'));
  chev.addEventListener('click', close);

  const acts = [];
  if (item.state) acts.push(chip(stateWord(item.state), { tone: stateTone(item.state) }));
  if (item.kind === 'question') acts.push(chip('open', { tone: item.waitsFor === WAITS_FOR.you ? 'warning' : 'neutral' }));
  if (item.sessionId) {
    acts.push(el('button', {
      class: 'btn btn-small attn-act attn-peek', type: 'button', title: 'Picks this session in the tree and shows it in the Peek card',
      onclick: (ev) => peekSession(item.sessionId, ev.currentTarget ?? chev),
    }, 'Peek'));
  }
  if (item.kind === 'question') {
    acts.push(cardLink('Rule it', item.href, { primary: true, label: 'Goes to where the question is ruled; the board itself rules nothing' }));
  } else if (item.kind === 'thread') {
    const viaRail = Boolean(item.open?.thread && openThread);
    acts.push(cardLink('Open the thread', item.href, {
      primary: true, notify: !viaRail,
      onclick: viaRail ? (ev) => {
        if (railAvailable && !railAvailable()) return; // no rail: the href (#/inbox) navigates as usual
        ev.preventDefault();
        openThread(item.open.thread);
      } : null,
    }));
  } else if (item.kind === 'draft-plans') {
    acts.push(cardLink('Open the plans', item.href, { primary: true }));
  } else if (item.sessionId) {
    acts.push(cardLink('Open session', item.href, { primary: true }));
  }

  const facts = [
    fact('Why it is here', kindWord(item.kind)),
    fact('Who', item.who || (item.lane && item.lane.key !== 'own' ? item.lane.title : '') || 'you'),
    fact('Since', el('span', { title: when.title || null }, when.text || '—')),
    fact('Now', item.now || '—'),
  ];
  const q = item.question;
  const fullLabel = item.kind === 'thread' ? 'Message' : item.kind === 'question' ? 'Question' : 'Title in full';
  const body = [
    el('div', { class: 'attn-fulltitle' }, el('span', { class: 'attn-k' }, fullLabel), item.fullTitle ?? item.title),
    el('div', { class: 'attn-facts' }, ...facts),
  ];
  if (q) {
    const ruler = q.ruledBy ? `${q.ruledBy}${q.tier != null ? ` · tier ${q.tier}` : ''}` : (q.tier != null ? `tier ${q.tier}` : '—');
    body.push(el('div', { class: 'attn-facts attn-qfacts' }, fact('Ruled by', ruler)));
    if (q.body) body.push(el('p', { class: 'attn-lead' }, q.body));
    if (q.options.length) {
      body.push(el('div', { class: 'attn-qopts', role: 'list', 'aria-label': 'Options' }, ...q.options.map((o) => el('div', {
        class: `attn-qopt${o.recommended ? ' rec' : ''}`, role: 'listitem',
      },
      el('span', { class: 'attn-radio', 'aria-hidden': 'true' }),
      el('div', { class: 'attn-qopt-text' },
        el('div', { class: 'attn-ol' }, o.label, o.recommended ? [' ', el('span', { class: 'attn-tag' }, 'recommended')] : null),
        o.body ? el('div', { class: 'attn-ob' }, o.body) : null)))));
    }
  }
  if (item.kind === 'draft-plans' && Array.isArray(item.plans)) {
    body.push(el('ul', { class: 'attn-plans' }, ...item.plans.map((p) => el('li', {}, p.title || p.plan_id))));
  }

  return el('div', { class: `attn-card attn-card-${item.kind}`, id: cardIdOf(item), 'data-state': 'expanded' },
    el('div', { class: 'attn-chead' },
      chev,
      el('div', { class: 'attn-ctitle' }, el('span', { class: 'attn-ctext', title: item.title }, el('b', {}, lead), rest ? el('span', { class: 'rest' }, rest) : null)),
      el('div', { class: 'attn-cact' }, ...acts)),
    el('div', { class: 'attn-cbody', id: bodyId }, ...body));
}

// One item: a row (kind | title | what stands now | when) and, while it is open, its card under it. A click or Enter / Space on the
// row opens and closes the card in place; the choice is kept in `ui` so that a repaint draws it again.
function itemRow(item, deps) {
  const { ui, now } = deps;
  const when = whenWords(item.at, now);
  const [lead, rest] = titleCut(item.title);
  const tone = item.tone === 'critical' ? 'critical' : item.tone === 'warning' ? 'warning' : 'neutral';
  const row = el('div', {
    class: `attn-row attn-row-${item.kind} attn-edge-${item.tone ?? 'info'}`, role: 'button', tabindex: '0',
    'aria-expanded': 'false', 'data-kind': item.kind, 'data-id': item.id, 'data-href': item.href,
  },
  el('span', { class: `attn-kind badge badge-${tone}` }, kindWord(item.kind)),
  el('span', { class: 'attn-main' }, el('span', { class: 'attn-title', title: item.title }, rest ? [el('b', {}, lead), el('span', { class: 'rest' }, rest)] : el('b', {}, lead))),
  el('span', { class: 'attn-now' }, item.now ?? ''),
  el('span', { class: 'attn-at muted small', title: when.title || null }, when.text));
  const li = el('li', { class: 'attn-item', 'data-id': item.id }, row);

  let card = null;
  // `reader`: the reader opened or closed it (a click, a key), not a repaint drawing it again; then the list it scrolls in is sized
  // to the open card and the card is brought into that list's view.
  const setOpen = (open, reader = false) => {
    if (open) ui.open.add(item.id); else ui.open.delete(item.id);
    row.setAttribute('aria-expanded', open ? 'true' : 'false');
    row.classList.toggle('is-open', open);
    if (open && !card) {
      card = cardNode(item, { ...deps, close: () => { setOpen(false, true); row.focus?.(); } });
      row.setAttribute('aria-controls', cardIdOf(item));
      li.append(card);
    } else if (!open && card) {
      ui.cardRo?.unobserve(card);
      card.remove();
      card = null;
      row.removeAttribute('aria-controls');
    }
    if (!open) openHeights(ui).delete(item.id);
    if (reader) {
      sizeOpenCards(li.parentNode, ui);
      if (open) revealInList(li.parentNode, li);
    }
  };
  row.addEventListener('click', () => setOpen(!ui.open.has(item.id), true));
  row.addEventListener('keydown', (ev) => {
    if (ev.key !== 'Enter' && ev.key !== ' ') return;
    ev.preventDefault();
    setOpen(!ui.open.has(item.id), true);
  });
  if (ui.open.has(item.id)) setOpen(true);
  return li;
}

function tierNode(id, items, deps) {
  const { ui } = deps;
  const det = el('details', { class: `attn-tier attn-tier-${id}`, 'data-tier': id },
    el('summary', { class: 'attn-grp-h' },
      el('span', { class: `attn-dot attn-dot-${id}`, 'aria-hidden': 'true' }),
      el('h3', { class: 'attn-heading' }, TIERS[id].heading, el('span', { class: 'attn-count muted small' }, String(items.length))),
      el('span', { class: 'attn-why muted small' }, whyOf(id))),
    items.length
      ? openSized(el('ul', { class: 'attn-list' }, ...items.map((it) => itemRow(it, deps))), items, ui)
      : el('p', { class: 'muted small attn-empty' }, EMPTY_LINE[id]));
  det.open = !ui.folded.has(id);
  // A fold made by the reader is told once; setting `open` while drawing fires a toggle too, which must not be read as a choice.
  det.addEventListener('toggle', () => { if (det.open) ui.folded.delete(id); else ui.folded.add(id); });
  return det;
}

// openThread(threadId): opens that thread in the rail's Inbox section.
// railAvailable(): false at 800 px and below and on bare routes — "Open the thread" then follows its href (#/inbox).
// card: true = the list is a card of its own (.surf — the board's Needs you panel, its one
// leaf card under the card system); false (default) = a bare list inside someone else's card (a lane's attention).
// ui: { open: Set, folded: Set } — the rows that are open and the groups that are folded; by default one pair for the
// board's card and one for the lanes' lists, so that a repaint keeps what the reader opened.
export function attentionPanel({ result, openThread = null, railAvailable = null, card = false, ui = null, now = Date.now() } = {}) {
  const deps = { openThread, railAvailable, ui: ui ?? (card ? sharedUi.board : sharedUi.lane), now };
  const r = result ?? { needs: [], look: [] };
  // The card's lists scroll; the reader's place is read from the card this one replaces while that one is still on the page
  const place = card ? placeOf(deps.ui) : null;
  const node = el('div', { class: card ? 'attn-panel surf' : 'attn-panel' },
    card ? el('p', { class: 'attn-hint muted small' }, 'what waits for a ruling or a reply, then what is worth a look · a row opens in place') : null,
    tierNode('needs', r.needs, deps),
    tierNode('look', r.look, deps));
  if (card) {
    deps.ui.drawn = node;
    // the caller puts the card on the page in the same task (replace(slot, attentionPanel(...))); the place is given back after
    // that and before the next frame is drawn
    if (typeof queueMicrotask === 'function') queueMicrotask(() => restorePlace(node, place, deps.ui));
  }
  return node;
}

// --- The reader's place in the card's scrolling lists ----------------
// The board draws the card again whenever the derivation changes (one row's activity moves on, at the next 4 s poll), and new
// lists start at their top. Over a repaint this keeps what the page kept before the lists scrolled: each list's place (the scrollTop
// that keeps the most of what the reader saw where it stood, whichever row changed: placeTop; a list at its top stays at its top), the open cards
// (ui.open) and the keyboard focus when it was in the card (the same row, the same control of its card). An open card makes
// its list 4.5 rows plus that card tall (style.css, --attn-open-h, set here in px through the CSSOM), and the
// reader's own open brings the row and its card into the list's view.
const FOCUSABLE = 'summary, button, a[href], [tabindex]';
const openHeights = (ui) => (ui.openH ??= new Map()); // item id -> the block height of its open card in px (for the next drawing)
const listOf = (node, id) => node.querySelector?.(`:scope > .attn-tier-${id} > .attn-list`) ?? null;
const itemIn = (list, id) => [...(list?.children ?? [])].find((li) => li.getAttribute?.('data-id') === id) ?? null;
const topIn = (list, child) => child.getBoundingClientRect().top - list.getBoundingClientRect().top - (list.clientTop || 0) + list.scrollTop;

// a new list carries the open cards' height of the last drawing at once (no frame with a short list); measured again once drawn
function openSized(list, items, ui) {
  const h = Math.max(0, ...items.filter((it) => ui.open.has(it.id)).map((it) => openHeights(ui).get(it.id) ?? 0));
  if (h > 0) list.style?.setProperty?.('--attn-open-h', `${Math.ceil(h)}px`);
  return list;
}

// an open card whose width changes (a window resize re-wraps its text) is measured again, so its list keeps the room for the whole card; one observer
// per ui, its targets the open cards on the page (a card that left the page is dropped when it is seen)
function cardWatch(ui) {
  if (ui.cardRo === undefined) {
    ui.cardRo = typeof ResizeObserver === 'function' ? new ResizeObserver((entries) => {
      const lists = new Set();
      for (const e of entries) { if (e.target.isConnected) lists.add(e.target.parentNode?.parentNode); else ui.cardRo.unobserve(e.target); }
      for (const list of lists) sizeOpenCards(list, ui);
    }) : null;
  }
  return ui.cardRo;
}

function sizeOpenCards(list, ui) {
  if (!list?.isConnected || typeof getComputedStyle !== 'function') return;
  let h = 0;
  for (const li of list.children) {
    const c = li.querySelector(':scope > .attn-card');
    if (!c) continue;
    cardWatch(ui)?.observe(c);
    const s = getComputedStyle(c);
    const px = c.getBoundingClientRect().height + (parseFloat(s.marginTop) || 0) + (parseFloat(s.marginBottom) || 0);
    openHeights(ui).set(li.getAttribute('data-id'), px);
    h = Math.max(h, px);
  }
  if (h > 0) list.style.setProperty('--attn-open-h', `${Math.ceil(h)}px`);
  else list.style.removeProperty('--attn-open-h');
}

// the row and its card in the list's view: as far as its foot needs, never so far that the row's top leaves the view
function revealInList(list, li) {
  if (!list?.isConnected || list.scrollHeight <= list.clientHeight + 1) return;
  const top = topIn(list, li);
  const bottom = top + li.getBoundingClientRect().height;
  let next = list.scrollTop;
  if (bottom > next + list.clientHeight) next = bottom - list.clientHeight;
  if (top < next) next = top;
  list.scrollTop = Math.max(0, next);
}

// The list's new scrollTop over a repaint: ONE objective, no priorities. An item is a row together with its open card (its <li>).
// Before the repaint every item with any pixel in the list's view is recorded with its offset in the view and its visible pixels (placeOf). After it,
// `items` = [{ id, cand, px }] for the recorded items still in the list: cand = the scrollTop that puts that item back at its offset (its new top - its
// old offset, not clamped), px = its recorded visible pixels. The candidates are the old scrollTop (`was`) and every item's cand, each clamped to
// [0, max] (`max` = the list's scrollHeight - clientHeight). A candidate's score = the sum of px of the items that stand at their old offset (+-1 px)
// under it. The highest score wins; a tie goes to the candidate nearest to `was`. So an open card is followed only when it outweighs the rest of the
// view, and the result never keeps fewer seen pixels in place than a plain pixel restore (`was` is a candidate).
export function placeTop(items, { was = 0, max = Infinity } = {}) {
  const hi = Math.max(0, max);
  const clamp = (v) => Math.min(hi, Math.max(0, Math.round(v)));
  const score = (s) => items.reduce((sum, it) => sum + (Math.abs(it.cand - s) <= 1 ? it.px : 0), 0);
  let best = clamp(was);
  let bestScore = score(best);
  for (const it of items) {
    const s = clamp(it.cand);
    const k = score(s);
    if (k > bestScore || (k === bestScore && Math.abs(s - was) < Math.abs(best - was))) { best = s; bestScore = k; }
  }
  return best;
}

function placeOf(ui) {
  const old = ui.drawn;
  if (!old?.isConnected) return null;
  const doc = old.ownerDocument;
  const lists = {};
  for (const id of Object.keys(TIERS)) {
    const list = listOf(old, id);
    if (!list || list.scrollTop <= 0) continue; // a list at its top stays at its top
    const edge = list.getBoundingClientRect().top + (list.clientTop || 0);
    const foot = edge + list.clientHeight;
    // every item (a row and its open card) with any part in the list's view: its offset and its visible pixels
    const seen = [];
    for (const li of list.children) {
      const r = li.getBoundingClientRect();
      if (r.bottom <= edge + 0.5) continue;
      if (r.top >= foot - 0.5) break;
      seen.push({ item: li.getAttribute('data-id'), off: r.top - edge, px: Math.min(r.bottom, foot) - Math.max(r.top, edge) });
    }
    lists[id] = { top: list.scrollTop, seen };
  }
  let focus = null;
  const a = doc?.activeElement;
  if (a && a !== doc.body && old.contains(a)) {
    const li = a.closest('.attn-item');
    const tier = a.closest('.attn-tier');
    const scope = li ?? tier;
    if (scope) focus = { item: li?.getAttribute('data-id') ?? null, tier: tier?.getAttribute('data-tier') ?? null, nth: [...scope.querySelectorAll(FOCUSABLE)].indexOf(a) };
  }
  return { lists, focus };
}

function restorePlace(node, place, ui) {
  if (!node.isConnected) return;
  for (const id of Object.keys(TIERS)) {
    const list = listOf(node, id);
    if (!list) continue;
    sizeOpenCards(list, ui);
    const k = place?.lists[id];
    if (!k) continue;
    const byId = new Map([...list.children].map((li) => [li.getAttribute('data-id'), li]));
    const items = [];
    for (const s of k.seen) {
      const li = byId.get(s.item);
      if (li) items.push({ id: s.item, cand: topIn(list, li) - s.off, px: s.px }); // an item that left the group has no candidate
    }
    list.scrollTop = placeTop(items, { was: k.top, max: list.scrollHeight - list.clientHeight });
  }
  const f = place?.focus;
  const doc = node.ownerDocument;
  if (!f || f.nth < 0 || (doc.activeElement && doc.activeElement !== doc.body)) return;
  const tier = f.tier ? node.querySelector(`:scope > .attn-tier-${f.tier}`) : null;
  const scope = f.item ? itemIn(tier?.querySelector(':scope > .attn-list'), f.item) : tier;
  scope?.querySelectorAll(FOCUSABLE)[f.nth]?.focus({ preventScroll: true });
}

// --- feeds -------------------------------------------------------------------

// The board's attention inputs that sessionStore does not carry. Every fetch
// is skipped while the document is hidden, and one catch-up round runs when it
// becomes visible again. The inbox threads are NOT fetched here: the feed
// subscribes to the one inbox feed (inboxStore.js, which does its own hidden /
// catch-up handling) and keeps the threads it was last given.
// `questionsStore` (optional): the shared open-question feed (questionsStore.js, the one poll the sidebar badge and
// attentionStore.js also read). When given, the feed subscribes to it instead of polling the route and never starts a
// timer or a visibility handler (that store owns both); the jobs then come from `setJobs` alone. Without it the feed
// polls as before (the Overview page still does).
// `setJobs` is the seam for the gate panel's own list:
// when it feeds jobs in, this feed's own /api/build-jobs read is only a
// fallback for a gate panel nobody has opened.
export function createAttentionFeed({
  api, getMe = () => null, onChange = () => {}, doc = globalThis.document, timers = globalThis,
  inboxStore = sharedInboxStore, questionsStore = null,
} = {}) {
  const state = { threads: [], questions: [], jobs: [], planTitles: {} };
  let plansLoaded = false;
  let jobsFed = false;
  let handles = [];
  let stopped = true;
  let unsubscribeInbox = null;
  let unsubscribeQuestions = null;
  const hidden = () => Boolean(doc?.hidden);

  function onInbox(snap) {
    if (stopped || !snap.loaded) return;
    state.threads = Array.isArray(snap.threads) ? snap.threads : [];
    onChange(state);
  }

  async function plans() {
    if (plansLoaded) return;
    plansLoaded = true; // one attempt at a time; a failure re-arms below
    try {
      const list = await api.get('/api/work/plans');
      if (stopped) return;
      const titles = {};
      for (const p of Array.isArray(list) ? list : []) if (p?.plan_id) titles[p.plan_id] = p.title;
      state.planTitles = titles;
      onChange(state);
    } catch { plansLoaded = false; }
  }

  async function questions() {
    if (hidden()) return;
    try {
      const list = await api.get('/api/work/questions?status=open', { fresh: true });
      if (stopped) return;
      state.questions = Array.isArray(list) ? list : [];
      onChange(state);
      if (state.questions.some((q) => q.plan_id)) plans();
    } catch { /* transient */ }
  }

  async function jobs() {
    if (hidden() || jobsFed) return;
    try {
      const res = await api.get(`/api/build-jobs?limit=${JOBS_LIMIT}`, { fresh: true });
      if (stopped || jobsFed) return;
      state.jobs = Array.isArray(res?.jobs) ? res.jobs : [];
      onChange(state);
    } catch { /* transient */ }
  }

  function setJobs(list) {
    jobsFed = true;
    state.jobs = Array.isArray(list) ? list : [];
    onChange(state);
  }

  function onSharedQuestions(snap) {
    if (stopped || !snap?.loaded) return;
    state.questions = Array.isArray(snap.rows) ? snap.rows : [];
    onChange(state);
    if (state.questions.some((q) => q.plan_id)) plans();
  }

  function refreshAll() { if (!questionsStore) { questions(); jobs(); } }
  function onVisible() { if (!hidden() && !stopped) refreshAll(); }

  function start() {
    if (!stopped) return;
    stopped = false;
    inboxStore.useUser?.(getMe);
    unsubscribeInbox = inboxStore.subscribe(onInbox);
    if (questionsStore) {
      unsubscribeQuestions = questionsStore.subscribe(onSharedQuestions);
      return;
    }
    refreshAll();
    handles = [
      timers.setInterval(() => { questions(); jobs(); }, QUESTIONS_POLL_MS),
    ];
    doc?.addEventListener?.('visibilitychange', onVisible);
  }

  function stop() {
    stopped = true;
    unsubscribeInbox?.();
    unsubscribeInbox = null;
    unsubscribeQuestions?.();
    unsubscribeQuestions = null;
    for (const h of handles) timers.clearInterval(h);
    handles = [];
    doc?.removeEventListener?.('visibilitychange', onVisible);
  }

  return { state, start, stop, setJobs, refreshAll };
}
