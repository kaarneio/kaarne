// SPDX-License-Identifier: AGPL-3.0-or-later
// The Settings page's Instance-tier
// "Reaping" panel: the reaping schedule, adjustable from the dashboard. The worktree and build
// reap ages and the run interval are all adjustable; the server rejects an age under 24 h,
// while the run interval may be under 24 h.
//
// One card (a package of rows, Save in its head), three groups:
//   Worktrees      — worktreeReapEnabled (session_reap_enabled) · worktreeReapAfterHours
//   Builds         — buildReapMode (build_reap: auto | manual) · buildReapAfterHours
//   Run interval   — reapRunIntervalHours (how often the daemon's reap pass runs; may be < 24 h)
// Backed by GET/PUT /api/instance/reap-settings (admin-only write). The SERVER is the judge:
// the form is novalidate (the browser never blocks 23.99 on its own), a save sends only the
// fields that changed, and a refusal (400 / 409) lands inline under the field it is about —
// the server's own words — with the typed value kept for correction. An env-sourced value is
// read-only with the variable's NAME as a warning badge (never copied into config.json).
// Admin only: settings/index.js mounts this panel for admins and nobody else.
//
// The Runs section, below the form: a "Runs" leaf card (next run, absolute
// and relative, with the passes it will run; the last run's start, end and results) and "Recent runs", a
// .st-list of framed leaf cards, one per run, newest first — siblings of the form card, never nested in
// it (the harnesses list's shape). Backed by GET /api/instance/reap-runs and the
// next-run fields of GET /api/instance/reap-settings (nextRunAt / nextRunPasses / nextSweepAt).

import { api, friendlyMessage } from '../../api.js';
import { el, replace, notice, badge, fmtDateTime, fmtBytes, fmtDuration } from '../../dom.js';
import { field, fieldError } from '../../ui/form.js';
import { notify } from '../../ui/notices.js';
import { formSection, subPanel, sectionCard } from './subPanel.js';
import { reapNoticeText, reapPassesLabel } from '../../ui/reapNotices.js';

export const REAP_SETTINGS_PATH = '/api/instance/reap-settings';
export const REAP_RUNS_PATH = '/api/instance/reap-runs';
export const RECENT_RUNS = 10; // How many runs the Recent runs list shows
export { reapNoticeText };

// JSON key -> the config key / validator name the server's messages start with.
const FIELD_ALIASES = {
  worktreeReapEnabled: ['session_reap_enabled', 'worktree_reap_enabled'],
  worktreeReapAfterHours: ['worktree_reap_after_hours', 'session_reap_after_hours'],
  buildReapMode: ['build_reap'],
  buildReapAfterHours: ['build_reap_after_hours'],
  reapRunIntervalHours: ['reap_run_interval_hours'],
  quickChatScratchReapDays: ['quick_chat_scratch_reap_days'],
};

/** Which field a refusal is about: the error's own `field`, else the name its message starts with. */
export function refusedField(e) {
  if (e?.field && FIELD_ALIASES[e.field]) return e.field;
  const message = String(e?.message ?? '');
  let best = null;
  let bestLength = 0;
  for (const [key, aliases] of Object.entries(FIELD_ALIASES)) {
    for (const name of [key, ...aliases]) {
      if (message.startsWith(`${name} `) && name.length > bestLength) { best = key; bestLength = name.length; }
    }
  }
  return best;
}

/** "every 24 h" / "every 30 min" — the run interval in the panel summary. */
export function fmtInterval(hours) {
  const h = Number(hours);
  if (!Number.isFinite(h)) return '—';
  if (h < 1) return `every ${Math.round(h * 60)} min`;
  return `every ${Number.isInteger(h) ? h : h.toFixed(2).replace(/0+$/, '')} h`;
}

/** The panel's one-line summary from a GET answer. */
export function reapSummary(settings) {
  const wt = settings?.worktreeReapEnabled?.value
    ? `worktrees after ${settings.worktreeReapAfterHours?.value ?? '?'} h`
    : 'worktrees off';
  const builds = settings?.buildReapMode?.value === 'auto'
    ? `builds auto, idle ${settings.buildReapAfterHours?.value ?? '?'} h`
    : 'builds manual';
  return `${wt} · ${builds} · ${fmtInterval(settings?.reapRunIntervalHours?.value)}`;
}

