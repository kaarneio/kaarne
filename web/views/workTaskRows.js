// SPDX-License-Identifier: AGPL-3.0-or-later
// The Tasks section of the single-plan page: one line per task, grouped by state, and a
// click opens the task's card IN PLACE (header, "Title in full", outcome facts, the brief in its sections, the newest note
// folded; a History tab and a Sessions tab).
//
// All derivations are workDerive.js's (shortName, taskSubState, groupTasks, parseNote, outcomeFacts, briefSections, …); this file
// only draws them. It fetches nothing: the plan envelope, the session store's rows and the change rows are handed in, and opening
// a card is a DOM change only. (The card's History tab is workHistory.js; its "Read the whole note" is the one read a card can
// make, and only on that click.)
//
// THE ONE-LINE RULE: every one-line slot is a `.ppr-tx` carrying `data-one` and a `title` with the full text; the CSS
// (style.css, block PLAN-PAGE-REDESIGN) cuts it with an ellipsis and never lets it wrap.
//
// FRAMES: the opened card's frame (border, background, radius, inset) is the one rule set `.ppr-open`, the Tasks section's
// frame is the one rule set `.ppr-tasks`; both are in the PLAN-PAGE-REDESIGN block, so either can change without a markup edit.
//
// worked_in: a worked_in session link is drawn only as a clickable chip, and only when the server says the
// session is a manual one with a proper name (target_session.agent === false && target_session.named === true). For an agent
// session it is not drawn; while target_session is absent, nothing is drawn.

import { friendlyMessage } from '../api.js';
import { el, replace, notice, priorityChip } from '../dom.js';
import { whenIn } from '../localTime.js'; // the viewer's own time
import { findLinks, linkifyText, viewerFileLink } from '../render/autolink.js'; // An absolute path / URL in a note is a link
import {
  shortName, titleRest, taskSubState, taskActivity, groupTasks, parseNote, entities, outcomeFacts, briefSections, staleBlockedHint,
} from './workDerive.js';
import {
  goalStatusBadge, linkChip, edgeLines, statusControl, priorityControl, editHistoryDisclosure, planIsSplit, groupTasksByResolvedGoal,
  goalDot, goalColorClass,
} from './workShared.js';
import { taskHistory, newTaskHistoryUi } from './workHistory.js'; // The card's History tab
import { causedToggle } from './trail.js'; // "What did this cause" on the plan's tasks
import { preferredVariantControl } from './taskPreferredVariant.js';
import { taskStagePicker } from './taskStagePicker.js'; // The card's Stage control
import { markPlace, hang } from './workMarks.js'; // The reliability marks (beside a slot a mark hangs: it takes no room)
import { notify } from '../ui/notices.js'; // A failed pin toggle is said in the one notice system
import { sessionStateKey, stateWord, stateCountsText, emptyStateCounts } from '../ui/sessionStateWords.js'; // The one session state mapping
import { deliverablesSection } from './taskDeliverables.js'; // The card's Deliverables section

// A group over ROW_LIMIT rows shows ROW_SHOWN and "show N more" in place (18 / 15).
export const ROW_SHOWN = 15;
export const ROW_LIMIT = 18;

export const MODES = [['state', 'by state'], ['added', 'by time added']];
const RELEASE_MODE = ['release', 'by release'];

const str = (v) => (typeof v === 'string' ? v : v == null ? '' : String(v));
const arr = (v) => (Array.isArray(v) ? v : []);

// ---- adapters: the page's real rows -> workDerive's shapes ---------------------------------------------------------------------
// workDerive reads `id`; the route's rows say `task_id`. The derived object keeps a pointer to the real row.
export function toDeriveTask(t) {
  return { ...t, id: str(t?.task_id), _task: t };
}
// Session store rows (sessionStore.js: sessionId, role, status, origin) -> { id, role, state, task, title }.
export function toDeriveSession(r) {
  const origin = r?.origin;
  return {
    id: str(r?.sessionId), role: str(r?.role), title: str(r?.title), updatedAt: r?.updatedAt ?? null,
    // `state` is the task sub-state's reading (workDerive.taskSubState: a running session is on the task, whatever it does between turns);
    // `key` is the one state table's key, the one the words on the row come from.
    state: r?.status === 'running' ? 'working' : str(r?.status),
    key: sessionStateKey(r),
    task: origin?.kind === 'task' ? str(origin.id) : '',
  };
}
export const toDeriveSessions = (rows) => arr(rows).map(toDeriveSession);
const toDeriveQuestions = (qs) => arr(qs).map((q) => ({ id: str(q.question_id), title: str(q.title), status: str(q.status), options: arr(q.options), chosen_option: q.chosen_option, answered_at: q.answered_at }));

// The rule for a worked_in link. Pure, so the tests pin it.
export function workedInDrawn(link) {
  const s = link?.target_session;
  return link?.relation === 'worked_in' && link?.target_kind === 'session' && !!s && s.agent === false && s.named === true;
}

// ---- small formatting ------------------------------------------------------------------------------------------------------
// "09:32" for a time of today, "Oct 20 09:32" for another day - the viewer's own zone, no "Z" (`zone` overrides the browser's,
// web/localTime.js). The hover title of the cell that shows it carries the exact UTC ISO text.
export function whenLabel(isoText, now = new Date(), zone) {
  const t = Date.parse(str(isoText));
  if (Number.isNaN(t)) return '—';
  return whenIn(t, now, zone);
}
function agoLabel(isoText, now = new Date()) {
  const t = Date.parse(str(isoText));
  if (Number.isNaN(t)) return '';
  const m = Math.max(0, Math.round((now.getTime() - t) / 60000));
  if (m < 60) return `${m} min ago`;
  if (m < 1440) return `${Math.round(m / 60)} h ago`;
  return `${Math.round(m / 1440)} d ago`;
}

