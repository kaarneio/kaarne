// SPDX-License-Identifier: AGPL-3.0-or-later
// The History section of the single-plan page and the History tab of
// an opened task card.
//
// Both are one stream of dated entries, newest first. An entry is ONE line — time, kind chip, headline, ids as chips, who — and the
// long text (a note, a ruling, an old field value) is folded under it. The derivations are workDerive.js's (planTimeline,
// taskTimeline, parseNote, entities); this file adds what the page shows on top of them ("question asked" rows, a task's field
// edits), groups by day, filters and draws.
//
// PLAN HISTORY  planHistory(c): the plan's notes, its status changes, the change rows (landed / gated), questions asked and ruled,
//   tasks added and closed. Grouped by UTC day with a day summary line; the first three days open, older ones folded (a folded
//   day's entries are drawn when it is first opened). Filter chips: All / Notes / Landings / Rulings / Gates. A landing note is
//   folded under its landing. A task or question chip is a button: `onJump(kind, id)` — the page opens it in its own section.
// TASK HISTORY  taskHistory(c): the task's edit_history (note previews, gate lines, field edits, status rows), its change rows,
//   created and closed. A note the page received as a clip (the route's 80 characters + "…") has "Read the whole note": it pages
//   GET /api/work/tasks/:id/notes until that note is in hand and replaces the clip — and every other clip the loaded
//   pages cover. A 404 (a server that does not serve the route yet) leaves the clip and says nothing. A task with no status row
//   in its history gets one dotted line saying so.
//
// GUESSED HEADLINES: kind, headline and role of a note are guessed from its text by workDerive.parseNote; a served
// note_kind / note_title wins. Every such field is optional here.
//
// UNTRUSTED TEXT: every note, title and answer goes into the page as a text node (dom.js el()); nothing is parsed as markup.
//
// STATE: the filter, the day folds, the opened notes and the loaded notes live in a `ui` object the caller keeps, so a repaint of
// the section (a status change refetches the plan) draws the same thing again.

import { api, friendlyMessage } from '../api.js';
import { el, replace } from '../dom.js';
import { dayHeadingIn, dayKeyIn, whenIn, clockIn, utcTitle } from '../localTime.js'; // The viewer's own time, one formatter
import { findLinks, linkifyText, viewerFileLink } from '../render/autolink.js'; // An absolute path / URL in a note is a link
import { planTimeline, taskTimeline, parseNote, entities, shortName, questionCode } from './workDerive.js';
import { markPlace, noteMarkKind, hang } from './workMarks.js'; // The reliability marks (beside a slot a mark hangs: it takes no room)

const str = (v) => (typeof v === 'string' ? v : v == null ? '' : String(v));
const arr = (v) => (Array.isArray(v) ? v : []);

export const DAYS_OPEN = 3; // the first three days are open, older days folded
export const NOTES_PAGE = 100; // the route's largest page
export const NOTES_MAX_PAGES = 20; // one click never asks for more pages than this

export const PLAN_FILTERS = [['', 'All'], ['note', 'Notes'], ['land', 'Landings'], ['rule', 'Rulings'], ['gate', 'Gates']];
export const TASK_FILTERS = [['', 'All'], ['note', 'Notes'], ['gate', 'Gates'], ['land', 'Landings']];

// ---- time ---------------------------------------------------------------------------------------------------------------------
// The routes serve ISO-8601 UTC; "YYYY-MM-DD HH:MM:SS" (the store's own spelling) is read as UTC too.
export function toMs(v) {
  const s = str(v);
  const t = Date.parse(/^\d{4}-\d{2}-\d{2} \d{2}:\d{2}(:\d{2})?$/.test(s) ? `${s.replace(' ', 'T')}Z` : s);
  return Number.isNaN(t) ? null : t;
}
// The clock, the day and "today" are the viewer's own (the browser's zone; `zone` overrides it - see web/localTime.js); the
// hover title of a time is the exact UTC ISO text.
export function dayLabel(ms, now = new Date(), zone) { return dayHeadingIn(ms, now, zone); }
// A task's history is not grouped by day: a time of today is the clock, an older one carries its day.
const whenLabel = (ms, now, zone) => whenIn(ms, now, zone);

const byNewest = (a, b) => (b.ms - a.ms) || (a.seq - b.seq);
const plural = (n, one, many) => `${n} ${n === 1 ? one : (many ?? `${one}s`)}`;
const words = (s) => str(s).replace(/_/g, ' ');

