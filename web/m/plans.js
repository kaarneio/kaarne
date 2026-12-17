// SPDX-License-Identifier: AGPL-3.0-or-later
// web/m/plans.js — the Plans tab.
//
// #/plans      the list from GET /api/work/plans, three filter chips
//              (Active / Draft / Done), one card per plan.
// #/plans/:id  one plan from GET /api/work/plans/:id in three segments:
//              Summary, Tasks (tap a task for its body; the last note and the
//              close note under the title; in the opened task a status select and
//              a note box, behind a confirmation -- PATCH
//              /api/work/tasks/:id with {status?, note?} and nothing else) and
//              Document (GET
//              /api/work/plans/:id/doc, fetched the first time the segment is
//              opened, rendered as markdown, wide tables and code scroll
//              inside their own box).
//
// The server already limits what the device's member may see: the page shows
// what it gets, and "Not available" for a 404.
//
// Reuse, by import only: views/workShared.js (planStatusBadge,
// taskStatusBadge, progressMeter, taskNoteNodes), ui/chips.js (chip,
// questionChip), ui/card.js (card), ui/states.js, ui/dialog.js (confirm),
// render/markdown.js (renderMarkdown), dom.js. planCard (workShared.js) is NOT used: it hard-codes
// a '#/work/plans/…' link, a hash the phone page does not have, and it may not
// be edited — the row is built from card() with the phone's own href.
//
// statusControl (workShared.js) is NOT used either. It sends
// `close_note` (a device PATCH is limited to `status` and `note`: 400 device_body
// for anything else), changes the status on the select's change event with no
// confirmation (the confirmation here is required), and builds on editableCard/
// form/modal, which are laid out for a desktop. The constant TASK_STATUSES is
// imported from workShared.js (through W); the control itself is local (taskEditor).
//
// Ask AI about an item: an "Ask AI" button over the plan's segments and one in each opened
// task open the Ask AI tab on a fresh chat about that plan / task (askAboutButton, ask.js; admin only).
//
// Old browsers: no syntax or API newer than api.js and dom.js
// already use. workShared.js and render/markdown.js are loaded with import() the
// first time a page needs them, not at module load: markdown.js builds DOMPurify
// when it is evaluated and throws under a window stand-in that is not a full
// browser (the test DOM of web/m/shell.test.mjs), and app.js imports this file
// at start. import() is Gecko 67+, older than the `?.` / `??` the page already
// needs (Gecko 74), so it lowers no floor.

import { api, ApiError } from '../api.js';
import { el, replace, fmtAgo } from '../dom.js';
import { loading, emptyState } from '../ui/states.js';
import { chip, questionChip } from '../ui/chips.js';
import { card } from '../ui/card.js';
import { confirm } from '../ui/dialog.js';
import { classify, messageFor } from './net.js';
import { askAboutButton } from './ask.js';
import { linkifyText, viewerFileLink } from '../render/autolink.js';

export const FILTERS = [
  { key: 'active', label: 'Active', tone: 'info' },
  { key: 'draft', label: 'Draft', tone: 'neutral' },
  { key: 'done', label: 'Done', tone: 'good' },
];
export const SEGMENTS = [
  { key: 'summary', label: 'Summary' },
  { key: 'tasks', label: 'Tasks' },
  { key: 'doc', label: 'Document' },
];

// The chosen chip survives a re-mount (leaving the list for a plan and coming back).
let chosenFilter = 'active';
export function resetState() { chosenFilter = 'active'; }

// ---------------------------------------------------------------------------
// Pure helpers (tested)
// ---------------------------------------------------------------------------

export function filterPlans(plans, key) {
  return (plans ?? []).filter((p) => p.status === key)
    .sort((a, b) => String(b.updated_at ?? '').localeCompare(String(a.updated_at ?? '')));
}

export function countByFilter(plans) {
  const out = {};
  for (const f of FILTERS) out[f.key] = 0;
  for (const p of plans ?? []) if (p.status in out) out[p.status] += 1;
  return out;
}

// The newest person/agent note of a task: edit_history is oldest-first, a note
// is a row with field "note" and its text in `reason` (the build tool's own
// lines are field "attestation" and are not notes).
export function lastNote(task) {
  const history = task && Array.isArray(task.edit_history) ? task.edit_history : [];
  for (let i = history.length - 1; i >= 0; i -= 1) {
    const e = history[i];
    if (e && e.field === 'note' && typeof e.reason === 'string' && e.reason.trim()) {
      return { text: e.reason, by: e.edited_by ?? null, at: e.edited_at ?? null };
    }
  }
  return null;
}