// A one-line slot: cut with an ellipsis, never wraps, the full text in the tooltip.
const one = (children, full, cls = '') => el('span', { class: `ppr-tx ${cls}`.trim(), 'data-one': '', title: str(full) }, children);

// Ids inside a text as chips (workDerive.entities): jobs, attestations, changes, shas, the plan's own tasks and questions, sessions.
function entityNodes(text, dctx) {
  const s = str(text);
  const out = [];
  let at = 0;
  const paths = findLinks(s, { ids: false }).map((l) => [l.start, l.end]);
  for (const e of entities(s, dctx)) {
    if (e.start < at || paths.some(([from, to]) => e.start >= from && e.start < to)) continue; // an id inside a path is part of the path
    if (e.start > at) out.push(...linkifyText(s.slice(at, e.start), { fileLink: viewerFileLink, ids: false }));
    out.push(el('span', { class: `ppr-ent ppr-ent-${e.kind}`, title: e.title ? `${e.id} — ${e.title}` : e.id }, e.short));
    at = e.end;
  }
  if (at < s.length) out.push(...linkifyText(s.slice(at), { fileLink: viewerFileLink, ids: false }));
  return out;
}

// ---- grouping (pure) ------------------------------------------------------------------------------------------------------
// groupView(tasks, mode, { sessions, changes, plan }) -> [{ key, label, tone, why, tasks: [real task rows] }]
//   mode 'state': workDerive.groupTasks' six state groups; 'added': one group per local day; both newest activity first.
//   The Done group is `fold`ed (starts closed) unless the plan is finished (every task but at most three is done, or the plan is done).
//   order (the Tasks board): a comparator of two task rows; given, the rows INSIDE each group are in that order (the board's Sort
//   select). Absent: the group's own order (newest activity first), as on the plan page.
export function groupView(tasks, mode, { sessions = [], changes = [], plan = null, order = null, zone } = {}) {
  const dTasks = arr(tasks).map(toDeriveTask);
  const groups = groupTasks(dTasks, mode === 'added' ? 'added' : 'state', { sessions: toDeriveSessions(sessions), changes, zone });
  const doneN = dTasks.filter((t) => taskSubState(t, [], []) === 'done').length;
  const finished = plan?.status === 'done' || doneN >= dTasks.length - 3;
  return groups.map((g) => ({
    key: g.key, label: g.label, tone: g.tone, why: g.why,
    open: mode === 'added' ? true : g.key !== 'done' || finished,
    tasks: typeof order === 'function' ? g.tasks.map((t) => t._task).sort(order) : g.tasks.map((t) => t._task),
  }));
}

// The "now" cell of a row: [text, full text for the tooltip].
export function nowCell(task, sub, c) {
  const sessions = arr(c.dSessions).filter((s) => s.task === task.task_id && s.state === 'working');
  const change = latestChange(task.task_id, c.changes);
  if (sub === 'done') {
    const tip = str(change?.mergedTip).slice(0, 8);
    if (tip) return [`landed ${tip}`, `landed ${change.mergedTip}`];
    return [str(task.status).replace('_', ' '), str(task.status)];
  }
  if (sub === 'live') {
    const roles = [...new Set(sessions.map((s) => s.role).filter(Boolean))].join(', ');
    const counts = emptyStateCounts();
    for (const s of sessions) counts[s.key in counts ? s.key : 'working']++; // the table's words ("1 active: implementer")
    const txt = `${stateCountsText(counts) || `0 ${stateWord('working')}`}${roles ? `: ${roles}` : ''}`;
    return [txt, txt];
  }
  if (sub === 'gated') {
    const head = str(change?.headSha).slice(0, 8);
    return [head ? `gated ${head}` : 'gated, waits to land', head ? `gated change ${change.headSha}` : 'gated, waits to land'];
  }
  if (sub === 'blocked' || sub === 'idle') {
    const hint = staleBlockedHint(task.title, c.dQuestions);
    if (hint) {
      const txt = hint.ruled.length ? `title says blocked on ${hint.says} — ${hint.ruled.map((r) => r.code).join(', ')} ruled` : `title says blocked on ${hint.says}`;
      return [txt, txt];
    }
    if (task.close_note) { const p = parseNote({ text: task.close_note }); return [p.head, str(task.close_note).slice(0, 400)]; }
    return ['—', 'no note yet'];
  }
  return ['not started', 'not started'];
}

// What the "now" cell of a row is made of, branch for branch as nowCell above: { once: kinds marked where they first appear in the
// section, each: kinds graded per value }. A note headline in this cell is read out of task.close_note's text: always a guess.
export function nowMarks(task, sub, c) {
  const change = latestChange(task.task_id, c.changes);
  if (sub === 'done') return { once: str(change?.mergedTip) ? ['changeRows'] : [], each: [] };
  if (sub === 'live') return { once: ['subState', 'liveSessions'], each: [] };
  if (sub === 'gated') return { once: str(change?.headSha) ? ['subState', 'changeRows'] : ['subState'], each: [] };
  if (sub === 'blocked' || sub === 'idle') {
    if (staleBlockedHint(task.title, c.dQuestions)) return { once: ['staleTitle'], each: [] };
    return { once: [], each: task.close_note ? ['headline'] : [] };
  }
  return { once: [], each: [] };
}

const latestChange = (taskId, changes) => arr(changes)
  .filter((ch) => str(ch?.task?.taskId ?? ch?.taskId) === taskId)
  .sort((a, b) => (str(b.landedAt ?? b.createdAt) < str(a.landedAt ?? a.createdAt) ? -1 : 1))[0] ?? null;

// effort at a glance: notes, gate lines, red runs — counted over the task's edit_history (class 2: derivable)
export function meters(task) {
  const h = arr(task.edit_history);
  const notes = h.filter((x) => x?.kind === 'note' || x?.field === 'note').length;
  const gates = h.filter((x) => x?.field === 'attestation');
  const reds = gates.filter((x) => /\bred\b|\bfailed\b/i.test(str(x.reason ?? x.line ?? x.preview))).length;
  return { notes, gates: gates.length, reds };
}

