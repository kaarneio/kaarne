// SPDX-License-Identifier: AGPL-3.0-or-later
// The page for long jobs (one page in the Code area, plus the top-bar chip).
//
//   #/jobs        running and waiting jobs first, then the history (newest first)
//   #/jobs/<id>   one job: facts, live progress, warnings and errors, and — for a migration job — the stored dry-run
//                 report (what moves, what is kept, collisions, the user's steps, links), the stated point of no return, and Confirm / Cancel / Resume
//
// Data: jobsStore.js (GET /api/jobs/list + /api/jobs/:id, refreshed by the "job" family of /api/events). Build jobs are not
// here: they keep their board, and the page links there.
//
// Confirm: the person types the count the dry run reported. A wrong count never leaves the page (the button stays off and a
// forced click is refused here); the server repeats the check (POST /api/jobs/:id/confirm {expectedCount}).

import { el, replace, badge, notice, fmtAgo, fmtDateTime, fmtCount } from '../dom.js';
import { pageHeader } from '../ui/page.js';
import { linkifyText, viewerFileLink } from '../render/autolink.js';
import { jobsStore, activeJobs, isActive, statusLabel, statusTone, outcomeLabel, countMatches } from '../jobsStore.js';

// --- the report (pure) -----------------------------------------------------------------------------------------------
// Every migration kind stores its own dry-run report (JobStore report_json, served as job.report). The keys below are the ones the
// C++ builders emit today:
//   move_root          (MoveRoot.cpp)   folders, repos, dependentRows, blockers, workspaceLinks, ownerSteps, ownerNotes, manualSteps,
//                                       notReady, readyToConfirm, reverse (a sentence) -- no summary, kept, moved, collisions or pointOfNoReturn
//   rename_path        (RenamePath.cpp) move, left, linksIntoPrefix, dependentRows, steps, rule, afterApply, reverse {how},
//                                       rowsToMove, rowsLeft -- the same absences
//   move_repo          (NameOps.cpp)    summary, counts, moved, kept (the unbound rows that can be ticked carry tickable), optional,
//   rename_workspace                    collisions, linksRemoved, rule, afterApply, pointOfNoReturn, notReady, reverse {how, params};
//                                       rename_workspace also runningSessions, ownerSteps, manualSteps and, with folders, the move_root report
// A section that is not in a report is not drawn; a key the page does not know is not drawn either.

const TABLES = [
  { key: 'folders', title: 'Folders', blurb: 'renamed by the job, or by you', columns: ['from', 'to', 'owner', 'state', 'action', 'step'] },
  { key: 'repos', title: 'Repos', blurb: 'their stored roots are changed', columns: ['repo', 'oldRoot', 'newRoot', 'tracked', 'found', 'notFound'] },
  { key: 'moved', title: 'Moved', blurb: 'changes place or name', empty: 'Nothing moves.', always: true, columns: ['row', 'title', 'from', 'to', 'why', 'id'] },
  { key: 'move', title: 'Rows that follow the rename', blurb: 'keep their file id and history', columns: ['from', 'to', 'fileId', 'onDisk'] },
  { key: 'kept', title: 'Kept', blurb: 'stays where it is', empty: 'Nothing is kept as it is.', always: true, columns: ['row', 'title', 'where', 'why', 'tickable', 'id'],
    format: { tickable: (v) => (v === true ? 'yes: tick it (take) to move it too' : '') } },
  { key: 'left', title: 'Left where they are', blurb: 'not touched by this job', columns: ['path', 'newPath', 'reason', 'fileId'] },
  { key: 'optional', title: 'Unbound rows that can be ticked', blurb: 'move only when you tick them (take)', columns: ['row', 'title', 'why', 'id'],
    skip: (report) => { const kept = Array.isArray(report.kept) ? report.kept : []; return report.optional.every((o) => kept.some((k) => k && k.id === o?.id)); } },
  { key: 'collisions', title: 'Collisions', blurb: 'would land on something that is already there', empty: 'No collisions.', always: true, collision: true,
    columns: ['name', 'slug', 'path', 'rootPath', 'why', 'reason'] },
  { key: 'linksRemoved', title: 'Workspace links removed', blurb: 'link them again afterwards', columns: ['from', 'to'], note: 'linksRule' },
  { key: 'linksIntoPrefix', title: 'Links into the folder', blurb: 'listed, not rewritten', columns: ['table', 'owner', 'relation', 'targetId'], note: 'linksRule' },
  { key: 'workspaceLinks', title: 'Workspace links', blurb: 'not changed by this job', columns: ['from', 'to'], note: 'workspaceLinksRule' },
  { key: 'runningSessions', title: 'Running sessions', blurb: 'stop them before confirming', columns: ['sessionId', 'title'] },
  { key: 'blockers', title: 'Blockers', blurb: 'the job will not run while these stand' },
];
const TEXTS = [
  { key: 'rule', title: 'How it works' },
  { key: 'afterApply', title: 'Afterwards' },
];
const LISTS = [
  { key: 'ownerSteps', title: 'Your steps, before you confirm' },
  { key: 'steps', title: 'Steps' },
  { key: 'manualSteps', title: 'By hand, afterwards' },
  { key: 'ownerNotes', title: 'Notes' },
];
const MAX_COLUMNS = 6;
const MAX_ROWS = 200;

