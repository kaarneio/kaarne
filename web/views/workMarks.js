// SPDX-License-Identifier: AGPL-3.0-or-later
// The 1 / 2 / 3 reliability marks of the plan page, the Tasks board and
// the Questions board, and the one switch that shows or hides them. A mark says HOW SURE THE VALUE IS, as a plain number.
//
//   1  recorded    Kaarne stores the value as shown
//   2  worked out  the page computes it from recorded data
//   3  guessed     the page reads it out of free text
//
// THE TABLE is MARK_KINDS below: every element kind once, with its grade and a one-line source (a field or a route). The
// grade is 1 for a value that exists today, 2 for one derivable in the client — except the three guesses (headline, roleFromText,
// noteOnLanding), which are 3 — and 1 for what was a missing field and is now built (typed notes, status moves, whole task notes).
// WHERE THE ROW CAN TELL, the grade is per value: a note that carries a recorded note_kind / note_title is `noteType` (1), one
// without is `headline` (3) — noteMarkKind() is that one decision.
//
// A MARK (mark(kind)) is a small numbered box beside a label. It is never a one-line slot and never sits inside one (no data-one;
// a sibling of the .ppr-tx it grades), and it holds no text node — the digit is drawn by style.css from data-mark — so no slot
// count and no textContent of the views changes.
// A MARK NEVER TAKES ROOM FROM A ONE-LINE SLOT. Where its label has no slot beside it (a tile's label, a field label, a section
// header) the mark stands in the text. Where a slot shares the row (a task row's cell, a history line, a fold's one-line peek, the
// page title) it HANGS: hang() puts it in a holder that is zero wide and gives back the one gap it would add, and style.css draws
// it raised over the gap after its label, like a footnote number. So the fit numbers of a page (one-line slots, wrapped, cut with
// an ellipsis, pushed out) are the same in every state of the switch — by construction, not by luck of the text.
// Its accessible name and its tooltip are one sentence, markText(kind): "Reliability 1 of 3, recorded: task.body". The tooltip is
// ONE shared box on <body> (position: fixed, so no clipping parent and no sticky bar can cut it), shown while the mark is hovered
// or focused; a mark is focusable so the keyboard reaches it. A click or Enter / Space on a mark stays on the mark: the row, tile
// or fold it sits in does not act.
//
// ONCE PER PLACE: markPlace().once(kind) hands out a kind's mark the first time it is asked for in that place (a section, a pane
// of a task card, a tile) and nothing after, so "All" marks each element kind once where it first appears, not on every row.
// A per-value grade (a note's headline, its author's role, a landing note's pairing) is place.each(kind): on every value.
//
// THE SWITCH (marksSwitch()): None / Guesses only / All, one choice per browser (MARKS_KEY, through ui/prefs.js like the document
// reader's "Full length"). A browser that never touched it starts on MARKS_START.
// The state is ONE attribute on <html> (data-ppr-marks); style.css shows a mark only under "all", or under "guesses" when it is
// a 3 — so changing the switch repaints nothing, and a hidden mark is display: none (out of the tab order and the accessibility tree).
//
// MARKING ANOTHER MODULE'S NODES: the question cards and rows are workQuestionCard.js's; their two marks are placed from outside by
// keepMarked(root, QUESTION_SITES) — idempotent (a second run changes nothing), and re-run whenever the subtree changes (a ruled
// row opens its detail later; a new proposal redraws the list).

import { el } from '../dom.js';
import { pref } from '../ui/prefs.js';

// ---- the switch's state ---------------------------------------------------------------------------------------------------------
export const MARKS_KEY = 'kaarne.work.marks.v1'; // 'none' | 'guesses' | 'all'; per browser, every page
export const MARK_STATES = Object.freeze([['none', 'None'], ['guesses', 'Guesses only'], ['all', 'All']]);
// THE START STATE of a browser that has never touched the switch (guesses only). Change it here, nowhere else.
export const MARKS_START = 'guesses';
export const MARKS_ATTR = 'data-ppr-marks';

