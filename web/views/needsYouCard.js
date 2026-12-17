// SPDX-License-Identifier: AGPL-3.0-or-later
// The acts inside the "Needs you" card. A row opens its card (needsYouTenant.js);
// this module draws what the card can DO, by the kind of the item:
//
//   question     the question's options: "Answer <the recommended option>" (one click), "Other…" (any option, or free
//                text). Offered only to an admin, who alone may rule (the question page's rule: Answer is admin-gated,
//                proposing is not). The same PATCH /api/work/questions/:id the Questions board sends, the same refusal
//                text (friendlyMessage) and the same "A ruling needs substance" line.
//   thread       the compact thread view, mountThreadView(..., { compact: true }) from the Threads panel: its reply box
//                and Resolve/Reopen, the same code, so reading, replying and resolving mean exactly what they mean there.
//   draft-plans  the list of draft plans, each with "Open" and, for an admin, "Promote": one confirmation
//                ("Promote <title> to active?"), then PATCH /api/work/plans/:id {status: 'active'} (planStatusControl's
//                own call on the plan page).
//
//   ping         a session(action="notify") ping (the panel that used to list it is News now): "×" dismisses
//                it (POST .../notifications/:id/dismiss, notificationsTenant.js dismissNotification) and, on a lead_no_successor
//                ping, "Rotate now" asks for the lead's rotation (rotateSession.js requestRotation). Either answer, a
//                refusal included, is shown in the card in the server's own words; a dismissed ping leaves at the next delivery.
//                An api_resume_gave_up ping has "Resume now" (apiResume.js resumeNow) beside them.
//
// A failure stays in the card, in words (friendlyMessage). After an act the item leaves at the next delivery: the
// question's store is asked to refresh so that delivery comes now; a thread's own mount refreshes the Inbox feed.
//
// below actionNode() sits cardNode(), the whole child card a row opens into, for every kind (the
// block at the foot of this file has the kinds). actionNode()/these acts stay what they were; cardNode() calls them.
//
// Pure helpers (actionKind, recommendedIndex, rulingBody, ruleQuestion, promotePlan) need no DOM and are what
// needsYouCard.test.mjs holds; actionNode() draws them and is what railNeedsYou.browser.mjs drives.
//
// Imports: the API, the dialog, the Threads panel's mountThreadView (inbox.js, unchanged) and questionsStore.js. It reads
// /api/me once per page (amAdmin) to know whether the viewer may rule or promote.

import { el, replace, notice, fmtAgo } from '../dom.js';
import { api, friendlyMessage } from '../api.js';
import { confirm as confirmDialog, modal } from '../ui/dialog.js';
import { mountThreadView } from './inbox.js';
import { questionsStore } from '../questionsStore.js';
import { requestRotation } from './rotateSession.js';
import { resumeNow } from './apiResume.js';
import { sectionByKey, sectionOf, WAITS_FOR } from '../attentionKinds.js';
import { stateWord } from '../ui/sessionStateWords.js'; // The one state -> word table
import { tabPinStore } from '../taskPinStore.js';

// The line the question page gives for an answer with neither an option nor text (workQuestionCard.js submitAnswer).
export const NEEDS_SUBSTANCE = 'A ruling needs substance — pick an option and/or write an answer.';
export const AWAITING_RULING = 'Awaiting a ruling — ruling is admin-gated.';
export const NO_RECOMMENDED = 'This question names no recommended option — pick one with Other….';

// What the card can do, by the item's kind. Other kinds (a failed job, a stuck session, a report) keep their own card alone.
export function actionKind(item) {
  return item?.kind === 'question' || item?.kind === 'thread' || item?.kind === 'draft-plans' || item?.kind === 'ping' ? item.kind : null;
}

// The question id an attention item stands for: its id is `question:<question_id>` (boardAttention.js).
export function questionIdOf(item) {
  return item?.kind === 'question' ? String(item.id ?? '').replace(/^question:/, '') : null;
}

// The thread id: the item's open.thread (boardAttention.js), else its id `thread:<threadId>`.
export function threadIdOf(item) {
  if (item?.kind !== 'thread') return null;
  return item.open?.thread ?? String(item.id ?? '').replace(/^thread:/, '') ?? null;
}

// The open question's row, from the questions the store holds (the same answer the count comes from; no request of its own).
export function questionRowOf(item, rows) {
  const id = questionIdOf(item);
  if (!id) return null;
  return (rows ?? []).find((q) => q?.question_id === id) ?? null;
}

// The index of the recommended option, or -1 when the question names none.
export function recommendedIndex(options) {
  return (Array.isArray(options) ? options : []).findIndex((o) => o?.recommended);
}

// The body of a ruling, as the question page builds it: the text always, the option when one is chosen. `{ error }` when
// neither is given (the page refuses it before it sends anything).
export function rulingBody(text, chosen) {
  const t = String(text ?? '').trim();
  if (!t && (chosen == null || chosen < 0)) return { error: NEEDS_SUBSTANCE };
  const body = { answer: t };
  if (chosen != null && chosen >= 0) body.chosen_option = chosen;
  return { body };
}

// A ruling PATCH. Resolves to { ok, row } or { ok: false, message } where message is the server's own refusal, in words.
export async function ruleQuestion({ http = api, questionId, body }) {
  try {
    const row = await http.patch(`/api/work/questions/${encodeURIComponent(questionId)}`, body);
    return { ok: true, row };
  } catch (e) {
    return { ok: false, message: friendlyMessage(e) };
  }
}

// Promotion: asks once (`ask` resolves to true/false), then PATCHes the plan to active. `ask` not confirmed = nothing sent.
export async function promotePlan({ http = api, planId, title, ask }) {
  const yes = await ask({ title: `Promote ${title} to active?`, confirmLabel: 'Promote' });
  if (!yes) return { ok: false, cancelled: true };
  try {
    const row = await http.patch(`/api/work/plans/${encodeURIComponent(planId)}`, { status: 'active' });
    return { ok: true, row };
  } catch (e) {
    return { ok: false, message: friendlyMessage(e) };
  }
}

// Admin probe: GET /api/me once per page. A failed read is retried on the next ask.
let adminP = null;
export function amAdmin(http = api) {
  if (!adminP) {
    adminP = Promise.resolve()
      .then(() => http.get('/api/me'))
      .then((me) => !!me?.isAdmin, () => { adminP = null; return false; });
  }
  return adminP;
}

// The rail's card for one item: its action controls, and destroy() to release what it mounted (a thread view).
// deps: { rows() -> question rows, isAdmin() -> Promise<bool>, afterAct(), onActed(), onRuled(id) (a question's ruling went through), mountThread, dismiss(feedItem), rotate(sessionId), confirm, http }.
// onActed() is told when a thread's reply or Resolve went through (the panel drops the card at its next delivery).
export function actionNode(item, deps = {}) {
  const kind = actionKind(item);
  const d = {
    rows: () => [],
    isAdmin: () => amAdmin(),
    afterAct: () => questionsStore.refresh?.(),
    onActed: () => {},
    mountThread: mountThreadView,
    // The feed item a ping stands for is held by notificationsTenant.js, which pulls in the rail's whole render chain: loaded on demand.
    dismiss: (feedItem) => import('./notificationsTenant.js').then((m) => m.dismissNotification(feedItem)),
    rotate: requestRotation,
    resumeNow,
    confirm: confirmDialog,
    choose: (plans) => chooseDraftPlan({ plans }),
    go: (href) => { location.hash = href; },
    http: api,
    ...deps,
  };
  if (kind === 'question') return questionCard(item, d);
  if (kind === 'thread') return threadCard(item, d);
  if (kind === 'draft-plans') return plansCard(item, d);
  if (kind === 'ping') return pingCard(item, d);
  return { node: null, destroy() {} };
}