// ---- the plan's history as data -------------------------------------------------------------------------------------------------
// planHistoryModel({ plan, tasks, questions, changes }, now?) ->
//   { days: [{ key: 'YYYY-MM-DD', label, summary, entries }], entries, counts: { '': n, note, land, rule, gate } }
//   entry = a workDerive.planTimeline entry (or { kind: 'question_asked', question }) plus { key, ms, tags: [filter keys] }.
//   The rows are the routes' own (plan_id, task_id, question_id); nothing is fetched.
export function planHistoryModel({ plan, tasks, questions, changes, zone } = {}, now = new Date()) {
  const dPlan = { ...(plan ?? {}), id: str(plan?.plan_id ?? plan?.id) };
  const dTasks = arr(tasks).filter((t) => t && typeof t === 'object').map((t) => ({ ...t, id: str(t.task_id ?? t.id) }));
  const dQuestions = arr(questions).filter((q) => q && typeof q === 'object').map((q) => ({ ...q, id: str(q.question_id ?? q.id) }));
  const raw = planTimeline(dPlan, dTasks, dQuestions, arr(changes));
  for (const q of dQuestions) if (toMs(q.created_at) != null) raw.push({ at: q.created_at, kind: 'question_asked', question: q });
  const entries = [];
  raw.forEach((e, seq) => {
    const ms = toMs(e.at);
    if (ms == null) return; // an entry that cannot be dated has no day to stand in
    entries.push({ ...e, ms, seq, tags: planTags(e) });
  });
  entries.sort(byNewest);
  const seen = new Map();
  for (const e of entries) { // a stable key per entry: what it is about and when (two of a kind in one second are numbered)
    const about = str(e.task?.id ?? e.question?.id ?? e.change?.changeId ?? '');
    const base = `${e.kind}:${e.at}:${about}`;
    const n = seen.get(base) ?? 0;
    seen.set(base, n + 1);
    e.key = n ? `${base}:${n}` : base;
  }
  const byDay = new Map();
  for (const e of entries) { const k = dayKeyIn(e.ms, zone); if (!byDay.has(k)) byDay.set(k, []); byDay.get(k).push(e); }
  const days = [...byDay].map(([key, list]) => ({ key, label: dayLabel(list[0].ms, now, zone), summary: daySummary(list), entries: list }));
  const counts = Object.fromEntries(PLAN_FILTERS.map(([k]) => [k, k ? entries.filter((e) => e.tags.includes(k)).length : entries.length]));
  return { days, entries, counts, dTasks, dQuestions };
}

function planTags(e) {
  if (e.kind === 'landing') return e.note ? ['land', 'note'] : ['land'];
  if (e.kind === 'gated') return ['gate'];
  if (e.kind === 'ruling') return ['rule'];
  if (e.kind === 'note') return e.noteKind === 'landing' ? ['note', 'land'] : e.noteKind === 'ruling' ? ['note', 'rule'] : ['note'];
  return []; // tasks added / closed, the plan's own status, a question asked: under "All" only
}

// "7 landings · 6 gated · 1 ruling · 1 task added · 1 note" — what the day holds, in the order the filters name it.
export function daySummary(list) {
  const n = (kind) => list.filter((e) => e.kind === kind).length;
  const notes = list.filter((e) => e.kind === 'note').length + list.filter((e) => e.kind === 'landing' && e.note).length;
  return [
    [n('landing'), 'landing'], [n('gated'), 'gated', 'gated'], [n('ruling'), 'ruling'], [n('question_asked'), 'question asked', 'questions asked'],
    [n('task_added'), 'task added', 'tasks added'], [n('task_closed'), 'task closed', 'tasks closed'],
    [n('plan_status') + n('plan_created'), 'plan change'], [notes, 'note'],
  ].filter((b) => b[0]).map((b) => plural(b[0], b[1], b[2])).join(' · ');
}

// The days a filter leaves, each with its matching entries only (a day with none is left out).
export function filterDays(days, filter) {
  if (!filter) return days;
  return days.map((d) => ({ ...d, entries: d.entries.filter((e) => e.tags.includes(filter)) })).filter((d) => d.entries.length)
    .map((d) => ({ ...d, summary: daySummary(d.entries) }));
}

// ---- a task's history as data ---------------------------------------------------------------------------------------------------
const NOT_A_FIELD_EDIT = new Set(['note', 'attestation', 'status']);
const isClip = (text) => /…$/.test(str(text));
const clipStem = (text) => str(text).replace(/…$/, '');

