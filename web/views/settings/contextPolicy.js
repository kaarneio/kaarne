// SPDX-License-Identifier: AGPL-3.0-or-later
// The per-profile
// context policy in the Settings roster editor: observer flag, mode
// (off | rotate | compact) and threshold. The daemon acts on it
// (src/kaarne/Mcp/Tools/ContextRotation.hpp): a session running under this
// profile whose context passes the threshold is rotated into a fresh successor
// (after a handoff note) or compacted in place, at a safe point. A new profile
// starts at "off"; the v84 migration turned "rotate" on for the existing leads.
// The user changes either here.
//
// The pure half (labels, payload validation) is exported for
// web/settingsContextPolicy.test.mjs; contextPolicyControls builds the form
// nodes both the edit and the create card use.

import { el } from '../../dom.js';
import { field } from '../../ui/form.js';
import { tokenCountInput } from '../../ui/tokenCountInput.js';
import { TOKEN_HELP } from '../../lib/tokenCount.js';

// How long one run of a lead lasts. Whole numbers, 0 = off; the store's ceilings. A variant row that carries
// the fields comes from a server whose variant route takes them.
export const RUN_CAP_FIELDS = [
  { field: 'runMaxTurns', label: 'run max turns', max: 100000, help: 'Model calls in one run. Past this the lead hands off and sleeps. 0 = off.' },
  { field: 'runMaxMinutes', label: 'run max minutes', max: 43200, help: 'Minutes in one run. Past this the lead hands off and sleeps. 0 = off.' },
  { field: 'runMaxTokensW', label: 'run max tokens (weighted)', max: 1000000000000, help: 'Weighted tokens in one run: input + 2 x cache create + 0.1 x cache read + 5 x output. 0 = off.' },
  { field: 'idleSleepMinutes', label: 'idle sleep minutes', max: 43200, help: 'A lead with no turn and no wait for this long hands off and sleeps. 0 = never.' },
];

export const CONTEXT_MODES = [
  { value: 'off', label: 'Off — never rotate or compact' },
  { value: 'rotate', label: 'Rotate — ask for a handoff note, then continue in a fresh session' },
  { value: 'compact', label: 'Compact — /compact in place; rotate if still over the threshold' },
];

// The store's own accepted range (AgentProfileStore.hpp).
export const MIN_CONTEXT_THRESHOLD = 20000;
export const MAX_CONTEXT_THRESHOLD = 2000000;
export const DEFAULT_CONTEXT_THRESHOLD = 300000;

// A profile's policy as one short chip label, or null when it is off.
export function contextPolicyLabel(profile) {
  const mode = profile?.contextMode ?? 'off';
  if (mode === 'off') return null;
  const threshold = Number.isFinite(profile?.contextThresholdTokens) ? profile.contextThresholdTokens : DEFAULT_CONTEXT_THRESHOLD;
  const k = Math.round(threshold / 1000);
  const when = profile?.contextObserver ? 'at any rest point' : 'at task boundaries';
  return `${mode === 'compact' ? 'Compacts' : 'Rotates'} over ${k}K tokens, ${when}`;
}

// Form values -> the API body fields. Throws an Error with a user-facing
// message for an unknown mode or a threshold outside the store's range, so
// the form can show it next to the field instead of a server 400.
export function contextPolicyPayload({ observer, mode, thresholdTokens }) {
  if (!CONTEXT_MODES.some((m) => m.value === mode)) {
    throw new Error(`Unknown context mode "${mode}".`);
  }
  const threshold = Number(thresholdTokens);
  if (!Number.isInteger(threshold) || threshold < MIN_CONTEXT_THRESHOLD || threshold > MAX_CONTEXT_THRESHOLD) {
    throw new Error(`The context threshold must be a whole number of tokens between ${MIN_CONTEXT_THRESHOLD} and ${MAX_CONTEXT_THRESHOLD}.`);
  }
  return { contextObserver: observer === true, contextMode: mode, contextThresholdTokens: threshold };
}

// The three controls, prefilled from `profile` (null = a new profile).
// Returns { nodes, read } — `read()` is contextPolicyPayload over the
// current values (it throws on a bad threshold).
export function contextPolicyControls(profile) {
  const observerCheck = el('input', { type: 'checkbox', checked: profile?.contextObserver === true });
  const modeSelect = el('select', {}, CONTEXT_MODES.map((m) => el('option', { value: m.value }, m.label)));
  modeSelect.value = profile?.contextMode ?? 'off';
  // 300K / 1.5M shorthand; the payload stays the integer.
  const threshold = tokenCountInput({
    label: 'Context threshold (tokens)',
    value: Number.isFinite(profile?.contextThresholdTokens) ? profile.contextThresholdTokens : DEFAULT_CONTEXT_THRESHOLD,
    min: MIN_CONTEXT_THRESHOLD,
    max: MAX_CONTEXT_THRESHOLD,
    allowBlank: false,
    dataKey: 'contextThresholdTokens',
    ariaLabel: 'Context threshold (tokens)',
    help: `Measured as the model context of the latest turn (the board's contextTokens). ${TOKEN_HELP}`,
  });
  const thresholdInput = threshold.input;
  const thresholdField = threshold.node;
  const nodes = [
    el('label', { class: 'check' }, observerCheck,
      'Observer role (a lead that mostly watches the board: context rotation/compaction may act whenever it is at rest, ' +
      'including while it waits; without this, only at a task boundary)'),
    el('div', { class: 'form-row' },
      field('Context policy', modeSelect),
      thresholdField),
  ];
  return {
    nodes,
    observerCheck,
    modeSelect,
    thresholdInput,
    thresholdField,
    read: () => {
      const t = threshold.read();
      if (!t.ok) {
        throw new Error(`The context threshold must be a whole number of tokens between ${MIN_CONTEXT_THRESHOLD} and ${MAX_CONTEXT_THRESHOLD}. (${t.message})`);
      }
      return contextPolicyPayload({ observer: observerCheck.checked, mode: modeSelect.value, thresholdTokens: t.value });
    },
  };
}