function questionCard(item, d) {
  const qid = questionIdOf(item);
  const qrow = questionRowOf(item, d.rows());
  const msg = el('div', { class: 'ny-act-msg', role: 'status' });
  // The buttons are their own node (the card hoists it into its one action row), what comes under the row (the admin-gated
  // line, the form of Other…, the message) another.
  const row = el('div', { class: 'ny-act-row' });
  const note = el('div', { class: 'ny-act-note-slot' });
  const formSlot = el('div', { class: 'ny-other-slot' });
  const below = el('div', { class: 'ny-act-below' }, note, formSlot, msg);
  let destroyed = false;
  let busy = false; // one ruling in flight: a second press (a key held down) sends nothing

  // Resolves { ok } (or { ok: false, message | reason }). The panel is told first (onRuled: the next question opens), then the
  // questions store is asked to refresh, so the delivery that takes the ruled row away finds the next one already open.
  async function rule(body) {
    if (busy) return { ok: false, reason: 'busy' };
    busy = true;
    const r = await ruleQuestion({ http: d.http, questionId: qid, body });
    busy = false;
    if (destroyed) return r;
    if (!r.ok) { replace(msg, notice('critical', r.message)); return r; }
    replace(msg, notice('good', 'Answer saved.'));
    d.onRuled?.(item.id);
    d.afterAct?.();
    return r;
  }

  function otherForm(options) {
    const name = `ny-other-${qid}`;
    let chosen = null;
    const radios = options.map((opt, i) => {
      const input = el('input', { type: 'radio', name, value: String(i) });
      input.addEventListener('change', () => { chosen = i; });
      return el('label', { class: 'ny-other-option' }, input, ' ', opt?.label || `Option ${i + 1}`);
    });
    const text = el('textarea', { rows: '2', placeholder: 'Ruling (optional when an option is chosen)…', 'aria-label': `Ruling on ${item.title}` });
    const send = el('button', { class: 'btn btn-small btn-primary', type: 'button', onclick: () => {
      const r = rulingBody(text.value, chosen);
      if (r.error) { replace(msg, notice('warning', r.error)); return; }
      rule(r.body);
    } }, 'Answer');
    return el('div', { class: 'ny-other' }, ...radios, text, send);
  }

  function draw(isAdmin) {
    if (destroyed) return;
    const options = Array.isArray(qrow?.options) ? qrow.options : [];
    if (!qrow || qrow.status !== 'open') { replace(row); replace(note); replace(formSlot); return; }
    if (!isAdmin) { replace(row); replace(note, el('p', { class: 'ny-act-note muted small' }, AWAITING_RULING)); return; }
    const rec = recommendedIndex(options);
    let open = false;
    const toggle = el('button', { class: 'btn btn-small', type: 'button', 'aria-expanded': 'false', onclick: () => {
      open = !open;
      toggle.setAttribute('aria-expanded', open ? 'true' : 'false');
      replace(formSlot, open ? otherForm(options) : null);
    } }, 'Other…');
    const answerRec = rec >= 0
      ? el('button', { class: 'btn btn-small btn-primary ny-answer-rec', type: 'button', 'data-option': String(rec), onclick: () => {
          rule(rulingBody('', rec).body);
        } }, `Answer ${options[rec].label || `Option ${rec + 1}`}`)
      : null;
    replace(row, answerRec, toggle);
  }

  // The admin check is one read per page: the card draws its controls when it lands.
  const pending = Promise.resolve().then(() => d.isAdmin());
  pending.then((isAdmin) => draw(!!isAdmin), () => draw(false));

  // The key "a" — the recommended option, as the button "Answer <it>" sends it. Waits for the admin read the buttons wait
  // for; a question that is not open, a reader who may not rule it, or a question with no recommended option sends nothing and
  // says so in the card.
  async function answerRecommended() {
    const isAdmin = await pending.then((a) => !!a, () => false);
    if (destroyed) return { ok: false, reason: 'gone' };
    if (!qrow || qrow.status !== 'open') return { ok: false, reason: 'closed' };
    if (!isAdmin) return { ok: false, reason: 'admin' };
    const rec = recommendedIndex(Array.isArray(qrow.options) ? qrow.options : []);
    if (rec < 0) { replace(msg, notice('warning', NO_RECOMMENDED)); return { ok: false, reason: 'no-recommended' }; }
    return rule(rulingBody('', rec).body);
  }

  return {
    node: el('div', { class: 'ny-actions', 'data-kind': 'question' }, row, below),
    row, below,
    destroy() { destroyed = true; },
    answerRecommended,
  };
}

function threadCard(item, d) {
  const tid = threadIdOf(item);
  const body = el('div', { class: 'ny-thread inbox-rail-thread-body' });
  let handle = null;
  let gone = false;
  // mountThreadView calls onChanged once the open has marked the thread read (not an act: the card stays open), then once
  // for each act that went through: a reply, a Resolve or a Reopen. Only the acts reach the panel (d.onActed).
  let changes = 0;
  const onChanged = () => { changes += 1; if (changes > 1 && !gone) d.onActed?.(); };
  Promise.resolve()
    .then(() => d.mountThread(body, tid, { compact: true, onChanged }))
    .then((h) => { if (gone) h?.destroy?.(); else handle = h ?? null; }, () => {});
  return {
    node: el('div', { class: 'ny-actions', 'data-kind': 'thread' }, body),
    destroy() { gone = true; handle?.destroy?.(); handle = null; },
  };
}

// "Promote…" with several drafts asks which one. The choice is the confirmation (its button says Promote, Cancel and Escape send
// nothing); a single draft is asked as before ("Promote <title> to active?", promotePlan). Resolves to the chosen plan or null.
export function chooseDraftPlan({ plans, open = modal }) {
  return new Promise((resolve) => {
    let picked = plans[0];
    let settled = false;
    let close = null;
    const settle = (value) => { if (settled) return; settled = true; resolve(value); close?.(); };
    const options = plans.map((plan, i) => {
      const input = el('input', { type: 'radio', name: 'ny-promote-which', value: String(i) });
      if (i === 0) input.checked = true;
      input.addEventListener('change', () => { picked = plan; });
      return el('label', { class: 'ny-other-option' }, input, ' ', plan.title || plan.plan_id);
    });
    const go = el('button', { class: 'btn btn-small btn-primary', type: 'button', onclick: () => settle(picked) }, 'Promote');
    const cancel = el('button', { class: 'btn btn-small', type: 'button', onclick: () => settle(null) }, 'Cancel');
    close = open('Promote which draft plan to active?', el('div', { class: 'ui-confirm-body ny-choose' }, ...options, el('div', { class: 'form-row ui-confirm-actions' }, go, cancel)), { onClose: () => settle(null) });
  });
}