// taskHistoryModel(task, changes, loaded?) -> { entries, counts, hasStatus }
//   task: the route's row (task_id, edit_history, …). loaded: note rows of GET /api/work/tasks/:id/notes already in hand
//   ({ edited_at, edited_by, text, note_kind, note_title }); a clip whose whole note is among them becomes that note.
//   A note entry carries `clip` (true = the page holds only its first 80 characters).
export function taskHistoryModel(task, changes, loaded = []) {
  const dTask = { ...(task ?? {}), id: str(task?.task_id ?? task?.id) };
  const raw = taskTimeline(dTask, arr(changes));
  for (const h of arr(dTask.edit_history)) {
    if (!h || typeof h !== 'object' || str(h.kind) === 'note' || NOT_A_FIELD_EDIT.has(str(h.field)) || !str(h.field)) continue;
    raw.push({ at: str(h.edited_at), kind: 'edit', field: str(h.field), old: str(h.old_value), by: str(h.edited_by) || null });
  }
  const pool = arr(loaded).filter((n) => n && typeof n === 'object').map((n) => ({ row: n, ms: toMs(n.edited_at), used: false }));
  const entries = [];
  raw.forEach((e, seq) => {
    const ms = toMs(e.at);
    if (ms == null) return;
    const out = { ...e, ms, seq, tags: e.kind === 'note' ? ['note'] : e.kind === 'gate' || e.kind === 'gated' ? ['gate'] : e.kind === 'landing' ? ['land'] : [] };
    if (e.kind === 'note') {
      out.clip = !e.full && isClip(e.text);
      if (out.clip) {
        const same = pool.filter((n) => !n.used && n.ms === ms);
        const hit = same.find((n) => str(n.row.text).startsWith(clipStem(e.text))) ?? (same.length === 1 ? same[0] : null);
        if (hit) {
          hit.used = true;
          out.text = str(hit.row.text);
          out.parsed = parseNote({ text: out.text, note_kind: hit.row.note_kind, note_title: hit.row.note_title });
          out.by = str(hit.row.edited_by) || out.by;
          out.clip = false;
        }
      }
    }
    entries.push(out);
  });
  entries.sort(byNewest);
  const seen = new Map();
  for (const e of entries) { const base = `${e.kind}:${e.at}`; const n = seen.get(base) ?? 0; seen.set(base, n + 1); e.key = n ? `${base}:${n}` : base; }
  const counts = Object.fromEntries(TASK_FILTERS.map(([k]) => [k, k ? entries.filter((e) => e.tags.includes(k)).length : entries.length]));
  return { entries, counts, hasStatus: entries.some((e) => e.kind === 'status') };
}

// ---- drawing: the shared pieces ---------------------------------------------------------------------------------------------------
// A one-line slot (the rule of workTaskRows.js): cut with an ellipsis, never wraps, the full text in the tooltip.
const one = (children, full, cls = '') => el('span', { class: `ppr-tx ${cls}`.trim(), 'data-one': '', title: str(full) }, children);

// Ids inside a text as chips (workDerive.entities). A task or a question of this plan is a button that jumps to it on the page
// when the caller gave `onJump`; every other id is a plain chip. The text itself stays text, except an absolute path / http(s) URL in it
// ("Evidence: C:/Projects/ws/build/evidence/<id>/gate.log"), which is a link into the content viewer.
export function entityNodes(text, dctx, onJump) {
  const s = str(text);
  const out = [];
  let at = 0;
  const paths = findLinks(s, { ids: false }).map((l) => [l.start, l.end]);
  for (const e of entities(s, dctx)) {
    if (e.start < at || paths.some(([from, to]) => e.start >= from && e.start < to)) continue; // an id inside a path is part of the path
    if (e.start > at) out.push(...linkifyText(s.slice(at, e.start), { fileLink: viewerFileLink, ids: false }));
    const tip = e.title ? `${e.id} — ${e.title}` : e.id;
    if (onJump && (e.kind === 'task' || e.kind === 'question')) out.push(jumpChip(e.kind, e.id, e.short, tip, onJump));
    else out.push(el('span', { class: `ppr-ent ppr-ent-${e.kind}`, title: tip }, e.short));
    at = e.end;
  }
  if (at < s.length) out.push(...linkifyText(s.slice(at), { fileLink: viewerFileLink, ids: false }));
  return out;
}

function jumpChip(kind, id, label, tip, onJump) {
  return el('button', {
    class: `ppr-ent ppr-ent-${kind} ppr-jump`, type: 'button', title: tip, 'data-jump': kind, 'data-jump-id': id,
    'aria-label': `Go to ${kind} ${str(label).slice(0, 80)}`,
    onclick: (ev) => { ev.preventDefault?.(); ev.stopPropagation?.(); onJump(kind, id); },
  }, label);
}

// A task named in a headline: its short name, a button that jumps to the task when the page can.
function taskLink(task, onJump) {
  const name = shortName(task?.title) || str(task?.title) || str(task?.id).slice(0, 8);
  if (!onJump || !task?.id) return el('span', { class: 'ppr-tname' }, name);
  return el('button', {
    class: 'ppr-tlink ppr-jump', type: 'button', 'data-jump': 'task', 'data-jump-id': task.id, 'aria-label': `Go to task ${name.slice(0, 80)}`,
    onclick: (ev) => { ev.preventDefault?.(); ev.stopPropagation?.(); onJump('task', task.id); },
  }, name);
}