// --- the Runs section ------------------------------------------------------------------------

/** "in 3 h 20 min" / "in 12 min" / "due now" — how far away an ISO instant is. */
export function fmtUntil(iso, nowMs = Date.now()) {
  const at = Date.parse(iso ?? '');
  if (!Number.isFinite(at)) return '—';
  const seconds = Math.round((at - nowMs) / 1000);
  if (seconds <= 30) return 'due now';
  const minutes = Math.max(1, Math.round(seconds / 60));
  if (minutes < 60) return `in ${minutes} min`;
  const h = Math.floor(minutes / 60);
  const m = minutes % 60;
  if (h < 48) return m ? `in ${h} h ${m} min` : `in ${h} h`;
  return `in ${Math.round(h / 24)} days`;
}

/** A run's duration: "640 ms" / "3.4 s" / "1m". */
export function fmtRunDuration(ms) {
  if (ms == null) return '—';
  if (ms < 1000) return `${ms} ms`;
  if (ms < 60000) return `${(ms / 1000).toFixed(1).replace(/\.0$/, '')} s`;
  return fmtDuration(Math.round(ms / 1000));
}

const RUN_STATUS = {
  running: ['info', 'running'],
  ok: ['good', 'ok'],
  error: ['critical', 'errors'],
  interrupted: ['warning', 'interrupted'],
};
function runBadge(run) {
  const [tone, label] = RUN_STATUS[run.status] ?? ['neutral', run.status];
  return badge(tone, label);
}

/** The "Next run" line: absolute · relative · passes (or why there is none). */
export function nextRunText(settings, nowMs = Date.now()) {
  if (!settings?.nextRunAt) return 'not scheduled — the reaper runs in the dashboard process only';
  const passes = reapPassesLabel(settings.nextRunPasses ?? []);
  return `${fmtDateTime(settings.nextRunAt)} · ${fmtUntil(settings.nextRunAt, nowMs)}${passes ? ` · ${passes}` : ''}`;
}

/** The "Last run" line: started … · ended … (duration), or started … · still running. */
export function lastRunText(run) {
  if (!run) return 'no run recorded yet';
  const started = `started ${fmtDateTime(run.startedAt)}`;
  if (run.status === 'running') return `${started} · still running`;
  return `${started} · ended ${fmtDateTime(run.endedAt)} (${fmtRunDuration(run.durationMs)})`;
}

function runCard(run) {
  const c = run.counts ?? {};
  const meta = [
    run.status === 'running' ? 'running' : fmtRunDuration(run.durationMs),
    `${fmtBytes(Number(c.bytesFreed ?? 0))} freed`,
    `${Number(c.worktreesYoung ?? 0)} too young`,
  ];
  if (Number(c.buildDirsSkipped ?? 0) > 0) meta.push(`${c.buildDirsSkipped} build dirs kept`);
  if (run.trigger === 'manual') meta.push('manual');
  return el('div', { class: 'card reap-run', 'data-run-id': String(run.id), 'data-status': run.status },
    el('div', { class: 'reap-run-head' },
      runBadge(run),
      el('strong', { class: 'reap-run-passes' }, reapPassesLabel(run.passes ?? run.kind)),
      el('span', { class: 'reap-run-when muted' }, fmtDateTime(run.startedAt))),
    el('p', { class: 'reap-run-notice' }, run.notice ?? reapNoticeText(run)),
    el('p', { class: 'reap-run-meta muted' }, meta.join(' · ')),
    run.errorText ? el('p', { class: 'reap-run-error' }, run.errorText) : null);
}

/**
 * The Runs section's nodes, in order: the "Runs" leaf card, the "Recent runs" heading, the list of
 * run leaf cards (or an empty line). `runsError` (the run log could not be read) shows in the card.
 */
