// SPDX-License-Identifier: AGPL-3.0-or-later
// Split out of the old monolithic settings.js.
// Harnesses: the in-code registry (never fake
// CRUD over code — the registry itself stays read-only).
//
// Each entry now
// shows its capability tokens (unsupported ones greyed), and this page hosts
// the two INSTANCE-level knobs that are real settings, not registry edits —
// the default harness a launch uses when nothing names one, and the
// "codex enabled" gate (off by default: a codex launch is refused with
// "codex is not enabled on this instance" until an admin turns it on).
// The Instance tier is admin-only (settings/index.js), and PUT
// /api/instance/harness-settings is admin-gated server-side as well.

import { api, friendlyMessage } from '../../api.js';
import { el, replace, notice, badge } from '../../dom.js';
import { field } from '../../ui/form.js';
import { notify } from '../../ui/notices.js'; // UX-NOTICES
import { formSection } from './subPanel.js';
import { capabilityRows, harnessUnavailableReason } from '../harnessPicker.js';

function harnessNode(h) {
  const reason = harnessUnavailableReason(h);
  // A harness is a leaf card of its own, not a divided row.
  return el('div', { class: 'card harness-row', dataset: { harness: h.key } },
    el('strong', {}, h.displayName || h.key),
    el('span', { class: 'muted' }, ` (${h.key})`),
    h.isDefault ? badge('info', 'instance default') : null,
    reason ? badge('warning', reason) : null,
    el('div', {},
      (h.authModes ?? []).map((mode) => badge(mode.headlessOk ? 'neutral' : 'warning', mode.key + (mode.headlessOk ? '' : ' — no headless')))),
    el('div', { class: 'cap-row' },
      capabilityRows(h).map((row) => el('span', {
        class: row.supported ? 'chip cap-on' : 'chip cap-off muted',
      }, row.label))));
}

export async function renderHarnesses(container) {
  let harnesses;
  let settings;
  try {
    [harnesses, settings] = await Promise.all([
      api.get('/api/harnesses'),
      api.get('/api/instance/harness-settings').catch(() => null),
    ]);
  } catch (e) {
    replace(container, notice('critical', friendlyMessage(e)));
    return;
  }

  const message = el('div', {});
  let settingsForm = null;
  if (settings) {
    const defaultSelect = el('select', {},
      harnesses.map((h) => el('option', { value: h.key, disabled: h.enabled === false }, h.displayName || h.key)));
    defaultSelect.value = settings.defaultHarness;
    const codexCheck = el('input', { type: 'checkbox', checked: !!settings.codexEnabled });
    // instance.codex_tool_receipts, default OFF.
    const receiptsCheck = el('input', { type: 'checkbox', checked: settings.codexToolReceipts === true });
    const saveBtn = el('button', { class: 'btn btn-primary', type: 'submit' }, 'Save');
    // "Instance defaults" is a header bar (title, hint, Save) above one titleless leaf card of settings rows.
    ({ form: settingsForm } = formSection({
      key: 'harness-defaults', title: 'Instance defaults', summary: 'the harness a launch uses when nothing names one · the Codex gate',
      save: saveBtn, formClass: 'harness-settings', novalidate: false,
      children: [el('div', { class: 'rows st-rows' },
        el('div', { class: 'row' }, field('Default harness', defaultSelect, {
          help: 'Used when neither the launch request nor the launching roster profile names a harness.',
        })),
        el('div', { class: 'row' },
          el('label', { class: 'check' }, codexCheck, 'Allow Codex on this instance (off by default; a Codex launch is refused until this is on)'),
          el('p', { class: 'field-help' }, 'The one switch behind every "codex is not enabled" badge on the role cards.')),
        el('div', { class: 'row' },
          el('label', { class: 'check' }, receiptsCheck, 'Codex tool receipts (off by default)'),
          el('p', { class: 'field-help' }, 'For the owner-attended live verification of whether Codex 0.160.0 preserves ' +
            'content and _meta in item/completed. Keep this OFF until that is proven.'))),
      message],
    }));
    settingsForm.addEventListener('submit', async (ev) => {
      ev.preventDefault();
      saveBtn.disabled = true;
      replace(message);
      try {
        // One call carries every field, so enabling codex and defaulting to it works together
        // and a save never resets a field it did not show.
        await api.put('/api/instance/harness-settings', {
          defaultHarness: defaultSelect.value,
          codexEnabled: codexCheck.checked,
          codexToolReceipts: receiptsCheck.checked,
        });
        notify('Harness settings saved.', { variant: 'success', id: 'settings-save' }); // UX-NOTICES
        await renderHarnesses(container);
      } catch (e) {
        replace(message, notice('critical', friendlyMessage(e)));
        notify(friendlyMessage(e), { variant: 'error' }); // UX-NOTICES
        saveBtn.disabled = false;
      }
    });
  }

  // The "Running-session caps" card moved to the Gate & build panel (settings/gateBuild.js).

  replace(container,
    el('p', { class: 'field-help' }, 'The in-code registry kaarne can spawn — read-only (no fake CRUD over code). ' +
      'Capabilities show what each harness can do; the launch form and roster editor grey out what the chosen harness lacks.'),
    harnesses.length ? el('div', { class: 'st-list' }, harnesses.map(harnessNode)) : el('p', { class: 'muted' }, 'No harnesses registered.'),
    settingsForm);
}