const kchip = (kind, label) => el('span', { class: `ppr-kchip k-${kind}` }, label ?? kind);
const sha = (v, title) => (str(v) ? el('span', { class: 'ppr-ent ppr-ent-sha', title: title ?? str(v) }, str(v).slice(0, 8)) : null);
const idChip = (kind, v) => (str(v) ? el('span', { class: `ppr-ent ppr-ent-${kind}`, title: str(v) }, str(v).slice(0, 11)) : null);
const who = (children, full) => one(children, full, 'ppr-who');

// The line: time, kind chip, headline, chips, who. `parts` are nodes in reading order.
const line1Of = (when, parts, ms) => el('div', { class: 'ppr-l1' }, el('span', { class: 'ppr-when', title: utcTitle(ms) }, when), parts);

// A folded long text under an entry: one line while closed, the whole text when opened. `open` is a Set of entry keys the caller keeps.
// `lead`: the holder of the marks that grade the fold itself (workMarks.hang), before its one-line peek.
function fold(key, open, peek, peekFull, body, label = 'full note', lead = null) {
  const det = el('details', { class: 'ppr-fold', 'data-fold': key },
    el('summary', {}, lead, one(peek, peekFull, 'ppr-peek'), el('span', { class: 'ppr-lbl' }, label)),
    el('div', { class: 'ppr-fold-body' }, body));
  det.open = open.has(key);
  det.addEventListener('toggle', () => { if (det.open) open.add(key); else open.delete(key); });
  return det;
}

// What a change row's gate said, in words: "web gate, 1200 cases".
function attestationText(change) {
  const a = change?.attestation;
  if (!a || typeof a !== 'object') return '';
  return `${a.scope ? `${str(a.scope)} gate` : 'gate'} green${a.casesTotal ? `, ${a.casesTotal} cases` : ''}`;
}
const changeWho = (change) => {
  const text = attestationText(change);
  const a = change?.attestation;
  const nodes = [text, text ? ' · ' : null, idChip('change', change?.changeId), a?.buildJobId ? [' · ', idChip('job', a.buildJobId)] : null];
  return change ? who(nodes, `${text} ${str(change.changeId)}`.trim()) : null;
};

const NOTE_LABEL = { landing: 'landing', ruling: 'ruling', blocked: 'blocked', handoff: 'handoff', note: 'note' };
const NOTE_TONE = { landing: 'merge', ruling: 'rule', blocked: 'block', handoff: 'hand', note: '' };
// Who wrote a note: the role its text opens with (a guess), else who the row says.
function noteWho(parsed, by) {
  const text = parsed.role ? `${parsed.role}${parsed.ctx ? ` · ${parsed.ctx}` : ''}` : str(by);
  return text ? who(text, text) : null;
}
// The parts of a note's line, with their marks. The kind chip and the headline are ONE value, graded per note (recorded when the
// row carries note_kind / note_title, else a guess); a role read from the note's opening word is a guess, every time; `once` is what
// the place marks on its first note (where the text comes from, the ids recognised in it).
// IN A LINE EVERY MARK HANGS (workMarks.hang: a holder that takes no room), so the headline and the who part keep their width. The
// marks of the line follow the kind chip; the role's mark stands before the who part and is drawn to its left (the who part is the
// line's last, shrinking node: a mark drawn after its start could reach past the line's end). A LINE NEVER ENDS IN A HOLDER: its
// last node stays the one it was, so "does the last cell leave the row" (the fit check) reads the same node in every state.
function noteLine(p, by, headNodes, headClass, place, once) {
  return [
    kchip(p.kind, NOTE_LABEL[p.kind] ?? 'note'),
    hang(place.each(noteMarkKind(p)), place.once(once), headNodes.some((n) => typeof n !== 'string') ? place.once('entities') : null),
    one(headNodes, p.head, headClass),
    p.role ? hang(place.each('roleFromText'), { left: true }) : null, noteWho(p, by),
  ];
}

function filterBar(filters, counts, current, label, onPick) {
  const bar = el('span', { class: 'ppr-chipbar', role: 'group', 'aria-label': label });
  for (const [key, text] of filters) {
    bar.append(el('button', {
      class: 'ppr-fchip', type: 'button', 'data-filter': key, 'aria-pressed': String(current === key), onclick: () => onPick(key),
    }, text, el('span', { class: 'ppr-n' }, String(counts[key] ?? 0))));
  }
  return bar;
}

// ---- the plan's History section -----------------------------------------------------------------------------------------------
export function newHistoryUi() {
  return { filter: '', days: new Map(), open: new Set() };
}