export function runsSection(settings, runs, runsError = null, nowMs = Date.now()) {
  const list = Array.isArray(runs) ? runs : [];
  const last = list[0] ?? null;
  const row = (key, label, ...value) => el('div', { class: 'row reap-runs-row', 'data-row': key },
    el('span', { class: 'reap-runs-label' }, label),
    el('span', { class: 'reap-runs-value' }, ...value));
  const card = subPanel({
    key: 'reap-runs', title: 'Runs', summary: 'every run’s start and end also shows as a notice',
    body: sectionCard('reap-runs',
    el('div', { class: 'rows st-rows' },
      row('next', 'Next run', nextRunText(settings, nowMs)),
      row('last', 'Last run',
        last ? runBadge(last) : null,
        el('span', { class: 'reap-runs-last-when' }, lastRunText(last)),
        last ? el('span', { class: 'reap-runs-last-result' }, last.notice ?? reapNoticeText(last)) : null)),
    runsError ? notice('critical', runsError) : null),
  }).element;
  const heading = el('section', { class: 'st-section reap-runs-recent' },
    el('h3', { class: 'st-section-title' }, 'Recent runs', el('span', { class: 'hint' }, 'newest first')));
  const body = list.length
    ? el('div', { class: 'st-list reap-run-list' }, list.slice(0, RECENT_RUNS).map(runCard))
    : el('p', { class: 'muted reap-run-empty' }, runsError ? 'The run log could not be read.' : 'No reap run recorded yet.');
  return [card, heading, body];
}

function sourceBadge(setting) {
  if (setting.source === 'env') return badge('warning', `env · ${setting.envVar}`);
  if (setting.source === 'config') return badge('info', 'config');
  return badge('neutral', 'default');
}

const GROUPS = [
  {
    id: 'worktrees',
    title: 'Worktrees',
    hint: 'finished sessions’ worktrees and their build dirs',
    rows: [
      { key: 'worktreeReapEnabled', kind: 'toggle', label: 'Reap worktrees automatically',
        help: 'Off: the daemon never removes a finished session’s worktree on its own (`kaarne --reap-worktrees` still can).' },
      { key: 'worktreeReapAfterHours', kind: 'hours', label: 'Reap after (hours)', step: '1',
        help: 'A worktree is reapable once every session that owned it has been finished this long. Whole hours, 24 or more.' },
    ],
  },
  {
    id: 'builds',
    title: 'Builds',
    hint: 'central build dirs under the build root',
    rows: [
      { key: 'buildReapMode', kind: 'mode', label: 'Build reap mode',
        help: 'auto: the daemon evicts the coldest build dirs when the build root is over budget. manual: only the per-row Reap button deletes.' },
      { key: 'buildReapAfterHours', kind: 'hours', label: 'Reap after idle (hours)', step: '1',
        help: 'A build dir written to more recently than this is never deleted by the automatic passes. Whole hours, 24 or more.' },
    ],
  },
  {
    id: 'interval',
    title: 'Run interval',
    hint: 'how often the reaper runs — may be under a day',
    rows: [
      { key: 'reapRunIntervalHours', kind: 'interval', label: 'Run the reaper every (hours)', step: '0.25',
        help: 'Between 0.25 and 168 hours. A save takes effect at once — no restart.' },
    ],
  },
  // quick_chat_scratch_reap_days, on the same route.
  {
    id: 'scratch',
    title: 'Quick-chat scratch',
    hint: 'the scratch folders of sessions launched with no repo',
    rows: [
      { key: 'quickChatScratchReapDays', kind: 'days', label: 'Remove scratch after (days)', step: '1',
        help: 'A scratch folder is removed once every session that used it has been finished this many days. 0 = never. ' +
          'Needs "Reap worktrees automatically" on — the one switch for every unattended reaper. Whole days, 0 to 3650.' },
    ],
  },
];

function controlFor(row, setting) {
  const disabled = setting.readOnly === true;
  if (row.kind === 'toggle') {
    return el('input', { type: 'checkbox', name: row.key, checked: setting.value === true, disabled });
  }
  if (row.kind === 'mode') {
    const options = setting.options ?? ['auto', 'manual'];
    const select = el('select', { name: row.key, disabled },
      options.map((o) => el('option', { value: o, selected: setting.value === o }, o)));
    select.value = setting.value; // after the options exist, so the browser can select it
    return select;
  }
  return el('input', {
    type: 'number', name: row.key, step: row.step,
    min: setting.min != null ? String(setting.min) : null,
    max: setting.max != null ? String(setting.max) : null,
    value: String(setting.value), disabled,
  });
}