// The PATCH body of a task edit: `status` only when it differs from the task's
// current one, `note` only when it has text; null = nothing to send. These are the ONLY
// two keys a device may send; any other key is refused by the server (400 device_body).
export function taskEditBody(task, status, note) {
  const body = {};
  if (status && status !== task.status) body.status = status;
  const text = String(note ?? '').trim();
  if (text) body.note = text;
  return Object.keys(body).length ? body : null;
}

// Blocked needs something to say what it waits on: a note, or a link the task already has.
// The server enforces it (400 blocked_needs_edge); this only spares the round trip for a task
// with no links at all.
export function blockedNeedsNote(task, body) {
  return Boolean(body && body.status === 'blocked' && !body.note && !(Array.isArray(task.links) && task.links.length));
}

// Deferred (parked on purpose) always needs the reason / the trigger that un-parks it, links or not.
// The server enforces it; this only spares the round trip.
export function deferredNeedsNote(body) {
  return Boolean(body && body.status === 'deferred' && !body.note);
}

export function isNotFound(err) {
  return err instanceof ApiError && err.status === 404;
}

// The two heavy imports, once (see the header).
let shared = null;
async function loadShared() {
  if (!shared) {
    const [work, md] = await Promise.all([import('../views/workShared.js'), import('../render/markdown.js')]);
    shared = { ...work, renderMarkdown: md.renderMarkdown };
  }
  return shared;
}

// A wide table scrolls sideways inside its own box: the shell turns every table in
// .m-page into a block box (so it can scroll), which stacks its rows and cells; here
// the table stays a table and a wrapper does the scrolling.
export function wrapTables(root) {
  for (const table of root.querySelectorAll('table')) {
    const parent = table.parentNode;
    if (!parent || (parent.classList && parent.classList.contains('m-scroll-x'))) continue;
    const box = el('div', { class: 'm-scroll-x' });
    parent.insertBefore(box, table);
    box.appendChild(table);
  }
}

// ---------------------------------------------------------------------------
// Small renderers
// ---------------------------------------------------------------------------

function notAvailable() {
  return emptyState({ icon: 'clipboard', text: 'Not available' });
}

function errorBox(ctx, err, retry) {
  if (classify(err) === 'unauthorized') { ctx.report(err); return loading('Signing in again…'); }
  return el('div', { class: 'notice notice-critical m-load-error', role: 'alert' },
    el('p', {}, messageFor(err)),
    retry ? el('button', { class: 'btn', type: 'button', onclick: retry }, 'Try again') : null);
}

function planRow(plan, W) {
  const counts = plan.task_counts;
  return card({
    href: `#/plans/${encodeURIComponent(plan.plan_id)}`,
    title: plan.title,
    chips: [W.planStatusBadge(plan.status), questionChip(plan.open_question_count ?? 0)].filter(Boolean),
    body: [
      counts && counts.total > 0 ? W.progressMeter(counts) : el('div', { class: 'muted small' }, 'not decomposed'),
      el('div', { class: 'm-plan-meta muted small' },
        plan.workspace_id ? el('span', { class: 'mono' }, plan.workspace_id) : null,
        plan.updated_at ? el('span', {}, ` · ${fmtAgo(plan.updated_at)}`) : null),
    ],
  });
}

// ---------------------------------------------------------------------------
// The list
// ---------------------------------------------------------------------------