// planHistory(c) -> the section's node.
//   c: { plan, tasks, questions, changes (change rows of GET /api/changes?plan=), changesTotal? (the route's total, when it holds more rows than
//        were read), ui (newHistoryUi()), now?, onJump?(kind, id) }
export function planHistory(c) {
  const ui = c.ui ?? newHistoryUi();
  const now = c.now ?? new Date();
  const model = planHistoryModel(c, now);
  if (!PLAN_FILTERS.some(([k]) => k === ui.filter)) ui.filter = '';
  const ctx = { ...c, ui, now, dctx: { tasks: model.dTasks, questions: model.dQuestions } };
  const list = el('div', { class: 'ppr-days' });
  const barSlot = el('span', { class: 'ppr-chipbar-slot' });
  const paint = () => {
    ctx.place = markPlace(); // The section as drawn now is one place (a day opened later draws into the same one)
    replace(barSlot, filterBar(PLAN_FILTERS, model.counts, ui.filter, 'Filter the history', (key) => { ui.filter = key; paint(); }));
    const days = filterDays(model.days, ui.filter);
    if (!days.length) {
      replace(list, el('p', { class: 'ppr-muted ppr-small ppr-hnone' }, model.entries.length ? 'Nothing of this kind in the history.' : 'Nothing has happened on this plan yet.'));
      return;
    }
    replace(list, days.map((day, i) => dayNode(day, i < DAYS_OPEN, ctx)));
  };
  paint();
  const hint = 'one line each, newest first · click a line to read the whole text';
  // change rows the page did not read (the route pages them): said, never silently left out
  const unread = Math.max(0, (Number(c.changesTotal) || 0) - arr(c.changes).length);
  return el('div', { class: 'surf ppr-hist', 'data-history': 'plan' },
    el('div', { class: 'ppr-bar ppr-hbar' }, one(hint, hint, 'ppr-hint'), el('span', { class: 'ppr-sp' }), barSlot),
    list,
    unread ? el('p', { class: 'ppr-muted ppr-small ppr-hnone ppr-hmore' }, `+ ${plural(unread, 'older change row')} not loaded into this page (landings and gated changes before the oldest one shown).`) : null);
}

// One day: a summary line and its entries (drawn when the day is first open).
function dayNode(day, openByDefault, ctx) {
  const { ui } = ctx;
  let expected = ui.days.has(day.key) ? ui.days.get(day.key) : openByDefault;
  const body = el('ul', { class: 'ppr-tl' });
  let drawn = false;
  const draw = () => { if (drawn) return; drawn = true; replace(body, day.entries.map((e) => planEntry(e, ctx))); };
  const det = el('details', { class: 'ppr-day', 'data-day': day.key },
    el('summary', {}, el('b', {}, day.label), one(day.summary, day.summary, 'ppr-daysum'), el('span', { class: 'ppr-n' }, String(day.entries.length))),
    body);
  det.open = expected;
  if (expected) draw();
  det.addEventListener('toggle', () => {
    if (det.open) draw();
    if (det.open !== expected) { expected = det.open; ui.days.set(day.key, det.open); } // only a change the reader made is remembered
  });
  return det;
}