/** One draft plan's name as the drawing bolds it: the part before " — " (or through the colon of "name: rest"), then the rest. */
export function draftPlanParts(plan) {
  const t = oneLine(plan?.title) || String(plan?.plan_id ?? '');
  for (const sep of [' — ', ': ']) {
    const i = t.indexOf(sep);
    if (i > 0 && i < 60) return { b: t.slice(0, i + (sep === ': ' ? 1 : 0)), rest: sep === ': ' ? t.slice(i + sep.length) : `— ${t.slice(i + sep.length)}` };
  }
  return { b: t, rest: '' };
}

function plansCard(item, d) {
  const plans = Array.isArray(item.plans) ? item.plans : [];
  const msg = el('div', { class: 'ny-act-msg', role: 'status' });
  // The card's ONE "Promote…" (an admin's) stands in the action row; its node is hoisted there by cardNode.
  const row = el('span', { class: 'ny-act-row ny-promote-slot' });
  let destroyed = false;

  async function promote(btn) {
    btn.disabled = true;
    let plan = plans[0];
    let ask = d.confirm;
    if (plans.length > 1) {
      plan = await d.choose(plans);
      ask = async () => true; // the chooser was the question
      if (destroyed) return;
      if (!plan) { btn.disabled = false; return; }
    }
    const r = await promotePlan({ http: d.http, planId: plan.plan_id, title: plan.title, ask });
    if (destroyed) return;
    btn.disabled = false;
    if (r.cancelled) return;
    if (!r.ok) { replace(msg, notice('critical', r.message)); return; }
    replace(msg, notice('good', `${plan.title} is active.`));
    d.afterAct?.();
  }

  // One sub-row per plan, as the drawing's .k-row.nx-sub: the name in bold, the rest muted, the date at the right. The row opens its plan.
  const list = el('div', { class: 'ny-plans' }, ...plans.map((plan) => {
    const parts = draftPlanParts(plan);
    const href = `#/work/plans/${encodeURIComponent(plan.plan_id)}`;
    const sub = el('div', { class: 'ppr-row nx-sub ny-plan', role: 'link', tabindex: '0', title: `Open ${plan.title || plan.plan_id}`, 'data-plan-id': plan.plan_id },
      el('span', { class: 'ppr-t' }, el('span', { class: 'ppr-tx' }, el('b', {}, parts.b), parts.rest ? [' ', el('span', { class: 'rest' }, parts.rest)] : null)),
      el('span', { class: 'ppr-c ppr-w' }, when(plan.created_at)));
    sub.addEventListener('click', () => d.go(href));
    sub.addEventListener('keydown', (e) => {
      if (e.key !== 'Enter' && e.key !== ' ') return;
      e.preventDefault();
      d.go(href);
    });
    return sub;
  }));

  // Promote shows for an admin only; a non-admin's card has the link to the board alone.
  Promise.resolve()
    .then(() => d.isAdmin())
    .then((isAdmin) => {
      if (destroyed || !isAdmin || !plans.length) return;
      const btn = el('button', { class: 'ppr-btn ny-promote', type: 'button' }, 'Promote…');
      btn.addEventListener('click', () => promote(btn));
      replace(row, btn);
    }, () => {});

  return {
    node: el('div', { class: 'ny-actions', 'data-kind': 'draft-plans' }, list, row, msg),
    list, row, below: msg,
    destroy() { destroyed = true; },
  };
}

// The labels of Rotate now's outcomes (requestRotation's kinds), as the News list had them.
const ROTATE_LABEL = { accepted: 'Rotation requested', rotated: 'Already rotated', deferred: 'Rotation held', error: 'Rotate now' };
const ROTATE_TONE = { accepted: 'good', rotated: 'good', deferred: 'warning', error: 'critical' };

// The feed item a ping stands for, as notificationsTenant.js dismissNotification() takes it.
export function pingFeedItem(item) {
  return { kind: 'notify', id: item?.notificationId, workspaceSlug: item?.workspaceSlug ?? null };
}

// Dismiss: { ok: true }, or { ok: false, message } with the server's own refusal (never throws).
export async function dismissPing({ dismiss, item }) {
  try {
    const r = await dismiss(pingFeedItem(item));
    return r?.ok ? { ok: true } : { ok: false, message: r?.message || 'Could not dismiss this ping.' };
  } catch (e) {
    return { ok: false, message: friendlyMessage(e) };
  }
}

// Rotate now: the button's new label, whether it may be pressed again (only after an error), and the sentence the card shows.
export async function rotatePing({ rotate, item }) {
  const out = await rotate(item.sessionId);
  return {
    label: ROTATE_LABEL[out.kind] ?? 'Rotate now', tone: ROTATE_TONE[out.kind] ?? 'critical',
    message: out.message, again: out.kind === 'error',
  };
}

/** The stored notification kind the daemon's auto-resume raises when it gave up or the error needs the user. */
export const API_RESUME_GAVE_UP_KIND = 'api_resume_gave_up';

function pingCard(item, d) {
  const msg = el('div', { class: 'ny-act-msg', role: 'status' });
  let destroyed = false;

  async function dismiss(btn) {
    btn.disabled = true;
    const r = await dismissPing({ dismiss: d.dismiss, item });
    if (destroyed) return;
    if (r.ok) { replace(msg, notice('good', 'Dismissed.')); return; } // the ping leaves at the next delivery, its card with it
    btn.disabled = false;
    replace(msg, notice('critical', r.message));
  }

  async function rotate(btn) {
    btn.disabled = true;
    const r = await rotatePing({ rotate: d.rotate, item });
    if (destroyed) return;
    btn.textContent = r.label;
    btn.title = r.message;
    btn.disabled = !r.again;
    replace(msg, notice(r.tone, r.message));
  }

  const dismissBtn = el('button', { class: 'notification-dismiss ny-ping-dismiss', type: 'button', title: 'Dismiss', 'aria-label': 'Dismiss' }, '×');
  dismissBtn.addEventListener('click', () => dismiss(dismissBtn));
  let rotateBtn = null;
  if (item.notificationKind === 'lead_no_successor' && item.sessionId) {
    rotateBtn = el('button', { class: 'notification-rotate ny-ping-rotate', type: 'button', title: 'Rotate this session into a fresh successor at its next safe point' }, 'Rotate now');
    rotateBtn.addEventListener('click', () => rotate(rotateBtn));
  }

  // An api_resume_gave_up ping -- the daemon's auto-resume gave up on the session (or the error
  // needs the user) -- carries "Resume now": the composer's send, or the resume route when nothing is live behind the session.
  // The answer, a refusal included, is shown in the card in the server's own words.
  let resumeBtn = null;
  if (item.notificationKind === API_RESUME_GAVE_UP_KIND && item.sessionId) {
    resumeBtn = el('button', { class: 'notification-resume ny-ping-resume', type: 'button', 'data-resume-now': item.sessionId,
      title: 'Send this session "continue" now (a stopped process is resumed first)' }, 'Resume now');
    resumeBtn.addEventListener('click', async () => {
      resumeBtn.disabled = true;
      const r = await d.resumeNow(item.sessionId);
      if (destroyed) return;
      resumeBtn.disabled = r.ok;
      replace(msg, notice(r.ok ? 'good' : 'critical', r.message));
    });
  }

  return {
    node: el('div', { class: 'ny-actions', 'data-kind': 'ping' }, el('div', { class: 'ny-act-row' }, resumeBtn, rotateBtn, dismissBtn), msg),
    destroy() { destroyed = true; },
  };
}