const STATE_HELP = {
  none: 'Hide every reliability mark',
  guesses: 'Show a mark only on values the page guessed from text (3)',
  all: 'Show every reliability mark: 1 recorded, 2 worked out, 3 guessed',
};
const isState = (v) => MARK_STATES.some(([key]) => key === v);

// ---- the table ------------------------------------------------------------------------------------------------------------------
export const GRADE_WORDS = Object.freeze({ 1: 'recorded', 2: 'worked out', 3: 'guessed' });

// kind -> [grade, source].
export const MARK_KINDS = Object.freeze({
  // 1 — recorded: Kaarne stores the value as shown
  planFields: [1, 'GET /api/work/plans/:id (plan: status, importance, stage, goal, doc, created, updated)'],
  counts: [1, 'plan.task_counts'],
  summaryText: [1, 'plan.summary'],
  planNotes: [1, 'plan.notes (work_edit_history field "note")'],
  planStatusTrail: [1, 'plan.edit_history field "status"'],
  questions: [1, 'the question rows (GET /api/work/plans/:id questions, GET /api/work/questions)'],
  qProposals: [1, 'question.proposals'],
  qMemory: [1, 'question.links relation "produced"'],
  taskRow: [1, 'the task row (title, status, priority, ordinal, created_at, closed_at)'],
  taskBody: [1, 'task.body'],
  lastNote: [1, 'task.close_note'],
  lastGate: [1, 'task.last_attestation'],
  gateLines: [1, 'task.edit_history field "attestation"'],
  notePreviews: [1, 'task.edit_history kind "note" (80 characters); the whole note: GET /api/work/tasks/:id/notes'],
  taskStatusTrail: [1, 'task.edit_history field "status"'],
  noteType: [1, 'work_edit_history note_kind / note_title'],
  changeRows: [1, 'the change rows (GET /api/changes)'],
  sessionLinks: [1, 'task.links (session links)'],
  closedBy: [1, 'task.closed_by_session_id'],
  liveSessions: [1, 'the session rows (GET /api/agent-sessions)'],
  variants: [1, 'task.preferredVariant'],
  docRender: [1, 'GET /api/repos/:id/file (plan.doc)'],
  // 2 — worked out by the page from recorded data
  shortTitle: [2, 'the title, cut at its first " — " or ": "'],
  glance: [2, 'tasks + session rows + change rows + questions'],
  stateGroups: [2, 'status, closed_at, created_at, updated_at'],
  subState: [2, 'task status + session rows + the newest change row'],
  meters: [2, 'counts over task.edit_history'],
  entities: [2, 'id patterns in the text + the plan\'s own task and question ids'],
  planTimeline: [2, 'notes, change rows, rulings, tasks and plan status merged by time'],
  taskTimeline: [2, 'task.edit_history, change rows, created_at and closed_at merged by time'],
  briefSections: [2, 'the labels inside task.body'],
  outcomeFacts: [2, 'the change row, task fields and a pattern match on the closing note'],
  staleTitle: [2, 'the title text against the question\'s status'],
  qOrder: [2, 'question.status, answered_at'],
  docOutline: [2, 'the headings of the document'],
  // 3 — guessed from text
  headline: [3, 'the note text (its first clause and key words); exact only with a typed note'],
  roleFromText: [3, 'the note\'s opening word'],
  noteOnLanding: [3, 'same task named, within 30 minutes of the landing'],
});

export const markGrade = (kind) => (MARK_KINDS[kind] ? MARK_KINDS[kind][0] : null);

// The one sentence a mark says, as its accessible name and its tooltip. '' for a kind the table does not hold.
export function markText(kind) {
  const row = MARK_KINDS[kind];
  return row ? `Reliability ${row[0]} of 3, ${GRADE_WORDS[row[0]]}: ${row[1]}` : '';
}

// Which kind grades a note's kind chip and headline: recorded when the row carries note_kind / note_title (workDerive.parseNote
// says so in `served`), a guess otherwise.
export const noteMarkKind = (parsed) => (parsed && parsed.served === true ? 'noteType' : 'headline');