// One report section -> { count, columns: [name], rows: [[cell]], more } or null when the report has no such key.
// opts.columns: the columns to show first, in this order (only those some row has); the others follow while there is room.
// opts.format: { column: (value) => text } for a column whose raw value reads badly.
export function reportTable(report, key, opts = {}) {
  if (!report || typeof report !== 'object' || !(key in report)) return null;
  const value = report[key];
  if (typeof value === 'number') return { count: value, columns: [], rows: [], more: 0 };
  if (!Array.isArray(value)) return null;
  const items = value;
  const objects = items.filter((x) => x && typeof x === 'object' && !Array.isArray(x));
  let columns;
  let rows;
  if (objects.length === items.length && items.length > 0) {
    const seen = [];
    for (const o of items) for (const k of Object.keys(o)) if (!seen.includes(k)) seen.push(k);
    const first = (opts.columns ?? []).filter((c) => seen.includes(c));
    columns = [...first, ...seen.filter((c) => !first.includes(c))].slice(0, MAX_COLUMNS);
    const format = opts.format ?? {};
    rows = items.slice(0, MAX_ROWS).map((o) => columns.map((c) => (format[c] ? format[c](o[c]) : cell(o[c]))));
  } else {
    columns = ['Item'];
    rows = items.slice(0, MAX_ROWS).map((x) => [cell(x)]);
  }
  return { count: items.length, columns, rows, more: Math.max(0, items.length - MAX_ROWS) };
}

function cell(v) {
  if (v == null) return '';
  if (typeof v === 'string') return v;
  if (typeof v === 'number' || typeof v === 'boolean') return String(v);
  try { return JSON.stringify(v); } catch { return String(v); }
}

// rename_workspace with folders carries the whole move_root report under "folders": its folder list and repos are lifted up.
export function flattenReport(report) {
  if (!report || typeof report !== 'object') return report;
  const inner = report.folders;
  if (!inner || Array.isArray(inner) || typeof inner !== 'object') return report;
  const out = { ...report, folders: Array.isArray(inner.folders) ? inner.folders : [] };
  if (Array.isArray(inner.repos) && !Array.isArray(report.repos)) out.repos = inner.repos;
  return out;
}

// The one sentence above the tables: the report's own summary, or what the kinds without one can say from their counts.
export function reportSummary(report) {
  if (!report || typeof report !== 'object') return '';
  if (typeof report.summary === 'string' && report.summary) return report.summary;
  const n = (v) => (Number.isFinite(v) ? v : null);
  if (report.kind === 'rename_path' && n(report.rowsToMove) != null) {
    return `${fmtCount(report.rowsToMove)} file row(s) follow the rename of "${report.from}" to "${report.to}"; ${fmtCount(report.rowsLeft ?? 0)} are left where they are.`;
  }
  if (report.kind === 'move_root' && n(report.kaarneRenames) != null) {
    const steps = Array.isArray(report.ownerSteps) ? report.ownerSteps.length : 0;
    const repos = Array.isArray(report.repos) ? report.repos.length : 0;
    return `${fmtCount(report.kaarneRenames)} Kaarne folder(s) are renamed by the job; ${fmtCount(steps)} step(s) are yours; ${fmtCount(repos)} repo(s) get a new root.`;
  }
  return '';
}

