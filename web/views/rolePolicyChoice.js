// SPDX-License-Identifier: AGPL-3.0-or-later
// The dashboard half of "human selection and exact choice visible":
//
//  - the launch picker lists every approved EXECUTION VARIANT of every
//    role POLICY (GET /api/workspaces/:slug/role-policies), as
//    "<policy> · <variant>", with the launch resolver's own availability
//    verdict: an unavailable variant is listed but disabled, its reason in
//    the option text and tooltip -- never silently hidden or swapped for
//    another one (no fallback);
//  - picking one sends {role: <policyKey>, variant: <variantKey>} -- an
//    explicit human choice (selected_by "explicit", which beats a task's
//    preferredVariant);
//  - the board's role badge shows the binding a session actually runs under
//    ("verifier · codex"), with the label and revisions in its tooltip.
//
// Pure functions only (no fetch, no DOM) so node --test can pin them.

// The option text names ONE harness -- the one the variant RUNS on -- and only
// when the key does not already say it ("investigator · codex" on codex needs no tail; "investigator · claude
// (claude_code)" and a mislabeled "investigator · codex (claude_code)" keep it).
const harnessTail = (v) => (v.harness && v.harness !== v.variantKey ? ` (${v.harness})` : '');

// The harness a variant KEY names, when it names one ('claude' is the key the default Claude variant carries).
const KEY_NAMES_HARNESS = { claude: 'claude_code', claude_code: 'claude_code', 'claude-code': 'claude_code', codex: 'codex' };

// A variant whose key names a harness it does not run on (the two rows the old "+ Add variant" cloned from a
// Claude profile): { key, named, runs, text } or null. A key that names no harness, or a variant with no harness
// stated, never mismatches.
export function variantKeyMismatch(variant) {
  const key = String(variant?.variantKey ?? '');
  const named = KEY_NAMES_HARNESS[key];
  const raw = String(variant?.harness ?? '').trim();
  const runs = raw === 'claude-code' ? 'claude_code' : raw;
  if (!named || !runs || named === runs) return null;
  return { key, named, runs, text: `key "${key}" names ${named}, but it runs on ${runs}` };
}

// One option per live variant, grouped in policy order:
// [{ value, policyKey, variantKey, label, harness, available, reason, text, title,
//    model, effort, permissionMode, endpointId, isDefault, gateBearing, permissionCeiling }]
// (the second line is what the launch dialog pre-fills its fields from).
export function variantChoices(policies) {
  const out = [];
  for (const policy of Array.isArray(policies) ? policies : []) {
    for (const v of Array.isArray(policy?.variants) ? policy.variants : []) {
      const reasons = Array.isArray(v.unavailableReasons) ? v.unavailableReasons : [];
      const available = v.available !== false && reasons.length === 0;
      const reason = available ? '' : (reasons[0] || 'unavailable');
      const base = `${v.label || v.variantKey} — ${policy.policyKey} · ${v.variantKey}${harnessTail(v)}${v.isDefault ? ', default' : ''}`;
      out.push({
        value: `${policy.policyKey}/${v.variantKey}`,
        policyKey: policy.policyKey,
        variantKey: v.variantKey,
        label: v.label || '',
        harness: v.harness || '',
        model: v.model || '',
        effort: v.effort || '',
        permissionMode: v.permissionMode || '',
        endpointId: v.endpointId || '',
        isDefault: v.isDefault === true,
        gateBearing: policy.gateBearing === true,
        permissionCeiling: policy.permissionCeiling || '',
        available,
        reason,
        text: available ? base : `${base} — unavailable: ${shorten(reason, 80)}`,
        title: available
          ? `${policy.policyKey} rev ${policy.policyRevision ?? '?'} · ${v.variantKey} rev ${v.variantRevision ?? '?'}${v.model ? ` · model ${v.model}` : ''}`
          : reason,
      });
    }
  }
  return out;
}

// "verifier/codex" -> { role: 'verifier', variant: 'codex' }; anything else -> {}.
export function choiceToLaunchFields(value) {
  if (typeof value !== 'string') return {};
  const slash = value.indexOf('/');
  if (slash <= 0 || slash === value.length - 1) return {};
  return { role: value.slice(0, slash), variant: value.slice(slash + 1) };
}

// The launch dialog's raw fields a picked variant pre-fills (the picker's own
// shape; '' = the variant defines none, so the field stays on its default).
export function choicePrefill(choice) {
  return {
    endpointId: choice?.endpointId || '',
    model: choice?.model || '',
    effort: choice?.effort || '',
    permissionMode: choice?.permissionMode || '',
  };
}

// The raw fields to send ON TOP of role+variant: only those the human changed
// away from the variant's own values, so an untouched pick sends exactly
// role+variant. A gate-bearing policy takes none (the launch route 400s any of
// model/permissionMode/effort/endpointId/credentialId there), and a
// field cleared back to '' is simply not sent (the variant's value applies).
export function launchOverrides(choice, picker) {
  if (!choice || choice.gateBearing) return {};
  const base = choicePrefill(choice);
  const out = {};
  for (const field of ['endpointId', 'model', 'effort', 'permissionMode']) {
    const value = picker?.[field] || '';
    if (value && value !== base[field]) out[field] = value;
  }
  return out;
}

// Why the dialog's model/effort/permission/endpoint fields are read-only for
// this choice ('' = editable).
export function pickerLockReason(choice) {
  return choice?.gateBearing
    ? `Gate-bearing role (${choice.policyKey}): its model, effort, permission mode and endpoint are fixed by the policy and cannot be overridden - pick another variant instead.`
    : '';
}

// The harness-registry key a variant runs on ('claude-code' is the legacy
// spelling of 'claude_code'); '' when the variant names none.
export function variantHarnessKey(choice) {
  const h = String(choice?.harness ?? '').trim();
  return h === 'claude-code' ? 'claude_code' : h;
}

// Everything a role pick adds to the POST body. `value` is the select value:
// "policy/variant" for a roster variant (-> role + variant + changed raw fields),
// a bare profile name for the profile-name fallback (-> role only, as before).
export function roleLaunchFields(value, choice, picker) {
  const fields = choiceToLaunchFields(value);
  if (!fields.role) return { role: value };
  return { role: fields.role, variant: fields.variant, ...launchOverrides(choice, picker) };
}

// The badge text for a session row: its binding ("verifier · codex") when the
// server reported one, else the plain role label (a pre-binding row / mock).
export function bindingBadgeText(row) {
  const pv = typeof row?.policyVariant === 'string' ? row.policyVariant : '';
  const slash = pv.indexOf('/');
  if (slash > 0) return `${pv.slice(0, slash)} · ${pv.slice(slash + 1)}`;
  return row?.role || null;
}

// The tooltip: label, revisions, how it was selected; or why it is refused.
export function bindingTitle(row) {
  const b = row?.binding;
  if (!b) return row?.role ? `Roster role ${row.role}` : '';
  if (b.unresolved) return `Role binding cannot be resolved: ${b.reason || ''}`.trim();
  const parts = [
    `${b.variantLabel || row.role || ''}`.trim(),
    `policy ${b.policyKey} rev ${b.policyRevision}`,
    `variant ${b.variantKey} rev ${b.variantRevision}`,
  ];
  if (b.selectedBy) parts.push(`selected by ${b.selectedBy.replace(/_/g, ' ')}`);
  if (b.legacyAlias) parts.push('legacy alias');
  return parts.filter(Boolean).join(' · ');
}

function shorten(text, max) {
  const s = String(text ?? '');
  return s.length <= max ? s : `${s.slice(0, max - 1)}…`;
}