// ======================================================================================================================
// THE CARD A ROW OPENS INTO, for every kind, in both lists (page and rail).
//
// The card is a child card,
//   .k-open.k-child > .k-chead [ button.k-chev (aria-expanded, aria-label "Collapse|Expand <title>"), .k-ctitle = the row's title ]
//                   + .k-cbody [ chips · title in full · the kind's content · the acts at the foot · "Why it is listed" ]
// and its live names are the plan page's own (.ppr-open > .ppr-chead): ppr-open ppr-child nx-card > ppr-chead [ppr-chev,
// ppr-ctitle] + ppr-cbody. The kinds, by cardKind(item):
//
//   question        you rule it: the body folded, every option with its text, then Answer <recommended> and Other… (questionCard)
//   agent-question  an agent rules it: who, the options read-only, "Take it over (tier 3)" = PATCH { tier: 3 } (admin only; a
//                   refusal is shown in the card in the server's words)
//   session         a session that asks you: role, launched by, last activity, "Open session", a one-line message box that posts
//                   POST /api/agent-sessions/:id/messages { text } (the composer's own call, orchestratorComposer.js; the
//                   box needs none of the composer's state)
//   update          a session update: reports to, report number, last activity, its task, "Open session", "Seen". The report's
//                   TEXT is not shown: the web is not served it
//   started         a task started: the title in full, plan, who runs it, who launched that agent, "Pin task" (taskPinStore.js),
//                   "Open task", "Open session", "Seen"
//   askai           the Ask AI chats (item.chats = [{ sessionId, title, at }]): the list, "Open Sessions", and (an admin) "Stop the N
//                   idle chats…": ONE confirmation naming N, then one POST /api/agent-sessions/:id/stop per
//                   idle chat — the call the board's and the peek's "Stop" make (boardPeek.js doStop; the stop route is admin-only)
//   thread / drafts / ping   the acts above (actionNode), inside the same card
//   look            failed job, stuck, not acted on, killed: what the daemon says, "Seen", the way to it
//
// Every card ends with "Why it is listed": the sentence of its section (attentionKinds.js SECTIONS[].whyListed). "Seen" calls
// deps.onSeen(item.id); the panel wires it to the seen set. Nothing here edits a store, a list or a route.
//
// cardNode(item, deps) draws; the helpers before it (cardKind, titleParts, chipsFor, factsFor, whyListed, takeOverQuestion,
// sendSessionMessage, pinTask, ...) are pure or take their transport and are what needsYouCard.test.mjs holds.
// deps (all optional): { session(id) -> the session row | null, planTitle(planId) -> string | null, rows() -> question rows,
//   isAdmin(), onSeen(id), pins() -> the task pin store, http, afterAct(), onActed(), mountThread, dismiss, rotate, confirm }.
// ======================================================================================================================

/** The tier "Take it over" sets: the user rules a tier-3 question. */
export const TAKE_OVER_TIER = 3;
export const NEEDS_MESSAGE = 'Write the message first.';
export const SEEN_LABEL = 'Seen';
export const SESSIONS_HREF = '#/orchestrator/sessions';

/** The route one chat is stopped through: the board's and the peek's Stop (boardPeek.js doStop). Admin-only on the server. */
export const stopChatPath = (sessionId) => `/api/agent-sessions/${encodeURIComponent(sessionId)}/stop`;

/**
 * The chats "Stop the N idle chats…" stops: the item's chats, each once, that are still an idle Ask AI chat. The item is built from
 * rows that were idle (an isQuick row that waits for nobody); when the panel also holds the session's own row, that row has the
 * last word, so a chat that has since ended, started a turn or is not a chat is left out. Never another session.
 * @param {{ chats?: Array<{sessionId: string, title?: string, at?: string|null}> }} item
 * @param {{ session?: (id: string) => object|null }} [deps]
 */
export function idleChats(item, deps = {}) {
  const seen = new Set();
  const out = [];
  for (const c of Array.isArray(item?.chats) ? item.chats : []) {
    const id = c?.sessionId;
    if (typeof id !== 'string' || !id || seen.has(id)) continue;
    seen.add(id);
    const row = deps.session?.(id) ?? null;
    if (row && (row.isQuick === false || (row.status && row.status !== 'running') || row.needsInput === false)) continue;
    out.push(c);
  }
  return out;
}

/** The button's label, as the drawing has it: "Stop the 15 idle chats…" (the dots: it asks first). */
export const stopChatsLabel = (n) => `Stop the ${n} idle chat${n === 1 ? '' : 's'}…`;

/**
 * Stops the chats: ONE confirmation that names how many (`ask` resolves true/false; not confirmed = nothing sent), then one stop
 * call per chat, one after the other. A chat the server refuses is told in words with its id and the rest go on.
 * @returns {Promise<{ ok: boolean, cancelled?: boolean, stopped: string[], failed: Array<{ sessionId: string, message: string }> }>}
 */
export async function stopChats({ http = api, chats, ask }) {
  const n = chats.length;
  const stopped = [];
  const failed = [];
  if (!n) return { ok: false, stopped, failed };
  const yes = await ask({
    title: `Stop ${n} idle Ask AI chat${n === 1 ? '' : 's'}?`,
    body: `This ends the running agent of ${n === 1 ? 'this chat' : `each of these ${n} chats`}; nothing else is stopped. A stopped chat can be resumed from its page.`,
    confirmLabel: `Stop ${n}`, danger: true,
  });
  if (!yes) return { ok: false, cancelled: true, stopped, failed };
  for (const c of chats) {
    try {
      await http.post(stopChatPath(c.sessionId), {});
      stopped.push(c.sessionId);
    } catch (e) {
      failed.push({ sessionId: c.sessionId, message: friendlyMessage(e) });
    }
  }
  return { ok: failed.length === 0, stopped, failed };
}

/** What the card says after the stops: [tone, sentence] — the count stopped, and every chat that could not be, with the server's words. */
export function stopChatsSummary(r) {
  const n = r.stopped.length;
  const said = n ? `Stopped ${n} chat${n === 1 ? '' : 's'}; ${n === 1 ? 'it' : 'they'} leave${n === 1 ? 's' : ''} the list at the next update.` : 'No chat was stopped.';
  if (!r.failed.length) return ['good', said];
  return ['critical', `${said} ${r.failed.length} could not be stopped: ${r.failed.map((f) => `${id8(f.sessionId)} — ${f.message}`).join('; ')}`];
}