function readControl(row, control) {
  if (row.kind === 'toggle') return control.checked === true;
  if (row.kind === 'mode') return control.value;
  return control.value === '' ? null : Number(control.value);
}

export async function renderReaping(container, { onSummary } = {}) {
  let settings;
  // The run log is read alongside; a failure there only costs the Runs section.
  const runsRead = api.get(`${REAP_RUNS_PATH}?limit=${RECENT_RUNS}`, { fresh: true })
    .then((res) => ({ runs: res?.runs ?? [], error: null }))
    .catch((e) => ({ runs: [], error: friendlyMessage(e) }));
  try {
    settings = await api.get(REAP_SETTINGS_PATH, { fresh: true });
  } catch (e) {
    replace(container, notice('critical', friendlyMessage(e)));
    return;
  }
  const runLog = await runsRead;
  onSummary?.(reapSummary(settings));

  const message = el('div', { class: 'reap-message' });
  const controls = {};
  const fields = {};
  const save = el('button', { class: 'btn btn-primary', type: 'submit' }, 'Save');

  // A row the server does not send (an older build) is simply not drawn — nor sent.
  const shown = GROUPS.map((group) => ({ ...group, rows: group.rows.filter((row) => settings[row.key]) })).filter((g) => g.rows.length);
  const groups = shown.map((group) => el('section', { class: 'st-section reap-group', 'data-group': group.id },
    el('h3', { class: 'st-section-title' }, group.title, el('span', { class: 'hint' }, group.hint)),
    el('div', { class: 'rows st-rows' }, group.rows.map((row) => {
      const setting = settings[row.key];
      const control = controlFor(row, setting);
      controls[row.key] = control;
      let help = row.help;
      if (setting.readOnly) help = `Set by the ${setting.envVar} environment variable — read-only here. ${row.help}`;
      else if (row.key === 'worktreeReapAfterHours' && setting.legacyOff) help = `0 = off (saved by an older build). ${row.help}`;
      // The control and its source badge share the field's control column (.st-add: an inline
      // flex row), so a long help line never pushes the badge onto a line of its own.
      const node = field(row.label, el('div', { class: 'st-add reap-control' }, control, sourceBadge(setting)), { help });
      fields[row.key] = node;
      return el('div', { class: 'row reap-setting-row', 'data-setting': row.key }, node);
    }))));

  const editable = shown.flatMap((g) => g.rows).filter((row) => settings[row.key].readOnly !== true);
  if (!editable.length) save.disabled = true;

  const { form } = formSection({
    key: 'reap-schedule', title: 'Schedule', summary: 'nothing is reaped younger than 24 h — the server refuses less',
    save, formClass: 'reap-settings', children: [groups, message],
  });

  form.addEventListener('submit', async (ev) => {
    ev.preventDefault();
    save.disabled = true;
    replace(message);
    for (const node of Object.values(fields)) fieldError(node, null);
    // Sparse: only what changed (an untouched legacy 0 is never re-sent and refused).
    const body = {};
    for (const row of editable) {
      const value = readControl(row, controls[row.key]);
      if (value !== settings[row.key].value) body[row.key] = value;
    }
    try {
      await api.put(REAP_SETTINGS_PATH, body);
      notify('Reaping schedule saved.', { variant: 'success', id: 'settings-save' });
      await renderReaping(container, { onSummary });
    } catch (e) {
      const key = refusedField(e);
      if (key && fields[key]) fieldError(fields[key], friendlyMessage(e));
      else replace(message, notice('critical', friendlyMessage(e)));
      notify(friendlyMessage(e), { variant: 'error' });
      save.disabled = false;
    }
  });

  replace(container,
    el('p', { class: 'field-help' },
      'When the daemon reaps finished work. A value from an environment variable wins over a saved one; ' +
      'the same values are set from the command line with `kaarne --set-session-reap on|off`, `--set-session-reap-hours H`, ' +
      '`--set-build-reap auto|manual`, `--set-build-reap-hours H` and `--set-reap-interval H`.'),
    form,
    ...runsSection(settings, runLog.runs, runLog.error));
}
