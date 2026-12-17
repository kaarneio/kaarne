// SPDX-License-Identifier: AGPL-3.0-or-later
// The Settings page's Instance-tier "Storage" panel: the database
// backup card. Backup is optional: the dashboard sets the backup copies count and the backup delay (a timer, how many
// are kept etc.), while a real server may have its own cron jobs start the backups to an external
// location. So: a timer copy (SQLite only, built in), a backup command both drivers can run, how many copies stay.
//
// Two leaf cards, siblings (the Reaping card's shape):
//   Storage backup (form) — Schedule (enabled · intervalMinutes) · Retention (keep · dir) · Gate (quietWhileGate) ·
//                           Command (command, admin only). A save sends only what changed; the SERVER judges every value
//                           and its refusal lands inline under the field it names (400 / 409 carry `field`).
//   Backups (status)      — the built-in copy, the next timer run, running / queued, copies on disk, the last backup's
//                           result, its command's exit code and output tail (admin only), and "Back up now".
// Backed by GET /api/storage/backup (any signed-in principal), PUT (admin + loopback, sparse) and POST …/run (admin +
// loopback). A non-admin sees both cards read-only: settings.command.hidden is the server's own "not an admin" answer.
// An env-sourced value is read-only with the variable's NAME as a badge, as on the Reaping card.
//
// Above the form, a read-only "Storage" summary (no inputs) from GET /api/storage:
// backend, where it lives (a local file for SQLite; host:port / database for PostgreSQL), the password's env var NAME,
// the schema version and the last backup. The server's redaction rides along: a non-admin gets no path and a fixed error
// sentence; no DSN credentials ever reach the wire, only host/port/database and the variable NAME.

import { api, friendlyMessage } from '../../api.js';
import { el, replace, notice, badge, fmtDateTime, fmtBytes } from '../../dom.js';
import { field, fieldError } from '../../ui/form.js';
import { notify } from '../../ui/notices.js';
import { fmtRunDuration, fmtUntil } from './reaping.js';
import { STORAGE_PATH } from './machine.js';
import { formSection, subPanel, sectionCard } from './subPanel.js';

export const STORAGE_BACKUP_PATH = '/api/storage/backup';
export const STORAGE_BACKUP_RUN_PATH = '/api/storage/backup/run';
// How often the status card re-reads GET while a copy runs or waits. Only the status card is redrawn: the form
// keeps whatever the person is typing.
export const BACKUP_POLL_MS = 5000;

const BACKEND_LABELS = { sqlite: 'SQLite', postgres: 'PostgreSQL' };
const BUILTIN_KIND = { 'sqlite-online-copy': 'online copy of the database file, one pass', none: 'none' };
const BUILTIN_RESULT = { copied: 'built-in copy', external: 'backup command', failed: 'failed', stopped: 'stopped at shutdown' };

export function backendLabel(backend) {
  return BACKEND_LABELS[backend] ?? String(backend ?? 'unknown');
}

/** "every 1 h" / "every 60 min" / "every 1440 min" -> hours when whole: the interval in the panel summary. */
export function fmtMinutes(minutes) {
  const m = Number(minutes);
  if (!Number.isFinite(m)) return '—';
  if (m >= 60 && m % 60 === 0) return `every ${m / 60} h`;
  return `every ${m} min`;
}

/** The panel's one-line summary from a GET answer: "SQLite · every 1 h · keep 3". */
export function backupSummary(status) {
  const s = status?.settings;
  if (!s) return 'backup settings unavailable';
  const timer = s.enabled?.value === true ? fmtMinutes(s.intervalMinutes?.value) : 'timer off';
  const keep = s.keep?.value === 0 ? 'keep all' : `keep ${s.keep?.value ?? '?'}`;
  return `${backendLabel(status.backend)} · ${timer} · ${keep}`;
}