/** The kind of card an item opens into, or null for a kind this file does not know. */
export function cardKind(item) {
  switch (item?.kind) {
    case 'question': return (item.waitsFor ?? WAITS_FOR.you) === WAITS_FOR.you ? 'question' : 'agent-question';
    case 'needs-input': return sectionOf({ kind: 'needs-input', waitsFor: item.waitsFor ?? WAITS_FOR.you }) === 'sessions' ? 'session' : 'update';
    case 'report': case 'session-update': return 'update';
    case 'task-started': return 'started';
    case 'ask-ai-chats': return 'askai';
    case 'thread': return 'thread';
    case 'draft-plans': return 'drafts';
    case 'ping': return 'ping';
    case 'failed-job': case 'stuck': case 'unacked': case 'killed': return 'look';
    default: return null;
  }
}

const present = (v) => v !== undefined && v !== null && v !== '';
const id8 = (id) => String(id ?? '').slice(0, 8);
const oneLine = (text) => String(text ?? '').replace(/\s+/g, ' ').trim();
const clipTo = (text, n) => { const t = oneLine(text); return t.length > n ? `${t.slice(0, n - 1)}…` : t; };
const when = (at) => (at ? fmtAgo(at) : '—');

/** The sentence "Why it is listed" ends the card with: the section's own (attentionKinds.js), from the item's section or its kind. */
export function whyListed(item) {
  const key = item?.section ?? sectionOf({ kind: item?.kind, waitsFor: item?.waitsFor ?? WAITS_FOR.you });
  return sectionByKey(key)?.whyListed ?? null;
}

// A question title's bold lead when it does not start with "Q": the text up to the first colon, short (<= 40 characters,
// colon included), no sentence stop in it, and the colon followed by a space ("VM round 2: the five ..."; not a URL or a clock time).
const TITLE_LEAD_RE = /^([^:.!?;]{1,39}:)\s+(.*)$/;

/**
 * The header band's title as the drawing cuts it: [{ b: true, text }, { text }] — the bold lead, then the rest.
 *  question  "Names:" bold, then the question               needs-input, update, look   the role bold, then "— <title>"
 *  started   "<role> started <task>" with the role and the task's name bold, then "— <rest>"
 *  thread    the sender bold, then the message               askai, drafts   the count line bold, then what it holds
 */
export function titleParts(item) {
  const title = oneLine(item?.fullTitle ?? item?.title) || '(untitled)';
  const who = oneLine(item?.who);
  const role = who.split(' · ')[0];
  switch (cardKind(item)) {
    case 'question': case 'agent-question': {
      const m = /^(Q[\w-]*(?: \([^)]*\))?:)\s*(.*)$/.exec(title) ?? TITLE_LEAD_RE.exec(title);
      return m ? [{ b: true, text: m[1] }, { text: ` ${m[2]}` }] : [{ text: title }];
    }
    case 'started': {
      const m = /^(.+?)\s+[—–]\s+(.*)$/.exec(title);
      const name = m ? m[1] : title;
      return [...(role ? [{ b: true, text: role }, { text: ' started ' }] : []), { b: true, text: name }, ...(m ? [{ text: ` — ${m[2]}` }] : [])];
    }
    case 'thread': return who ? [{ b: true, text: `${who}:` }, { text: ` ${title}` }] : [{ text: title }];
    case 'drafts': case 'askai': {
      const m = /^(\d+ (?:\w+ )*?(?:plans?|chats?))\b\s*(.*)$/.exec(title);
      // The drawing's draft-plans row names the first plan and how many more wait.
      if (m && cardKind(item) === 'drafts' && Array.isArray(item.plans) && item.plans.length) {
        const n = item.plans.length;
        const first = draftPlanParts(item.plans[0]).b.replace(/:$/, '');
        return [{ b: true, text: m[1] }, { text: n === 1 ? ` ${first} waits for you to promote or drop it` : ` ${first} and ${n - 1} more wait for you to promote or drop them` }];
      }
      return m ? [{ b: true, text: m[1] }, ...(m[2] ? [{ text: ` ${m[2]}` }] : [])] : [{ b: true, text: title }];
    }
    case 'session': return role && role !== title ? [{ b: true, text: title }, { text: ` ${role}` }] : [{ b: true, text: title }];
    default: return role && role !== title ? [{ b: true, text: role }, { text: ` — ${title}` }] : [{ text: title }];
  }
}

/** The text of the parts, for the aria-label and the tooltip. */
export const partsText = (parts) => parts.map((p) => p.text).join('').replace(/\s+/g, ' ').trim();

// ---- who launched whom: the session row when the panel has it, else what the item itself carries ---------------------

const rowOf = (item, deps) => (present(item?.sessionId) ? deps.session?.(item.sessionId) ?? null : null);

/** The lead a session reports to, as words; null when it has none (a session of the user's own). */
export function leadName(item, deps = {}) {
  const row = rowOf(item, deps);
  if (present(row?.parentSessionId)) {
    const lead = deps.session?.(row.parentSessionId);
    if (lead) return lead.role === 'Chief' ? 'the Chief' : (lead.title || lead.role || id8(lead.sessionId));
    return `lead ${id8(row.parentSessionId)}`;
  }
  const kind = cardKind(item);
  const now = String(item?.now ?? '');
  if (kind === 'update') {
    const m = /→\s*(.+?)\s+·/.exec(now) ?? /waits for (.+)$/.exec(now);
    if (m) return m[1];
  }
  if (kind === 'started') {
    const m = /^.* · (.+)$/.exec(now);
    if (m && m[1] !== 'your own session') return m[1];
    return null;
  }
  if (item?.lane && item.lane.key !== 'own') return item.lane.title;
  return null;
}

/** The report number of an update: the row's reportSeq, else the "report N" of the item's line. */
export function reportNumber(item, deps = {}) {
  const n = Number(rowOf(item, deps)?.reportSeq ?? /report (\d+)/.exec(item?.now ?? '')?.[1]);
  return n > 0 ? n : null;
}

const roleOf = (item, deps) => rowOf(item, deps)?.role || oneLine(item?.who).split(' · ')[0] || null;

/** The facts block of a card: [{ key, label, value, ent?, entValue?, title? }]. A kind with no facts has none. */
export function factsFor(item, deps = {}) {
  const kind = cardKind(item);
  const lead = leadName(item, deps);
  const role = roleOf(item, deps);
  if (kind === 'session') {
    return [
      { key: 'role', label: 'Role', value: role ?? 'a session' },
      { key: 'launched', label: 'Launched by', value: lead ?? 'you (no lead above it)' },
      { key: 'last', label: 'Last activity', value: when(item.at) },
    ];
  }
  if (kind === 'update') {
    const n = reportNumber(item, deps);
    const row = rowOf(item, deps);
    const taskId = (row?.origin?.kind === 'task' ? row.origin.id : null) ?? item.taskId;
    return [
      { key: 'to', label: 'Reports to', value: lead ?? 'its lead' },
      { key: 'seq', label: 'Reports so far', value: n != null ? String(n) : 'none' },
      { key: 'last', label: 'Last activity', value: when(item.at) },
      ...(taskId ? [{ key: 'task', label: 'Task', value: id8(taskId), ent: 'task', title: taskId }] : []),
    ];
  }
  if (kind === 'started') {
    const plan = present(item.planId) ? (deps.planTitle?.(item.planId) ?? item.planId) : 'none';
    return [
      { key: 'runby', label: 'Run by', value: role ?? 'an agent', ent: 'session', entValue: id8(item.sessionId), title: item.sessionId },
      { key: 'launched', label: 'Launched by', value: lead ?? 'you' },
      { key: 'plan', label: 'Plan', value: plan },
      { key: 'last', label: 'Last activity', value: when(item.at) },
    ];
  }
  return [];
}