function renderList(container, ctx) {
  let disposed = false;
  let plans = null;
  let W = null;
  const filterBar = el('div', { class: 'm-filters', role: 'group', 'aria-label': 'Show plans' });
  const listSlot = el('div', { class: 'm-plan-list' });
  replace(container, filterBar, listSlot);
  replace(listSlot, loading('Loading plans…'));

  function paint() {
    const counts = countByFilter(plans);
    replace(filterBar, FILTERS.map((f) => {
      const on = f.key === chosenFilter;
      return el('button', {
        class: 'm-filter' + (on ? ' m-filter-on' : ''), type: 'button', 'aria-pressed': String(on),
        dataset: { filter: f.key },
        onclick: () => { chosenFilter = f.key; paint(); },
      }, chip(`${f.label} ${counts[f.key]}`, { tone: on ? f.tone : 'neutral' }));
    }));
    const rows = filterPlans(plans, chosenFilter);
    const label = FILTERS.filter((f) => f.key === chosenFilter)[0].label.toLowerCase();
    replace(listSlot, rows.length
      ? rows.map((p) => planRow(p, W))
      : emptyState({ icon: 'clipboard', text: `No ${label} plans.` }));
  }

  async function load() {
    const [rows, loaded] = await Promise.all([api.get('/api/work/plans', { fresh: true }), loadShared()]);
    plans = rows;
    W = loaded;
    if (!disposed) paint();
  }

  const unsubscribe = ctx.onPoll(async () => { await load(); }); // a failure here is the shell's to classify
  load().catch((e) => {
    if (disposed) return;
    replace(listSlot, errorBox(ctx, e, () => { replace(listSlot, loading('Loading plans…')); load().catch((e2) => { if (!disposed) replace(listSlot, errorBox(ctx, e2, null)); }); }));
  });
  return () => { disposed = true; unsubscribe(); };
}

// ---------------------------------------------------------------------------
// One plan
// ---------------------------------------------------------------------------

function summaryPane(plan, questions, W) {
  const open = (questions ?? []).filter((q) => q.status === 'open').length;
  return el('div', { class: 'm-plan-summary' },
    el('div', { class: 'chip-row m-chip-row' }, W.planStatusBadge(plan.status), questionChip(open)),
    plan.summary ? el('p', { class: 'm-plan-summary-text' }, linkifyText(plan.summary, { fileLink: viewerFileLink, ids: false })) : el('p', { class: 'muted' }, 'No summary.'),
    plan.task_counts && plan.task_counts.total > 0 ? W.progressMeter(plan.task_counts) : el('p', { class: 'muted small' }, 'Not decomposed into tasks yet.'),
    el('div', { class: 'm-plan-meta muted small' },
      plan.workspace_id ? el('span', { class: 'mono' }, plan.workspace_id) : null,
      plan.updated_at ? el('span', {}, ` · updated ${fmtAgo(plan.updated_at)}`) : null),
    plan.superseded_by ? el('p', { class: 'muted small' }, 'Superseded by ', el('span', { class: 'mono' }, plan.superseded_by)) : null);
}

function statusLabel(s) { return String(s).replace('_', ' '); }

function confirmBody(task, body) {
  const lines = [el('span', { class: 'm-confirm-line m-confirm-q' }, task.title)];
  if (body.status) {
    lines.push(el('span', { class: 'm-confirm-line' }, el('strong', {}, 'Status: '),
      `${statusLabel(task.status)} \u2192 ${statusLabel(body.status)}`));
  }
  if (body.note) lines.push(el('span', { class: 'm-confirm-line m-confirm-text' }, el('strong', {}, 'Note: '), body.note));
  return el('span', { class: 'm-confirm' }, lines);
}