/** The command's outcome in one line, or null when no command was involved. */
export function commandText(c) {
  if (!c) return null;
  if (c.error) return `error: ${c.error}`;
  if (c.stopped) return 'stopped at shutdown';
  if (c.timedOut) return `timed out after ${fmtRunDuration(c.durationMs)}`;
  if (!c.ran) return 'not run';
  return `exit ${c.exitCode ?? '—'} · ${fmtRunDuration(c.durationMs)}`;
}

/** A word from the server, or a plain "unknown" when it is absent: never the text "null" or "undefined". */
export function word(v, fallback = 'unknown') {
  return v == null || v === '' ? fallback : String(v);
}

/** The newest copy's path as the card shows it. A non-admin gets path null (the API redacts it): say so, do not print it. */
export function copyPathText(path, redacted = false) {
  if (path) return path;
  return redacted ? 'copy (path hidden)' : 'copy (path unknown)';
}

/** The last backup's facts as [label, text] pairs (the output tail is drawn apart, admin only). */
export function lastResultRows(last, redacted = false) {
  if (!last) return [['Result', 'no backup has run in this server process yet']];
  const rows = [
    ['Result', `${last.ok ? 'ok' : 'failed'} · ${BUILTIN_RESULT[last.builtin] ?? word(last.builtin)} · ${word(last.trigger)}`],
    ['When', `${fmtDateTime(last.startedAt)} · ${fmtRunDuration(last.durationMs)}`],
  ];
  if (last.path) rows.push(['Copy', `${last.path} · ${fmtBytes(last.bytes)}`]);
  else if (redacted && last.builtin === 'copied') {
    rows.push(['Copy', `path hidden (an administrator can see it)${last.bytes ? ` · ${fmtBytes(last.bytes)}` : ''}`]);
  }
  rows.push(['Integrity', last.integrity ?? 'not-run']);
  if (last.pruned > 0) rows.push(['Pruned', `${last.pruned} older cop${last.pruned === 1 ? 'y' : 'ies'} deleted`]);
  if (last.restarts > 0) {
    const deferred = last.deferredMs > 0 ? ` · deferred ${fmtRunDuration(last.deferredMs)} while a gate ran` : '';
    rows.push(['Restarts', `${last.restarts} (the copy began again ${last.restarts === 1 ? 'once' : `${last.restarts} times`} as the database changed)${deferred}`]);
  }
  if (last.error) rows.push(['Error', last.error]);
  const command = commandText(last.command);
  if (command) rows.push(['Command', command]);
  return rows;
}

/** A busy service: a copy is running (not merely waiting for the gate lock, which Back up now pre-empts) or one is queued.
 *  Drives the button and the busy mark. */
export function isBackupBusy(status) {
  const svc = status?.service;
  return (svc?.running === true && svc?.waitingForGate !== true) || svc?.queued === true;
}

/** The "Next timer run" line. The server gives nextRunAt null in three different situations, so the line says which:
 *  the timer is off; a copy is running or queued (the next run waits for it, and a gate wait is named as such); or
 *  the timer is on, nothing runs or waits, and no timer is scheduled in this server process (the one real gap). */
export function nextRunText(status) {
  const svc = status?.service ?? {};
  if (svc.nextRunAt) return `${fmtDateTime(svc.nextRunAt)} · ${fmtUntil(svc.nextRunAt)}`;
  if (status?.settings?.enabled?.value !== true) return 'off';
  if (svc.waitingForGate === true) return 'deferred · waiting for the gate lock';
  if (svc.running === true || svc.queued === true) return 'after the copy in progress';
  return 'not scheduled in this process';
}

/** Something the poll should keep re-reading: a copy running, a timer run waiting for the gate lock, or one queued. */
export function isBackupPolling(status) {
  return status?.service?.running === true || status?.service?.queued === true;
}