/**
 * The chips of a card: [{ tone, text, dot? } | { ent, text, title }]; tone '' | 'warn' | 'work' | 'crit'. `row` is the question row.
 * As the drawing draws them, a STATE chip (what the card is in) carries a dot and a plain chip (tier, role, lane, plan, "ruled by …")
 * none: a toned chip always has its dot, a neutral state chip names it in `dot` ('' = the grey one, 'work', 'info', 'warning').
 */
export function chipsFor(item, deps = {}, row = null) {
  const kind = cardKind(item);
  const role = roleOf(item, deps);
  const ses = present(item?.sessionId) ? [{ ent: 'session', text: id8(item.sessionId), title: item.sessionId }] : [];
  const qid = questionIdOf(item);
  const tier = row?.tier != null ? [{ tone: '', text: `tier ${row.tier}` }] : [];
  const planName = present(item?.planId) ? deps.planTitle?.(item.planId) : null;
  const plan = planName ? [{ tone: '', text: planName }] : [];
  const lane = item?.lane && item.lane.key !== 'own' ? [{ tone: '', text: item.lane.title }] : [];
  switch (kind) {
    case 'question': return [{ tone: 'warn', text: 'open · waits for you' }, ...tier, { ent: 'question', text: `Q ${id8(qid)}`, title: qid }, ...plan];
    case 'agent-question': return [{ tone: '', dot: '', text: 'open · an agent rules it' }, ...tier, ...(row?.ruled_by ? [{ tone: '', text: `ruled by ${row.ruled_by}` }] : []), { ent: 'question', text: `Q ${id8(qid)}`, title: qid }, ...plan];
    case 'session': return [{ tone: 'warn', text: item.now === 'waits for your permission' ? 'waits for your decision' : 'idle · waits for you' }, ...ses, ...(role ? [{ tone: '', text: role }] : [])];
    case 'update': { const again = /working again/.test(item.now ?? ''); return [{ tone: '', dot: again ? 'work' : '', text: again ? 'working again' : 'idle' }, ...ses, ...(role ? [{ tone: '', text: role }] : [])]; }
    case 'started': return [{ tone: 'work', text: 'in progress' }, ...(item.taskId ? [{ ent: 'task', text: id8(item.taskId), title: item.taskId }] : []), { tone: '', text: present(item.planId) ? (deps.planTitle?.(item.planId) ?? 'in a plan') : 'no plan' }];
    // The look's whole reason is the quote's ("what the daemon says"); the chip is the short word, as the drawing has it.
    case 'look': return [LOOK_CHIP[item.kind]?.(item) ?? { tone: 'warn', text: item.now || item.kind }, ...ses, ...lane];
    // A message: a neutral chip, the blue dot, "N unread" (the row's second cell goes on with "· written to you").
    case 'thread': return [{ tone: '', dot: 'info', text: oneLine(item.now).split(' · ')[0] || 'unread' }];
    case 'ping': return [{ tone: item.notificationKind === API_RESUME_GAVE_UP_KIND ? 'crit' : 'warn', text: item.notificationKind === API_RESUME_GAVE_UP_KIND ? 'auto-resume gave up' : 'ping' }, ...ses];
    default: return [];
  }
}

// The short chip of each look kind (chipsFor): a stuck or unanswered session is a neutral chip with the yellow dot, a failed or killed one the red chip.
const LOOK_CHIP = {
  'failed-job': () => ({ tone: 'crit', text: 'failed job' }),
  killed: () => ({ tone: 'crit', text: stateWord('stopped') }), // A killed session reads "stopped"
  stuck: () => ({ tone: '', dot: 'warning', text: 'stuck?' }),
  unacked: (item) => ({ tone: '', dot: 'warning', text: oneLine(item.now) || 'message not acted on' }),
};

/** The options of a question row, as the card draws them: [{ label, body, recommended }]. */
export function optionsOf(row) {
  return (Array.isArray(row?.options) ? row.options : []).map((o, i) => ({
    label: String(o?.label ?? '') || `Option ${i + 1}`, body: String(o?.body ?? ''), recommended: !!o?.recommended,
  }));
}

// ---- the acts that call the server ---------------------------------------------------------------------------------------

/** The body "Take it over (tier 3)" sends. */
export const takeOverBody = () => ({ tier: TAKE_OVER_TIER });

/** PATCH /api/work/questions/:id { tier: 3 }. Resolves { ok, row } or { ok: false, message } — the server's own refusal, in words. */
export async function takeOverQuestion({ http = api, questionId }) {
  try {
    const row = await http.patch(`/api/work/questions/${encodeURIComponent(questionId)}`, takeOverBody());
    return { ok: true, row };
  } catch (e) {
    return { ok: false, message: friendlyMessage(e) };
  }
}

/** The path and body of a message to a session: the composer's own call (orchestratorComposer.js send()). `{ error }` for an empty text. */
export function sessionMessage(sessionId, text) {
  const t = String(text ?? '').trim();
  if (!t) return { error: NEEDS_MESSAGE };
  return { path: `/api/agent-sessions/${encodeURIComponent(sessionId)}/messages`, body: { text: t } };
}

/** POST the message. Resolves { ok } or { ok: false, message, empty? } (the server's own words). */
export async function sendSessionMessage({ http = api, sessionId, text }) {
  const m = sessionMessage(sessionId, text);
  if (m.error) return { ok: false, message: m.error, empty: true };
  try {
    await http.post(m.path, m.body);
    return { ok: true };
  } catch (e) {
    return { ok: false, message: friendlyMessage(e) };
  }
}

/** Pin the card's task through the task pin store. Resolves { ok } or { ok: false, message }. */
export async function pinTask({ store, taskId, title }) {
  if (!taskId) return { ok: false, message: 'This row names no task.' };
  try {
    const r = await store.pin({ task_id: taskId, title });
    if (r?.ok) return { ok: true };
    return { ok: false, message: r?.reason === 'unavailable' ? 'Pinned tasks are not available on this server yet.' : friendlyMessage(r?.error) };
  } catch (e) {
    return { ok: false, message: friendlyMessage(e) };
  }
}

/** Where "Open task" goes: the plan page when the task has a plan, else the Tasks board. */
export const taskHref = (item) => (present(item?.planId) ? `#/work/plans/${encodeURIComponent(item.planId)}` : '#/work/tasks');