const PRIO = { 2: ['high', '!'], 3: ['critical', '!!'] };

// ---- the section ---------------------------------------------------------------------------------------------------------------
// taskRows(c) -> the Tasks section node.
//   c: { plan, tasks, goalById, refresh, isAdmin, onPlanJump, variantOptions, sessions (store rows on this plan), changes (change rows),
//        questions, ui, repaint, now?, edgeTasks?, order?, actions: { setPriority(task, next), patchTask(task, body) },
//        canDeliver?(task) (may the caller add / remove this task's deliverables; absent: admins only), openSet?, api? (tests) }
//   order: see groupView — the order of the rows inside a group; absent: newest activity first.
//   edgeTasks (the Tasks board): the task set a card's "blocks / blocked by" lines and its status control's "is there a blocks edge"
//   rule are read from, when `tasks` is only the rows drawn here (a board panel after the filter). Absent: `tasks`, as on the plan page.
//   The two writes are the page's (workPlanDetail.js): a PATCH + notice + refresh.
//   ui: { mode, open:Set(task ids), tab:Map, expanded:Set(group keys), fold:Map(group key -> open), hist:Map(task id -> the History
//        tab's own state, workHistory.newTaskHistoryUi()), deliv:Map(task id -> the Deliverables section's read, taskDeliverables.js) }
//   — the page keeps it across repaints.
//   c.onJump?(kind, id) makes a task / question chip of a card's History a jump on the page; c.fetchNotes? replaces the notes read (tests).
export function newRowsUi() {
  return { mode: 'state', open: new Set(), tab: new Map(), expanded: new Set(), fold: new Map(), tray: new Set(), hist: new Map(), deliv: new Map() };
}

// Bring a task's row into view state inside a drawn Tasks section — its group opened, the "show N more" rest shown.
// Returns the row's wrapper (.ppr-item) or null when the task is not drawn.
export function revealTask(root, taskId) {
  const item = [...(root?.querySelectorAll?.('.ppr-item') ?? [])].find((n) => n.getAttribute('data-task-id') === taskId);
  if (!item) return null;
  for (let n = item.parentNode; n && n !== root; n = n.parentNode) {
    if (n.tagName === 'DETAILS' && !n.open) n.open = true;
    if (n.classList?.contains('ppr-rest') && n.hidden) n.parentNode?.querySelector('.ppr-more')?.dispatchEvent(new Event('click'));
  }
  return item;
}

export function taskRows(c) {
  const ui = c.ui ?? newRowsUi();
  const now = c.now ?? new Date();
  const split = planIsSplit(c.plan, c.tasks);
  const modes = split ? [...MODES, RELEASE_MODE] : MODES;
  if (!modes.some(([k]) => k === ui.mode)) ui.mode = 'state';
  const ctx = {
    ...c, ui, now,
    dSessions: toDeriveSessions(c.sessions),
    dQuestions: toDeriveQuestions(c.questions),
    changes: arr(c.changes),
  };
  ctx.dTasks = arr(c.tasks).map(toDeriveTask);
  ctx.place = markPlace(); // this section is one place — a kind is marked on the first row that shows it

  const switcher = el('span', { class: 'ppr-seg', role: 'group', 'aria-label': 'Group tasks' },
    modes.map(([key, label]) => el('button', {
      class: 'ppr-seg-btn', type: 'button', 'aria-pressed': String(ui.mode === key), 'data-mode': key,
      onclick: () => { ui.mode = key; c.repaint?.(); },
    }, label)));
  const hint = 'one line each · click a row to open it';
  const body = ui.mode === 'release' ? releaseGroups(ctx) : stateGroups(ctx);
  return el('div', { class: 'surf ppr-tasks' },
    el('div', { class: 'ppr-bar' }, one(hint, hint, 'ppr-hint'), el('span', { class: 'ppr-sp' }), el('span', { class: 'ppr-nw ppr-muted' }, 'group'), hang(ctx.place.once('stateGroups')), switcher),
    body);
}

function stateGroups(ctx) {
  const { ui } = ctx;
  const groups = groupView(ctx.tasks, ui.mode, { sessions: ctx.sessions, changes: ctx.changes, plan: ctx.plan, order: ctx.order, zone: ctx.zone });
  return el('div', { class: 'ppr-groups' }, groups.map((g) => {
    const key = `${ui.mode}:${g.key}`;
    // a group holding an open card stays open (a card must not vanish when its task's status moves it into a folded group)
    const open = ui.fold.has(key) ? ui.fold.get(key) : g.open || g.tasks.some((t) => ui.open.has(t.task_id));
    const det = el('details', { class: `ppr-grp ppr-grp-${g.key}`, 'data-group': g.key },
      el('summary', {},
        el('span', { class: `ppr-dot ${g.tone}`.trim() }),
        one(g.label, g.label, 'ppr-glabel'),
        el('span', { class: 'ppr-n' }, String(g.tasks.length)),
        g.why ? one(g.why, g.why, 'ppr-why') : null,
        g.key === 'done' && ui.mode === 'state' && typeof ctx.order !== 'function' ? el('span', { class: 'ppr-muted ppr-right' }, 'newest first') : null),
      rowList(g.tasks, key, ctx));
    det.open = open;
    det.addEventListener('toggle', () => { ui.fold.set(key, det.open); });
    return det;
  }));
}