// A table of one object: { 'file.path': 4 } or { 'build_job.log_path': { matching, newPathMissing, rewrite } } -> { columns, rows }.
export function objectRows(obj) {
  if (!obj || typeof obj !== 'object' || Array.isArray(obj)) return null;
  const entries = Object.entries(obj);
  if (!entries.length) return null;
  const nested = entries.every(([, v]) => v && typeof v === 'object' && !Array.isArray(v));
  if (!nested) return { columns: ['Name', 'Value'], rows: entries.map(([k, v]) => [k, cell(v)]) };
  const cols = [];
  for (const [, v] of entries) for (const k of Object.keys(v)) if (!cols.includes(k)) cols.push(k);
  return { columns: ['Name', ...cols], rows: entries.map(([k, v]) => [k, ...cols.map((c) => cell(v[c]))]) };
}

// The words the page says before Confirm. A report may carry its own (move_repo and rename_workspace emit report.pointOfNoReturn);
// otherwise the kind decides. Only merge_workspace has a real point of no return, at apply: the text of a
// report that has one is shown as it is, but it is the KIND that marks it final -- the text move_repo / rename_workspace emit
// says "no row is deleted" and must not wear the red badge. move_root and rename_path emit none: they get the default below.
export function pointOfNoReturn(job) {
  const own = job?.report && typeof job.report === 'object' ? job.report.pointOfNoReturn : null;
  const hasOwn = typeof own === 'string' && own.trim();
  if (job?.kind === 'merge_workspace') {
    return {
      final: true,
      text: hasOwn ? own.trim() : 'Point of no return: the apply step. After it the rows of the two workspaces cannot be told apart; the only way back is '
        + 'to restore the database copy taken before the first write, and that loses everything written since.',
    };
  }
  if (hasOwn) return { final: false, text: own.trim() };
  return {
    final: false,
    text: 'No point of no return: this job deletes nothing. A verified database copy is taken before the first write, and the '
      + 'undo is the same job with from and to swapped.',
  };
}

// --- small pieces ---------------------------------------------------------------------------------------------------

const when = (iso) => (iso ? fmtAgo(iso) : '—');
const mono = (t) => el('span', { class: 'mono' }, t);

function progressCell(job) {
  const live = job.live;
  if (live && Number.isFinite(live.progress)) {
    const pct = Math.round(live.progress * 100);
    const fill = el('div', { class: 'meter-fill' });
    fill.style.width = pct + '%'; // CSSOM, not a style attribute — CSP-safe
    return el('div', { class: 'meter-row jobs-meter', title: `${live.filesProcessed ?? 0} of ${live.filesTotal ?? 0} files` },
      el('div', { class: 'meter', role: 'progressbar', 'aria-valuemin': '0', 'aria-valuemax': '100', 'aria-valuenow': String(pct) }, fill),
      el('span', {}, pct + '%'));
  }
  if (job.source === 'runner') return el('span', { class: 'muted' }, job.phase ? `phase ${job.phase} · ${job.batches ?? 0} batches` : `${job.batches ?? 0} batches`);
  return el('span', { class: 'muted' }, '—');
}

function problems(job) {
  const w = job.warningCount ?? 0;
  const e = job.errorCount ?? 0;
  if (!w && !e) return el('span', { class: 'muted' }, 'none');
  return el('span', {}, e ? badge('critical', `${fmtCount(e)} ${e === 1 ? 'error' : 'errors'}`) : null, e && w ? ' ' : null,
    w ? badge('warning', `${fmtCount(w)} ${w === 1 ? 'warning' : 'warnings'}`) : null);
}

function statusBadge(job) {
  return el('span', { class: 'jobs-status', 'data-status': job.status }, badge(statusTone(job), outcomeLabel(job)));
}