// Each setting's row: its key, control kind and label. Server bounds come from the GET answer (min / max / maxLength).
const GROUPS = [
  {
    id: 'schedule',
    title: 'Schedule',
    hint: 'when a timer copy runs',
    rows: [
      { key: 'enabled', kind: 'toggle', label: 'Back up on a timer',
        help: 'Off: no timer copies. Back up now still works.' },
      { key: 'intervalMinutes', kind: 'number', label: 'Every (minutes)', step: '1',
        help: 'Between 1 and 10080 minutes (a week). A save re-arms the timer at once.' },
    ],
  },
  {
    id: 'retention',
    title: 'Retention',
    hint: 'how many copies stay on disk',
    rows: [
      { key: 'keep', kind: 'number', label: 'Copies kept', step: '1',
        help: 'The newest copies stay. Older ones are deleted only after a new copy passes its integrity check. 0 = keep all.' },
      { key: 'dir', kind: 'text', label: 'Folder',
        help: 'Where the copies are written. Clear it to use the default folder.' },
    ],
  },
  {
    id: 'gate',
    title: 'Gate',
    hint: 'the build gate and the copy',
    rows: [
      { key: 'quietWhileGate', kind: 'toggle', label: 'Wait while a gate runs',
        help: 'A timer copy never starts while the gate lock is held, because a copy stalls gate runs. The wait is capped. Back up now never waits.' },
    ],
  },
  {
    id: 'command',
    title: 'Command',
    hint: 'your own backup, e.g. a copy to another disk or a server',
    adminOnly: true,
    rows: [
      { key: 'command', kind: 'text', label: 'Backup command',
        help: 'Run on each timer tick and by Back up now. It gets KAARNE_BACKUP_FILE (the copy, when there is one), KAARNE_BACKUP_DIR, KAARNE_BACKUP_BACKEND and KAARNE_BACKUP_TRIGGER. Its exit code and output tail are recorded. Clear it to remove.' },
    ],
  },
];

function sourceBadge(setting) {
  if (setting.source === 'env') return badge('warning', `env · ${setting.envVar}`);
  if (setting.source === 'config') return badge('info', 'config');
  return badge('neutral', 'default');
}

function controlFor(row, setting, editable) {
  const disabled = !editable || setting.readOnly === true;
  const value = setting.value == null ? '' : String(setting.value);
  if (row.kind === 'toggle') {
    return el('input', { type: 'checkbox', name: row.key, checked: setting.value === true, disabled });
  }
  if (row.kind === 'number') {
    return el('input', {
      type: 'number', name: row.key, step: row.step,
      min: setting.min != null ? String(setting.min) : null,
      max: setting.max != null ? String(setting.max) : null,
      value, disabled,
    });
  }
  // A value the server withheld from a non-admin (dir.hidden) is an empty box that says so, never a "null" string.
  return el('input', {
    type: 'text', name: row.key, value, disabled, spellcheck: 'false', maxLength: setting.maxLength ?? null,
    placeholder: setting.hidden === true ? 'hidden from non-admins' : null,
  });
}

function readControl(row, control) {
  if (row.kind === 'toggle') return control.checked === true;
  if (row.kind === 'number') return control.value === '' ? null : Number(control.value);
  return control.value; // text: "" is sent as-is (dir "" / command "" restore the default / clear)
}

function helpFor(row, setting) {
  if (setting.readOnly) return `Set by the ${setting.envVar} environment variable — read-only here. ${row.help}`;
  if (setting.hidden === true) return `${row.label} is hidden from non-admins: an administrator sees it here. ${row.help}`;
  if (row.key === 'dir' && setting.default) return `${row.help} Default: ${setting.default}`;
  return row.help;
}