// The status select and the note box of one opened task. Nothing is sent before the
// confirmation sheet; a failure keeps what was typed and says "Not changed -- <why>"; the retry
// is a tap that goes through the confirmation again. `edits` keeps the draft of each task over a
// repaint (a poll that changed the plan rebuilds the rows).
function taskEditor(task, edits, ctx, W, onSaved) {
  const draft = edits.get(task.task_id) ?? { status: task.status, note: '' };
  edits.set(task.task_id, draft);
  const select = el('select', { class: 'm-task-status', 'aria-label': `Status of ${task.title}`, dataset: { taskStatus: task.task_id } },
    W.TASK_STATUSES.map((s) => el('option', { value: s }, statusLabel(s))));
  select.value = draft.status;
  const box = el('textarea', {
    class: 'm-answer-input m-task-note-input', rows: '3', 'aria-label': `Note on ${task.title}`,
    placeholder: 'Add a note (optional)\u2026', dataset: { taskNote: task.task_id },
  });
  box.value = draft.note;
  const hint = el('div', { class: 'm-q-hint', role: 'status' });
  const fail = el('div', { class: 'm-send-fail m-hidden', role: 'alert' });
  const save = el('button', { class: 'btn btn-primary m-wide-btn', type: 'button', dataset: { taskSave: task.task_id } }, 'Update task');
  let sending = false;

  function sync() {
    draft.status = select.value;
    draft.note = box.value;
    save.disabled = sending || !taskEditBody(task, select.value, box.value);
    replace(hint);
  }
  select.addEventListener('change', sync);
  box.addEventListener('input', sync);

  async function send() {
    const body = taskEditBody(task, select.value, box.value);
    if (!body || sending) return;
    if (blockedNeedsNote(task, body)) { replace(hint, 'A blocked task needs a note saying what it waits for.'); return; }
    if (deferredNeedsNote(body)) { replace(hint, 'A deferred task needs a note saying why it is parked and what brings it back.'); return; }
    const ok = await confirm({ title: 'Change this task?', body: confirmBody(task, body), confirmLabel: 'Change' });
    if (!ok) return;
    sending = true;
    sync();
    fail.classList.add('m-hidden');
    let row;
    try {
      row = await api.patch(`/api/work/tasks/${encodeURIComponent(task.task_id)}`, body);
    } catch (e) {
      sending = false;
      sync();
      replace(fail, `Not changed \u2014 ${messageFor(e)} `, el('button', { class: 'm-retry', type: 'button', onclick: () => { send(); } }, 'Retry'));
      fail.classList.remove('m-hidden');
      if (classify(e) === 'unauthorized') ctx.report(e);
      return;
    }
    sending = false;
    edits.delete(task.task_id);
    onSaved(row && row.task_id ? row : { ...task, status: body.status ?? task.status });
  }
  save.addEventListener('click', () => { send(); });
  save.disabled = !taskEditBody(task, select.value, box.value);

  return el('div', { class: 'm-task-edit' },
    el('label', { class: 'm-task-edit-label' }, el('span', { class: 'm-q-sub' }, 'Status'), select),
    el('label', { class: 'm-task-edit-label' }, el('span', { class: 'm-q-sub' }, 'Note'), box),
    hint, save, fail);
}

function taskRow(task, openIds, repaintTask, W, edit) {
  const note = lastNote(task);
  const opened = openIds.has(task.task_id);
  const same = note && task.close_note && note.text === task.close_note;
  const body = el('div', { class: 'm-task-body' + (opened ? '' : ' m-hidden') },
    task.body ? el('div', { class: 'm-task-body-text' }, linkifyText(task.body, { fileLink: viewerFileLink, ids: false })) : el('div', { class: 'muted small' }, 'No description.'),
    opened && edit
      ? el('div', { class: 'm-task-ask' },
        askAboutButton(edit.ctx, { workspace: task.workspace_id || edit.workspace, kind: 'task', id: task.task_id, title: task.title }))
      : null,
    opened && edit ? taskEditor(task, edit.edits, edit.ctx, W, edit.onSaved) : null);
  const head = el('button', { class: 'm-task-head', type: 'button', 'aria-expanded': String(opened) },
    W.taskStatusBadge(task.status),
    el('span', { class: 'm-task-title' }, task.title));
  head.addEventListener('click', () => {
    if (openIds.has(task.task_id)) openIds.delete(task.task_id); else openIds.add(task.task_id);
    repaintTask();
  });
  return el('li', { class: 'm-task' },
    head,
    note ? el('div', { class: 'm-task-note task-close-note' },
      el('span', { class: 'chip-rel' }, 'last note'), linkifyText(note.text, { fileLink: viewerFileLink, ids: false }),
      note.at ? el('span', { class: 'muted small' }, ` · ${fmtAgo(note.at)}`) : null) : null,
    ...W.taskNoteNodes(same ? { ...task, close_note: null } : task),
    body);
}

function tasksPane(tasks, openIds, W, edit) {
  // The task rows sit in one leaf card, so an open task's body (the --well inset) is inside a card
  const list = el('ul', { class: 'm-task-list surf' });
  function paint() {
    replace(list, (tasks ?? []).length
      ? tasks.map((t) => taskRow(t, openIds, paint, W, edit))
      : emptyState({ icon: 'clipboard', text: 'This plan has no tasks yet.' }));
  }
  paint();
  return list;
}