function jobTable(jobs, emptyText) {
  if (!jobs.length) return el('p', { class: 'muted jobs-empty' }, emptyText);
  const head = ['Status', 'Kind', 'Job', 'Repos', 'Progress', 'Warnings and errors', 'Started'];
  return el('table', { class: 'jobs-table' },
    el('thead', {}, el('tr', {}, head.map((h) => el('th', {}, h)))),
    el('tbody', {}, jobs.map((j) => el('tr', { 'data-job-id': j.id, 'data-status': j.status },
      el('td', {}, statusBadge(j)),
      el('td', {}, mono(j.kind)),
      el('td', {}, el('a', { class: 'jobs-link', href: `#/jobs/${encodeURIComponent(j.id)}` }, j.description || j.id),
        j.description ? el('div', { class: 'muted small mono' }, j.id) : null),
      el('td', {}, (j.repos ?? []).length ? (j.repos ?? []).map((r, i) => [i ? ', ' : null, mono(r)]) : el('span', { class: 'muted' }, '—')),
      el('td', {}, progressCell(j)),
      el('td', {}, problems(j)),
      el('td', {}, el('span', { title: j.startedAt ? fmtDateTime(j.startedAt) : '' }, when(j.startedAt ?? j.createdAt)))))));
}

function listBlock(title, jobs, emptyText, id) {
  return el('section', { class: 'jobs-section', 'data-section': id },
    el('h2', { class: 'jobs-h2' }, title, ' ', el('span', { class: 'muted small jobs-count' }, String(jobs.length))),
    jobTable(jobs, emptyText));
}

function dataTable(columns, rows) {
  return el('table', { class: 'jobs-report' },
    el('thead', {}, el('tr', {}, columns.map((c) => el('th', {}, c)))),
    el('tbody', {}, rows.map((r) => el('tr', {}, r.map((c) => el('td', {}, el('span', { class: 'mono' }, c)))))));
}

function reportBlock(job) {
  if (!job.report || typeof job.report !== 'object') return null;
  const report = flattenReport(job.report);
  const parts = [];
  const summary = reportSummary(report);
  if (summary) parts.push(el('p', { class: 'jobs-report-summary' }, linkifyText(summary, { fileLink: viewerFileLink })));
  const notReady = Array.isArray(report.notReady) ? report.notReady.filter((x) => typeof x === 'string' && x) : [];
  if (notReady.length) {
    parts.push(el('section', { class: 'jobs-notready', 'data-report': 'notReady' },
      notice('warning', 'Not ready to confirm yet. What still stands in the way:'),
      el('ul', { class: 'jobs-steps' }, notReady.map((t) => el('li', {}, t)))));
  }
  let any = Boolean(summary) || notReady.length > 0;
  for (const t of TABLES) {
    if (t.skip && Array.isArray(report[t.key]) && t.skip(report)) continue;
    const table = reportTable(report, t.key, { columns: t.columns, format: t.format });
    if (!table || (!table.count && !t.always)) continue;
    any = true;
    const collisions = t.collision && table.count > 0;
    parts.push(el('section', { class: 'jobs-report-table', 'data-report': t.key },
      el('h3', { class: 'jobs-h3' }, t.title, ' ', collisions ? badge('critical', String(table.count)) : el('span', { class: 'muted small' }, fmtCount(table.count)),
        ' ', el('span', { class: 'muted small' }, `— ${t.blurb}`)),
      table.rows.length
        ? dataTable(table.columns, table.rows)
        : el('p', { class: 'muted' }, table.count > 0 ? `${fmtCount(table.count)} in total (no rows were stored).` : t.empty),
      table.more ? el('p', { class: 'muted small' }, `… and ${fmtCount(table.more)} more are not shown.`) : null,
      t.note && typeof report[t.note] === 'string' ? el('p', { class: 'muted small' }, report[t.note]) : null));
  }
  const counts = report.counts && typeof report.counts === 'object' && !Array.isArray(report.counts)
    ? Object.entries(report.counts).filter(([, v]) => Number.isFinite(v) && v > 0) : [];
  if (counts.length) {
    any = true;
    parts.push(el('p', { class: 'muted small jobs-counts', 'data-report': 'counts' }, counts.map(([k, v], i) => [i ? ' · ' : null, `${k} ${fmtCount(v)}`])));
  }
  const dep = objectRows(report.dependentRows);
  if (dep) {
    any = true;
    parts.push(el('section', { class: 'jobs-report-table', 'data-report': 'dependentRows' },
      el('h3', { class: 'jobs-h3' }, 'Stored paths that change', ' ', el('span', { class: 'muted small' }, '— rows that hold the old path')),
      dataTable(dep.columns, dep.rows),
      typeof report.dependentRowsRule === 'string' ? el('p', { class: 'muted small' }, report.dependentRowsRule) : null));
  }
  for (const l of LISTS) {
    const items = Array.isArray(report[l.key]) ? report[l.key].filter((x) => typeof x === 'string' && x) : [];
    if (!items.length) continue;
    any = true;
    parts.push(el('section', { class: 'jobs-report-list', 'data-report': l.key },
      el('h3', { class: 'jobs-h3' }, l.title), el('ol', { class: 'jobs-steps' }, items.map((t) => el('li', {}, t)))));
  }
  const reverse = typeof report.reverse === 'string' ? report.reverse : (typeof report.reverse?.how === 'string' ? report.reverse.how : '');
  for (const t of [...TEXTS, { key: 'reverse', title: 'To undo', value: reverse }]) {
    const value = t.value ?? report[t.key];
    if (typeof value !== 'string' || !value) continue;
    any = true;
    parts.push(el('section', { class: 'jobs-report-text', 'data-report': t.key }, el('h3', { class: 'jobs-h3' }, t.title), el('p', {}, value)));
  }
  if (!any) return null;
  return el('div', { class: 'jobs-report-block' }, el('h2', { class: 'jobs-h2' }, 'Dry-run report'), parts);
}