function planEntry(e, ctx) {
  const { ui, onJump, dctx } = ctx;
  const place = ctx.place ?? markPlace();
  const when = clockIn(e.ms, ctx.zone);
  const line1 = (w, parts) => line1Of(w, parts, e.ms);
  const li = (tone, ...kids) => el('li', { class: `ppr-ev${tone ? ` ppr-ev-${tone}` : ''}`, 'data-kind': e.kind, 'data-tags': e.tags.join(' '), 'data-key': e.key }, kids);
  const ents = (text) => entityNodes(text, dctx, onJump);

  if (e.kind === 'landing' || e.kind === 'task_closed' || e.kind === 'gated' || e.kind === 'task_added') {
    const verb = { landing: 'landed', task_closed: 'closed', gated: 'gated', task_added: null }[e.kind];
    const title = str(e.task?.title ?? e.change?.task?.title);
    const name = e.task ? taskLink(e.task, onJump) : (shortName(title) || 'A change');
    const head = e.kind === 'task_added' ? ['Task added: ', name] : [name, ` ${verb}`];
    const chip = { landing: kchip('landing'), task_closed: kchip('task'), gated: kchip('gate', 'gated'), task_added: kchip('task') }[e.kind];
    const tip = e.kind === 'landing' ? sha(e.tip ?? e.change?.mergedTip, 'merged tip') : e.kind === 'gated' ? sha(e.change?.headSha ?? e.change?.head, 'gated head') : null;
    // A landing or a gated change is a change row; a task added or closed is the task row (each marked on the section's first one)
    const made = e.kind === 'gated' || (e.kind === 'landing' && e.change) ? 'changeRows' : 'taskRow';
    const node = li({ landing: 'merge', gated: 'gate' }[e.kind] ?? 'state',
      line1(when, [chip, hang(place.once(made)), one(head, title, e.kind === 'landing' ? 'ppr-hl' : 'ppr-hl ppr-sub'), tip, e.kind === 'landing' || e.kind === 'gated' ? changeWho(e.change) : null]));
    if (e.kind === 'landing' && e.note) {
      const p = e.note.parsed;
      const lead = `the ${p.role || 'operator'}'s note on this landing: `;
      // That this note belongs to this landing is a guess (same task named, within 30 minutes), and so is a role read from its opening word
      node.append(fold(e.key, ui.open, [lead, ents((p.rest || p.head).slice(0, 260))], e.note.text.slice(0, 400), ents(e.note.text), 'full note',
        hang(place.each('noteOnLanding', p.role ? 'roleFromText' : null))));
    }
    return node;
  }
  if (e.kind === 'plan_status' || e.kind === 'plan_created') {
    const text = e.kind === 'plan_created' ? `Plan created with ${plural(e.count ?? 0, 'task')}` : `Plan ${words(e.from) || '—'} → ${words(e.to) || '—'}`;
    return li('state', line1(when, [kchip('plan'), hang(place.once(e.kind === 'plan_created' ? 'planFields' : 'planStatusTrail')), one(text, text, 'ppr-hl ppr-sub'), e.by ? who(e.by, e.by) : null]));
  }
  if (e.kind === 'ruling' || e.kind === 'question_asked') {
    const q = e.question;
    const code = questionCode(q);
    const title = str(q?.title);
    const qchip = onJump && q?.id ? jumpChip('question', q.id, str(q.id).slice(0, 8), `${q.id} — ${title}`, onJump) : idChip('question', str(q?.id).slice(0, 8));
    if (e.kind === 'question_asked') {
      const by = str(q?.author_id);
      return li('rule', line1(when, [kchip('question'), hang(place.once('questions')), one(`Question asked: ${title}`, title, 'ppr-hl ppr-sub'), qchip, by ? who(by, by) : null]));
    }
    const chosenIdx = typeof q?.chosen_option === 'number' ? q.chosen_option : typeof q?.chosenIdx === 'number' ? q.chosenIdx : null;
    const chosen = chosenIdx != null ? str(arr(q?.options)[chosenIdx]?.label) : '';
    const answer = str(q?.answer);
    const by = str(q?.answered_by ?? q?.by);
    const byText = by === 'user' ? 'owner' : by;
    const node = li('rule', line1(when, [kchip('ruling'), hang(place.once('questions')), one(code ? `${code} ruled` : `Ruled: ${title}`, title, 'ppr-hl'), qchip, byText ? who(byText, byText) : null]));
    const peek = [chosen, chosen && answer ? ' — ' : '', answer ? `“${answer.slice(0, 260)}”` : ''].join('');
    if (peek) {
      node.append(fold(e.key, ui.open, peek, `${chosen} ${answer}`.trim().slice(0, 400),
        [el('div', { class: 'ppr-k' }, 'Question'), title, chosen ? [el('div', { class: 'ppr-k' }, 'Chosen'), chosen] : null, answer ? [el('div', { class: 'ppr-k' }, 'Ruling'), ents(answer)] : null], 'the ruling in full'));
    }
    return node;
  }
  // a note of the plan
  const p = e.parsed ?? parseNote(e.text);
  const node = li(NOTE_TONE[p.kind] ?? '', line1(when, noteLine(p, e.by, ents(p.head), 'ppr-hl', place, 'planNotes')));
  if (str(e.text).trim() !== p.head.trim()) node.append(fold(e.key, ui.open, ents((p.rest || e.text).slice(0, 320)), str(e.text).slice(0, 400), ents(e.text)));
  return node;
}

// ---- a task card's History tab ------------------------------------------------------------------------------------------------
export function newTaskHistoryUi() {
  return { filter: '', open: new Set(), notes: [], before: null, done: false, gone: false, busy: false, error: '', tried: new Set(), refresh: null };
}

const defaultFetchNotes = (taskId, { limit, before } = {}) => api.get(
  `/api/work/tasks/${encodeURIComponent(taskId)}/notes?limit=${limit ?? NOTES_PAGE}${before ? `&before=${encodeURIComponent(before)}` : ''}`);

