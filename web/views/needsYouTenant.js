// SPDX-License-Identifier: AGPL-3.0-or-later
// The "Needs you" panel: the right rail's first
// panel, drawn before Ask AI (a lead tenant). It shows attentionStore's one list of what waits for you, as follows:
//
//   the filter bar   "only what needs me" | "everything", the lane select, one button per kind
//   the sections     each a fold (<details>) with its mark, name, count and "quiet" button, from viewOf()
//   the foot line    what "only what needs me" leaves out, with "show everything"
//
// A row is mark | what it is | what stands now | when (two lines in the rail: the style's container rule under 560 px). A row
// opens the card of its kind where it stands (cardNode); one card is open at a time; the focus stays on the row.
//
// The panel keeps its header (web/ui/panels.js): the summary says "18 wait for you · 64 do not" and follows the filters; the
// strip's number is view.badge, the things that wait for you in sections that are counted and not quiet. The header's own count
// badge is not drawn beside the title (the header rule; the style hides it for this panel, the strip keeps it).
//
// The panel opens by itself (the rail's autoExpand) only for an arrival that is counted: a new row in a section that
// is counted and not quiet. A session update, a started task or a question an agent rules never opens it. The rail's own rules
// still hold: no hidden or collapsed rail is opened, and a panel is never opened while the user types in another one.
//
// The reader's choices (only-me, lane, kinds hidden, quiet, folds, seen) are kept per browser by createNeedsYouPrefs();
// "Seen" in a card writes the row's id to that seen set.
//
// Answer and next: the panel's keys, while the focus is in the panel. j and k move the
// focus down and up the rows, Enter opens a row (its own key), a answers the question the row stands for with its recommended
// option (the card's "Answer <it>"), e marks the row seen. After an answer goes through, the next row of "Questions for you"
// opens its card and takes the focus. No key acts while the reader types in a box (input, textarea, select, contenteditable), nor
// with Ctrl, Alt or Meta held, nor while a key is held down (a and e send nothing on a repeat).
//
// No request of its own, and no timer: it reads attentionStore, which holds the feeds the app already runs on every page
// (attentionStore.js); a card reads the session rows sessionStore already holds. A scope move re-derives through scopeChanged(),
// which opens nothing.
//
// createNeedsYou() takes its store and prefs as arguments and its rail API through bindRail() (the test drives it without a rail).
// The module imports no rail module: boot hands quickChatTenant's updateBadge and autoExpand in through init().

import { replace } from '../dom.js';
import { attentionStore } from '../attentionStore.js';
import { questionsStore } from '../questionsStore.js';
import { getRows as sessionRows } from '../sessionStore.js';
import { viewOf, createNeedsYouPrefs, onPrefsChange } from '../needsYouView.js';
import { cardNode, actionKind, cardKind } from './needsYouCard.js';
import { listNode } from './needsYouRows.js';

export const TENANT_ID = 'needs-you';
export const LABEL = 'Needs you';
// The first derivation of a session lands feed by feed (sessions, threads, jobs, questions): an item that arrives in
// the first seconds is the page loading, not news, so nothing opens the panel before this grace has passed.
export const GRACE_MS = 5000;

/** The header's summary line: what waits for you and what does not, as the filters leave it. */
export function summaryText(view) {
  const n = view?.badge ?? 0;
  const rest = Math.max(0, (view?.everything ?? 0) - n);
  const head = n === 0 ? 'nothing waits for you' : `${n} wait${n === 1 ? 's' : ''} for you`;
  return rest ? `${head} · ${rest} do not` : head;
}

/** The ids of the rows that count: in a section that is counted and not quiet (the badge's rows). */
export function countedIds(view) {
  const ids = new Set();
  for (const s of view?.sections ?? []) if (s.counted && !s.quiet) for (const r of s.rows) ids.add(r.id);
  return ids;
}

/** The counted ids the previous view did not have. `prev` null = no baseline yet: nothing is new. */
export function arrivals(prev, ids) {
  if (!prev) return [];
  return [...ids].filter((id) => !prev.has(id));
}

// ---- The keys ---------------------------------------------------------------------------------------------------

/** What each key asks for. Enter is not here: a row opens on Enter by itself (needsYouRows.js rowNode). */
export const KEY_INTENT = Object.freeze({ j: 'next', k: 'prev', a: 'answer', e: 'seen' });

/** True while the node is a place the reader types in: input, textarea, select, or an editable element. */
export function typingTarget(node) {
  const tag = String(node?.tagName ?? '').toLowerCase();
  if (tag === 'input' || tag === 'textarea' || tag === 'select') return true;
  if (node?.isContentEditable) return true;
  const ce = node?.closest?.('[contenteditable]');
  return !!ce && String(ce.getAttribute('contenteditable')).toLowerCase() !== 'false';
}