// A task run's stored summary: the counts and the warning / error samples.
function samplesBlock(job) {
  const rep = job.report && typeof job.report === 'object' ? job.report : {};
  const live = job.live ?? {};
  const warnings = Array.isArray(rep.warnings) && rep.warnings.length ? rep.warnings : (live.warnings ?? []);
  const errors = Array.isArray(rep.errors) && rep.errors.length ? rep.errors : (live.errors ?? []);
  if (!warnings.length && !errors.length && !job.error) return null;
  const list = (items, cls) => el('ul', { class: `jobs-samples ${cls}` }, items.map((s) => el('li', {}, mono(typeof s === 'string' ? s : cell(s)))));
  return el('div', { class: 'jobs-samples-block' },
    el('h2', { class: 'jobs-h2' }, 'Warnings and errors'),
    errors.length ? [el('h3', { class: 'jobs-h3' }, `Errors (${fmtCount(job.errorCount ?? errors.length)})`), list(errors, 'jobs-errors')] : null,
    warnings.length ? [el('h3', { class: 'jobs-h3' }, `Warnings (${fmtCount(job.warningCount ?? warnings.length)})`), list(warnings, 'jobs-warnings')] : null,
    (job.warningCount ?? 0) > warnings.length || (job.errorCount ?? 0) > errors.length
      ? el('p', { class: 'muted small' }, 'Only the first samples are stored; the counts above are complete.') : null);
}

// A job whose details belong to its creator (and the admins) arrives with restricted: true and none of the
// detail keys. The page shows its status and timing and one plain line; no report box, no actions, no error.
const RESTRICTED_LINE = 'The details of this job (its settings and its report) belong to the person who started it and to the admins.';

function restrictedFacts(job) {
  const rows = [
    ['Job', mono(job.id)],
    ['Kind', mono(job.kind)],
    ['Started by', job.createdBy ? mono(job.createdBy) : '—'],
    ['Created', job.createdAt ? `${fmtDateTime(job.createdAt)} (${fmtAgo(job.createdAt)})` : '—'],
    ['Started', job.startedAt ? fmtDateTime(job.startedAt) : '—'],
    ['Finished', job.finishedAt ? fmtDateTime(job.finishedAt) : '—'],
  ];
  if (job.source === 'runner') rows.push(['Phase', job.phase ? mono(job.phase) : '—'], ['Batches done', fmtCount(job.batches ?? 0)]);
  return el('dl', { class: 'kv jobs-facts' }, rows.flatMap(([k, v]) => [el('dt', {}, k), el('dd', {}, v)]));
}