function backupForm(container, status, opts) {
  const s = status.settings;
  const isAdmin = s.command?.hidden !== true;
  const message = el('div', { class: 'storage-backup-message' });
  const controls = {};
  const fields = {};
  const editableRows = [];
  const save = el('button', { class: 'btn btn-primary', type: 'submit' }, 'Save');

  const groups = GROUPS
    .filter((group) => !group.adminOnly || isAdmin)
    .map((group) => ({ ...group, rows: group.rows.filter((row) => s[row.key]) }))
    .filter((group) => group.rows.length)
    .map((group) => el('section', { class: 'st-section storage-backup-group', 'data-group': group.id },
      el('h3', { class: 'st-section-title' }, group.title, el('span', { class: 'hint' }, group.hint)),
      el('div', { class: 'rows st-rows' }, group.rows.map((row) => {
        const setting = s[row.key];
        const editable = isAdmin && setting.readOnly !== true;
        if (editable) editableRows.push(row);
        const control = controlFor(row, setting, isAdmin);
        controls[row.key] = control;
        const node = field(row.label,
          el('div', { class: 'st-add storage-backup-control' }, control, sourceBadge(setting)),
          { help: helpFor(row, setting) });
        fields[row.key] = node;
        return el('div', { class: 'row storage-backup-setting-row', 'data-setting': row.key }, node);
      }))));

  if (!editableRows.length) save.disabled = true;

  const { form } = formSection({
    key: 'storage-backup-settings', title: 'Backup settings', summary: 'the server refuses a value it cannot use and says why',
    save: isAdmin ? save : null, formClass: 'storage-backup-settings', children: [groups, message],
  });

  form.addEventListener('submit', async (ev) => {
    ev.preventDefault();
    save.disabled = true;
    replace(message);
    for (const node of Object.values(fields)) fieldError(node, null);
    // Sparse: only what changed since the answer this form was drawn from.
    const body = {};
    for (const row of editableRows) {
      const value = readControl(row, controls[row.key]);
      if (value !== s[row.key].value) body[row.key] = value;
    }
    if (!Object.keys(body).length) {
      save.disabled = false;
      return;
    }
    try {
      const next = await api.put(STORAGE_BACKUP_PATH, body);
      notify('Backup settings saved.', { variant: 'success', id: 'settings-save' });
      opts.onSummary?.(backupSummary(next));
      renderBackupPanels(container, next, opts);
    } catch (e) {
      // A refusal names its field (400 bad value, 409 env_managed); anything else lands in the card's message line.
      if (e?.field && fields[e.field]) fieldError(fields[e.field], friendlyMessage(e));
      else replace(message, notice('critical', friendlyMessage(e)));
      notify(friendlyMessage(e), { variant: 'error' });
      save.disabled = false;
    }
  });
  return form;
}

/** "host:port / database" from GET /api/storage's `connection` ("not configured" when the DSN carries none of it). */
export function connectionText(connection) {
  const c = connection ?? {};
  if (!c.dsn_set && !c.host) return 'not configured';
  const hostPort = c.host ? `${c.host}${c.port ? `:${c.port}` : ''}` : 'host unknown';
  return c.database ? `${hostPort} / ${c.database}` : hostPort;
}

/** The newest backup as one line: the last run's result and time, else the newest copy on disk, else a plain "none yet". */
export function lastBackupText(backup) {
  const last = backup?.lastResult;
  if (last) return `${last.ok ? 'ok' : 'failed'} · ${fmtDateTime(last.startedAt)}`;
  const created = backup?.copies?.newest?.createdAt;
  if (created) return `newest copy · ${fmtDateTime(created)}`;
  return 'none yet';
}

/** The read-only summary as [key, label, text] rows from GET /api/storage (`storage`) and GET /api/storage/backup (`backup`).
 *  SQLite is a local file (no host); PostgreSQL shows host:port / database and the NAME of the password's variable. */