function releaseGroups(ctx) {
  const { plan, tasks, goalById } = ctx;
  const planGoalId = plan.goal_id ?? null;
  const groups = groupTasksByResolvedGoal(plan, tasks, goalById);
  return el('div', { class: 'ppr-groups goal-split-groups' },
    notice('info', `This plan is split — its ${tasks.length} tasks are staged across ${groups.length} goals, not just its own.`),
    groups.map((group) => {
      const { goalId, goal } = group;
      const label = goal ? goal.title : (goalId || 'No goal');
      const note = goalId === planGoalId ? "this plan's own goal" : 'staged here via task override';
      const key = `release:${goalId ?? 'none'}`;
      const det = el('details', { class: `ppr-grp ppr-grp-release ${goalColorClass(goal?.ordinal) ?? ''}`.trim(), 'data-group': key },
        el('summary', {},
          el('span', { class: 'chip goal-chip' }, goalDot(goal?.ordinal), el('span', { class: 'chip-rel' }, 'goal'), label),
          goal ? goalStatusBadge(goal.status) : null,
          one(note, note, 'ppr-why')),
        rowList(group.tasks, key, ctx));
      det.open = ctx.ui.fold.has(key) ? ctx.ui.fold.get(key) : true;
      det.addEventListener('toggle', () => { ctx.ui.fold.set(key, det.open); });
      return det;
    }));
}

// The rows of one group; a long group shows ROW_SHOWN and "show N more" in place.
function rowList(list, groupKey, ctx) {
  const rowsOf = (ts) => ts.map((t) => rowWithCard(t, ctx));
  if (list.length <= ROW_LIMIT) return el('div', { class: 'ppr-rows' }, rowsOf(list));
  const { ui } = ctx;
  const rest = el('div', { class: 'ppr-rest' }, rowsOf(list.slice(ROW_SHOWN)));
  const counter = el('span', { class: 'ppr-muted ppr-small' });
  const btn = el('button', { class: 'ppr-btn ppr-more', type: 'button', 'aria-expanded': 'false' });
  const paint = () => {
    const on = ui.expanded.has(groupKey);
    rest.hidden = !on;
    btn.setAttribute('aria-expanded', String(on));
    replace(btn, on ? 'show fewer' : `show ${list.length - ROW_SHOWN} more`);
    replace(counter, `${on ? list.length : ROW_SHOWN} of ${list.length} shown`);
  };
  btn.addEventListener('click', () => { if (ui.expanded.has(groupKey)) ui.expanded.delete(groupKey); else ui.expanded.add(groupKey); paint(); });
  paint();
  return el('div', { class: 'ppr-rows' }, rowsOf(list.slice(0, ROW_SHOWN)), el('div', { class: 'ppr-morebar' }, btn, counter), rest);
}

// ---- a row, and the card that opens under it -------------------------------------------------------------------------------
function rowWithCard(task, ctx) {
  const { ui } = ctx;
  const sub = taskSubState(toDeriveTask(task), ctx.dSessions, ctx.changes);
  // The pin buttons of this task (the row's and, while open, the card's) repaint together after a toggle
  const pinNodes = new Set();
  let cardPin = null;
  const onRowPin = (n) => pinNodes.add(n);
  const onCardPin = (n) => { if (cardPin) pinNodes.delete(cardPin); cardPin = n; pinNodes.add(n); };
  const paintPins = () => { const on = !!ctx.pins?.isPinned(task.task_id); for (const n of pinNodes) pinPaint(n, on); };
  const row = taskRow(task, sub, ctx, { onPin: onRowPin, paintPins });
  const slot = el('div', { class: 'ppr-slot', 'data-task-id': task.task_id });
  const openNow = () => {
    row.setAttribute('aria-expanded', 'true');
    replace(slot, taskCard(task, sub, ctx, { onPin: onCardPin, paintPins }));
    slot.hidden = false;
  };
  const closeNow = () => {
    row.setAttribute('aria-expanded', 'false');
    replace(slot);
    slot.hidden = true;
  };
  const toggle = () => { if (ui.open.has(task.task_id)) { ui.open.delete(task.task_id); closeNow(); } else { ui.open.add(task.task_id); openNow(); } };
  row.addEventListener('click', toggle);
  row.addEventListener('keydown', (e) => { if (e.key === 'Enter' || e.key === ' ') { e.preventDefault?.(); toggle(); } });
  slot.hidden = true;
  if (ui.open.has(task.task_id)) openNow();
  // The wrapper keeps the `task-row` hook the plan page's rows always had: the opened card (its controls) is inside it.
  return el('div', { class: 'task-row ppr-item', 'data-task-id': task.task_id }, row, slot);
}

function taskRow(task, sub, ctx, pin = null) {
  const name = shortName(task.title);
  const rest = titleRest(task.title);
  const prio = PRIO[Math.min(3, Math.max(0, Number(task.priority) || 0))] ?? null;
  const [nowText, nowFull] = nowCell(task, sub, ctx);
  const m = meters(task);
  const plural = (n, w) => `${n} ${w}${n === 1 ? '' : 's'}`;
  const meterText = m.notes || m.gates ? `${plural(m.notes, 'note')} · ${plural(m.gates, 'gate')}${m.reds ? ` · ${m.reds} red` : ''}` : '—';
  const act = taskActivity(toDeriveTask(task));
  const place = ctx.place ?? markPlace();
  const nm = nowMarks(task, sub, ctx);
  return el('div', {
    class: `ppr-row s-${sub}${task.status === 'done' || task.status === 'cancelled' || task.status === 'deferred' ? ' closed' : ''}${ctx.pins ? ' ppr-has-pin' : ''}`,
    role: 'button', tabindex: '0', 'aria-expanded': 'false', 'aria-label': `Open task ${name.length > 120 ? `${name.slice(0, 117)}…` : name}`, 'data-task-id': task.task_id, 'data-sub': sub,
  },
    el('span', { class: 'ppr-ord task-ordinal' }, task.ordinal != null ? `#${task.ordinal}` : '·'),
    el('span', { class: 'ppr-t' }, one([
      el('b', { class: 'task-title' }, name),
      prio ? el('span', { class: `ppr-pr ppr-pr-${prio[0]}`, title: `priority: ${prio[0]}` }, prio[1]) : null,
      rest ? el('span', { class: 'ppr-rest-title' }, ` ${rest}`) : null,
    ], task.title), hang(place.once('shortTitle'))),
    el('span', { class: 'ppr-c' }, one([sub === 'live' ? el('span', { class: 'ppr-dot work' }) : null, sub === 'live' ? ' ' : null, nowText], nowFull), hang(place.once(nm.once), place.each(nm.each))),
    el('span', { class: 'ppr-c ppr-x' }, one(meterText, `${m.notes} notes · ${m.gates} gate/build lines${m.reds ? ` · ${m.reds} red` : ''}`), m.notes || m.gates ? hang(place.once('meters')) : null),
    el('span', { class: 'ppr-c ppr-w', title: act ?? '' }, act ? whenLabel(act, ctx.now, ctx.zone) : '—'),
    ctx.pins && pin ? el('span', { class: 'ppr-pincell' }, rowPinButton(task, ctx, pin)) : null);
}

