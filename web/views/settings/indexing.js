// SPDX-License-Identifier: AGPL-3.0-or-later
// The Settings page's
// Instance-tier "Indexing" panel: the directory indexer's two admin budgets.
//   index_max_depth            — the ceiling an explicit `maxDepth` may not exceed (default 32)
//   index_walk_budget_entries  — directory entries one walk may visit before it stops (default 200000)
// Backed by GET/PUT /api/instance/index-settings (admin-only write). Each row shows its value and
// where it comes from (env / config / default). A value that comes from its environment variable
// is shown read-only with the variable's NAME — the page never copies an env value into config.json.

import { api, friendlyMessage } from '../../api.js';
import { el, replace, notice, badge } from '../../dom.js';
import { field } from '../../ui/form.js';
import { notify } from '../../ui/notices.js'; // UX-NOTICES
import { formSection } from './subPanel.js';

const ROWS = [
  {
    key: 'indexMaxDepth',
    label: 'Max walk depth (index_max_depth)',
    help: 'The ceiling an explicit maxDepth on index(action="directory") may not exceed. Directory levels below the walked path; default 32.',
  },
  {
    key: 'indexWalkBudgetEntries',
    label: 'Walk budget, entries (index_walk_budget_entries)',
    help: 'Directory entries one walk may visit before it stops with a walk_budget_exceeded warning (and skips deletion detection). Default 200000.',
  },
];

function sourceBadge(setting) {
  if (setting.source === 'env') return badge('warning', `env · ${setting.envVar}`);
  if (setting.source === 'config') return badge('info', 'config');
  return badge('neutral', 'default');
}

export async function renderIndexing(container) {
  let settings;
  try {
    settings = await api.get('/api/instance/index-settings');
  } catch (e) {
    replace(container, notice('critical', friendlyMessage(e)));
    return;
  }

  const message = el('div', {});
  const inputs = {};
  const save = el('button', { class: 'btn btn-primary', type: 'submit' }, 'Save');
  const rows = ROWS.map((row) => {
    const setting = settings[row.key];
    const input = el('input', {
      type: 'number', min: String(setting.min), max: String(setting.max), step: '1',
      value: String(setting.value), disabled: setting.readOnly === true, name: row.key,
    });
    inputs[row.key] = input;
    const help = setting.readOnly
      ? `Set by the ${setting.envVar} environment variable — read-only here. ${row.help}`
      : `${row.help} Range ${setting.min}–${setting.max}.`;
    return el('div', { class: 'row index-setting-row', 'data-setting': row.key },
      field(row.label, input, { help }),
      sourceBadge(setting));
  });
  const editable = ROWS.filter((row) => settings[row.key].readOnly !== true);
  if (!editable.length) save.disabled = true;

  // "Indexing budgets" is a header bar (title, hint, Save) above one titleless leaf card of settings rows.
  const { form } = formSection({
    key: 'index-budgets', title: 'Indexing budgets', summary: 'index(action="directory") — an env value wins over a saved one',
    save, formClass: 'index-settings', novalidate: false,
    children: [el('div', { class: 'rows st-rows' }, rows), message],
  });
  form.addEventListener('submit', async (ev) => {
    ev.preventDefault();
    save.disabled = true;
    replace(message);
    try {
      // Sparse: only the fields this page may change (env-sourced ones are read-only).
      const body = {};
      for (const row of editable) body[row.key] = Number(inputs[row.key].value);
      await api.put('/api/instance/index-settings', body);
      notify('Indexing limits saved.', { variant: 'success', id: 'settings-save' }); // UX-NOTICES
      await renderIndexing(container);
    } catch (e) {
      replace(message, notice('critical', friendlyMessage(e)));
      notify(friendlyMessage(e), { variant: 'error' }); // UX-NOTICES
      save.disabled = false;
    }
  });

  replace(container,
    el('p', { class: 'field-help' },
      'Admin limits for index(action="directory"). A value from an environment variable wins over a saved one; ' +
      'the same values are set from the command line with `kaarne --set-index-max-depth N` / `--set-index-walk-budget N`.'),
    form);
}