function renderPlan(container, ctx) {
  const id = ctx.route.params.id;
  let disposed = false;
  let data = null;
  let W = null;
  let lastJson = '';
  let segment = 'summary';
  let docState = 'idle'; // idle | loading | ready | missing | error
  let docNode = null;
  const openIds = new Set();
  const edits = new Map(); // task_id -> the unsent {status, note} of an opened task

  const segBar = el('nav', { class: 'm-segments m-plan-segs', 'aria-label': 'Plan sections' });
  const pane = el('div', { class: 'm-plan-pane' });
  const askSlot = el('div', { class: 'm-plan-ask' }); // filled once the plan has loaded
  replace(container, segBar, askSlot, pane);
  replace(pane, loading('Loading plan…'));

  function paintSegBar() {
    replace(segBar, SEGMENTS.map((s) => {
      const n = s.key === 'tasks' && data ? data.tasks.length : null;
      return el('button', {
        class: 'm-seg' + (s.key === segment ? ' m-seg-active' : ''), type: 'button',
        'aria-pressed': String(s.key === segment), dataset: { segment: s.key },
        onclick: () => open(s.key),
      }, s.label, n != null ? el('span', { class: 'm-seg-count m-seg-count-quiet' }, String(n)) : null);
    }));
  }

  function paintPane() {
    if (!data) return;
    if (segment === 'summary') replace(pane, summaryPane(data.plan, data.questions, W));
    else if (segment === 'tasks') replace(pane, tasksPane(data.tasks, openIds, W, { edits, ctx, onSaved: taskSaved, workspace: data.plan.workspace_id }));
    else replace(pane, docPane());
  }

  function docPane() {
    if (docState === 'loading') return loading('Loading document…');
    if (docState === 'missing') return notAvailable();
    if (docState === 'error') return docNode;
    return el('div', { class: 'm-plan-doc' }, docNode ?? loading('Loading document…'));
  }

  async function loadDoc() {
    docState = 'loading';
    if (segment === 'doc') paintPane();
    try {
      // Document can be tapped before the plan has loaded (W is set by load()): wait for the shared code too.
      const [res, shared] = await Promise.all([api.get(`/api/work/plans/${encodeURIComponent(id)}/doc`, { fresh: true }), W || loadShared()]);
      if (disposed) return;
      docNode = shared.renderMarkdown(typeof res === 'string' ? res : (res && res.text) || '', { ids: false });
      wrapTables(docNode);
      docState = 'ready';
    } catch (e) {
      if (disposed) return;
      if (isNotFound(e)) { docState = 'missing'; } else {
        docNode = errorBox(ctx, e, () => { docState = 'idle'; open('doc'); });
        docState = 'error';
      }
    }
    if (segment === 'doc') paintPane();
  }

  // A saved task edit: the returned row replaces the task at once, the plan (its counts) reloads.
  function taskSaved(row) {
    if (disposed || !data) return;
    data = { ...data, tasks: data.tasks.map((t) => (t.task_id === row.task_id ? row : t)) };
    lastJson = '';
    if (segment === 'tasks') paintPane();
    load().catch(() => {}); // the next poll tries again
  }

  function open(key) {
    segment = key;
    paintSegBar();
    paintPane();
    if (key === 'doc' && docState === 'idle') loadDoc(); // fetched when the segment first opens, not before
  }

  async function load() {
    const [res, loaded] = await Promise.all([api.get(`/api/work/plans/${encodeURIComponent(id)}`, { fresh: true }), loadShared()]);
    if (disposed) return;
    W = loaded;
    const json = JSON.stringify(res);
    const changed = json !== lastJson;
    const first = !data;
    lastJson = json;
    data = { plan: res.plan, tasks: res.tasks ?? [], questions: res.questions ?? [] };
    if (changed) { ctx.setTitle(data.plan.title); replace(askSlot, askAboutButton(ctx, { workspace: data.plan.workspace_id, kind: 'plan', id: data.plan.plan_id, title: data.plan.title })); paintSegBar(); if (segment !== 'doc' || first) paintPane(); } // a poll never repaints the open document; the first load does (Document tapped early)
  }

  const unsubscribe = ctx.onPoll(async () => { if (data) await load(); });
  paintSegBar();
  load().catch((e) => {
    if (disposed) return;
    if (isNotFound(e)) { replace(container, notAvailable()); return; }
    replace(pane, errorBox(ctx, e, () => { replace(pane, loading('Loading plan…')); load().catch((e2) => { if (!disposed) replace(pane, isNotFound(e2) ? notAvailable() : errorBox(ctx, e2, null)); }); }));
  });
  return () => { disposed = true; unsubscribe(); };
}

// ---------------------------------------------------------------------------
// The view contract (web/m/README.md)
// ---------------------------------------------------------------------------

export function render(container, ctx) {
  return ctx.route.name === 'plan' ? renderPlan(container, ctx) : renderList(container, ctx);
}