// ---- pins: c.pins = { isPinned(id), toggle(task) } is the page's; without it nothing here is drawn. A pin is never a click on the row:
// its own click and key handlers stop the event (the row opens on click, Enter and Space). A pin writes no change to the task.
function pinPaint(node, on) {
  node.setAttribute('aria-pressed', String(on));
  if (node.classList?.contains('ppr-pin')) node.setAttribute('aria-label', `${on ? 'Unpin' : 'Pin'} ${node.getAttribute('data-name') ?? 'task'}`);
  else replace(node, on ? 'Pinned' : 'Pin');
}
// one toggle: the page's toggle is called once; both pins repaint at once, and again when the page's write settles. The page's toggle
// may throw at once or return a promise that rejects: either is a failed pin, never an uncaught error or an unhandled rejection —
// the pins repaint from the page's state (which the page put back) and a notice says so in words. Every promise made here is handled.
function pinToggle(task, ctx, paintPins, e) {
  e?.stopPropagation?.();
  e?.preventDefault?.();
  const verb = ctx.pins.isPinned(task.task_id) ? 'unpin' : 'pin';
  const failed = (err) => notify(`Could not ${verb} ${shortName(task.title)}: ${friendlyMessage(err)}`, { variant: 'error', id: `pin-${task.task_id}` });
  let r;
  try { r = ctx.pins.toggle(task); } catch (err) { r = Promise.reject(err); }
  try { paintPins(); } catch (err) { failed(err); }
  Promise.resolve(r).then(() => paintPins(), (err) => { try { paintPins(); } finally { failed(err); } }).catch(failed);
}
function rowPinButton(task, ctx, pin) {
  const name = shortName(task.title);
  const node = el('span', {
    class: 'ppr-pin', role: 'button', tabindex: '0', 'aria-pressed': 'false', 'data-name': name, 'aria-label': `Pin ${name}`, title: 'Pin this task',
    onclick: (e) => pinToggle(task, ctx, pin.paintPins, e),
    onkeydown: (e) => { if (e.key === 'Enter' || e.key === ' ') pinToggle(task, ctx, pin.paintPins, e); else e.stopPropagation?.(); },
  }, '📌');
  pin.onPin(node);
  pinPaint(node, !!ctx.pins.isPinned(task.task_id));
  return node;
}

const STATE_CHIP = {
  done: ['good', 'done'], live: ['work', 'in progress'], gated: ['prov', 'in progress · gated'], todo: ['', 'pending'], idle: ['warn', 'in progress'], blocked: ['warn', 'blocked'],
};