// ---- the tooltip: one box for every mark --------------------------------------------------------------------------------------
let tipNode = null;
let tipFor = null;
const view = () => (typeof window === 'object' && window ? window : null);

function watchTip(on) {
  const doc = typeof document === 'object' ? document : null;
  const fn = on ? doc?.addEventListener : doc?.removeEventListener;
  if (typeof fn !== 'function') return;
  fn.call(doc, 'mousemove', checkTip, true);
  fn.call(doc, 'scroll', hideTip, true);
  const w = view();
  (on ? w?.addEventListener : w?.removeEventListener)?.call(w, 'hashchange', hideTip);
}
// A mark that left the page while its tooltip was up (a section was redrawn under the pointer) takes the tooltip with it.
function checkTip() {
  if (!tipFor) return;
  const hovered = typeof tipFor.matches === 'function' ? safeMatches(tipFor, ':hover') : true;
  if (tipFor.isConnected === false || (!hovered && document.activeElement !== tipFor)) hideTip();
}
function safeMatches(node, sel) { try { return node.matches(sel); } catch { return true; } }

function hideTip() {
  if (!tipFor) return;
  tipFor = null;
  if (tipNode) tipNode.hidden = true;
  watchTip(false);
}

function showTip(node) {
  const text = node.getAttribute('aria-label');
  if (!text || typeof document !== 'object' || !document.body) return;
  if (!tipNode) {
    tipNode = el('div', { class: 'ppr-mark-tip', role: 'tooltip', 'aria-hidden': 'true' });
    tipNode.hidden = true;
  }
  if (tipNode.parentNode !== document.body) document.body.append(tipNode);
  if (!tipFor) watchTip(true);
  tipFor = node;
  tipNode.textContent = text;
  tipNode.hidden = false;
  // under the mark, its left edge on the mark's; kept inside the window, above the mark when there is no room below
  const r = node.getBoundingClientRect?.();
  const w = view();
  if (!r || !Number.isFinite(r.left) || !Number.isFinite(r.bottom) || !w) return;
  const vw = Number(w.innerWidth) || 0;
  const vh = Number(w.innerHeight) || 0;
  const tw = Number(tipNode.offsetWidth) || 0;
  const th = Number(tipNode.offsetHeight) || 0;
  const left = Math.max(8, Math.min(r.left, vw - tw - 8));
  const below = r.bottom + 6;
  const top = vh && below + th > vh - 8 ? Math.max(8, r.top - th - 6) : below;
  tipNode.style.left = `${Math.round(left)}px`;
  tipNode.style.top = `${Math.round(top)}px`;
}

// For the tests: the shared tooltip box (null until a mark showed it) and the mark it speaks for.
export const markTip = () => ({ node: tipNode, mark: tipFor, shown: !!tipFor && !!tipNode && tipNode.hidden === false });

// ---- a mark -------------------------------------------------------------------------------------------------------------------
// mark(kind) -> the mark's node, or null for a kind the table does not hold (a call site never draws an unexplained number).
export function mark(kind) {
  const row = MARK_KINDS[kind];
  if (!row) return null;
  const text = markText(kind);
  const node = el('span', {
    class: `ppr-mark ppr-mark-${row[0]}`, role: 'img', tabindex: '0', 'aria-label': text, title: '', 'data-mark': String(row[0]), 'data-mark-kind': kind,
  });
  node.addEventListener('mouseenter', () => showTip(node));
  node.addEventListener('mouseleave', () => { if (tipFor === node && document.activeElement !== node) hideTip(); });
  node.addEventListener('focus', () => showTip(node));
  node.addEventListener('blur', () => { if (tipFor === node) hideTip(); });
  // a mark is not part of the control it sits in: the row does not open, the tile does not jump, the fold does not toggle
  node.addEventListener('click', (e) => { e.preventDefault?.(); e.stopPropagation?.(); showTip(node); });
  node.addEventListener('keydown', (e) => {
    if (e.key === 'Escape') { if (tipFor === node) hideTip(); return; }
    if (e.key === 'Enter' || e.key === ' ') { e.preventDefault?.(); e.stopPropagation?.(); showTip(node); }
  });
  return node;
}