// loadWholeNote(taskId, at, st, fetchNotes) — pages the notes route (newest first, `before` = the last row of the page before)
// until the note written at `at` is in `st.notes`, the log ends, or the pages have passed that time. A 404 sets st.gone (the
// server does not serve the route): nothing else changes. Any other failure leaves st.error for the caller to show.
export async function loadWholeNote(taskId, at, st, fetchNotes = defaultFetchNotes) {
  const target = toMs(at);
  st.error = '';
  try {
    for (let page = 0; page < NOTES_MAX_PAGES; page += 1) {
      if (st.done || st.gone) break;
      if (target != null && st.notes.some((n) => toMs(n.edited_at) === target)) break;
      const passed = toMs(st.before);
      if (target != null && passed != null && passed < target) break; // the pages are already older than this note
      const res = await fetchNotes(taskId, { limit: NOTES_PAGE, before: st.before });
      const rows = arr(res?.notes).filter((n) => n && typeof n === 'object');
      st.notes.push(...rows);
      st.total = typeof res?.total === 'number' ? res.total : st.total;
      if (!rows.length || !res?.more) st.done = true;
      else st.before = str(rows[rows.length - 1].edited_at) || st.before;
      if (!str(rows[rows.length - 1]?.edited_at)) st.done = true; // a page that cannot be continued ends the log
    }
  } catch (e) {
    if (e?.status === 404) st.gone = true;
    else st.error = friendlyMessage(e);
  }
  if (!st.error) st.tried.add(str(at)); // asked and answered (found or not): not offered again; a failure may be retried
  return st;
}