/**
 * The intent of a keydown, or null when the panel leaves it alone: a modified key, one made while composing text, one made in a
 * box the reader types in, one already handled, a key held down for an act (a, e), any key but j k a e.
 */
export function keyIntent(e) {
  if (!e || e.defaultPrevented || e.ctrlKey || e.metaKey || e.altKey || e.shiftKey || e.isComposing) return null;
  if (typingTarget(e.target)) return null;
  const intent = KEY_INTENT[e.key] ?? null;
  if (!intent) return null;
  if (e.repeat && (intent === 'answer' || intent === 'seen')) return null;
  return intent;
}

/** The id of the row after `id` in "Questions for you" (the questions you rule), or null when it is the last or not there. */
export function nextQuestionId(view, id) {
  const rows = (view?.sections ?? []).find((s) => s.key === 'questions')?.rows ?? [];
  const at = rows.findIndex((r) => r.id === id);
  return at === -1 ? null : (rows[at + 1]?.id ?? null);
}

/** The id one step from `id` along `ids` (-1 up, +1 down); no `id` starts at the first (down) or the last (up); null at the ends. */
export function stepId(ids, id, dir) {
  if (!ids.length) return null;
  const at = ids.indexOf(id);
  if (at === -1) return dir > 0 ? ids[0] : ids[ids.length - 1];
  return ids[at + dir] ?? null;
}

// What the body draws, as a string: a repaint is skipped when nothing the body shows has changed (a poll that brings the same
// items must not take the focus away from a row).
function signature(view, openId, heldId) {
  const row = (i) => [i.id, i.kind, i.title, i.fullTitle, i.who, i.now, i.at, i.href, i.lane?.key];
  return JSON.stringify([
    view.sections.map((s) => [s.key, s.open, s.quiet, s.countText, s.rows.map(row), s.groups.map((g) => [g.key, g.count])]),
    view.kinds.map((k) => [k.key, k.count, k.hidden, k.quiet]), view.lanes.map((l) => [l.key, l.title]),
    view.lane, view.onlyMe, view.badge, view.everything, view.footLine, openId ?? null, heldId ?? null,
  ]);
}

function findItem(view, id) {
  if (!id) return null;
  for (const s of view?.sections ?? []) { const hit = s.rows.find((i) => i.id === id); if (hit) return hit; }
  return null;
}

/**
 * The view as drawn: viewOf's, and a held thread (its card still open after being read) at the top of Messages. A held row is
 * not waiting: it is listed, never counted (the section's count, the badge and the summary stay the store's).
 */
export function withHeld(view, held) {
  if (!held || findItem(view, held.id)) return view;
  const at = view.sections.findIndex((s) => s.key === 'messages');
  if (at !== -1) {
    const sections = view.sections.slice();
    sections[at] = { ...sections[at], rows: [held, ...sections[at].rows], open: true };
    return { ...view, sections };
  }
  if (view.kinds.find((k) => k.key === 'messages')?.hidden) return view;
  // Messages has no row left: the held thread is its only row (count 0: nothing waits there any more).
  const first = view.sections.findIndex((s) => !s.counted);
  const sec = {
    key: 'messages', label: 'Messages', short: 'Messages', mark: { shape: 'square', tone: 'blue', glyph: 'mail' },
    why: 'unread threads written to you', words: 'messages', counted: true, hiddenWhenOnlyMe: false,
    rows: [held], groups: [], count: 0, countText: '0', open: true, quiet: false,
  };
  const sections = view.sections.slice();
  sections.splice(first === -1 ? sections.length : first, 0, sec);
  return { ...view, sections };
}

// Until bindRail() the rail answers nothing: a badge or an opening has nowhere to go.
const NO_RAIL = Object.freeze({ updateBadge() {}, autoExpand() { return false; } });