// marks('a', ['b', null]) -> the nodes of the kinds given, in order; nothing for a falsy or unknown kind.
export function marks(...kinds) {
  return kinds.flat(Infinity).map((k) => (k ? mark(k) : null)).filter(Boolean);
}

// hang(marks…, { left? }) -> the holder of marks that stand BESIDE A ONE-LINE SLOT (in a task row's cell, a history line, a fold's
// one-line peek, beside the page title); null when there is no mark to hold. The holder takes NO ROOM in its row: it is zero wide
// and style.css takes back the one gap it would add as a flex item, so the slot beside it keeps every pixel in every state of the
// switch. The marks are drawn raised, over the gap after the label they grade (like a footnote number); `left: true` draws them
// before the holder instead (a mark standing before the last, shrinking part of a line must not reach past the line's end).
export function hang(...parts) {
  const opts = parts.find((p) => p && typeof p === 'object' && !Array.isArray(p) && typeof p.nodeType !== 'number') ?? {};
  const nodes = parts.flat(Infinity).filter((p) => p && typeof p.nodeType === 'number');
  if (!nodes.length) return null;
  return el('span', { class: `ppr-hang${opts.left ? ' ppr-hang-left' : ''}` }, el('span', { class: 'ppr-hang-box' }, nodes));
}

// markPlace() -> { once(...kinds), each(...kinds), seen(kind) }: ONE place of the page (a section, a pane, a tile).
//   once  the marks of the kinds this place has not marked yet (a kind is marked where it first appears, and only there)
//   each  the marks of the kinds, every time (a grade decided per value)
export function markPlace() {
  const had = new Set();
  return {
    once: (...kinds) => marks(kinds.flat(Infinity).filter((k) => {
      if (!k || !MARK_KINDS[k] || had.has(k)) return false;
      had.add(k);
      return true;
    })),
    each: (...kinds) => marks(...kinds),
    seen: (kind) => had.has(kind),
  };
}

// ---- the switch ---------------------------------------------------------------------------------------------------------------
// marksState(store?) -> the state this browser is in: what it stored, or MARKS_START when it stored nothing it understands.
export function marksState(store = pref(MARKS_KEY)) {
  let v = null;
  try { v = store.get(); } catch { v = null; }
  return isState(v) ? v : MARKS_START;
}

// The ONE place the state reaches the page: an attribute on <html> that style.css reads.
export function applyMarksState(state) {
  const root = typeof document === 'object' && document ? document.documentElement : null;
  const next = isState(state) ? state : MARKS_START;
  root?.setAttribute?.(MARKS_ATTR, next);
  if (next === 'none') hideTip();
  return next;
}

const liveSwitches = new Set(); // every switch drawn and still on a page: one choice, every switch shows it

// marksSwitch({ store? }) -> the three-way control: a labelled group of three buttons, the chosen one pressed.
//   Drawing it applies the stored state (or MARKS_START) and stores NOTHING; only a click on a button stores a choice.
export function marksSwitch({ store = pref(MARKS_KEY) } = {}) {
  let state = applyMarksState(marksState(store));
  const buttons = MARK_STATES.map(([key, label]) => el('button', {
    class: 'ppr-seg-btn', type: 'button', 'data-marks': key, 'aria-pressed': String(key === state), title: STATE_HELP[key],
    onclick: () => choose(key),
  }, label));
  const node = el('span', { class: 'ppr-marks-switch', role: 'group', 'aria-label': 'Marks' },
    el('span', { class: 'ppr-marks-label', 'aria-hidden': 'true' }, 'Marks'),
    el('span', { class: 'ppr-seg' }, buttons));
  const entry = {
    node,
    show(next) {
      state = next;
      for (const b of buttons) b.setAttribute('aria-pressed', String(b.getAttribute('data-marks') === next));
    },
  };
  function choose(key) {
    if (!isState(key)) return;
    try { store.set(key); } catch { /* storage full or disabled: the choice holds for this page */ }
    applyMarksState(key);
    for (const s of [...liveSwitches]) {
      if (s !== entry && liveSwitches.size > 8 && s.node.isConnected === false) { liveSwitches.delete(s); continue; } // a page long gone
      s.show(key);
    }
  }
  liveSwitches.add(entry);
  return node;
}