// taskHistory(c) -> { node (the tab's pane), count (entries) }
//   c: { task (the route's row), changes, dctx ({ tasks, questions } for the id chips), ui (newTaskHistoryUi()), now?, onJump?,
//        fetchNotes?(taskId, { limit, before }) -> { notes, total, more } }
export function taskHistory(c) {
  const st = c.ui ?? newTaskHistoryUi();
  const now = c.now ?? new Date();
  const task = c.task ?? {};
  const taskId = str(task.task_id ?? task.id);
  if (!TASK_FILTERS.some(([k]) => k === st.filter)) st.filter = '';
  const barSlot = el('span', { class: 'ppr-chipbar-slot' });
  const list = el('ul', { class: 'ppr-tl' });
  const foot = el('div', { class: 'ppr-hfoot' });
  let model = taskHistoryModel(task, c.changes, st.notes);
  const ents = (text) => entityNodes(text, c.dctx, c.onJump);
  let place = markPlace(); // The pane as drawn now is one place (paint() starts a new one)
  const timelineMark = el('span', { class: 'ppr-marks' });

  // The pane drawn LAST from this state is the one a finished read repaints: the Tasks section may be redrawn (a session started, a
  // status changed) while a read is under way, and the card on the page is then a new node holding the same state.
  st.refresh = () => { model = taskHistoryModel(task, c.changes, st.notes); paint(); };
  const readWhole = async (e) => {
    if (st.busy) return;
    st.busy = true;
    st.refresh();
    await loadWholeNote(taskId, e.at, st, c.fetchNotes ?? defaultFetchNotes);
    st.busy = false;
    st.refresh();
  };

  const entryNode = (e) => {
    const when = whenLabel(e.ms, now, c.zone);
    const line1 = (w, parts) => line1Of(w, parts, e.ms);
    const li = (tone, ...kids) => el('li', { class: `ppr-ev${tone ? ` ppr-ev-${tone}` : ''}`, 'data-kind': e.kind, 'data-tags': e.tags.join(' '), 'data-key': e.key }, kids);
    if (e.kind === 'note') {
      const p = e.parsed ?? parseNote(e.text);
      const node = li(NOTE_TONE[p.kind] ?? '', line1(when, noteLine(p, e.by, ents(p.head), 'ppr-hl ppr-sub', place, 'notePreviews')));
      if (e.clip) {
        // only the route's clip is in hand: the rest of the clip on one line, and the way to the whole note
        const offer = !st.gone && !st.tried.has(str(e.at));
        node.append(el('div', { class: 'ppr-sub1', 'data-clip': '' },
          p.rest ? one(ents(p.rest), e.text, 'ppr-muted') : null,
          offer ? el('button', {
            class: 'ppr-btn ppr-whole', type: 'button', disabled: st.busy, 'aria-label': `Read the whole note of ${when}`, onclick: () => readWhole(e),
          }, st.busy ? 'loading…' : 'Read the whole note') : null));
      } else if (str(e.text).trim() !== p.head.trim()) {
        node.append(fold(e.key, st.open, ents((p.rest || e.text).slice(0, 320)), str(e.text).slice(0, 400), ents(e.text)));
      }
      return node;
    }
    if (e.kind === 'gate') {
      const cls = e.verdict === 'green' ? 'ppr-v-good' : e.verdict === 'red' ? 'ppr-v-bad' : 'ppr-muted';
      return li(e.verdict === 'green' ? 'merge' : e.verdict === 'red' ? 'block' : 'gate',
        line1(when, [kchip('gate'), hang(place.once('gateLines')), one(ents(e.line), e.line, 'ppr-hl ppr-sub'), who(['verdict ', el('span', { class: cls }, e.verdict)], `verdict ${e.verdict}`)]));
    }
    if (e.kind === 'status') {
      const text = `${words(e.from) || '—'} → ${words(e.to) || '—'}`;
      return li('state', line1(when, [kchip('status'), hang(place.once('taskStatusTrail')), one(text, `status: ${text}`, 'ppr-hl ppr-sub'), e.by ? who(e.by, e.by) : null]));
    }
    if (e.kind === 'gated' || e.kind === 'landing') {
      const ch = e.change;
      const session = str(ch?.sessionId);
      const bits = [
        ch?.baseSha ? ['onto ', sha(ch.baseSha, 'base'), ' · '] : null, attestationText(ch), attestationText(ch) ? ' · ' : null, idChip('change', ch?.changeId),
        ch?.attestation?.attestationId ? [' · ', idChip('attestation', ch.attestation.attestationId)] : null,
        session ? [' · session ', el('span', { class: 'ppr-ent ppr-ent-session', title: session }, session.slice(0, 8))] : null,
      ];
      const headSha = e.kind === 'landing' ? (e.tip ?? e.head) : e.head;
      return li(e.kind === 'landing' ? 'merge' : 'gate', line1(when, [
        kchip(e.kind === 'landing' ? 'landing' : 'gate', e.kind === 'landing' ? 'landing' : 'gated'), hang(place.once(ch ? 'changeRows' : 'taskRow')),
        one(e.kind === 'landing' ? 'Landed on main' : 'Gated', e.kind === 'landing' ? 'Landed on main' : 'Gated, waits to land', e.kind === 'landing' ? 'ppr-hl' : 'ppr-hl ppr-sub'),
        sha(headSha, e.kind === 'landing' ? 'merged tip' : 'gated head'), ch ? who(bits, `${attestationText(ch)} ${str(ch.changeId)}`.trim()) : null,
      ]));
    }
    if (e.kind === 'edit') {
      const long = e.old.length > 60;
      const text = long || !e.old ? `${words(e.field)} changed` : `${words(e.field)} changed — was ${e.old}`;
      const node = li('state', line1(when, [kchip('edit'), one(text, text, 'ppr-hl ppr-sub'), e.by ? who(e.by, e.by) : null]));
      if (long) node.append(fold(e.key, st.open, `was: ${e.old.slice(0, 320)}`, e.old.slice(0, 400), e.old, 'the earlier text'));
      return node;
    }
    // created / closed
    const closer = e.kind === 'closed' ? str(task.closed_by_session_id) : '';
    const by = e.kind === 'created' ? str(task.author_id) : '';
    return li('state', line1(when, [
      kchip('task'), hang(place.once(closer ? 'closedBy' : 'taskRow')),
      one(e.kind === 'closed' ? 'Task closed' : 'Task created', e.kind === 'closed' ? 'Task closed' : 'Task created', 'ppr-hl ppr-sub'),
      closer ? who(['by session ', el('span', { class: 'ppr-ent ppr-ent-session', title: closer }, closer.slice(0, 8))], `closed by session ${closer}`) : by ? who(by, by) : null,
    ]));
  };

  function paint() {
    place = markPlace();
    replace(timelineMark, place.once('taskTimeline'));
    replace(barSlot, filterBar(TASK_FILTERS, model.counts, st.filter, 'Filter this task\'s history', (key) => { st.filter = key; paint(); }));
    const shown = st.filter ? model.entries.filter((e) => e.tags.includes(st.filter)) : model.entries;
    const ghostText = 'status moves were not recorded for this task';
    // no status row in the history: one dotted line says so (created and closed are always known)
    const ghost = !st.filter && !model.hasStatus
      ? el('li', { class: 'ppr-ev ppr-ev-ghost', 'data-kind': 'no-status' },
          line1Of('—', [one(ghostText, 'This task\'s history holds no status row: moves such as pending → in progress or a blocked spell were not written down for it. Created and closed are known.', 'ppr-hl ppr-sub ppr-muted')]))
      : null;
    replace(list, shown.map(entryNode), ghost);
    replace(foot,
      !shown.length && !ghost ? el('p', { class: 'ppr-muted ppr-small ppr-hnone' }, 'Nothing of this kind in this task\'s history.') : null,
      st.error ? el('p', { class: 'ppr-muted ppr-small ppr-herr', role: 'status' }, `The whole note could not be loaded: ${st.error}`) : null);
  }
  paint();

  const node = el('div', { class: 'ppr-pane ppr-thist', 'data-pane': 'hist', 'data-history': 'task' },
    el('div', { class: 'ppr-bar ppr-hbar' }, barSlot, timelineMark, el('span', { class: 'ppr-sp' })),
    list, foot);
  return { node, count: model.entries.length };
}