// ---- drawing --------------------------------------------------------------------------------------------------------------

// The dot of a state chip: its tone's, or the kind's (nx-dot-info / nx-dot-warning in style.css); a plain chip draws none.
const DOT_CLASS = { info: 'nx-dot-info', warning: 'nx-dot-warning' };
const chipNode = (c) => {
  if (c.ent) return el('span', { class: `ppr-ent ppr-ent-${c.ent}`, title: c.title ?? null }, c.text);
  const kind = c.dot ?? null;
  const dot = c.tone || kind !== null
    ? el('span', { class: `ppr-dot ${c.tone || (DOT_CLASS[kind] ?? kind)}`.trim() })
    : null;
  return el('span', { class: `ppr-chip ${c.tone ?? ''}`.trim() }, dot, c.text);
};

function factsNode(facts) {
  if (!facts.length) return null;
  return el('div', { class: 'ppr-facts' }, facts.map((f) => el('div', { class: `ppr-fact ppr-fact-${f.key}` },
    el('span', { class: 'ppr-k' }, f.label),
    el('div', { class: 'ppr-v' }, f.ent
      ? [f.entValue ? el('span', { class: 'ppr-tx' }, `${f.value} `) : null, el('span', { class: `ppr-ent ppr-ent-${f.ent}`, title: f.title ?? null }, f.entValue ?? f.value)]
      : el('span', { class: 'ppr-tx' }, f.value)))));
}

function optionsNode(options) {
  if (!options.length) return null;
  return el('div', { class: 'ppr-qopts', role: 'list', 'aria-label': 'Options' }, options.map((o) => el('div', { class: `ppr-qopt${o.recommended ? ' rec' : ''}`, role: 'listitem' },
    el('span', { class: 'ppr-radio', 'aria-hidden': 'true' }),
    el('div', { class: 'ppr-qopt-text' },
      el('div', { class: 'ppr-ol' }, o.label, o.recommended ? [' ', el('span', { class: 'ppr-tag good' }, 'recommended')] : null),
      o.body ? el('div', { class: 'ppr-ob' }, o.body) : null))));
}

function foldNode(text, label) {
  const full = String(text ?? '').trim();
  if (!full) return null;
  return el('details', { class: 'ppr-fold' },
    el('summary', {}, el('span', { class: 'ppr-tx ppr-peek', title: clipTo(full, 400) }, clipTo(full, 240)), el('span', { class: 'ppr-lbl' }, label)),
    el('div', { class: 'ppr-fold-body' }, full));
}

const linkNode = (href, text) => el('a', { class: 'ny-open', href }, text);

/**
 * The child card around a body: the band (the .ppr-chev button left of the row's title) and the body. The button hides the
 * body and leaves the band: aria-expanded and the label ("Collapse <title>" / "Expand <title>") follow, data-state too.
 * @param {{ domId: string, parts: Array, body: Array<Node|null>, open?: boolean, kind?: string|null }} o
 */
export function cardShell({ domId, parts, body, open = true, kind = null }) {
  const label = clipTo(partsText(parts), 80);
  const bodyId = `${domId}-body`;
  const chev = el('button', {
    class: 'ppr-chev', type: 'button', 'aria-expanded': open ? 'true' : 'false', 'aria-controls': bodyId,
    'aria-label': `${open ? 'Collapse' : 'Expand'} ${label}`, title: 'Collapse or expand this card',
  }, el('span', { 'aria-hidden': 'true' }, '▸'));
  const cbody = el('div', { class: 'ppr-cbody', id: bodyId }, ...body.filter(Boolean));
  cbody.hidden = !open;
  const node = el('div', { class: 'ppr-open ppr-child nx-card', id: domId, 'data-state': open ? 'expanded' : 'collapsed', 'data-kind': kind },
    el('div', { class: 'ppr-chead' },
      chev,
      el('div', { class: 'ppr-ctitle' }, el('span', { class: 'ppr-tx', title: partsText(parts) },
        parts.map((p, i) => [i ? ' ' : null, p.b ? el('b', {}, p.text.trim()) : el('span', { class: 'rest' }, p.text.trim())])))),
    cbody);
  chev.addEventListener('click', () => {
    const next = chev.getAttribute('aria-expanded') !== 'true';
    chev.setAttribute('aria-expanded', next ? 'true' : 'false');
    chev.setAttribute('aria-label', `${next ? 'Collapse' : 'Expand'} ${label}`);
    cbody.hidden = !next;
    node.setAttribute('data-state', next ? 'expanded' : 'collapsed');
  });
  return node;
}

const domIdOf = (item) => `ny-card-${String(item?.id ?? 'x').replace(/[^\w-]+/g, '-')}`;

/**
 * The card a row opens into. Returns { node, destroy } at once; the admin-gated parts draw when /api/me lands.
 * @param {object} item a NeedsYouItem (attentionKinds.js)
 * @param {object} deps see the header
 */