function taskCard(task, sub, ctx, pin = null) {
  const { ui, plan, tasks, refresh, isAdmin, onPlanJump, goalById } = ctx;
  const edgeTasks = Array.isArray(ctx.edgeTasks) ? ctx.edgeTasks : tasks; // the wider set a board hands in, else the rows drawn
  const id = task.task_id;
  const dTask = toDeriveTask(task);
  const dctx = { tasks: ctx.dTasks, questions: ctx.dQuestions };
  const change = latestChange(id, ctx.changes);
  const trail = causedToggle({ root: { kind: 'task', id }, subject: task.title });
  // A card is its head plus three panes, each one place (only one pane is in sight at a time)
  const headPlace = markPlace();
  const briefPlace = markPlace();

  // the variant choice ("launch as"): only when the server's task row carries preferredVariant (taskPreferredVariant.js)
  const variantSlot = el('span', { class: 'ppr-variant' });
  const variantSelect = isAdmin
    ? preferredVariantControl(task, ctx.variantOptions?.get(task.workspace_id ?? plan.workspace_id), {
        patch: (body) => ctx.actions.patchTask(task, body),
        onError: (e) => replace(variantSlot, notice('critical', friendlyMessage(e))),
      })
    : null;
  if (variantSelect) replace(variantSlot, variantSelect);
  const tray = el('div', { class: 'ppr-tray', id: `ppr-tray-${id}` }, variantSlot, variantSelect ? headPlace.once('variants') : null);
  tray.hidden = !ui.tray.has(id);
  const trayBtn = variantSelect
    ? el('button', {
        class: 'ppr-btn', type: 'button', 'aria-expanded': String(!tray.hidden), 'aria-controls': `ppr-tray-${id}`, title: 'Which execution variant a launch for this task defaults to',
        onclick: (e) => {
          e.stopPropagation?.();
          tray.hidden = !tray.hidden;
          trayBtn.setAttribute('aria-expanded', String(!tray.hidden));
          if (tray.hidden) ui.tray.delete(id); else ui.tray.add(id);
        },
      }, 'launch as ▾')
    : null;

  // The task's own stage (an admin's select; anyone else sees the override chip). The write is the card's patchTask.
  const stagePicker = taskStagePicker(task, { plan, goalById, isAdmin, patch: (body) => ctx.actions.patchTask(task, body) });

  const [chipTone, chipText] = STATE_CHIP[sub] ?? ['', str(task.status)];
  const stateChip = el('span', { class: `ppr-chip ${chipTone}`.trim() }, el('span', { class: `ppr-dot ${chipTone}`.trim() }), task.status === 'cancelled' || task.status === 'deferred' ? task.status : chipText);
  const prio = isAdmin
    ? priorityControl(task.priority, `Priority of ${task.title}`, (next) => ctx.actions.setPriority(task, next))
    : priorityChip(task.priority);

  const name = shortName(task.title);
  const rest = titleRest(task.title);
  const head = el('div', { class: 'ppr-chead' },
    el('div', { class: 'ppr-ctitle' },
      el('span', { class: 'ppr-ord' }, task.ordinal != null ? `#${task.ordinal}` : ''),
      one([el('b', {}, name), rest ? ` — ${rest}` : null], task.title)),
    el('div', { class: 'ppr-cact' }, stateChip, prio, statusControl(task, edgeTasks, refresh, { plan, goalById }), trayBtn, trail.button, cardPinButton(task, ctx, pin)));

  // ---- Brief pane
  const facts = outcomeFacts(dTask, change);
  const sections = briefSections(task.body);
  const note = str(task.close_note);
  const noteAt = arr(task.edit_history).filter((h) => h?.kind === 'note' || h?.field === 'note').map((h) => h.edited_at).filter(Boolean).sort().pop() ?? task.closed_at ?? task.updated_at;
  const otherLinks = arr(task.links).filter((l) => !(l.relation === 'blocks' && l.target_kind === 'task') && l.target_kind !== 'session');
  const leadNode = sections.lead ? el('p', { class: 'ppr-lead' }, entityNodes(sections.lead, dctx), sections.sections.length ? null : briefPlace.once('taskBody')) : null;
  const sectionsNode = sections.sections.length
    ? el('dl', { class: 'ppr-brief' }, sections.sections.flatMap((s) => [
        el('dt', { class: `ppr-b-${s.key}` }, s.label, briefPlace.once('briefSections', 'taskBody')), el('dd', {}, entityNodes(s.text, dctx))]))
    : null;
  // the rail (ctx.rail): the brief is one folded line; its sections open under it
  const briefNodes = ctx.rail
    ? [el('details', { class: 'ppr-fold ppr-rail-brief' },
        el('summary', {}, one(sections.lead || sections.sections[0]?.text || 'the brief', sections.lead || sections.sections[0]?.text || '', 'ppr-peek'),
          el('span', { class: 'ppr-lbl' }, 'the brief')),
        el('div', { class: 'ppr-fold-body' }, leadNode, sectionsNode))]
    : [leadNode, sectionsNode];
  const noteFold = note
    ? el('details', { class: 'ppr-fold' },
        el('summary', {}, hang(briefPlace.once('lastNote')), one(`Newest note${noteAt ? `, ${whenLabel(noteAt, ctx.now, ctx.zone)}` : ''}: ${note.replace(/\s+/g, ' ').slice(0, 300)}`, note.slice(0, 400), 'ppr-peek'),
          el('span', { class: 'ppr-lbl' }, 'newest note in full')),
        el('div', { class: 'ppr-fold-body' }, entityNodes(note, dctx)))
    : null;
  if (noteFold && ctx.rail) noteFold.open = true; // the rail opens the newest note
  const brief = el('div', { class: 'ppr-pane', 'data-pane': 'brief' },
    el('p', { class: 'ppr-fulltitle' }, el('span', { class: 'ppr-k' }, 'Title in full', briefPlace.once('taskRow')), task.title),
    facts.length ? factsBlock(facts, ctx.now, briefPlace, ctx.zone) : null,
    briefNodes,
    noteFold,
    edgeLines(task, edgeTasks),
    otherLinks.length ? el('div', { class: 'chip-row' }, otherLinks.map((l) => linkChip(l, { repoId: task.repo_id ?? plan.repo_id, onPlanJump }))) : null,
    // The files the task hands over (its own read, kept in ui.deliv across a repaint)
    deliverablesSection({
      task, ui, now: ctx.now, api: ctx.api, openSet: ctx.openSet,
      canChange: typeof ctx.canDeliver === 'function' ? !!ctx.canDeliver(task) : !!isAdmin,
    }),
    editHistoryDisclosure(task.edit_history));

  // ---- History pane (workHistory.js): the task's notes, gate lines, field edits, status rows, change rows, created and closed
  if (!(ui.hist instanceof Map)) ui.hist = new Map();
  if (!ui.hist.has(id)) ui.hist.set(id, newTaskHistoryUi());
  const hist = taskHistory({ task, changes: ctx.changes, dctx, ui: ui.hist.get(id), now: ctx.now, zone: ctx.zone, onJump: ctx.onJump, fetchNotes: ctx.fetchNotes });

  // ---- Sessions pane
  const sessions = sessionsPane(task, ctx, change);
  const tabs = [['brief', 'Brief', null], ['hist', 'History', hist.count || null], ['ses', 'Sessions', sessions.count || null]];
  const panes = { brief, hist: hist.node, ses: sessions.node };
  const tabBar = el('div', { class: 'ppr-tabs', role: 'group', 'aria-label': `Task ${name}` });
  const show = (key) => {
    ui.tab.set(id, key);
    for (const b of tabBar.childNodes) b.setAttribute('aria-pressed', String(b.getAttribute('data-tab') === key));
    for (const [k, p] of Object.entries(panes)) p.hidden = k !== key;
  };
  for (const [key, label, n] of tabs) {
    tabBar.append(el('button', { class: 'ppr-tab', type: 'button', 'data-tab': key, 'aria-pressed': 'false', onclick: (e) => { e.stopPropagation?.(); show(key); } },
      label, n ? el('span', { class: 'ppr-n' }, String(n)) : null));
  }
  show(ui.tab.get(id) ?? 'brief');

  const card = el('div', { class: ctx.rail ? 'ppr-open ppr-rail-card' : 'ppr-open', 'data-task-id': id },
    head, ctx.rail ? railPlanLine(task, ctx) : null, stagePicker, tray, tabBar, brief, hist.node, sessions.node, trail.slot);
  // a click inside the opened card never closes it (the row is the toggle, the card is a sibling, so nothing bubbles to it)
  return card;
}