function factsBlock(job) {
  const rows = [
    ['Job', mono(job.id)],
    ['Kind', mono(job.kind)],
    ['Started by', job.createdBy ? mono(job.createdBy) : '—'],
    ['Created', job.createdAt ? `${fmtDateTime(job.createdAt)} (${fmtAgo(job.createdAt)})` : '—'],
    ['Started', job.startedAt ? fmtDateTime(job.startedAt) : '—'],
    ['Finished', job.finishedAt ? fmtDateTime(job.finishedAt) : '—'],
    ['Repos', (job.repos ?? []).length ? (job.repos ?? []).map((r, i) => [i ? ', ' : null, mono(r)]) : '—'],
  ];
  if (job.source === 'runner') {
    rows.push(['Phase', job.phase ? mono(job.phase) : '—'], ['Batches done', fmtCount(job.batches ?? 0)]);
    rows.push(['Database copy', job.backupPath ? mono(job.backupPath) : 'not taken yet']);
    rows.push(['Holds its repos', job.holding ? 'yes — index calls for them answer "job in progress"' : 'no']);
  }
  if (job.expectedCount != null) rows.push(['Expected count', fmtCount(job.expectedCount)]);
  if (job.ownerPid != null) rows.push(['Run by process', mono(String(job.ownerPid))]);
  return el('dl', { class: 'kv jobs-facts' }, rows.flatMap(([k, v]) => [el('dt', {}, k), el('dd', {}, v)]));
}

// --- the page ---------------------------------------------------------------------------------------------------------