export function storageSummaryRows(storage, backup) {
  const s = storage ?? {};
  const rows = [['backend', 'Backend', `${backendLabel(s.backend)}${s.source ? ` · ${s.source}` : ''}`]];
  if (s.connection) {
    rows.push(['host', 'Host', connectionText(s.connection)]);
    if (s.connection.schema) rows.push(['schema', 'Schema', s.connection.schema]);
    rows.push(['password', 'Password', `from the ${word(s.connection.password_env)} environment variable (the value is never shown)`]);
  } else if (s.backend === 'sqlite' || s.path !== undefined) {
    rows.push(['file', 'Database file', s.path ? s.path : (s.redacted === true ? 'local file (path hidden)' : 'local file')]);
  }
  const version = s.schema_version;
  rows.push(['schema-version', 'Schema version', version == null ? 'unknown' : (version === 0 ? '0 (database not created yet)' : String(version))]);
  if (s.reachable != null) {
    rows.push(['status', 'Status', s.reachable ? `reachable · ${s.writable ? 'writable' : 'read-only'}` : 'not reachable']);
  }
  rows.push(['last-backup', 'Last backup', lastBackupText(backup)]);
  return rows;
}

function storageSummaryCard(storage, backup, error) {
  const rows = error
    ? [['last-backup', 'Last backup', lastBackupText(backup)]]
    : storageSummaryRows(storage, backup);
  const card = sectionCard('storage-summary',
    error ? notice('critical', error) : null,
    el('div', { class: 'rows st-rows' }, rows.map(([key, label, text]) => statusRow(`summary-${key}`, label, text))),
    !error && storage?.error ? notice('critical', storage.error) : null);
  card.setAttribute('data-redacted', storage?.redacted === true ? 'true' : 'false');
  return subPanel({
    key: 'storage-summary', title: 'Database', summary: error ? 'summary unavailable' : backendLabel(storage?.backend), body: card,
  }).element;
}

function statusRow(key, label, ...value) {
  return el('div', { class: 'row storage-backup-row', 'data-row': key },
    el('span', { class: 'storage-backup-label' }, label),
    el('span', { class: 'storage-backup-value' }, ...value));
}

function statusCard(status, opts) {
  const s = status.settings;
  const svc = status.service ?? {};
  const last = status.lastResult ?? null;
  const copies = status.copies ?? { count: 0, newest: null };
  const isAdmin = s.command?.hidden !== true;
  const busy = isBackupBusy(status);
  const message = el('div', { class: 'storage-backup-run-message' });
  const run = el('button', {
    class: 'btn btn-small', type: 'button', 'data-action': 'run',
    disabled: !isAdmin || status.canRunNow !== true || busy,
  }, 'Back up now');
  run.addEventListener('click', async () => {
    run.disabled = true;
    replace(message);
    try {
      const next = await api.post(STORAGE_BACKUP_RUN_PATH);
      notify('Backup started.', { variant: 'success', id: 'storage-backup-run' });
      paintStatus(opts.host, next, opts);
    } catch (e) {
      replace(message, notice('critical', friendlyMessage(e)));
      // 409 backup_in_progress: a copy is already running — show its state rather than a bare refusal.
      if (e?.code === 'backup_in_progress') {
        try { paintStatus(opts.host, await api.get(STORAGE_BACKUP_PATH, { fresh: true }), opts); } catch { /* keep the message */ }
      } else {
        run.disabled = false;
      }
    }
  });

  const builtin = status.builtin ?? { supported: false, kind: 'none', message: null };
  const nextRun = nextRunText(status);
  const now = svc.running
    ? `${svc.waitingForGate ? 'waiting for gate lock' : 'running'} · ${svc.runningTrigger ?? 'timer'}${svc.queued ? ' · one more queued' : ''}`
    : (svc.queued ? 'queued' : 'idle');
  const redacted = status.redacted === true;
  const newest = copies.newest
    ? `newest ${copyPathText(copies.newest.path, redacted)} · ${fmtBytes(copies.newest.bytes)}${copies.newest.createdAt ? ` · ${fmtDateTime(copies.newest.createdAt)}` : ''}`
    : (copies.count > 0 ? 'newest not available' : 'none yet');
  const tail = isAdmin ? last?.command?.outputTail : null;

  const card = sectionCard('storage-backup-status',
    el('div', { class: 'rows st-rows' },
      statusRow('builtin', 'Built-in copy', builtin.supported ? (BUILTIN_KIND[builtin.kind] ?? word(builtin.kind)) : 'none — see the note above'),
      statusRow('timer', 'Next timer run', nextRun),
      statusRow('now', 'Now', now),
      statusRow('copies', 'Copies on disk', `${copies.count ?? 0} · ${newest}`),
      ...lastResultRows(last, redacted).map(([label, text]) => statusRow(`last-${label.toLowerCase()}`, label === 'Result' ? 'Last backup' : label, text))),
    tail ? el('pre', { class: 'storage-backup-output mono', 'data-row': 'output' }, tail) : null,
    message);
  card.setAttribute('data-busy', busy ? 'true' : 'false');
  return subPanel({
    key: 'storage-backups', title: 'Backups', summary: backendLabel(status.backend), actions: isAdmin ? run : null, body: card,
  }).element;
}

