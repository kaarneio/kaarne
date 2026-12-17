// SPDX-License-Identifier: AGPL-3.0-or-later
// The
// harness picker the launch form and the roster editor share. Reads the list
// GET /api/harnesses returns ({key, displayName, capabilities[], enabled,
// launchable, isDefault}); never fetches or edits anything itself.
//
// '' is the first choice and means "inherit": the instance default harness
// (launch form: or, with a roster profile selected, that profile's own harness;
// roster editor: the instance default). A harness the instance has not enabled
// (codex_enabled off) or that this build cannot launch stays listed but
// DISABLED, with the reason in its label, so the gate is visible instead of a
// surprise 400. Below the select, every capability token is listed and the
// ones the chosen harness lacks are greyed ("cap-off") -- the picker's
// "grey out unsupported capabilities" half.
//
// The pure half (labels, option shaping, capability rows, effective-harness
// resolution) is exported for web/harnessPicker.test.mjs.

import { el, replace } from '../dom.js';

// Same order as Orchestrator::all_harness_capabilities().
export const CAPABILITY_LABELS = {
  delivery_outcomes: 'Delivery outcomes',
  tool_result_receipts: 'Tool-result receipts',
  protocol_interrupt: 'Protocol interrupt',
  slash_compact: '/compact',
  usage_events: 'Usage events',
  images: 'Images',
  resume: 'Resume',
};

export function capabilityRows(harness) {
  const have = new Set(harness?.capabilities ?? []);
  return Object.entries(CAPABILITY_LABELS).map(([token, label]) => ({ token, label, supported: have.has(token) }));
}

export function harnessName(harnesses, key) {
  const h = (harnesses ?? []).find((x) => x.key === key);
  return h ? (h.displayName || h.key) : key;
}

// The model field is free text, and Codex's
// model PICKER shows display names ("GPT-6-Sol") while the provider takes the
// slug ("gpt-6-sol") -- sending the label was a 400. The server now resolves a
// label to its slug against Codex's model list and refuses an unknown name at
// launch; this is the hint beside the field so the slug is what gets typed.
// '' for any harness that has no such split.
export function modelSlugHint(harnessKey) {
  return harnessKey === 'codex'
    ? "Codex model: use the provider slug (e.g. gpt-6-sol), not the display name. It is checked against Codex's model list at launch; leave the model empty to use the default from ~/.codex/config.toml."
    : '';
}

// Why a harness cannot be chosen right now, or null when it can.
export function harnessUnavailableReason(h) {
  if (h.enabled === false) return 'not enabled on this instance';
  if (h.launchable === false) return 'no session adapter in this build yet';
  return null;
}

// The effective harness a launch/profile resolves to when the picker is left
// on '' -- the profile's own harness (when given and non-empty), else the
// instance default, else claude_code. Mirrors Orchestrator::resolve_harness.
export function effectiveHarnessKey(harnesses, { profileHarness = '' } = {}) {
  if (profileHarness) return profileHarness === 'claude-code' ? 'claude_code' : profileHarness;
  return (harnesses ?? []).find((h) => h.isDefault)?.key ?? 'claude_code';
}

// [{value, label, disabled}] -- '' first, then every registry entry.
export function harnessChoices(harnesses, { inheritLabel = 'Instance default' } = {}) {
  const defaultKey = effectiveHarnessKey(harnesses);
  const choices = [{ value: '', label: `${inheritLabel} (${harnessName(harnesses, defaultKey)})`, disabled: false }];
  for (const h of harnesses ?? []) {
    const reason = harnessUnavailableReason(h);
    choices.push({ value: h.key, label: reason ? `${h.displayName || h.key} — ${reason}` : (h.displayName || h.key), disabled: reason !== null });
  }
  return choices;
}

// harnessPicker(harnesses, {value, inheritLabel, profileHarness, onChange})
// -> {node, select, setProfileHarness(key), read()}. `read()` is the picker's
// explicit choice ('' = inherit; send nothing). `profileHarness` only feeds
// the capability preview while the choice is '' (what inheriting resolves to).
export function harnessPicker(harnesses, { value = '', inheritLabel = 'Instance default', profileHarness = '', onChange = () => {} } = {}) {
  const list = Array.isArray(harnesses) ? harnesses : [];
  let profileKey = profileHarness;
  const select = el('select', { class: 'picker-harness-choice', 'aria-label': 'Harness' },
    harnessChoices(list, { inheritLabel }).map((c) => el('option', { value: c.value, disabled: c.disabled }, c.label)));
  select.value = value;
  const capabilityLine = el('div', { class: 'cap-row' });
  const modelHint = el('div', { class: 'field-help muted' });

  function previewKey() {
    return select.value || effectiveHarnessKey(list, { profileHarness: profileKey });
  }
  function renderCapabilities() {
    const h = list.find((x) => x.key === previewKey());
    replace(modelHint, modelSlugHint(h?.key ?? previewKey()));
    replace(capabilityLine,
      capabilityRows(h).map((row) => el('span', {
        class: row.supported ? 'chip cap-on' : 'chip cap-off muted',
        title: row.supported ? `${harnessName(list, h?.key)} supports ${row.label}` : `${harnessName(list, h?.key)} does not support ${row.label}`,
      }, row.label)));
  }
  select.addEventListener('change', () => { renderCapabilities(); onChange(select.value); });
  renderCapabilities();

  const node = el('div', { class: 'harness-picker' }, select, capabilityLine, modelHint);
  return {
    node,
    select,
    setProfileHarness(key) { profileKey = key || ''; renderCapabilities(); },
    read: () => select.value,
  };
}