export function createNeedsYou({
  store = attentionStore,
  prefs = createNeedsYouPrefs(),
  now = () => Date.now(),
  graceMs = GRACE_MS,
  questions = null, // the questions store (rows for a question card's options); null in tests: nothing subscribes
  session = (id) => sessionRows().find((r) => r?.sessionId === id) ?? null, // a card's "launched by" (no request)
} = {}) {
  let rail = NO_RAIL;
  let snap = { needs: [], look: [], more: [] };
  let view = viewOf(snap, prefs.load());
  let prevCounted = null; // ids the last view counted; null until the first snapshot
  const armedAt = now() + graceMs;
  let quietScope = false; // a scope move re-derives: its new items are not arrivals
  let openId = null; // the one card open, by item id
  let container = null; // the panel body while mounted
  let started = false;
  let questionRows = []; // the open questions as the questions store served them (a card's options)
  let cardState = null; // the open card, kept across repaints: { id, parts }
  let held = null; // a thread whose card is open after it left the list by being read (see onSnapshot)
  let acted = null; // the id of a thread whose reply or Resolve went through from its card; gone at the next delivery

  const drawn = () => withHeld(view, held);
  function summary() { return summaryText(view); }

  // The view is re-read from the snapshot and the reader's choices. `arrive` is true for a delivery of the store: only then is a
  // new counted row an arrival (a filter the reader changes shows rows that are not news).
  function recompute({ arrive = false } = {}) {
    const before = findItem(drawn(), openId);
    view = viewOf(snap, prefs.load());
    const ids = countedIds(view);
    const fresh = arrive && prevCounted && !quietScope && now() >= armedAt ? arrivals(prevCounted, ids) : [];
    if (arrive || prevCounted) prevCounted = ids;
    if (arrive) quietScope = false;
    if (held && findItem(view, held.id)) held = null; // the thread is waiting again: it is the list's own row
    if (acted && arrive) {
      // A reply or a Resolve went through from the card: the thread leaves at this delivery, its card with it. (A read does not
      // come here: the card stays open after it, so its reply box and Resolve stay usable.)
      if (held && held.id === acted) held = null;
      if (openId === acted) openId = null;
      acted = null;
    }
    if (openId && !findItem(view, openId) && !(held && held.id === openId)) {
      // The open item left the list. A thread leaves it by being READ: the card that read it (mountThreadView marks it read, as
      // the Threads panel does) stays open until the reader closes it. Any other item's card closes.
      if (arrive && before && actionKind(before) === 'thread') held = before;
      else openId = null;
    }
    rail.updateBadge(TENANT_ID, view.badge);
    if (fresh.length) rail.autoExpand(TENANT_ID);
    repaint();
  }

  function onSnapshot(next) {
    snap = next ?? { needs: [], look: [], more: [] };
    recompute({ arrive: true });
  }

  function repaint() {
    if (!container) return;
    if (!openId) dropCard(); // no card is open: its card (a thread view) is released
    const v = drawn();
    const sig = signature(v, openId, held?.id ?? null);
    if (container.dataset.sig === sig) return;
    container.dataset.sig = sig;
    // The focus is kept on the control that had it (a row, a filter, a section line): the new body has the same data-focus key.
    const doc = container.ownerDocument;
    const key = doc?.activeElement && container.contains(doc.activeElement) ? doc.activeElement.closest?.('[data-focus]')?.dataset.focus : null;
    replace(container, listNode(v, {
      list: 'r', openId, heldId: held?.id ?? null, now: now(), cardFor,
      on: { open: toggle, fold, quiet, onlyMe, lane, kind },
    }));
    if (key) for (const n of container.querySelectorAll('[data-focus]')) { if (n.dataset.focus === key) { n.focus(); break; } }
  }

  // A ruling went through from the open question's card: the next row of "Questions for you" opens its card and takes
  // the focus (the ruled row leaves at the next delivery). Nothing follows when it was the last, or when its card is not the open one.
  function ruled(id) {
    if (openId !== id) return;
    const next = nextQuestionId(drawn(), id);
    if (!next) return;
    openId = next;
    held = null;
    repaint();
    focusRow(next);
  }

  function focusRow(id) {
    if (!container) return;
    for (const row of container.querySelectorAll('.nx-r')) {
      if (row.dataset.id === id) { row.focus(); break; }
    }
  }

  // The rows the reader can see, top to bottom (a row in a folded section is not one).
  function visibleRowIds() {
    if (!container) return [];
    return [...container.querySelectorAll('.nx-r')].filter((r) => r.getClientRects().length > 0).map((r) => r.dataset.id);
  }

  // "a": answer the recommended option of the question the key is about. Its card opens first when it is not open (the answer is the
  // card's own: same button, same body, same words when it is refused). Resolves { ok } (false: nothing was sent).
  async function answer(id) {
    const it = findItem(drawn(), id);
    if (!it || cardKind(it) !== 'question') return { ok: false, reason: 'not-a-question' };
    if (openId !== id) toggle(id);
    if (!cardState || cardState.id !== id) cardFor(it);
    return cardState.parts.answerRecommended();
  }

  // "e": the same as the card's "Seen", for the kinds that have one (an update, a started task, a look). A question is never marked
  // seen by a key: it would leave the list unanswered.
  function seenByKey(id) {
    const it = findItem(drawn(), id);
    if (!it || !['update', 'started', 'look'].includes(cardKind(it))) return false;
    seen(id);
    return true;
  }

  function onKeydown(e) {
    const intent = keyIntent(e);
    if (!intent) return;
    const target = e.target;
    const rowEl = target?.closest?.('.nx-r') ?? null;
    if (intent === 'next' || intent === 'prev') {
      const ids = visibleRowIds();
      const from = rowEl?.dataset.id ?? null;
      const id = stepId(ids, from, intent === 'next' ? 1 : -1);
      e.preventDefault();
      if (id) focusRow(id);
      return;
    }
    // a and e are about the row that has the focus, or the open card's row when the focus is in its card.
    const id = rowEl?.dataset.id ?? (target?.closest?.('.nx-card') ? openId : null);
    if (!id) return;
    e.preventDefault();
    if (intent === 'answer') answer(id);
    else seenByKey(id);
  }

  // One card at a time: a row toggles its own card; another row's card closes. The focus stays on the row.
  function toggle(id) {
    openId = openId === id ? null : id;
    held = null;
    repaint();
    if (!container) return;
    for (const row of container.querySelectorAll('.nx-r')) {
      if (row.dataset.id === id) { row.focus(); break; }
    }
  }

  // The reader's choices: kept, then drawn. A fold is already drawn by the browser; it is kept and the view re-read.
  function fold(key, open) { prefs.setFold(key, open); recompute(); }
  function quiet(key) { prefs.toggleQuiet(key); recompute(); }
  function onlyMe(on) { prefs.setOnlyMe(on); recompute(); }
  function lane(key) { prefs.setLane(key); recompute(); }
  function kind(key) { prefs.toggleHidden(key); recompute(); }
  function seen(id) {
    prefs.markSeen(id);
    if (openId === id) openId = null;
    recompute();
  }

  // The card of the open row, built once per open card: a repaint of the panel (a poll that changes the list) re-draws
  // the list around the same card, so a thread's reply box is not remounted under the reader.
  function dropCard() {
    cardState?.parts.destroy?.();
    cardState = null;
  }

  function cardFor(item) {
    if (cardState && cardState.id === item.id) return cardState.parts.node;
    dropCard();
    cardState = {
      id: item.id,
      parts: cardNode(item, {
        session,
        rows: () => questionRows,
        afterAct: () => questions?.refresh?.(),
        onActed: () => { acted = item.id; },
        onSeen: seen,
        onRuled: ruled,
      }),
    };
    return cardState.parts.node;
  }

  // The scope moved (app.js route()): the store re-derives; the items it shows now are not news.
  function scopeChanged() {
    quietScope = true;
    store.scopeChanged();
  }

  function tenantDef() {
    return {
      id: TENANT_ID,
      label: LABEL,
      fit: true,
      summary,
      mount(node) {
        container = node;
        container.dataset.sig = '';
        container.addEventListener('keydown', onKeydown);
        repaint();
        return { unmount() { container?.removeEventListener('keydown', onKeydown); container = null; } };
      },
    };
  }

  // Feeds attach through the store's first subscriber (attentionStore.subscribe); the rail must already be mounted
  // (quickChatTenant.init) so that updateBadge and autoExpand have a rail to answer.
  function start() {
    if (started) return;
    started = true;
    store.subscribe(onSnapshot);
    // A fold, a filter or a quiet kind the reader sets on the Overview's list is the rail's at once, not at the next reload:
    // the page's section already follows this list through the same notification (views/overviewNeeds.js start()).
    onPrefsChange(() => recompute());
    // The questions store is the one the attention store already reads (its own request, no second one here).
    questions?.subscribe?.((q) => { questionRows = Array.isArray(q?.rows) ? q.rows : []; });
  }

  function bindRail(api) { rail = api ?? NO_RAIL; }

  return {
    tenantDef, bindRail, start, scopeChanged, summary,
    _view: () => drawn(), _openId: () => openId, _toggle: toggle, _held: () => held,
    _acted: (id) => { acted = id; }, // what a card's reply or Resolve reports (onActed); the tests drive it without a DOM
    _ruled: ruled, _answer: answer, _seenByKey: seenByKey,
    _seen: seen, _fold: fold, _quiet: quiet, _onlyMe: onlyMe, _lane: lane, _kind: kind,
  };
}

const panel = createNeedsYou({ questions: questionsStore });

// The lead tenant definition for quickChatTenant.init({ lead: [...] }).
export function tenantDef() { return panel.tenantDef(); }

// Called once in boot, after quickChatTenant.init(): the rail's own updateBadge and autoExpand, handed in.
export function init(rail) { panel.bindRail(rail); panel.start(); }

// Called by app.js route() beside the other tenants' scopeChanged().
export function scopeChanged() { panel.scopeChanged(); }