function paintStatus(host, status, opts) {
  replace(host, statusCard(status, { ...opts, host }));
  // The summary's "Last backup" follows every status answer (a finished run, a poll), not just the first read.
  if (opts.summaryHost) replace(opts.summaryHost, storageSummaryCard(opts.storage, status, opts.storageError));
  if (isBackupPolling(status)) schedulePoll(host, opts);
}

// Re-reads GET while a copy runs, waits for the gate lock or is queued; stops by itself when the panel has been drawn away.
function schedulePoll(host, opts) {
  setTimeout(async () => {
    if (!host.isConnected) return;
    let next;
    try {
      next = await api.get(STORAGE_BACKUP_PATH, { fresh: true });
    } catch {
      return;
    }
    paintStatus(host, next, opts);
  }, opts.pollMs ?? BACKUP_POLL_MS);
}

/** Draws the summary and both cards for one GET (or PUT / run) answer into `container`. `opts.storage` is GET /api/storage's
 *  answer (or `opts.storageError` its failure text); with neither the summary is left out. Exported for the tests. */
export function renderBackupPanels(container, status, opts = {}) {
  const host = el('div', { class: 'storage-backup-status-host' });
  const hasSummary = opts.storage != null || opts.storageError != null;
  const summaryHost = hasSummary ? el('div', { class: 'storage-summary-host' }) : null;
  replace(container,
    el('p', { class: 'field-help' },
      'Copies of the database, kept in a folder. A value from an environment variable wins over a saved one. ' +
      'SQLite copies itself; PostgreSQL has no built-in copy, so use your server’s own backup or the command below.'),
    status.builtin?.supported === false && status.builtin.message ? notice('info', status.builtin.message) : null,
    status.redacted === true
      ? notice('info', 'Paths and error details are hidden from non-admins; an administrator sees them here.')
      : null,
    summaryHost,
    backupForm(container, status, opts),
    host);
  paintStatus(host, status, { ...opts, container, summaryHost });
}

/** The Settings panel's body: GET /api/storage/backup and GET /api/storage, then the summary and both cards. A failed backup
 *  read is the card's own error; a failed /api/storage read only leaves the summary saying so. */
export async function renderStorageBackup(container, { onSummary = null, pollMs = BACKUP_POLL_MS } = {}) {
  replace(container, el('p', { class: 'field-help storage-loading', 'aria-busy': 'true' }, 'Loading storage…'));
  let status;
  let storage = null;
  let storageError = null;
  try {
    [status, storage] = await Promise.all([
      api.get(STORAGE_BACKUP_PATH, { fresh: true }),
      api.get(STORAGE_PATH, { fresh: true }).catch((e) => { storageError = friendlyMessage(e); return null; }),
    ]);
  } catch (e) {
    replace(container, notice('critical', friendlyMessage(e)));
    return;
  }
  onSummary?.(backupSummary(status));
  renderBackupPanels(container, status, { onSummary, pollMs, storage, storageError });
}