export async function render(container, ctx) {
  const store = ctx?.jobsStore ?? jobsStore; // ctx.jobsStore: the seam of the page's test (its own feed, fake stream and timers)
  const id = ctx?.params?.[0] ? decodeURIComponent(ctx.params[0]) : null;
  const isAdmin = Boolean(ctx?.state?.me?.isAdmin);
  const root = el('div', { class: 'jobs-page', 'data-view': id ? 'job' : 'jobs' });
  const body = el('div', { class: 'jobs-body' });
  const result = el('div', { class: 'jobs-result', role: 'status', 'aria-live': 'polite' });
  let typed = '';
  let outcome = null; // { kind: 'success'|'warning'|'critical', text }
  let lastSig = null;
  let gone = false;
  let notFound = false;
  let unwatch = null;

  replace(container, root);
  const header = pageHeader(ctx, {
    crumbs: id
      ? [{ label: 'Code', onClick: () => ctx.navigate?.('#/code') }, { label: 'Jobs', onClick: () => ctx.navigate?.('#/jobs') }, { label: id }]
      : [{ label: 'Code', onClick: () => ctx.navigate?.('#/code') }, { label: 'Jobs' }],
    title: id ? 'Job' : 'Jobs',
    sub: id ? null : 'Index, ingest and embed runs, and the migration jobs that move things. They stay here when they are over.',
  });
  replace(root, header, body);

  function boardLink() {
    return el('p', { class: 'muted small jobs-board-link' }, 'Build and test jobs have their own board: ',
      el('a', { href: '#/orchestrator' }, 'Orchestrator board'), '.');
  }

  // ---- the list ----
  function paintList(snap) {
    const sig = JSON.stringify([snap.loaded, snap.error, snap.jobs]);
    if (sig === lastSig) return;
    lastSig = sig;
    if (!snap.loaded) {
      replace(body, snap.error ? notice('critical', 'The job list could not be read.') : el('p', { class: 'muted' }, 'Loading jobs…'));
      return;
    }
    const active = activeJobs(snap.jobs);
    const rest = snap.jobs.filter((j) => !isActive(j));
    replace(body,
      snap.error ? notice('warning', 'The job list could not be refreshed; what is shown may be old.') : null,
      listBlock('Running and waiting', active, 'No job is running or waiting.', 'active'),
      listBlock('History', rest, 'No finished job yet.', 'history'),
      snap.hasMore ? el('p', { class: 'muted small' }, 'Older jobs are not shown.') : null,
      boardLink());
  }

  // ---- one job ----
  function actionsBlock(job) {
    const runner = job.source === 'runner';
    const buttons = [];
    const note = [];
    const run = async (action, payload) => {
      outcome = { kind: 'info', text: `${action}…` };
      paintOutcome();
      const res = await store.act(job.id, action, payload);
      if (gone) return;
      if (res.ok && res.accepted) outcome = { kind: 'success', text: `${action[0].toUpperCase()}${action.slice(1)} accepted.` };
      else outcome = { kind: 'warning', text: res.message || `${action} was refused.` };
      paintOutcome();
      if (action === 'confirm') typed = '';
      lastSig = null;
      paint(store.snapshot());
    };

    if (runner && job.status === 'awaiting_confirmation') {
      const expected = job.expectedCount;
      const input = el('input', {
        class: 'jobs-confirm-input mono', type: 'text', inputmode: 'numeric', autocomplete: 'off', spellcheck: 'false',
        id: 'jobs-confirm-count', 'aria-describedby': 'jobs-confirm-help', placeholder: 'count',
        disabled: !isAdmin, value: typed,
      });
      const confirm = el('button', { class: 'btn btn-primary jobs-confirm', type: 'button', disabled: true }, 'Confirm');
      const sync = () => {
        typed = input.value;
        const ok = isAdmin && countMatches(typed, expected);
        confirm.disabled = !ok;
        wrong.hidden = !(typed.trim() && !countMatches(typed, expected));
      };
      const wrong = el('p', { class: 'jobs-wrong muted small', hidden: true, role: 'alert' },
        `That is not the count in the report. Type ${fmtCount(expected)} to confirm.`);
      input.addEventListener('input', sync);
      confirm.addEventListener('click', () => {
        if (!isAdmin || !countMatches(input.value, expected)) { sync(); return; } // a forced click is refused here too
        run('confirm', { expectedCount: expected });
      });
      queueMicrotask(sync);
      buttons.push(el('div', { class: 'jobs-confirm-row' },
        el('label', { for: 'jobs-confirm-count' }, 'Type the count to confirm'),
        input, confirm));
      note.push(el('p', { id: 'jobs-confirm-help', class: 'muted small' },
        `The dry run reported ${fmtCount(expected ?? 0)}. Confirming runs the job on exactly that. If the count has changed since, `
        + 'the job refuses and keeps the new report.'), wrong);
    }
    if (runner && (job.status === 'prepared' || job.status === 'interrupted' || job.status === 'failed') && job.resumable) {
      const resume = el('button', { class: 'btn btn-primary jobs-resume', type: 'button', disabled: !isAdmin }, 'Resume');
      resume.addEventListener('click', () => run('resume'));
      buttons.push(resume);
      note.push(el('p', { class: 'muted small' }, job.status === 'prepared'
        ? 'Prepared: the repos are held. Resume applies the job.'
        : `Continues at phase ${job.phase || 'the first'}, after ${fmtCount(job.batches ?? 0)} batches.`));
    }
    const cancellable = job.status === 'awaiting_confirmation' || job.status === 'dry_run' || job.status === 'prepared'
      || job.status === 'running' || (runner && (job.status === 'interrupted' || job.status === 'failed'));
    if (cancellable) {
      const cancel = el('button', { class: 'btn btn-danger jobs-cancel', type: 'button' }, 'Cancel');
      cancel.addEventListener('click', () => run('cancel'));
      buttons.push(cancel);
      if (runner && job.status === 'running') note.push(el('p', { class: 'muted small' }, 'A running job stops before its next batch and reads "interrupted"; Resume continues it.'));
    }
    if (runner && !isAdmin && (job.status === 'awaiting_confirmation' || job.status === 'prepared' || job.status === 'interrupted' || job.status === 'failed')) {
      note.push(el('p', { class: 'muted small jobs-admin-note' }, 'Only an admin can confirm, resume or cancel a migration job.'));
    }
    if (!buttons.length && !note.length) return null;
    return el('section', { class: 'jobs-actions', 'aria-label': 'Job actions' },
      el('h2', { class: 'jobs-h2' }, 'Actions'), el('div', { class: 'jobs-action-row' }, buttons), note);
  }

  function paintOutcome() {
    replace(result, outcome ? (outcome.kind === 'info'
      ? el('p', { class: 'muted' }, outcome.text) : notice(outcome.kind === 'success' ? 'info' : outcome.kind, outcome.text)) : null);
  }

  function paintDetail(snap) {
    const held = store.getDetail(id);
    const row = snap.jobs.find((j) => j.id === id);
    const job = held ?? row ?? null;
    const sig = JSON.stringify([job, snap.loaded, notFound]);
    if (sig === lastSig) return;
    lastSig = sig;
    if (!job) {
      replace(body, snap.loaded || notFound
        ? el('div', {}, notice('warning', 'No such job. It may be older than the history kept (the newest 1000 finished runs).'),
          el('p', {}, el('a', { href: '#/jobs' }, '← All jobs')))
        : el('p', { class: 'muted' }, 'Loading the job…'));
      return;
    }
    // keep the typed count and the focus across a repaint
    const active = document.activeElement;
    const hadFocus = Boolean(active?.classList?.contains('jobs-confirm-input'));
    const selStart = hadFocus ? active.selectionStart : null;
    const ponr = pointOfNoReturn(job);
    const mig = job.source === 'runner';
    if (job.restricted) {
      replace(body,
        el('div', { class: 'jobs-head' }, el('h2', { class: 'jobs-h2 jobs-title' }, job.id), ' ', statusBadge(job)),
        job.live ? el('div', { class: 'jobs-live' }, progressCell(job)) : null,
        restrictedFacts(job),
        (job.warningCount || job.errorCount) ? el('p', { class: 'jobs-problem-line' }, problems(job)) : null,
        el('p', { class: 'muted jobs-restricted', 'data-restricted': 'true' }, RESTRICTED_LINE),
        el('p', { class: 'jobs-back' }, el('a', { href: '#/jobs' }, '← All jobs')),
        boardLink());
      return;
    }
    replace(body,
      el('div', { class: 'jobs-head' },
        el('h2', { class: 'jobs-h2 jobs-title' }, job.description || job.id), ' ', statusBadge(job),
        job.holding ? el('span', { class: 'muted small' }, ' · holds its repos') : null),
      job.error ? notice('critical', job.error) : null,
      job.live || job.status === 'running' ? el('div', { class: 'jobs-live' }, progressCell(job),
        job.live?.currentFile ? el('p', { class: 'muted small mono' }, job.live.currentFile) : null) : null,
      factsBlock(job),
      (job.warningCount || job.errorCount) && !mig ? el('p', { class: 'jobs-problem-line' }, problems(job)) : null,
      mig ? reportBlock(job) : null,
      mig ? el('section', { class: `jobs-ponr${ponr.final ? ' jobs-ponr-final' : ''}`, 'data-final': String(ponr.final) },
        ponr.final ? badge('critical', 'point of no return') : badge('neutral', 'no point of no return'), ' ', el('span', {}, ponr.text)) : null,
      mig ? null : samplesBlock(job),
      mig && (job.warningCount || job.errorCount) ? samplesBlock(job) : null,
      actionsBlock(job),
      el('p', { class: 'jobs-back' }, el('a', { href: '#/jobs' }, '← All jobs')),
      boardLink());
    if (hadFocus) {
      const input = body.querySelector('.jobs-confirm-input');
      if (input) { input.focus(); try { input.setSelectionRange(selStart, selStart); } catch { /* not a text input */ } }
    }
  }

  function paint(snap) {
    if (gone) return;
    try {
      if (id) paintDetail(snap); else paintList(snap);
    } catch (e) {
      replace(body, notice('critical', `The page could not be drawn: ${e?.message ?? e}`));
    }
  }

  replace(root, header, body, result);
  const unsub = store.subscribe(paint);
  if (id) {
    unwatch = store.watch(id);
    // a job that is not there answers 404: the page says so instead of loading for ever
    store.loadDetail(id).then((job) => { if (!job && !store.getDetail(id)) { notFound = true; lastSig = null; paint(store.snapshot()); } });
  }
  paint(store.snapshot());

  return () => {
    gone = true;
    unwatch?.();
    unsub();
  };
}