export function cardNode(item, deps = {}) {
  const kind = cardKind(item);
  const d = {
    session: () => null, planTitle: () => null, rows: () => [], isAdmin: () => amAdmin(), onSeen: () => {},
    pins: () => tabPinStore(), afterAct: () => questionsStore.refresh?.(), http: api, confirm: confirmDialog, ...deps,
  };
  const row = kind === 'question' || kind === 'agent-question' ? questionRowOf(item, d.rows()) : null;
  const msg = el('div', { class: 'ny-act-msg', role: 'status' });
  let destroyed = false;
  const children = []; // the acts of a thread / question / plans / ping: released with the card
  let answerKey = null; // The question card's "Answer <recommended>", for the key a

  const full = oneLine(item.fullTitle ?? item.title);
  const chips = chipsFor(item, d, row);
  const chipRow = chips.length ? el('div', { class: 'ppr-chips' }, chips.map(chipNode)) : null;
  const fullTitle = full ? el('p', { class: 'ppr-fulltitle' }, full) : null;
  const body = [];
  const below = []; // what goes under the action row (the form of Other…, a refusal)
  const acts = [];
  const spacer = () => el('span', { class: 'ppr-sp' });
  const sessionLink = () => (item.sessionId ? linkNode(`#/orchestrator/${encodeURIComponent(item.sessionId)}`, 'Open session') : null);
  const seenBtn = () => {
    const b = el('button', { class: 'ppr-btn ny-seen', type: 'button' }, SEEN_LABEL);
    b.addEventListener('click', () => { b.disabled = true; try { d.onSeen(item.id); } catch { b.disabled = false; } });
    return b;
  };

  if (kind === 'question' || kind === 'agent-question') {
    body.push(chipRow, fullTitle, foldNode(row?.body, 'the question in full'), optionsNode(optionsOf(row)));
    if (kind === 'question') {
      const a = actionNode(item, d);
      children.push(a);
      answerKey = a.answerRecommended ?? null;
      acts.push(a.row); // The answer buttons are in the card's ONE action row, beside the link
      below.push(a.below);
    } else {
      const ruler = row?.ruled_by ? `ruled by ${row.ruled_by}` : 'ruled by an agent';
      const slot = el('span', { class: 'ny-takeover-slot' });
      const draw = (isAdmin) => {
        if (destroyed) return;
        if (!isAdmin) { replace(slot, el('span', { class: 'ny-act-note ppr-muted ppr-small' }, `An agent rules this question (${ruler}). Only an admin may take it over.`)); return; }
        const btn = el('button', { class: 'ppr-btn ny-takeover', type: 'button' }, `Take it over (tier ${TAKE_OVER_TIER})`);
        btn.addEventListener('click', async () => {
          btn.disabled = true;
          const r = await takeOverQuestion({ http: d.http, questionId: questionIdOf(item) });
          if (destroyed) return;
          if (!r.ok) { btn.disabled = false; replace(msg, notice('critical', r.message)); return; }
          replace(msg, notice('good', `Taken over: it is a tier ${TAKE_OVER_TIER} question now, yours to rule.`));
          d.afterAct?.();
        });
        replace(slot, btn);
      };
      Promise.resolve().then(() => d.isAdmin()).then((a) => draw(!!a), () => draw(false));
      acts.push(slot);
    }
    acts.push(spacer(), linkNode(item.href || '#/work/questions', 'Open on the Questions page'));
    if (kind === 'agent-question') body.push(msg);
  } else if (kind === 'session') {
    const text = el('textarea', { class: 'ppr-field ny-msg-box', rows: '1', placeholder: 'Your next message to it…', 'aria-label': `Message to ${partsText(titleParts(item))}` });
    const send = el('button', { class: 'ppr-btn ppr-primary ny-msg-send', type: 'button' }, 'Send');
    send.addEventListener('click', async () => {
      send.disabled = true;
      const r = await sendSessionMessage({ http: d.http, sessionId: item.sessionId, text: text.value });
      if (destroyed) return;
      send.disabled = false;
      if (!r.ok) { replace(msg, notice(r.empty ? 'warning' : 'critical', r.message)); return; }
      text.value = '';
      replace(msg, notice('good', 'Sent.'));
    });
    body.push(chipRow, fullTitle, factsNode(factsFor(item, d)), el('div', { class: 'ny-msg' }, text), msg);
    acts.push(send, spacer(), sessionLink());
  } else if (kind === 'update') {
    body.push(chipRow, fullTitle, factsNode(factsFor(item, d)));
    acts.push(seenBtn(), spacer(), sessionLink());
  } else if (kind === 'started') {
    const pinBtn = item.taskId ? el('button', { class: 'ppr-btn ny-pin', type: 'button', 'aria-pressed': 'false' }, 'Pin task') : null;
    pinBtn?.addEventListener('click', async () => {
      pinBtn.disabled = true;
      const r = await pinTask({ store: d.pins(), taskId: item.taskId, title: full });
      if (destroyed) return;
      pinBtn.disabled = false;
      if (!r.ok) { replace(msg, notice('critical', r.message)); return; }
      pinBtn.setAttribute('aria-pressed', 'true');
      pinBtn.textContent = 'Pinned';
      replace(msg);
    });
    body.push(chipRow, fullTitle, factsNode(factsFor(item, d)), msg);
    acts.push(pinBtn, seenBtn(), spacer(), item.taskId ? linkNode(taskHref(item), 'Open task') : null, sessionLink());
  } else if (kind === 'askai') {
    const chats = Array.isArray(item.chats) ? item.chats : [];
    body.push(fullTitle, el('div', { class: 'ny-chats' }, chats.map((c) => el('div', { class: 'ppr-row nx-sub' },
      el('span', { class: 'ppr-t' }, el('span', { class: 'ppr-tx' },
        el('a', { class: 'ppr-ent ppr-ent-session', href: `#/orchestrator/${encodeURIComponent(c.sessionId)}`, title: c.sessionId }, id8(c.sessionId)), ' ',
        el('span', { class: 'rest' }, oneLine(c.title) || 'no title'))),
      el('span', { class: 'ppr-c ppr-w' }, when(c.at))))));
    // The stop button is the admin's (the stop route is admin-only); it draws when /api/me has answered.
    const stoppable = idleChats(item, d);
    const stopSlot = el('span', { class: 'ny-stopchats-slot' });
    if (stoppable.length) {
      const draw = (isAdmin) => {
        if (destroyed || !isAdmin) return;
        const btn = el('button', { class: 'ppr-btn ny-stopchats', type: 'button' }, stopChatsLabel(stoppable.length));
        btn.addEventListener('click', async () => {
          btn.disabled = true;
          const r = await stopChats({ http: d.http, chats: stoppable, ask: d.confirm });
          if (destroyed) return;
          if (r.cancelled) { btn.disabled = false; return; }
          const [tone, said] = stopChatsSummary(r);
          replace(msg, notice(tone, said));
          // A chat that could not be stopped stays on offer; the ones stopped are not asked for again.
          const left = stoppable.filter((c) => !r.stopped.includes(c.sessionId));
          stoppable.splice(0, stoppable.length, ...left);
          if (left.length) { btn.textContent = stopChatsLabel(left.length); btn.disabled = false; } else replace(stopSlot);
        });
        replace(stopSlot, btn);
      };
      Promise.resolve().then(() => d.isAdmin()).then((a) => draw(!!a), () => draw(false));
    }
    body.push(msg);
    acts.push(stopSlot, spacer(), linkNode(SESSIONS_HREF, 'Open Sessions'));
  } else if (kind === 'thread' || kind === 'drafts' || kind === 'ping') {
    const a = actionNode(item, d);
    children.push(a);
    if (kind === 'drafts') {
      // The sub-rows, then ONE action row: Promote… (an admin's), the link to the board; a refusal below it
      body.push(chipRow, a.list);
      acts.push(a.row, spacer(), linkNode(item.href || '#/work/plans', 'Open the Plans board'));
      below.push(a.below);
    } else {
      body.push(chipRow, a.node);
    }
  } else if (kind === 'look') {
    body.push(chipRow, fullTitle, item.now ? el('div', { class: 'nx-quote' }, el('span', { class: 'who' }, 'what the daemon says'), item.now) : null);
    acts.push(seenBtn(), spacer(), item.href ? linkNode(item.href, item.kind === 'failed-job' ? 'Open the job' : 'Open session') : null);
  } else {
    body.push(fullTitle);
  }

  const why = whyListed(item);
  const node = cardShell({
    domId: domIdOf(item), parts: titleParts(item), kind,
    body: [
      ...body,
      acts.some(Boolean) ? el('div', { class: 'nx-acts' }, acts.filter(Boolean)) : null,
      ...below,
      why ? el('p', { class: 'nx-why' }, el('b', {}, 'Why it is listed:'), ` ${why}`) : null,
    ],
  });
  return {
    node,
    destroy() { destroyed = true; for (const c of children) c.destroy?.(); },
    // Only the card of a question you rule answers; any other card says it did nothing.
    answerRecommended: () => (answerKey ? answerKey() : Promise.resolve({ ok: false, reason: 'not-yours' })),
    // Whether the card has a "Seen" button of its own (an update, a started task, a look): the key e marks the same.
    hasSeen: kind === 'update' || kind === 'started' || kind === 'look',
  };
}
