// SPDX-License-Identifier: AGPL-3.0-or-later
// The Settings page's "This machine"
// panel: the paths this daemon's machine runs on, READ-ONLY. GET /api/instance/machine (admin only) answers the gate lock
// directory and the build / cache / worktrees roots, each with where it comes from (env / config / default) and the
// NAMES of its environment variable and config.json key. Nothing here is editable from a browser on purpose: moving a
// root moves disk, and changing the gate lock directory while a gate runs breaks its mutual exclusion — the command line
// keeps them (`kaarne --set-root build|cache|worktrees <path>`, KAARNE_GATE_LOCK_DIR / gate_lock_dir).
//
// A "Paths" section — header bar (toggle, title, hint) above one titleless leaf card of rows (label · path · source badge ·
// how to change it; settings/subPanel.js) — and the honest note that the rest of "this machine" is not built yet.

import { api, friendlyMessage } from '../../api.js';
import { el, replace, notice, badge } from '../../dom.js';
import { subPanel, sectionCard } from './subPanel.js';

export const MACHINE_PATH = '/api/instance/machine';
// The storage backend line, read-only, from `kaarne storage check`'s own JSON.
// Only backend, source and error are shown -- never the DSN.
export const STORAGE_PATH = '/api/storage';

export const MACHINE_ROWS = [
  { key: 'gateLockDir', label: 'Gate lock directory',
    how: (r) => `Change with the ${r.envVar} environment variable or config.json "${r.configKey}", with no gate running, then restart.` },
  { key: 'buildRoot', label: 'Build root', how: () => 'Change with `kaarne --set-root build <path>`, then restart.' },
  { key: 'cacheRoot', label: 'Cache root', how: () => 'Change with `kaarne --set-root cache <path>`, then restart.' },
  { key: 'worktreesRoot', label: 'Worktrees root', how: () => 'Change with `kaarne --set-root worktrees <path>`, then restart.' },
];

function sourceBadge(row) {
  if (row.source === 'env') return badge('warning', `env · ${row.envVar}`);
  if (row.source === 'config') return badge('info', 'config');
  return badge('neutral', 'default');
}

/** "4 paths, read-only" — the panel summary for a GET answer. */
export function machineSummary(machine) {
  if (!machine) return 'paths unavailable';
  const n = MACHINE_ROWS.filter((r) => machine[r.key]).length;
  return `${n} path${n === 1 ? '' : 's'}, read-only`;
}

/** The read-only "Storage backend" row: GET /api/storage's backend, where it comes from, and how to change it. */
export function storageRow(storage) {
  return el('div', { class: 'row st-row machine-row', 'data-setting': 'storageBackend' },
    el('span', { class: 'lbl' }, 'Storage backend'),
    el('span', { class: 'ctl' },
      el('code', { class: 'mono machine-path' }, storage.backend),
      sourceBadge({ source: storage.source, envVar: 'KAARNE_STORAGE_BACKEND' }),
      el('span', { class: 'field-help' }, storage.error || 'Change with `kaarne --set-storage <backend>`, then restart.')));
}

export function machineCard(machine, { storage = null } = {}) {
  const rows = MACHINE_ROWS.filter((r) => machine[r.key]).map((r) => {
    const row = machine[r.key];
    return el('div', { class: 'row st-row machine-row', 'data-setting': r.key },
      el('span', { class: 'lbl' }, r.label),
      el('span', { class: 'ctl' },
        el('code', { class: 'mono machine-path' }, row.path),
        sourceBadge(row),
        el('span', { class: 'field-help' }, r.how(row))));
  });
  if (storage?.backend) rows.push(storageRow(storage));
  return subPanel({
    key: 'machine-paths', title: 'Paths', summary: 'read-only — set on this machine, not from a browser',
    body: sectionCard('machine-paths', el('div', { class: 'rows st-rows' }, rows)),
  }).element;
}

export async function renderMachine(container, { onSummary = null } = {}) {
  let machine = null;
  let error = null;
  try {
    machine = await api.get(MACHINE_PATH, { fresh: true });
  } catch (e) {
    error = friendlyMessage(e);
  }
  // The storage line is an extra: when its route is unavailable the paths still render, without it.
  let storage = null;
  if (machine) {
    try {
      storage = await api.get(STORAGE_PATH, { fresh: true });
    } catch {
      storage = null;
    }
  }
  onSummary?.(machineSummary(machine));
  replace(container,
    machine ? machineCard(machine, { storage }) : notice('critical', `This machine: ${error}`),
    el('p', { class: 'muted machine-note' },
      'Runner role, local repo checkout paths and machine-local token entry land here once the runner-as-daemon-role ' +
      'topology exists. An endpoint\'s own token field lives under Instance → Endpoints today.'));
}