// The card's Pin / Pinned button (its action row); a click in the card never reaches the row, the card is a sibling of it.
function cardPinButton(task, ctx, pin) {
  if (!ctx.pins || !pin) return null;
  const node = el('button', {
    class: 'ppr-btn ppr-pinbtn', type: 'button', 'aria-pressed': 'false', title: 'Pin this task',
    onclick: (e) => pinToggle(task, ctx, pin.paintPins, e),
  }, 'Pin');
  pin.onPin(node);
  pinPaint(node, !!ctx.pins.isPinned(task.task_id));
  return node;
}

// The block is marked on its first label (what the facts are made of) and on "Last gate" (a recorded line).
function factsBlock(facts, now, place = markPlace(), zone) {
  return el('div', { class: 'ppr-facts' }, facts.map((f) => {
    let node;
    if (f.kind === 'sha') node = el('span', { class: 'ppr-ent ppr-ent-sha' }, f.value);
    else if (f.kind === 'attestation') node = el('span', { class: 'ppr-ent ppr-ent-attestation' }, f.value);
    else if (f.kind === 'time') node = `${whenLabel(f.value, now, zone)} · ${agoLabel(f.value, now)}`;
    else node = f.value;
    return el('div', { class: `ppr-fact ppr-fact-${f.key}` },
      el('div', { class: 'ppr-k' }, f.label, place.once('outcomeFacts'), f.key === 'lastGate' ? place.once('lastGate') : null),
      el('div', { class: 'ppr-v' }, one(node, f.kind === 'time' ? f.value : f.value)));
  }));
}

// The Sessions tab: live sessions on the task, the change row's session, who closed it, and the worked_in chips the rule allows.
function sessionsPane(task, ctx, change) {
  const id = task.task_id;
  const live = arr(ctx.sessions).filter((r) => r?.origin?.kind === 'task' && r.origin.id === id);
  const links = arr(task.links).filter((l) => l.target_kind === 'session');
  const closedBy = task.closed_by_session_id ?? links.find((l) => l.relation === 'closed_by')?.target_id ?? null;
  const worked = links.filter(workedInDrawn);
  const spawned = links.filter((l) => l.relation !== 'worked_in' && l.relation !== 'closed_by');
  const sessionLink = (sid, label, text) => el('a', { class: 'ppr-ent ppr-ent-session', href: `#/orchestrator/${encodeURIComponent(sid)}`, title: label }, text ?? str(sid).slice(0, 8));
  const place = markPlace(); // the Sessions pane is one place

  const cards = live.map((r) => {
    const state = sessionStateKey(r); // The one state mapping, not a key of this pane's own
    return el('a', { class: 'ppr-scard', href: `#/orchestrator/${encodeURIComponent(r.sessionId)}`, 'data-state': state, 'aria-label': `Session ${r.title || r.sessionId}` },
      el('span', { class: 'ppr-top' }, one([r.role ? `${r.role} ` : '', el('span', { class: 'ppr-ent ppr-ent-session' }, str(r.sessionId).slice(0, 8))], `${r.role ?? ''} ${r.sessionId}`),
        hang(place.once('liveSessions')), el('span', { class: 'ppr-meta' }, stateWord(state))),
      one(str(r.title), str(r.title), 'ppr-line'));
  });
  const certain = [];
  if (change?.sessionId) certain.push(el('li', {}, change.status === 'landed' ? 'Change landed by ' : 'Change gated by ', sessionLink(change.sessionId, `session ${change.sessionId}`), place.once('changeRows')));
  if (closedBy) certain.push(el('li', {}, 'Closed by ', sessionLink(closedBy, `session ${closedBy}`), place.once('closedBy')));
  const chips = [...worked, ...spawned].map((l) => el('a', {
    class: 'chip ppr-session-chip', href: `#/orchestrator/${encodeURIComponent(l.target_id)}`, title: `${l.relation}: ${l.target_label ?? l.target_id}`,
  }, el('span', { class: 'chip-rel' }, l.relation), l.target_label ?? l.target_id));

  const empty = !cards.length && !certain.length && !chips.length;
  const node = el('div', { class: 'ppr-pane', 'data-pane': 'ses' },
    cards.length ? el('div', { class: 'ppr-sgrid' }, cards) : null,
    certain.length ? el('ul', { class: 'ppr-certain' }, certain) : null,
    chips.length ? el('div', { class: 'chip-row' }, chips, place.once('sessionLinks')) : null,
    empty ? el('p', { class: 'ppr-muted ppr-small' }, 'No session is on this task now.') : null);
  return { node, count: cards.length + certain.length + chips.length };
}