// The switch's place on a page: the page header (.ui-page-header), at the right of the line under the title.
export function withMarksSwitch(header, opts) {
  if (!header) return header;
  header.classList?.add('ppr-marks-head');
  header.append(marksSwitch(opts));
  return header;
}

// ---- marking nodes another module drew -----------------------------------------------------------------------------------------
// A site: { id, kinds, find(root) -> the node the marks belong to | null, where: 'append' (inside it, last) | 'after' (right after it) }.
// markAt(root, sites) puts each site's marks at the node find() names and takes away any mark of that site elsewhere; when
// everything is already in place it changes nothing (so it can run from a MutationObserver without feeding itself).
export function markAt(root, sites) {
  if (!root || typeof root.querySelectorAll !== 'function') return;
  for (const site of sites) {
    let target = null;
    try { target = site.find(root) ?? null; } catch { target = null; }
    const have = [...root.querySelectorAll(`[data-mark-at="${site.id}"]`)];
    const after = site.where === 'after';
    const parent = target ? (after ? target.parentNode : target) : null;
    const inPlace = !!parent && have.length === site.kinds.length && have.every((m) => m.parentNode === parent)
      && (after ? target.nextSibling === have[0] : true);
    if (inPlace) continue;
    for (const m of have) m.remove();
    if (!parent) continue;
    const nodes = marks(site.kinds);
    for (const m of nodes) m.setAttribute('data-mark-at', site.id);
    if (after) { const ref = target.nextSibling; for (const m of nodes) parent.insertBefore(m, ref); } else parent.append(...nodes);
  }
}

const kept = new WeakMap(); // root -> { run, stop }

// keepMarked(root, sites) -> { run(), stop() }: markAt now, and again whenever something under root is added or removed.
//   One keeper per root: a second call for the same root runs the first one's sites again and returns it.
export function keepMarked(root, sites) {
  const old = kept.get(root);
  if (old) { old.run(); return old; }
  const run = () => markAt(root, sites);
  let observer = null;
  if (typeof MutationObserver === 'function') {
    observer = new MutationObserver(run);
    observer.observe(root, { childList: true, subtree: true });
  }
  const keeper = { run, stop() { observer?.disconnect(); observer = null; kept.delete(root); } };
  kept.set(root, keeper);
  run();
  return keeper;
}

const kids = (node, cls) => [...(node?.childNodes ?? [])].filter((c) => c.classList?.contains(cls));

// The two marks inside a question card or an opened ruled row (workQuestionCard.js draws both; this reads its class names):
//   qProposals  beside the "N proposals" label of the first proposals block drawn
//   qMemory     right after the decision-memory chip of the first opened ruled row that has one (the card draws it as an
//               id chip, .ppr-ent-mem — "decision <id>" — in place of the link chip with the relation "produced")
export const QUESTION_SITES = Object.freeze([
  {
    id: 'q-proposals', kinds: ['qProposals'], where: 'append',
    find: (root) => [...root.querySelectorAll('.ppr-qprops')].map((p) => kids(p, 'ppr-k')[0]).find(Boolean) ?? null,
  },
  {
    id: 'q-memory', kinds: ['qMemory'], where: 'after',
    find: (root) => [...root.querySelectorAll('.ppr-qfoot')].flatMap((foot) => kids(foot, 'ppr-ent-mem'))[0] ?? null,
  },
]);

// markQuestions(root): keep the question marks of a drawn Questions list (a plan's section, a board panel) in place.
export const markQuestions = (root) => (root ? keepMarked(root, QUESTION_SITES) : null);