// ---- the rail's list: the pinned tasks in the right rail ----------------------------------------------------------------
// railTaskList(c) -> the list node: the given rows, with no groups and no bar. Each row is two lines: the title and its pin; then the
// state in words, the board's "now" text and the time. No #ordinal. A row opens its card in place: the board's own taskCard (the same
// status, priority, launch-as, tabs, History and Sessions nodes), with the brief folded to one line, the newest note open, and a
// "Plan · #n of <plan title>" line with "Open in its plan" (or "Todo, no plan"). One card is open at a time.
//   c: { tasks, planById?: Map(plan id -> plan row), goalById, refresh, isAdmin, variantOptions, sessions, changes, questions, ui,
//        now?, zone?, edgeTasks?, actions: { setPriority, patchTask }, pins?: { isPinned, toggle }, onJump?, fetchNotes? }
//   ui: the rail's own newRowsUi(); ui.open holds at most one task id.
export function railTaskList(c) {
  const ui = c.ui ?? newRowsUi();
  const now = c.now ?? new Date();
  const ctx = {
    ...c, ui, now, rail: true,
    dSessions: toDeriveSessions(c.sessions),
    dQuestions: toDeriveQuestions(c.questions),
    changes: arr(c.changes),
  };
  ctx.dTasks = arr(c.edgeTasks ?? c.tasks).map(toDeriveTask);
  const closers = new Map(); // task id -> its slot's closing, so opening one card closes the others
  return el('div', { class: 'ppr-rail-list' }, arr(c.tasks).map((t) => railItem(t, ctx, closers)));
}

function railItem(task, ctx, closers) {
  const { ui } = ctx;
  const id = task.task_id;
  const sub = taskSubState(toDeriveTask(task), ctx.dSessions, ctx.changes);
  const pinNodes = new Set();
  let cardPin = null;
  const onRowPin = (n) => pinNodes.add(n);
  const onCardPin = (n) => { if (cardPin) pinNodes.delete(cardPin); cardPin = n; pinNodes.add(n); };
  const paintPins = () => { const on = !!ctx.pins?.isPinned(id); for (const n of pinNodes) pinPaint(n, on); };
  const row = railRow(task, sub, ctx, { onPin: onRowPin, paintPins });
  const slot = el('div', { class: 'ppr-slot', 'data-task-id': id });
  const openNow = () => {
    row.setAttribute('aria-expanded', 'true');
    replace(slot, railCard(task, sub, ctx, { onPin: onCardPin, paintPins }));
    slot.hidden = false;
  };
  const closeNow = () => {
    row.setAttribute('aria-expanded', 'false');
    replace(slot);
    slot.hidden = true;
  };
  closers.set(id, closeNow);
  const toggle = () => {
    if (ui.open.has(id)) { ui.open.clear(); closeNow(); return; }
    for (const [other, close] of closers) if (other !== id && ui.open.has(other)) close();
    ui.open.clear();
    ui.open.add(id);
    openNow();
  };
  row.addEventListener('click', toggle);
  row.addEventListener('keydown', (e) => { if (e.key === 'Enter' || e.key === ' ') { e.preventDefault?.(); toggle(); } });
  slot.hidden = true;
  if (ui.open.has(id)) openNow();
  return el('div', { class: 'ppr-ritem task-row', 'data-task-id': id }, row, slot);
}

// the state in words: the board's chip words, or the status itself for a cancelled / deferred task
function railStateWord(task, sub) {
  const [tone, chipText] = STATE_CHIP[sub] ?? ['', str(task.status)];
  return { tone, word: task.status === 'cancelled' || task.status === 'deferred' ? task.status : chipText };
}

function railRow(task, sub, ctx, pin) {
  const name = shortName(task.title);
  const rest = titleRest(task.title);
  const [nowText, nowFull] = nowCell(task, sub, ctx);
  const { tone, word } = railStateWord(task, sub);
  const act = taskActivity(toDeriveTask(task));
  const closed = task.status === 'done' || task.status === 'cancelled' || task.status === 'deferred';
  return el('div', {
    class: `ppr-row ppr-rrow s-${sub}${closed ? ' closed' : ''}${ctx.pins ? ' ppr-has-pin' : ''}`,
    role: 'button', tabindex: '0', 'aria-expanded': 'false', 'aria-label': `Open task ${name.length > 120 ? `${name.slice(0, 117)}…` : name}`, 'data-task-id': task.task_id, 'data-sub': sub,
  },
    el('span', { class: 'ppr-rl1' },
      el('span', { class: 'ppr-t' }, one([
        el('b', { class: 'task-title' }, name),
        rest ? el('span', { class: 'ppr-rest-title' }, ` ${rest}`) : null,
      ], task.title)),
      ctx.pins && pin ? el('span', { class: 'ppr-pincell' }, rowPinButton(task, ctx, pin)) : null),
    el('span', { class: 'ppr-rl2' },
      el('span', { class: `ppr-state ppr-dot-word ${tone}`.trim() }, el('span', { class: `ppr-dot ${tone}`.trim() }), word),
      one([sub === 'live' ? el('span', { class: 'ppr-dot work' }) : null, sub === 'live' ? ' ' : null, nowText], nowFull, 'ppr-now'),
      el('span', { class: 'ppr-c ppr-w', title: act ?? '' }, act ? whenLabel(act, ctx.now, ctx.zone) : '—')));
}

// the card of a rail row: the board's taskCard, with the task's own plan (a todo has none)
function railCard(task, sub, ctx, pin) {
  const plan = task.plan_id ? (ctx.planById?.get(task.plan_id) ?? {}) : {};
  return taskCard(task, sub, { ...ctx, plan }, pin);
}

// "Plan · #n of <plan title>" and "Open in its plan"; a todo reads "Todo, no plan"
function railPlanLine(task, ctx) {
  if (!task.plan_id) return el('p', { class: 'ppr-planline' }, one('Todo, no plan', 'Todo, no plan'));
  const title = str(ctx.plan?.title) || 'its plan';
  const label = `Plan · ${task.ordinal != null ? `#${task.ordinal} of ` : ''}${title}`;
  return el('p', { class: 'ppr-planline' },
    one(label, label, 'ppr-ptx'),
    el('a', { class: 'ppr-planlink', href: `#/work/plans/${encodeURIComponent(task.plan_id)}`, title: 'Open this task in its plan' }, 'Open in its plan'));
}
