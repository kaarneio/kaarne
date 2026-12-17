// SPDX-License-Identifier: AGPL-3.0-or-later
// The controls for role POLICIES and their execution
// VARIANTS in the Settings roster editor. The server side already exists:
//
//   GET  /api/workspaces/:slug/role-policies            -> [policy]
//   POST /api/workspaces/:slug/role-policies/:key/actions   (ADMIN ONLY), one per call:
//     {action:"enable"|"disable", variant}        enable re-checks protection parity
//     {action:"set-default", variant}             the workspace default variant
//     {action:"set-ceiling", ceiling}             read_only|ask|accept_edits|unrestricted
//     {action:"apply-to-running"}                 re-pin running sessions -> {ok, sessionsMoved, policyRevision}
//     {action:"attach", label, variantKey}        fold a roster entry in as a (disabled) variant
//     {action:"share", role}                      that role (a policy key or display name) takes THIS policy's group
//     {action:"unshare"[, role]}                  the role owns its copy again
//   every action but apply-to-running answers {ok:true, policies:[...]} (the fresh
//   roster); a refusal is 409 {error:{code:"conflict", message:<server text>}}.
//
// The role card per the template
// (the roles mock-up, 1400 px dark, headers b) — READ-ONLY AT REST: ceiling, capabilities,
// max delegation depth, rules and variants are text / chips / badges; ONE Edit per card (and one per variant row)
// opens the card (the row) in place with Save / Cancel, and NOTHING posts until Save (Apply to running is an
// action, not a field). Sharing is reversed into INHERIT: the inheriting role picks "Inherit policy from…"
// (= POST share to the SOURCE role's key naming this role — the share route is not direction-bound) and then its
// policy fields are read-only with the chip "inherits <role>'s policy · rev N"; "Own policy" detaches it (= a bare
// unshare to its own key); the source's card shows "shared with <role>" as a chip only.
//
// The P fields (capabilities, depth, rules) and the V fields (harness, model, effort, permission, endpoint,
// instructions) are stored on the roster entries (agent profiles) and mirrored server-side into the policy / variant
// revisions (RolePolicyStore update_agent_profile, which also reaches a share group) — so Save writes the P fields
// with PATCH /agent-profiles/:id.
//
// The variant has its own routes now, with the harness an explicit,
// required field --
//   POST  /api/workspaces/:slug/role-policies/:key/variants        {variantKey, harness, model?, effort?, copyFrom?}
//   PATCH /api/workspaces/:slug/role-policies/:key/variants/:vkey  {harness?, model?, effort?, permissionMode?, endpointId?}
// so "+ Add variant" is ONE request (no name box: the server derives "<Role> · <key>", the variant arrives disabled)
// and the variant Edit form changes the harness, model, effort, permission and endpoint through the PATCH (the key
// is read-only). The legacy path (POST /agent-profiles + attach) stays for a host with no `variantApi` and for the
// "attach a roster entry" mode. A variant whose key names a harness it does not run on shows a warning chip.
//
// A refusal is shown VERBATIM from the server next to the role it concerns and the card redraws from the truth
// (the UI never invents or paraphrases the reason, and never enables anything on its own).
//
// A collapsible, READ-ONLY "History" child
// card in the role card. Collapsed = one header row (the template's chevron BUTTON, aria-expanded); expanded = the
// policy's revisions newest first (rev · author · date · current / in use chips); a click on one shows its diff against
// the CURRENT revision (the plan-44 renderer, render/diff.js, over the two raw texts + the server's field diffs). The
// "rev N" chip of the Policy label opens it. There is no restore button and no write route -- the card only reads:
//   GET /api/workspaces/:slug/roles/:key/revisions                     list (oldest first; the card reverses)
//   GET /api/workspaces/:slug/roles/:key/revisions/:n                  one revision, raw
//   GET /api/workspaces/:slug/roles/:key/revisions/:a/diff/:b          unified text diff + field diffs
//
// The "System prompt append" editor gets the macro
// PICKER (insert `{{name}}` at the cursor, grouped by scope I/S/O/P, the prompt-only ones disabled here), the INLINE LINT (the
// engine's own lint through POST /api/prompt-macros/lint, underlined as you type) and, on a refused Save, the refusal as a list;
// and a collapsible "Preview resolved" child card (the same chevron BUTTON as History) that shows what the Kaarne-delivered text
// of a launch comes to per part -- raw -> expanded bytes, the macros used / unavailable -- for a dry run (optional origin task,
// worktree mode) or a stored session (GET .../launch-payload). components/macroPicker.js holds the pieces.
//
// No fetch in here: the caller injects `act(policyKey, payload)` (POST), `profileApi`, `historyApi`, `macroApi` and `previewApi`
// so node --test can drive it. Server data is untrusted -- everything goes through el().

import { el, replace, notice, badge } from '../../dom.js';
import { variantPick, variantChipSpecs } from './variantPick.js'; // The one variant control
import { PERMISSION_MODES, effortOptionsFor, advertisedCodexEfforts } from '../providerPicker.js';
import { harnessUnavailableReason, harnessName } from '../harnessPicker.js';
import { variantKeyMismatch } from '../rolePolicyChoice.js';
import { pref } from '../../ui/prefs.js';
import { notify } from '../../ui/notices.js'; // UX-NOTICES
import { endpointLabel, AMBIENT_ENDPOINT_LABEL } from '../../ui/endpointLabel.js'; // An endpoint is its label, never its hash
import { endpointBadge } from './endpoints.js';
import { tokenCountInput } from '../../ui/tokenCountInput.js';
import { TOKEN_HELP } from '../../lib/tokenCount.js';
import { CONTEXT_MODES, DEFAULT_CONTEXT_THRESHOLD, MIN_CONTEXT_THRESHOLD, MAX_CONTEXT_THRESHOLD, RUN_CAP_FIELDS } from './contextPolicy.js';
import { macroEditor, refusalItems, previewBody, previewQuery } from '../../components/macroPicker.js';
import { renderDiff } from '../../render/diff.js'; // the line-diff renderer -- the History card reuses it, no second one

// The four ceiling classes, in the order the server lists them.
export const CEILINGS = [
  { value: 'read_only', label: 'read_only — no writes' },
  { value: 'ask', label: 'ask — every write asks' },
  { value: 'accept_edits', label: 'accept_edits — edits auto-accepted' },
  { value: 'unrestricted', label: 'unrestricted — no limit' },
];

// The six capability bits of a role, in the template's order (the agent-profile route's field names).
export const CAPABILITIES = [
  { field: 'canDelegate', label: 'delegate' },
  { field: 'canNotifyUsers', label: 'notify users' },
  { field: 'canBuildPrimaryCheckout', label: 'build primary checkout' },
  { field: 'canReadAllTranscripts', label: 'read all transcripts' },
  { field: 'canViewProcesses', label: 'view processes' },
  { field: 'contextObserver', label: 'context observer' },
];

// 0-5, 0 = no delegation allowed.
export const DEPTHS = [0, 1, 2, 3, 4, 5].map((d) => ({ value: String(d), label: d === 0 ? '0 — no delegation allowed' : String(d) }));

export const GATE_NOTE = 'Gate-bearing: this role can close, merge, write to the primary checkout or interrupt. '
  + 'A variant on a harness with no recorded protection parity is refused when you enable it -- the server says why.';

export const ADD_VARIANT_HELP = 'pick a harness, a key and (optionally) a variant to copy — a new variant arrives disabled until you enable it · '
  + 'attach a roster entry… folds a legacy profile in';

// ---- payload builders (the one place the wire shapes live) --------------------

export const variantActionPayload = (action, variantKey) => ({ action, variant: variantKey });
export const ceilingPayload = (ceiling) => ({ action: 'set-ceiling', ceiling });
export const applyToRunningPayload = () => ({ action: 'apply-to-running' });
export const attachPayload = (label, variantKey) => ({ action: 'attach', label, variantKey });

// ---- the harness of a variant -----------------------------------------
// The harness FAMILY decides what carries across a switch: model names, effort levels, permission modes and
// endpoints of one family mean something else (or nothing) on the other (the server's cross-family copyFrom rule).
export const harnessFamily = (key) => (String(key ?? '').trim().toLowerCase() === 'codex' ? 'codex' : 'claude');
// The key a new variant defaults to: the harness' own ('claude' for claude_code, the key the default variant has).
export const defaultVariantKey = (harness) => (harness === 'codex' ? 'codex' : harness ? 'claude' : '');
// The fields that belong to ONE harness and are dropped when the harness changes family.
export const HARNESS_BOUND_FIELDS = ['model', 'effort', 'permissionMode', 'endpointId'];
export const CLAUDE_MODEL_SUGGESTIONS = ['opus', 'sonnet', 'haiku'];

// The harness <select> choices: [{value, label, disabled}] — a harness the instance has not enabled stays listed,
// greyed, with the reason (never a surprise 400). `keep` (a variant's current harness) is never disabled.
export function harnessChoicesFor(harnesses, keep = '') {
  const list = Array.isArray(harnesses) && harnesses.length ? harnesses
    : [{ key: 'claude_code', displayName: 'Claude Code' }, { key: 'codex', displayName: 'Codex' }];
  return list.map((h) => {
    const reason = h.key === keep ? null : harnessUnavailableReason(h);
    return { value: h.key, label: reason ? `${h.displayName || h.key} — ${reason}` : (h.displayName || h.key), disabled: reason !== null };
  });
}

// The model suggestions (a <datalist>) for one harness: Codex = the cached catalogue's slugs, Claude = the CLI aliases.
export function modelSuggestions(harness, codexModels) {
  if (harnessFamily(harness) === 'codex') {
    return (Array.isArray(codexModels) ? codexModels : []).map((m) => m?.model).filter((m) => typeof m === 'string' && m);
  }
  return CLAUDE_MODEL_SUGGESTIONS;
}

// The POST .../variants body of the Add form: harness + key always; the rest only when set; copyFrom is the source
// variant's id (the server also accepts a key of the same role).
export function newVariantBody({ harness, variantKey, model = '', effort = '', endpointId = '', permissionMode = '', copyFrom = '' }) {
  const body = { variantKey, harness };
  if (model) body.model = model;
  if (effort) body.effort = effort;
  if (harnessFamily(harness) !== 'codex' && endpointId) body.endpointId = endpointId;
  if (harnessFamily(harness) !== 'codex' && permissionMode) body.permissionMode = permissionMode;
  if (copyFrom) body.copyFrom = copyFrom;
  return body;
}

// The first free variant key for `base` among `taken` ("claude" is usually taken: "claude-2", "claude-3", ...).
export function freeVariantKey(base, taken) {
  if (!base) return '';
  const used = taken instanceof Set ? taken : new Set(taken ?? []);
  if (!used.has(base)) return base;
  for (let n = 2; n < 1000; n += 1) if (!used.has(`${base}-${n}`)) return `${base}-${n}`;
  return base;
}

// The Add form's draft after the HARNESS select changed: a cross-family move clears the fields that belong to the
// old harness (and says so); the key follows the harness while the user has not typed one. `sourceHarness` = the
// copy-from variant's harness, when one is picked (a cross-family copy carries the instruction mode only).
export function applyAddHarness(draft, harness, taken = new Set(), sourceHarness = null) {
  const before = draft.harness;
  draft.harness = harness;
  if (!draft.keyTouched) draft.variantKey = freeVariantKey(defaultVariantKey(harness), taken);
  draft.note = '';
  const from = before || sourceHarness;
  if (from && harness && harnessFamily(from) !== harnessFamily(harness)) {
    const dropped = HARNESS_BOUND_FIELDS.filter((f) => draft[f]);
    for (const f of HARNESS_BOUND_FIELDS) draft[f] = '';
    draft.note = dropped.length
      ? `Switching harness cleared ${dropped.join(', ')} — they belong to ${from}.`
      : (draft.copy ? 'Across harnesses only the instruction mode is copied.' : '');
  }
  return draft;
}

// The Add form's draft after a COPY-FROM source was picked: the harness is the source's EFFECTIVE one (the roster
// row's), the model and effort are the source's.
export function applyAddCopy(draft, source, taken = new Set()) {
  draft.harness = source?.harness === 'claude-code' ? 'claude_code' : (source?.harness || draft.harness);
  draft.model = source?.model ?? '';
  draft.effort = source?.effort ?? '';
  draft.endpointId = harnessFamily(draft.harness) === 'codex' ? '' : (source?.endpointId ?? '');
  draft.permissionMode = harnessFamily(draft.harness) === 'codex' ? '' : (source?.permissionMode ?? '');
  draft.note = '';
  if (!draft.keyTouched) draft.variantKey = freeVariantKey(defaultVariantKey(draft.harness), taken);
  return draft;
}

// The Edit form's draft after the harness select changed: a cross-family switch clears the model, effort,
// permission mode and endpoint (named in the note).
export function applyEditHarness(draft, harness) {
  const was = draft.fields.harness;
  draft.fields.harness = harness;
  draft.note = '';
  if (harnessFamily(was) !== harnessFamily(harness)) {
    const cleared = HARNESS_BOUND_FIELDS.filter((f) => draft.fields[f]);
    for (const f of HARNESS_BOUND_FIELDS) draft.fields[f] = '';
    if (cleared.length) draft.note = `Switching to ${harness} cleared ${cleared.join(', ')} — they belong to ${was}.`;
  }
  return draft;
}

// The share / unshare actions, read from the inheriting side.
export const sharePayload = (role) => ({ action: 'share', role });
export const unsharePayload = (role) => (role ? { action: 'unshare', role } : { action: 'unshare' });
// B inherits A's policy: POST to A's key {share, role: B}. B takes its own policy again: POST to B's key {unshare}.
export const inheritStep = (sourceKey, roleKey) => ({ kind: 'act', key: sourceKey, payload: sharePayload(roleKey) });
export const ownPolicyStep = (roleKey) => ({ kind: 'act', key: roleKey, payload: unsharePayload() });

// The toggle flips the variant's CURRENT state: enabled -> disable, else enable.
export const toggleAction = (variant) => (variant?.enabled ? 'disable' : 'enable');

// Roster entries (agent profiles) that can still be folded into a policy: not
// already a live variant of any policy (matched on label = profile name).
export function attachableProfiles(policies, profiles) {
  const used = new Set();
  for (const p of Array.isArray(policies) ? policies : []) {
    for (const v of p?.variants ?? []) used.add(v.label);
  }
  return (Array.isArray(profiles) ? profiles : []).filter((pr) => pr?.name && !used.has(pr.name));
}

export function applyToRunningSummary(result, policyKey) {
  const n = Number(result?.sessionsMoved ?? 0);
  return `${n} running ${policyKey} session${n === 1 ? '' : 's'} re-pinned to revision ${result?.policyRevision ?? '?'}.`;
}

export function variantStateText(v) {
  if (v.enabled) return v.available === false ? 'enabled, unavailable' : 'enabled';
  return v.approved ? 'approved, disabled' : 'not approved';
}

// ---- the role -> policy reference, read as INHERIT -----------------------------

// The server carries the role -> policy reference on every roster row (an unshared role: its own key + no
// sharers); an older binary carries none and offers no share route -- the inherit control is then left out.
export function supportsPolicySharing(policies) {
  return (Array.isArray(policies) ? policies : []).some((p) => p?.policyRef && typeof p.policyRef === 'object' && p.policyRef.policyKey);
}

const refNames = (list) => (Array.isArray(list) ? list : [])
  .map((s) => (typeof s === 'string' ? s : (s?.displayName || s?.policyKey || '')))
  .filter(Boolean);

// One role's place in its policy group:
//   inheritsFrom  = { policyKey, name, revision } when its reference points at ANOTHER role's policy, else null;
//   sharedWith    = the roles that inherit THIS role's policy (names), when it is a group root.
export function inheritState(policy, policies) {
  const ref = policy?.policyRef;
  if (!ref || typeof ref !== 'object' || !ref.policyKey) return { inheritsFrom: null, sharedWith: [] };
  if (ref.policyKey !== policy.policyKey) {
    const source = (Array.isArray(policies) ? policies : []).find((p) => p?.policyKey === ref.policyKey);
    return {
      inheritsFrom: {
        policyKey: String(ref.policyKey),
        name: source?.displayName || String(ref.policyKey),
        revision: source?.policyRevision ?? policy.policyRevision ?? '?',
      },
      sharedWith: [],
    };
  }
  return { inheritsFrom: null, sharedWith: refNames(ref.sharedWith) };
}

export const inheritChipText = (from) => `inherits ${from.name}'s policy · rev ${from.revision}`;
export const sharedWithChipText = (names) => `shared with ${names.join(' · ')}`;

// The roles this role may inherit from: every OTHER role that owns its policy (no reference to a third role —
// a shared policy never chains) and does not itself inherit from this role.
export function inheritCandidates(policies, policy) {
  return (Array.isArray(policies) ? policies : [])
    .filter((p) => p?.policyKey && p.policyKey !== policy?.policyKey)
    .filter((p) => !p.policyRef?.policyKey || p.policyRef.policyKey === p.policyKey)
    .map((p) => ({ value: p.policyKey, label: p.displayName || p.policyKey }));
}

// ---- the role's fields (stored on its roster entries) -----------------------------

// The roster entry behind a variant: its profileId (the roster row carries it), else the
// label (= profile name, the server's older join).
export const profileFor = (variant, profiles) => {
  const list = Array.isArray(profiles) ? profiles : [];
  const byId = variant?.profileId ? list.find((pr) => pr?.profileId === variant.profileId) : null;
  return byId ?? list.find((pr) => pr?.name && pr.name === variant?.label) ?? null;
};

// The P fields are the same on every entry of a policy (the server mirrors them): the first entry found is the role's.
export function policyProfile(policy, profiles) {
  for (const v of Array.isArray(policy?.variants) ? policy.variants : []) {
    const pr = profileFor(v, profiles);
    if (pr) return pr;
  }
  return null;
}

export function policyFields(profile) {
  const out = {};
  for (const c of CAPABILITIES) out[c.field] = profile?.[c.field] === true;
  out.maxDelegationDepth = Number.isInteger(profile?.maxDelegationDepth) ? profile.maxDelegationDepth : 0;
  out.systemPromptAppend = profile?.systemPromptAppend ?? '';
  out.defaultBriefRef = profile?.defaultBriefRef ?? '';
  return out;
}

// The role owns its P fields and GET .../role-policies carries them on the policy row
// (`capabilities` {delegate, notifyUsers, ...}, maxDelegationDepth, systemPromptAppend, defaultBriefRef, allowedTools).
// Feature-detected: an older server's row has no `capabilities` and the card keeps reading/writing the roster entry.
export const hasPolicyFields = (policy) => policy?.capabilities !== null && typeof policy?.capabilities === 'object';
// The card's field names (the roster entry's) <-> the role route's capability names.
export const POLICY_CAPABILITY_NAMES = {
  canDelegate: 'delegate', canNotifyUsers: 'notifyUsers', canBuildPrimaryCheckout: 'buildPrimaryCheckout',
  canReadAllTranscripts: 'readAllTranscripts', canViewProcesses: 'viewProcesses', contextObserver: 'contextObserver',
  canLaunchMetered: 'launchMetered',
};
// The policy row's P fields in policyFields()'s shape (so the same draft / changedFields work on either source).
export function policyRowFields(policy) {
  const caps = hasPolicyFields(policy) ? policy.capabilities : {};
  return policyFields({
    ...Object.fromEntries(Object.entries(POLICY_CAPABILITY_NAMES).map(([field, name]) => [field, caps[name] === true])),
    maxDelegationDepth: policy?.maxDelegationDepth,
    systemPromptAppend: policy?.systemPromptAppend,
    defaultBriefRef: policy?.defaultBriefRef,
  });
}
// A changedFields() diff of P fields as the PATCH .../role-policies/:key body: capability booleans folded into
// `capabilities`, everything else as is (a blank brief ref is already null).
export function policyPatchBody(diff) {
  const body = {};
  for (const [k, v] of Object.entries(diff ?? {})) {
    if (Object.hasOwn(POLICY_CAPABILITY_NAMES, k)) (body.capabilities ??= {})[POLICY_CAPABILITY_NAMES[k]] = v === true;
    else body[k] = v;
  }
  return body;
}

export const VARIANT_FIELDS = [
  { field: 'harness', label: 'harness' }, // Editable now (a cross-family switch clears the bound fields)
  { field: 'model', label: 'model' },
  { field: 'effort', label: 'effort' },
  { field: 'permissionMode', label: 'permission' },
  { field: 'endpointId', label: 'endpoint' },
  { field: 'instructionMode', label: 'instructions' },
];

export function variantFields(profile, variant) {
  const out = {};
  // the roster row (the variant's CURRENT revision, harness already effective) first, then the roster entry
  for (const f of VARIANT_FIELDS) out[f.field] = variant?.[f.field] ?? profile?.[f.field] ?? '';
  if (!out.instructionMode) out.instructionMode = 'replace';
  if (Object.hasOwn(variant ?? {}, 'contextMode')) {
    out.contextMode = variant.contextMode ?? 'off';
    out.contextThresholdTokens = variant.contextThresholdTokens ?? DEFAULT_CONTEXT_THRESHOLD;
    out.enablePermissionPrompts = variant.enablePermissionPrompts === true;
  }
  for (const { field } of RUN_CAP_FIELDS) if (Object.hasOwn(variant ?? {}, field)) out[field] = variant[field];
  return out;
}

// The summary row of one variant: [label, value] pairs, the harness excluded (it has its own chip). The endpoint shows its
// LABEL: the roster's `endpointLabel`, else the endpoints list, else "unknown endpoint <8>" -- never the
// id; a Claude-family variant with none reads "Ambient default" (a Codex variant has no endpoint to show).
export function variantSummary(v, profile, endpoints = []) {
  const out = [];
  for (const f of VARIANT_FIELDS) {
    if (f.field === 'harness') continue;
    const value = v?.[f.field] ?? profile?.[f.field];
    if (f.field === 'endpointId') {
      if (value) out.push([f.label, endpointLabel(value, endpoints, v?.endpointLabel ?? profile?.endpointLabel)]);
      else if (harnessFamily(v?.harness ?? profile?.harness) !== 'codex') out.push([f.label, AMBIENT_ENDPOINT_LABEL]);
    } else if (value) out.push([f.label, value]);
  }
  return out;
}

// Only what changed (a PATCH body); a blank brief ref clears it (null), every other field is a string / bool / int.
export function changedFields(before, after) {
  const out = {};
  for (const [k, v] of Object.entries(after)) {
    if ((before?.[k] ?? '') === (v ?? '')) continue;
    out[k] = k === 'defaultBriefRef' && v === '' ? null : v;
  }
  return out;
}

// ---- the save plans (pure: the ordered requests one Save sends) -----------------------

// The role card's Save. `truth` = { inheritFrom, ceiling, fields, defaultVariant } as drawn at rest; `draft` the
// same shape after editing. Steps: the inherit change first (share to the source / unshare own key); while
// inheriting nothing else of the policy is written (its fields are the source's); else the ceiling (an action)
// and the changed P fields (one PATCH of the role's entry — the server mirrors it to every entry of the policy
// and to the roles that inherit it); the default variant last.
// When the policy row carries its P fields and the host can write them (opts.viaPolicy), the changed
// P fields go as ONE `policy-patch` (PATCH .../role-policies/:key: a new policy revision, the mirror refreshed from it,
// the share group reached) instead of the roster-entry PATCH.
export function roleSavePlan(policy, truth, draft, profileId, opts = {}) {
  const steps = [];
  if ((draft.inheritFrom || '') !== (truth.inheritFrom || '')) {
    steps.push(draft.inheritFrom ? inheritStep(draft.inheritFrom, policy.policyKey) : ownPolicyStep(policy.policyKey));
  }
  if (!draft.inheritFrom) {
    if (draft.ceiling && draft.ceiling !== truth.ceiling) steps.push({ kind: 'act', key: policy.policyKey, payload: ceilingPayload(draft.ceiling) });
    const diff = changedFields(truth.fields, draft.fields);
    if (Object.keys(diff).length) {
      if (opts.viaPolicy && hasPolicyFields(policy)) steps.push({ kind: 'policy-patch', key: policy.policyKey, body: policyPatchBody(diff) });
      else if (profileId) steps.push({ kind: 'patch', profileId, body: diff });
    }
  }
  if (draft.defaultVariant && draft.defaultVariant !== truth.defaultVariant) {
    steps.push({ kind: 'act', key: policy.policyKey, payload: variantActionPayload('set-default', draft.defaultVariant) });
  }
  return steps;
}

// The V fields the variant route accepts (the rest — instructions — still ride the roster entry).
const VARIANT_ROUTE_FIELDS = ['harness', 'model', 'effort', 'permissionMode', 'endpointId', 'enablePermissionPrompts', 'contextMode', 'contextThresholdTokens',
  ...RUN_CAP_FIELDS.map((f) => f.field)];

// A variant row's Save: the changed V fields — through PATCH .../variants/:vkey when the host has a `variantApi`
// (opts.viaVariant: the server validates harness <-> model there), instructions through the roster entry; else all
// of them through the roster entry as before — then enable / disable.
// A variant row that carries `instructionMode` comes from a server whose variant route takes it too —
// then every V field goes through the variant PATCH and the roster entry is not written at all.
// The threshold box stores NaN for text it cannot parse or a value out of
// the store's range; JSON turned that into null and the server ignores a non-integer, so a Save said "saved." while
// nothing changed. A CHANGED threshold must be a safe integer in [MIN, MAX] — else this names the problem (null = fine).
export function variantDraftProblem(truth, draft) {
  const fields = draft?.fields ?? {};
  // Same rule for a changed run cap (the box stores NaN for text it cannot read).
  for (const { field, label, max } of RUN_CAP_FIELDS) {
    if (!Object.hasOwn(fields, field) || truth?.fields?.[field] === fields[field]) continue;
    const v = fields[field];
    if (!(Number.isSafeInteger(v) && v >= 0 && v <= max)) return { field, message: `Nothing saved: ${label} must be a whole number between 0 and ${max} (0 = off).` };
  }
  if (!Object.hasOwn(fields, 'contextThresholdTokens')) return null;
  const t = fields.contextThresholdTokens;
  if ((truth?.fields?.contextThresholdTokens ?? '') === (t ?? '')) return null; // untouched: changedFields would not send it
  if (Number.isSafeInteger(t) && t >= MIN_CONTEXT_THRESHOLD && t <= MAX_CONTEXT_THRESHOLD) return null;
  return { field: 'contextThresholdTokens',
    message: `Nothing saved: the context threshold must be a whole number of tokens between ${MIN_CONTEXT_THRESHOLD} and ${MAX_CONTEXT_THRESHOLD} (e.g. 300K or 1.5M).` };
}

export function variantSavePlan(policy, variant, truth, draft, profileId, opts = {}) {
  // Never build a body with a threshold the server would drop: the Save handlers check first; this is the backstop.
  const problem = variantDraftProblem(truth, draft);
  if (problem) throw new Error(problem.message);
  const steps = [];
  const diff = changedFields(truth.fields, draft.fields);
  if (opts.viaVariant) {
    const body = {};
    const rest = {};
    const routeFields = Object.hasOwn(variant ?? {}, 'instructionMode') ? [...VARIANT_ROUTE_FIELDS, 'instructionMode'] : VARIANT_ROUTE_FIELDS;
    for (const [k, v] of Object.entries(diff)) (routeFields.includes(k) ? body : rest)[k] = v;
    if (Object.keys(body).length) steps.push({ kind: 'variant-patch', policyKey: policy.policyKey, variantKey: variant.variantKey, body });
    if (profileId && Object.keys(rest).length) steps.push({ kind: 'patch', profileId, body: rest });
  } else if (profileId && Object.keys(diff).length) steps.push({ kind: 'patch', profileId, body: diff });
  if (Boolean(draft.enabled) !== Boolean(truth.enabled)) {
    steps.push({ kind: 'act', key: policy.policyKey, payload: variantActionPayload(draft.enabled ? 'enable' : 'disable', variant.variantKey) });
  }
  return steps;
}

// The role card's meta line: rev · n variants · default <key> [· rules N chars].
export function roleMeta(policy, profile = null) {
  const variants = Array.isArray(policy?.variants) ? policy.variants : [];
  const def = variants.find((v) => v.isDefault === true);
  const parts = [`rev ${policy?.policyRevision ?? '?'}`, `${variants.length} variant${variants.length === 1 ? '' : 's'}`,
    def ? `default ${def.variantKey}` : 'no default'];
  if (profile) parts.push(`rules ${(profile.systemPromptAppend ?? '').length.toLocaleString('en-US')} chars`);
  return parts.join(' · ');
}

// The state badges of one variant, words + glyph (state is never colour alone; a reason is a badge,
// never a red frame).
function variantBadges(v) {
  const reasons = Array.isArray(v.unavailableReasons) ? v.unavailableReasons : [];
  const out = [];
  if (v.enabled && v.available !== false && !reasons.length) out.push(badge('good', 'enabled'));
  if (!v.approved) out.push(badge('warning', 'not approved yet'));
  else if (!v.enabled) out.push(badge('neutral', 'approved · disabled'));
  for (const r of reasons) out.push(badge('critical', `unavailable: ${r}`));
  if (v.isDefault) out.push(badge('info', 'default'));
  return out;
}

// ---- collapse: the template's chevron BUTTON on every role card ------------------
// <button class="chev st-chev" type="button" aria-expanded aria-label="Collapse|Expand <role>">▸</button> (the roles mock-up);
// collapsed = the one-line header row. The collapsed roles are remembered per browser (web/ui/prefs.js, localStorage) as a
// JSON list of policy keys under one key per workspace.
export const ROLE_COLLAPSE_KEY = 'kaarne.settings.roles.collapsed';
export function readCollapsed(raw) {
  try {
    const list = JSON.parse(raw ?? '[]');
    return new Set(Array.isArray(list) ? list.filter((k) => typeof k === 'string' && k) : []);
  } catch { return new Set(); }
}
export const writeCollapsed = (set) => (set.size ? JSON.stringify([...set].sort()) : null);
export const chevLabel = (name, expanded) => `${expanded ? 'Collapse' : 'Expand'} ${name}`;

// ---- history -------------------------------------------------------------------------------------------
export const historyChevLabel = (name, expanded) => `${expanded ? 'Collapse' : 'Expand'} history: ${name}`;
export const revisionLabel = (key, n) => `Show revision ${n} against current: ${key}`;
// The list route answers oldest first; the card shows newest first.
export const newestFirst = (revisions) => (Array.isArray(revisions) ? [...revisions].sort((a, b) => (b.revision ?? 0) - (a.revision ?? 0)) : []);
// One revision's line: "rev 3 · lint-admin · <date> <time> · 63 bytes".
export function revisionText(row) {
  const parts = [`rev ${row?.revision ?? '?'}`, row?.author || 'unknown author'];
  if (row?.createdAt) parts.push(String(row.createdAt).slice(0, 16).replace('T', ' '));
  if (Number.isFinite(row?.bytes)) parts.push(`${row.bytes.toLocaleString('en-US')} byte${row.bytes === 1 ? '' : 's'}`);
  return parts.join(' · ');
}
// A deep link from elsewhere (a session's frozen binding) into this card: "#/workspaces/<ws>?history=<policyKey>:<rev>".
export const roleHistoryHref = (workspace, policyKey, revision) =>
  `#/workspaces/${encodeURIComponent(workspace)}?history=${encodeURIComponent(policyKey)}:${encodeURIComponent(revision)}`;
export function parseHistoryTarget(hash) {
  const m = /[?&]history=([^:&]+):(\d+)/.exec(String(hash ?? ''));
  return m ? { policyKey: decodeURIComponent(m[1]), revision: Number(m[2]) } : null;
}

const option = (value, label) => el('option', { value }, label);
const rowOf = (label, ...ctl) => el('div', { class: 'row st-row' }, el('span', { class: 'lbl' }, label), el('span', { class: 'ctl' }, ...ctl));
const ceilingLabel = (value) => CEILINGS.find((c) => c.value === value)?.label ?? (value || '—');
const depthLabel = (n) => DEPTHS.find((d) => d.value === String(n))?.label ?? String(n);
const isSlug = (s) => /^[a-z0-9-]+$/.test(s);

// ---- the History and Preview resolved child cards ----------------------------------------------------
// Shared by the legacy role card (rolePoliciesCard) and the merged roles page (rolesPage.js): one implementation of the two
// collapsible, read-only child cards. The host owns the redraw: `redraw()` repaints its list, `setRefocus({attr, key})` asks it to
// give the focus back to that chevron / button (data-<attr>=<key>) afterwards, `onOpen(key)` expands a collapsed role card when
// a child card opens, `profileName(policy)` is the roster name the Preview sends ('' when there is none).
export function roleChildCards({ historyApi = null, previewApi = null, profileName = () => '', redraw, setRefocus = () => {}, onOpen = () => {} }) {
  const historyOpen = new Set(); // policyKeys whose History child card is expanded (collapsed by default, not remembered)
  const history = new Map(); // policyKey -> { state: 'loading'|'ready'|'error', revisions, error, selected, detail }
  const previewOpen = new Set(); // policyKeys whose "Preview resolved" child card is expanded (collapsed by default)
  const preview = new Map(); // policyKey -> { mode: 'dry'|'task'|'session', id, worktree, launchContext, prompt, brief, state, data, error, options }

  // ---- HISTORY (read-only) -----------------------------------------------------------------------------------------

  async function loadHistory(policy, selectRevision = null) {
    const key = policy.policyKey;
    if (!historyApi?.list) return;
    history.set(key, { state: 'loading', revisions: [], selected: null, detail: null });
    redraw();
    try {
      const data = await historyApi.list(key);
      history.set(key, { state: 'ready', revisions: newestFirst(data?.revisions), current: data?.currentRevision ?? policy.policyRevision,
        selected: null, detail: null });
    } catch (e) {
      history.set(key, { state: 'error', revisions: [], error: e?.message || String(e), selected: null, detail: null });
    }
    redraw();
    if (selectRevision != null && history.get(key)?.state === 'ready') await selectRevisionOf(policy, selectRevision);
  }

  // Show revision `n` against the CURRENT revision: the raw texts go through render/diff.js, the field changes come from
  // the server's diff route; a clipped text (server bound) is said so, never silently compared.
  async function selectRevisionOf(policy, n) {
    const key = policy.policyKey;
    const h = history.get(key);
    if (!h || h.state !== 'ready') return;
    h.selected = n;
    h.detail = { state: 'loading' };
    redraw();
    try {
      const cur = h.current;
      if (n === cur) {
        const one = await historyApi.get(key, n);
        h.detail = { state: 'ready', current: true, text: one?.systemPromptAppend ?? '', truncated: Boolean(one?.truncated), fields: [] };
      } else {
        const [old, now, diff] = await Promise.all([historyApi.get(key, n), historyApi.get(key, cur), historyApi.diff(key, n, cur)]);
        h.detail = { state: 'ready', current: false, from: old?.systemPromptAppend ?? '', to: now?.systemPromptAppend ?? '',
          fields: Array.isArray(diff?.fields) ? diff.fields : [],
          truncated: Boolean(old?.truncated || now?.truncated || diff?.truncated), tooLarge: Boolean(diff?.systemPromptAppend?.tooLarge) };
      }
    } catch (e) {
      h.detail = { state: 'error', error: e?.message || String(e) };
    }
    redraw();
  }

  function openHistory(policy, revision = null) {
    const key = policy.policyKey;
    historyOpen.add(key);
    onOpen(key);
    loadHistory(policy, revision);
  }

  function historyDetail(h) {
    const d = h.detail;
    if (!d) return null;
    if (d.state === 'loading') return el('p', { class: 'muted small st-history-detail' }, 'Loading…');
    if (d.state === 'error') return notice('critical', d.error);
    const out = [];
    if (d.current) out.push(el('p', { class: 'muted small' }, `rev ${h.selected} is the current revision.`));
    if (d.truncated) out.push(el('p', { class: 'field-help' }, 'The server clipped a long text — the comparison below covers the part that was sent.'));
    if (d.tooLarge) out.push(el('p', { class: 'field-help' }, 'These texts are too large to compare line by line.'));
    for (const f of d.fields ?? []) {
      out.push(el('div', { class: 'st-line st-history-field', dataset: { field: f.field } },
        el('strong', {}, f.field), el('span', { class: 'muted small' }, `${f.from === '' || f.from == null ? '(empty)' : f.from} → ${f.to === '' || f.to == null ? '(empty)' : f.to}`)));
    }
    if (d.current) out.push(el('pre', { class: 'diff-block st-history-text' }, d.text || '(empty)'));
    else if (d.from === d.to) out.push(el('p', { class: 'muted small' }, 'The rules text is the same as the current revision.'));
    else out.push(renderDiff(d.from, d.to));
    return el('div', { class: 'st-history-detail', dataset: { revision: String(h.selected) } }, out);
  }

  // The collapsible History child card. Collapsed = one header row; nothing is fetched until it opens.
  function historyCard(policy) {
    const key = policy.policyKey;
    const open = historyOpen.has(key);
    const h = history.get(key);
    const name = policy.displayName || key;
    const chev = el('button', { class: 'chev st-chev', type: 'button', 'aria-expanded': open ? 'true' : 'false', 'aria-label': historyChevLabel(name, open),
      dataset: { histChev: key } }, '▸');
    chev.addEventListener('click', () => {
      setRefocus({ attr: 'histChev', key });
      if (historyOpen.has(key)) { historyOpen.delete(key); redraw(); } else openHistory(policy);
    });
    const count = open && h?.state === 'ready' ? el('span', { class: 'muted small' }, `${h.revisions.length} revision${h.revisions.length === 1 ? '' : 's'}`) : null;
    const head = el('div', { class: 'st-line st-history-head' }, chev, el('h4', {}, 'History'), count,
      el('span', { class: 'muted small st-line-end' }, 'read-only'));
    const cls = 'inset st-history';
    if (!open) return el('div', { class: cls, dataset: { history: key, state: 'collapsed' } }, head);
    return el('div', { class: cls, dataset: { history: key, state: 'expanded' } }, head, historyContent(policy));
  }

  // The History list and the selected revision's detail (the card's body; also the History TAB of a role row).
  function historyContent(policy) {
    const key = policy.policyKey;
    const h = history.get(key);
    let body;
    if (!h || h.state === 'loading') body = el('p', { class: 'muted small' }, 'Loading revisions…');
    else if (h.state === 'error') body = notice('critical', h.error);
    else {
      body = el('ul', { class: 'st-history-list' }, h.revisions.map((r) => {
        const btn = el('button', { class: 'btn btn-small st-history-row' + (h.selected === r.revision ? ' is-selected' : ''), type: 'button',
          'aria-label': revisionLabel(key, r.revision), 'aria-pressed': h.selected === r.revision ? 'true' : 'false', dataset: { revision: String(r.revision) } },
        revisionText(r));
        btn.addEventListener('click', () => { selectRevisionOf(policy, r.revision); });
        return el('li', {}, btn, r.current ? badge('info', 'current') : null, r.inUse ? badge('good', 'in use') : null);
      }));
    }
    return [body, h?.state === 'ready' ? historyDetail(h) : null];
  }

  // The History TAB of a role row -- no chevron of its own (the tab is the opener); the first build reads the list
  // (deferred: a build runs inside the page's draw, and the read redraws).
  function historyPane(policy) {
    const key = policy.policyKey;
    if (historyApi?.list && !history.has(key)) {
      history.set(key, { state: 'loading', revisions: [], selected: null, detail: null });
      Promise.resolve().then(() => loadHistory(policy));
    }
    return el('div', { class: 'st-history st-history-pane', dataset: { history: key, state: 'expanded' } }, historyContent(policy));
  }
  const historyCount = (key) => (history.get(key)?.state === 'ready' ? history.get(key).revisions.length : null);

  // ---- PREVIEW RESOLVED -------------------------------------------------------------------------------------

  const previewOf = (key) => {
    if (!preview.has(key)) preview.set(key, { mode: 'dry', id: '', worktree: false, launchContext: '', prompt: '', brief: '', state: 'idle', data: null, error: '', options: {} });
    return preview.get(key);
  };

  async function runPreview(policy) {
    const key = policy.policyKey;
    const st = previewOf(key);
    if (st.mode === 'session' && !st.id.trim()) { st.state = 'idle'; st.data = null; redraw(); return; }
    st.state = 'loading';
    redraw();
    try {
      const query = previewQuery({ mode: st.mode, id: st.id.trim(), worktree: st.worktree, profile: profileName(policy),
        launchContext: st.launchContext, prompt: st.prompt, brief: st.brief });
      st.data = await previewApi.get(query);
      st.state = 'ready';
    } catch (e) {
      st.state = 'error';
      st.error = e?.message || String(e);
    }
    redraw();
  }

  // Candidates for the session / task id (best-effort: a failed list leaves a plain text box).
  async function loadPreviewOptions(key, kind) {
    const st = previewOf(key);
    const fn = kind === 'session' ? previewApi.sessions : previewApi.tasks;
    if (typeof fn !== 'function' || st.options[kind]) return;
    try { st.options[kind] = (await fn()) ?? []; } catch { st.options[kind] = []; }
    redraw();
  }

  function openPreview(policy) {
    const key = policy.policyKey;
    previewOpen.add(key);
    onOpen(key);
    runPreview(policy);
  }

  // The collapsible "Preview resolved" child card. Collapsed = one header row; nothing is fetched until it opens.
  function previewCard(policy) {
    const key = policy.policyKey;
    const open = previewOpen.has(key);
    const name = policy.displayName || key;
    const chev = el('button', { class: 'chev st-chev', type: 'button', 'aria-expanded': open ? 'true' : 'false',
      'aria-label': `${open ? 'Collapse' : 'Expand'} preview: ${name}`, dataset: { prevChev: key } }, '▸');
    chev.addEventListener('click', () => {
      setRefocus({ attr: 'prevChev', key });
      if (previewOpen.has(key)) { previewOpen.delete(key); redraw(); } else openPreview(policy);
    });
    const head = el('div', { class: 'st-line st-preview-head' }, chev, el('h4', {}, 'Preview resolved'),
      el('span', { class: 'muted small st-line-end' }, 'what a launch would hand the session'));
    const cls = 'inset st-preview';
    if (!open) return el('div', { class: cls, dataset: { preview: key, state: 'collapsed' } }, head);
    return el('div', { class: cls, dataset: { preview: key, state: 'expanded' } }, head, previewContent(policy));
  }

  // The controls, the samples and the resolved payload (the card's body; also the Preview resolved TAB of a role row).
  function previewContent(policy) {
    const key = policy.policyKey;
    const st = previewOf(key);
    const mode = el('select', { 'aria-label': `Preview source: ${key}` },
      option('dry', 'Dry run (this role as saved)'), option('task', 'Dry run for a task…'), option('session', 'A stored session…'));
    mode.value = st.mode;
    mode.addEventListener('change', () => {
      st.mode = mode.value; st.data = null; st.state = 'idle'; st.error = '';
      if (st.mode !== 'dry') loadPreviewOptions(key, st.mode === 'session' ? 'session' : 'task');
      if (st.mode === 'dry') { runPreview(policy); return; }
      redraw();
    });
    const controls = [mode];
    if (st.mode !== 'dry') {
      const listId = `prev-ids-${key}-${st.mode}`;
      const id = el('input', { type: 'text', value: st.id, list: listId, placeholder: st.mode === 'session' ? 'session id' : 'task id',
        'aria-label': `Preview ${st.mode} id: ${key}` });
      id.addEventListener('input', () => { st.id = id.value; });
      const opts = st.options[st.mode === 'session' ? 'session' : 'task'] ?? [];
      controls.push(id, el('datalist', { id: listId }, opts.map((o) => el('option', { value: o.sessionId ?? o.taskId ?? '' }, o.title ?? ''))));
    }
    if (st.mode === 'task') {
      const wt = el('input', { type: 'checkbox', checked: st.worktree, 'aria-label': `Preview in worktree mode: ${key}` });
      wt.addEventListener('change', () => { st.worktree = wt.checked; });
      controls.push(el('label', { class: 'check' }, wt, 'worktree mode'));
    }
    const go = el('button', { class: 'btn btn-small', type: 'button', 'aria-label': `Preview: ${key}`, disabled: st.state === 'loading', dataset: { prevGo: key } }, 'Preview');
    go.addEventListener('click', () => { setRefocus({ attr: 'prevGo', key }); runPreview(policy); });
    controls.push(go);

    const samples = st.mode === 'session' ? null : el('div', { class: 'st-preview-samples' },
      ...[['launchContext', 'Sample launchContext'], ['prompt', 'Sample launch prompt'], ['brief', 'Sample brief']].map(([field, label]) => {
        const ta = el('textarea', { rows: '2', 'aria-label': `${label}: ${key}`, value: st[field], placeholder: `${label} (optional; try a macro in braces)` });
        ta.addEventListener('input', () => { st[field] = ta.value; });
        return ta;
      }));
    let body;
    if (st.state === 'loading') body = el('p', { class: 'muted small' }, 'Resolving…');
    else if (st.state === 'error') body = notice('critical', st.error);
    else if (st.state === 'ready' && st.data) body = previewBody(st.data);
    else body = el('p', { class: 'muted small' }, st.mode === 'session' ? 'Pick a session, then Preview.' : 'Press Preview.');
    return [el('div', { class: 'st-line st-preview-controls' }, controls),
      el('p', { class: 'field-help' }, 'Previews the role text as saved -- not unsaved edits. Nothing is launched.'),
      samples, body];
  }

  // The Preview resolved TAB of a role row -- the first build runs the dry run, as opening the card does (deferred).
  function previewPane(policy) {
    const key = policy.policyKey;
    if (previewApi?.get && !previewOpen.has(key)) {
      previewOpen.add(key);
      Promise.resolve().then(() => runPreview(policy));
    }
    return el('div', { class: 'st-preview st-preview-pane', dataset: { preview: key, state: 'expanded' } }, previewContent(policy));
  }

  return { historyCard, previewCard, openHistory, openPreview, historyPane, previewPane, historyCount };
}

// ---- the card ----------------------------------------------------------------

// ONE ROLE CARD PER POLICY (on the V2-BASE ladder): a leaf card (`section.card.st-role`, the
// 3px warning edge when gate-bearing). Header line: name · key · category · gate badge · ceiling chip · inherit /
// shared-with chip · meta · Edit (or Save / Cancel) · Apply to running. POLICY: a label over rows (ceiling ·
// capabilities · max delegation depth · rules · gate capabilities). VARIANTS: a label over one quiet inset per
// variant (`.inset.st-variant`: label · key · harness · rev · state badges · Edit; then the fields on one line, or
// the field controls when that row is being edited). "+ Add variant" a row, its form an inset. DEFAULT VARIANT the
// chip picker (read-only at rest, live in edit mode). Frames above any control: role card › inset = 2 at most.
//
// opts: { policies, profiles, act(policyKey, payload) -> Promise<response>,
//         profileApi?: { create(body), patch(profileId, body), remove(profileId), list(), policies() },
//         variantApi?: { create(policyKey, body), patch(policyKey, variantKey, body) },
//           + patchPolicy?(policyKey, body)   (PATCH .../role-policies/:key; used when the row carries the P fields),
//         harnesses?: GET /api/harnesses, codexModels?: GET /api/codex/models' `models`,
//         endpoints?: [{endpointId, label}], onProfilesChanged?(list),
//         historyApi?: { list(policyKey), get(policyKey, n), diff(policyKey, a, b) }   (read-only),
//         historyTarget?: { policyKey, revision }  open that role's History on that revision (a deep link),
//         macroApi?: { list(), lint(text, {scope, channel}) }   (the picker + inline lint; absent = a plain textarea),
//         previewApi?: { get(query) -> the launch-payload body, sessions?() -> [{sessionId,title}], tasks?() -> [{taskId,title}] }
//           (the Preview resolved card; absent = no card),
//         collapseKey? (the prefs key of the collapsed roles; default ROLE_COLLAPSE_KEY), collapseStore? ({get, set}; tests),
//         askConfirm?({title, body, confirmLabel}) -> Promise<boolean> }
// Returns { node, setPolicies(list), setProfiles(list) }.
export function rolePoliciesCard({ policies, profiles = [], act, profileApi = null, variantApi = null, harnesses = [], codexModels = [],
  endpoints = [], onProfilesChanged = null, askConfirm = null, collapseKey = ROLE_COLLAPSE_KEY, collapseStore = null,
  historyApi = null, historyTarget = null, macroApi = null, previewApi = null }) {
  let current = Array.isArray(policies) ? policies : [];
  let roster = Array.isArray(profiles) ? profiles : [];
  const messages = new Map(); // policyKey -> notice node
  const editing = new Map(); // policyKey -> the role draft (card edit mode)
  const editingVariant = new Map(); // `${policyKey}/${variantKey}` -> the variant draft
  const adding = new Map(); // policyKey -> the add-variant draft
  const busy = new Set(); // policyKeys with a Save in flight
  const host = el('div', { class: 'role-policies st-roles' });
  const store = collapseStore ?? (typeof localStorage !== 'undefined' ? pref(collapseKey) : null);
  const collapsed = readCollapsed((() => { try { return store?.get(); } catch { return null; } })()); // storage off: all open
  let refocus = null; // { attr, key }: the chevron (data-chev / data-hist-chev) that keeps the focus across a redraw
  const kids = roleChildCards({ historyApi, previewApi, profileName: (policy) => policyProfile(policy, roster)?.name ?? '', redraw: () => draw(),
    setRefocus: (r) => { refocus = r; }, onOpen: (key) => { collapsed.delete(key); } });
  const { openHistory } = kids;

  const sharingOn = () => supportsPolicySharing(current);
  const canWriteProfiles = () => Boolean(profileApi?.patch);
  const viaVariant = () => Boolean(variantApi?.patch);
  const viaPolicy = () => Boolean(variantApi?.patchPolicy); // PATCH .../role-policies/:key
  let datalistSeq = 0;
  let vocabulary = null; // The macro table is fetched once per card (a redraw rebuilds the editor, not the list)
  const loadVocabulary = () => { vocabulary ??= Promise.resolve(macroApi.list()).catch((e) => { vocabulary = null; throw e; }); return vocabulary; };

  function say(policyKey, kind, text) {
    if (text == null) { messages.set(policyKey, null); return; }
    // A save the macro lint refused is one sentence "<field> refused (nothing saved): line N: ...; line M: ..." --
    // shown as a list, the server's words unchanged.
    const refused = kind === 'critical' ? refusalItems(text) : null;
    messages.set(policyKey, refused
      ? notice(kind, el('p', { class: 'macro-refusal-head' }, refused.head), el('ul', { class: 'macro-refusal-list' }, refused.items.map((i) => el('li', {}, i))))
      : notice(kind, text));
    // UX-NOTICES: the card's own line stays; a success also reaches the page-level notice (a refusal is already on the card).
    if (kind === 'good') notify(String(text), { variant: 'success', id: 'role-policy' });
  }

  // Fresh roster + entries after a profile write (a PATCH bumps the policy revision server-side).
  async function refresh() {
    if (!profileApi) return;
    const [pols, profs] = await Promise.all([
      profileApi.policies ? profileApi.policies().catch(() => null) : null,
      profileApi.list ? profileApi.list().catch(() => null) : null,
    ]);
    if (Array.isArray(pols)) current = pols;
    if (Array.isArray(profs)) { roster = profs; onProfilesChanged?.(profs); }
  }

  // Send a plan's steps in order; the first refusal stops it and is shown verbatim. Returns true when all went.
  async function send(policyKey, steps) {
    let wroteProfile = false;
    try {
      for (const s of steps) {
        if (s.kind === 'act') {
          const result = await act(s.key, s.payload);
          if (Array.isArray(result?.policies)) current = result.policies;
        } else if (s.kind === 'patch') {
          wroteProfile = true;
          await profileApi.patch(s.profileId, s.body);
        } else if (s.kind === 'variant-patch') {
          wroteProfile = true;
          const result = await variantApi.patch(s.policyKey, s.variantKey, s.body);
          if (Array.isArray(result?.policies)) current = result.policies;
        } else if (s.kind === 'policy-patch') {
          wroteProfile = true;
          const result = await variantApi.patchPolicy(s.key, s.body);
          if (Array.isArray(result?.policies)) current = result.policies;
        }
      }
      return true;
    } catch (e) {
      say(policyKey, 'critical', e?.message || 'The request failed.');
      return false;
    } finally {
      if (wroteProfile) await refresh();
    }
  }

  // One immediate owner action (Apply to running). Success with a fresh roster redraws from it; a refusal shows
  // the server's own text and redraws from the unchanged state.
  async function run(policyKey, payload, onOk) {
    say(policyKey, 'info', null);
    try {
      const result = await act(policyKey, payload);
      if (Array.isArray(result?.policies)) current = result.policies;
      onOk?.(result);
    } catch (e) {
      say(policyKey, 'critical', e?.message || 'The request failed.');
    }
    draw();
  }

  // ---- the role's truth, as drawn at rest -------------------------------------------

  function roleTruth(policy) {
    const st = inheritState(policy, current);
    const pr = policyProfile(policy, roster);
    const def = (policy.variants ?? []).find((v) => v.isDefault === true);
    return {
      inheritFrom: st.inheritsFrom?.policyKey ?? '',
      ceiling: policy.permissionCeiling || '',
      fields: viaPolicy() && hasPolicyFields(policy) ? policyRowFields(policy) : policyFields(pr), // The role's own row
      defaultVariant: def?.variantKey ?? '',
    };
  }

  // ---- POLICY rows -------------------------------------------------------------------

  function capChips(fields) {
    return CAPABILITIES.map((c) => (fields[c.field]
      ? el('span', { class: 'chip st-cap is-on' }, `✓ ${c.label}`)
      : el('span', { class: 'chip st-cap cap-off', title: `${c.label}: off` }, c.label)));
  }

  function rulesText(fields) {
    return [
      el('span', { class: 'chip st-rules' }, `system prompt append · ${fields.systemPromptAppend.length.toLocaleString('en-US')} chars`),
      fields.defaultBriefRef
        ? el('span', { class: 'st-brief' }, 'brief ref ', el('code', {}, fields.defaultBriefRef))
        : el('span', { class: 'muted small' }, 'no default brief ref'),
    ];
  }

  // At rest (or while inheriting, in edit mode too): the rows as text. `fields` null = no roster entry carries them.
  function restRows(policy, ceiling, fields, sourceNote = null) {
    const caps = Array.isArray(policy.gateCapabilities) ? policy.gateCapabilities.filter(Boolean) : [];
    return el('div', { class: 'rows st-rows' },
      rowOf('Permission ceiling', el('span', { class: 'st-val' }, ceilingLabel(ceiling)), sourceNote),
      fields
        ? [
          rowOf('Capabilities', capChips(fields)),
          rowOf('Max delegation depth', el('span', { class: 'st-val' }, depthLabel(fields.maxDelegationDepth))),
          rowOf('Rules', rulesText(fields)),
        ]
        : rowOf('Capabilities', el('span', { class: 'muted small' }, 'no roster entry carries this role\'s fields')),
      caps.length ? rowOf('Gate capabilities', caps.map((c) => el('span', { class: 'chip' }, String(c)))) : null);
  }

  function editRows(policy, draft, hasProfile) {
    const key = policy.policyKey;
    const ceilingSelect = el('select', { 'aria-label': `Ceiling: ${key}`,
      title: 'The highest permission class any variant of this role may run with (a new policy revision).' },
    CEILINGS.map((c) => option(c.value, c.label)));
    ceilingSelect.value = draft.ceiling;
    ceilingSelect.addEventListener('change', () => { draft.ceiling = ceilingSelect.value; });
    const rows = [rowOf('Permission ceiling', ceilingSelect,
      el('span', { class: 'field-help' }, 'The highest permission class any variant of this role may run with — a new policy revision; running sessions keep theirs until applied.'))];
    if (hasProfile && canWriteProfiles()) {
      const boxes = CAPABILITIES.map((c) => {
        const box = el('input', { type: 'checkbox', checked: draft.fields[c.field] === true, 'aria-label': `${c.label}: ${key}` });
        box.addEventListener('change', () => { draft.fields[c.field] = box.checked; });
        return el('label', { class: 'check' }, box, c.label);
      });
      const depth = el('select', { 'aria-label': `Max delegation depth: ${key}` }, DEPTHS.map((d) => option(d.value, d.label)));
      depth.value = String(draft.fields.maxDelegationDepth);
      depth.addEventListener('change', () => { draft.fields.maxDelegationDepth = Number(depth.value); });
      let prompt;
      if (macroApi) {
        // picker around the same textarea (same aria-label, same draft field)
        prompt = macroEditor({ value: draft.fields.systemPromptAppend, ariaLabel: `System prompt append: ${key}`, rows: 3, field: 'system', scope: 'role',
          macroApi, loadMacros: loadVocabulary, onInput: (v) => { draft.fields.systemPromptAppend = v; } }).node;
      } else {
        prompt = el('textarea', { rows: '3', 'aria-label': `System prompt append: ${key}`, value: draft.fields.systemPromptAppend });
        prompt.addEventListener('input', () => { draft.fields.systemPromptAppend = prompt.value; });
      }
      const brief = el('input', { type: 'text', value: draft.fields.defaultBriefRef, placeholder: 'brief ref, e.g. worker-rules@v2 (blank = none)',
        'aria-label': `Default brief ref: ${key}` });
      brief.addEventListener('input', () => { draft.fields.defaultBriefRef = brief.value.trim(); });
      rows.push(rowOf('Capabilities', boxes),
        rowOf('Max delegation depth', depth),
        el('div', { class: 'row st-row st-rules-edit' }, el('span', { class: 'lbl' }, 'Rules',
          el('span', { class: 'field-help' }, 'system prompt append · default brief ref')),
        el('span', { class: 'ctl' }, prompt, brief)));
    } else {
      rows.push(rowOf('Capabilities', el('span', { class: 'muted small' },
        hasProfile ? 'read-only here (no roster write path on this page)' : 'no roster entry carries this role\'s fields')));
    }
    return el('div', { class: 'rows st-rows' }, rows);
  }

  // The inherit row (edit mode only): "Inherit policy from…" + "Own policy".
  function inheritRow(policy, draft, st) {
    const key = policy.policyKey;
    const candidates = inheritCandidates(current, policy);
    const select = el('select', { 'aria-label': `Inherit policy from: ${key}`,
      title: 'Take another role\'s policy as this role\'s own: its fields become read-only here and follow that role.' },
    option('', 'Own policy (this role only)'),
    candidates.map((c) => option(c.value, `Inherit policy from ${c.label}`)));
    select.value = candidates.some((c) => c.value === draft.inheritFrom) ? draft.inheritFrom : '';
    select.addEventListener('change', () => { draft.inheritFrom = select.value; draw(); });
    const own = draft.inheritFrom
      ? el('button', { class: 'btn btn-small', type: 'button', 'aria-label': `Own policy: ${key}`,
        title: 'Detach: this role keeps the current fields as its own policy (on Save).' }, 'Own policy')
      : null;
    own?.addEventListener('click', () => { draft.inheritFrom = ''; draw(); });
    return rowOf('Policy source', select, own,
      el('span', { class: 'field-help' }, st.sharedWith.length
        ? `${st.sharedWith.join(' · ')} inherit${st.sharedWith.length === 1 ? 's' : ''} this role's policy — a shared policy never chains, so they take their own policy first.`
        : 'Inherit: this role takes that role\'s policy and cannot set its own until you pick Own policy.'));
  }

  function policyBlock(policy, draft) {
    const st = inheritState(policy, current);
    const pr = policyProfile(policy, roster);
    const truthFields = pr ? policyFields(pr) : null;
    const revNote = st.inheritsFrom ? 'inherited' : (st.sharedWith.length ? 'shared' : 'this role only');
    const revChip = historyApi?.list
      ? el('button', { class: 'chip st-rev-link', type: 'button', 'aria-label': `Show revision history: ${policy.policyKey}`,
        title: 'Open this role\'s revision history (read-only).', dataset: { revLink: policy.policyKey } }, `rev ${policy.policyRevision ?? '?'}`)
      : null;
    revChip?.addEventListener('click', () => { refocus = { attr: 'revLink', key: policy.policyKey }; openHistory(policy, policy.policyRevision ?? null); });
    const label = el('h4', {}, 'Policy', el('span', { class: 'n' }, revChip ?? `rev ${policy.policyRevision ?? '?'}`, ` · ${revNote}`));
    const refLine = st.inheritsFrom
      ? el('div', { class: 'st-ref', dataset: { policyRef: st.inheritsFrom.policyKey } },
        el('span', { class: 'chip ref', dataset: { inherits: st.inheritsFrom.policyKey } }, inheritChipText(st.inheritsFrom)),
        el('span', { class: 'muted small' }, 'its policy fields are read-only here — edit them on that role, or Edit → Own policy to detach'))
      : null;
    if (!draft) return [label, refLine, restRows(policy, policy.permissionCeiling, truthFields)];
    const out = [label, sharingOn() ? el('div', { class: 'rows st-rows' }, inheritRow(policy, draft, st)) : null];
    if (draft.inheritFrom) {
      // inheriting (now or after Save): the fields are the source's, read-only
      const source = current.find((p) => p.policyKey === draft.inheritFrom);
      const spr = source ? policyProfile(source, roster) : null;
      const name = source?.displayName || draft.inheritFrom;
      out.push(el('div', { class: 'st-ref', dataset: { policyRef: draft.inheritFrom } },
        el('span', { class: 'chip ref', dataset: { inherits: draft.inheritFrom } },
          inheritChipText({ name, revision: source?.policyRevision ?? '?' }))),
      restRows(source ?? policy, source?.permissionCeiling ?? policy.permissionCeiling, spr ? policyFields(spr) : truthFields,
        el('span', { class: 'field-help' }, `read-only — ${name}'s policy`)));
      return out;
    }
    out.push(editRows(policy, draft, Boolean(pr)));
    return out;
  }

  // ---- VARIANTS ----------------------------------------------------------------------

  function variantInset(policy, v) {
    const id = `${policy.policyKey}/${v.variantKey}`;
    const pr = profileFor(v, roster);
    const vdraft = editingVariant.get(id);
    const off = !v.enabled || v.available === false;
    const kv = variantSummary(v, pr, endpoints);
    const endpointId = v.endpointId ?? pr?.endpointId;
    const endpointRow = (Array.isArray(endpoints) ? endpoints : []).find((e) => e.endpointId === endpointId);
    // The roster row's own `metered` (the server's one classifier) makes the badge API even when the
    // endpoints list is not loaded, so the card never disagrees with the launch guard.
    const endpointMark = harnessFamily(v.harness ?? pr?.harness) === 'codex' ? null
      : v.metered === true && !endpointRow ? { kind: 'api', label: 'API', title: 'A metered (API-billed) endpoint: launches on it bill its credential.' }
        : endpointBadge(endpointRow ?? {});
    const mismatch = variantKeyMismatch(v); // the key names a harness the variant does not run on (the two mislabeled rows)
    const editBtn = vdraft ? null : el('button', { class: 'btn btn-small', type: 'button', 'aria-label': `Edit variant: ${id}`,
      title: 'Edit this variant\'s fields and whether it is enabled — nothing is saved until Save.' }, 'Edit');
    editBtn?.addEventListener('click', () => {
      editingVariant.set(id, { enabled: v.enabled === true, fields: variantFields(pr, v), note: '' });
      draw();
    });
    const head = el('div', { class: 'st-line' },
      el('strong', { class: 'st-variant-title' }, v.label || v.variantKey),
      el('span', { class: 'chip mono', title: vdraft ? 'The key cannot be changed.' : null }, v.variantKey),
      v.harness ? el('span', { class: 'chip', dataset: { harness: v.harness } }, v.harness) : null,
      mismatch ? el('span', { class: 'chip st-mismatch', dataset: { mismatch: mismatch.runs }, title: 'Edit the variant to set its harness.' },
        `⚠ ${mismatch.text}`) : null,
      v.variantRevision != null ? el('span', { class: 'muted small' }, `rev ${v.variantRevision}`) : null,
      // A metered (API-billed) variant -- an agent launches it only with can_launch_metered.
      v.metered === true ? el('span', { class: 'chip ep-badge ep-badge-api st-metered', dataset: { metered: 'true' }, 'aria-label': `Metered (API-billed): ${id}`,
        title: 'Metered (API-billed): an agent launches it only when its own role holds "may launch metered variants"; never a default or a task preference.' }, '$') : null,
      el('span', { class: 'st-line-end' }, variantBadges(v), editBtn));
    if (!vdraft) {
      return el('div', { class: 'inset st-variant' + (v.isDefault ? ' is-default' : '') + (off ? ' is-off' : ''), dataset: { variant: v.variantKey } },
        head,
        kv.length ? el('div', { class: 'st-kv' }, kv.map(([k, val]) => el('span', {}, el('b', {}, k), el('span', { class: k === 'model' ? 'mono' : null }, String(val)),
          k === 'endpoint' && endpointMark ? el('span', { class: `chip endpoint-${endpointMark.kind}`, title: endpointMark.title }, endpointMark.label) : null))) : null);
    }
    // edit state: the same inset, the V fields as controls (never a modal)
    const writable = viaVariant() || (Boolean(pr) && canWriteProfiles());
    const ctl = [];
    if (writable) {
      const harnessKey = vdraft.fields.harness;
      const harness = el('select', { 'aria-label': `Harness: ${id}`, title: 'Switching harness clears the model, effort, permission and endpoint — they belong to the old one.' },
        harnessChoicesFor(harnesses, v.harness).map((c) => el('option', { value: c.value, disabled: c.disabled }, c.label)));
      harness.value = harnessKey;
      harness.addEventListener('change', () => { applyEditHarness(vdraft, harness.value); draw(); });
      const listId = `st-models-${datalistSeq += 1}`;
      const model = el('input', { type: 'text', value: vdraft.fields.model, 'aria-label': `Model: ${id}`, placeholder: 'model', list: listId });
      model.addEventListener('input', () => { vdraft.fields.model = model.value.trim(); });
      const suggestions = el('datalist', { id: listId }, modelSuggestions(harnessKey, codexModels).map((m) => option(m, m)));
      const effort = el('select', { 'aria-label': `Effort: ${id}` },
        effortOptionsFor(harnessKey, vdraft.fields.effort, advertisedCodexEfforts(codexModels, vdraft.fields.model)).map((o) => option(o.value, o.label)));
      effort.value = vdraft.fields.effort;
      effort.addEventListener('change', () => { vdraft.fields.effort = effort.value; });
      const perm = el('select', { 'aria-label': `Permission: ${id}`, disabled: harnessFamily(harnessKey) === 'codex',
        title: harnessFamily(harnessKey) === 'codex' ? 'Codex takes its approval policy / sandbox from .codex/config.toml.' : null },
      option('', "CLI's own default"), PERMISSION_MODES.map((x) => option(x, x)));
      perm.value = vdraft.fields.permissionMode;
      perm.addEventListener('change', () => { vdraft.fields.permissionMode = perm.value; });
      const eps = Array.isArray(endpoints) ? endpoints : [];
      const endpoint = el('select', { 'aria-label': `Endpoint: ${id}` }, option('', 'Ambient default'),
        eps.map((e) => option(e.endpointId, endpointLabel(e.endpointId, eps))),
        vdraft.fields.endpointId && !eps.some((e) => e.endpointId === vdraft.fields.endpointId)
          ? option(vdraft.fields.endpointId, endpointLabel(vdraft.fields.endpointId, eps, v.endpointLabel)) : null);
      endpoint.value = vdraft.fields.endpointId;
      endpoint.addEventListener('change', () => { vdraft.fields.endpointId = endpoint.value; });
      endpoint.disabled = harnessFamily(harnessKey) === 'codex';
      const instr = el('select', { 'aria-label': `Instructions: ${id}` }, option('replace', 'replace'), option('append', 'append'));
      instr.value = vdraft.fields.instructionMode;
      instr.addEventListener('change', () => { vdraft.fields.instructionMode = instr.value; });
      ctl.push(el('label', { class: 'st-field' }, el('b', {}, 'key'), el('span', { class: 'chip mono', title: 'The key cannot be changed.' }, `${v.variantKey} · read-only`)),
        el('label', { class: 'st-field' }, el('b', {}, 'harness'), harness),
        el('label', { class: 'st-field' }, el('b', {}, 'model'), model, suggestions), el('label', { class: 'st-field' }, el('b', {}, 'effort'), effort),
        el('label', { class: 'st-field' }, el('b', {}, 'permission'), perm), el('label', { class: 'st-field' }, el('b', {}, 'endpoint'), endpoint),
        el('label', { class: 'st-field' }, el('b', {}, 'instructions'), instr));
      if (viaVariant() && Object.hasOwn(v, 'contextMode')) {
        const claudeOnly = harnessFamily(harnessKey) === 'codex';
        const prompts = el('input', { type: 'checkbox', checked: vdraft.fields.enablePermissionPrompts, disabled: claudeOnly,
          'aria-label': `Permission prompts: ${id}` });
        prompts.addEventListener('change', () => { vdraft.fields.enablePermissionPrompts = prompts.checked; });
        const context = el('select', { 'aria-label': `Context mode: ${id}`, disabled: claudeOnly },
          CONTEXT_MODES.map((m) => option(m.value, m.label)));
        context.value = vdraft.fields.contextMode;
        context.addEventListener('change', () => { vdraft.fields.contextMode = context.value; });
        // 300K / 1.5M shorthand; an unparsed value is stored as NaN, never guessed -- Save refuses it
        // (variantDraftProblem). The typed text rides on the draft so a redraw shows it, not "NaN".
        const threshold = tokenCountInput({ label: 'context threshold', value: vdraft.thresholdText ?? vdraft.fields.contextThresholdTokens,
          min: MIN_CONTEXT_THRESHOLD, max: MAX_CONTEXT_THRESHOLD, allowBlank: false, disabled: claudeOnly,
          dataKey: 'contextThresholdTokens', ariaLabel: `Context threshold: ${id}`, help: TOKEN_HELP });
        threshold.input.addEventListener('input', () => {
          const t = threshold.parse();
          vdraft.thresholdText = threshold.input.value;
          vdraft.fields.contextThresholdTokens = t.ok ? t.value : Number.NaN;
        });
        ctl.push(el('label', { class: 'st-field' }, el('b', {}, 'permission prompts'), prompts),
          el('label', { class: 'st-field' }, el('b', {}, 'context mode'), context),
          el('div', { class: 'st-field' }, threshold.node));
      }
      if (vdraft.note) ctl.push(el('span', { class: 'field-help st-note' }, vdraft.note));
    } else if (kv.length) {
      ctl.push(el('span', { class: 'muted small' }, 'fields read-only here (no roster entry to write)'));
    }
    const enabledBox = el('input', { type: 'checkbox', checked: vdraft.enabled === true, 'aria-label': `Enabled: ${id}`,
      title: 'Enable (= approve) or disable this variant on Save. Enabling a gate-bearing variant re-checks protection parity.' });
    enabledBox.addEventListener('change', () => { vdraft.enabled = enabledBox.checked; });
    const save = el('button', { class: 'btn btn-small btn-primary', type: 'button', 'aria-label': `Save variant: ${id}` }, 'Save');
    const cancel = el('button', { class: 'btn btn-small', type: 'button', 'aria-label': `Cancel variant: ${id}` }, 'Cancel');
    cancel.addEventListener('click', () => { editingVariant.delete(id); draw(); });
    save.addEventListener('click', async () => {
      const problem = variantDraftProblem({ fields: variantFields(pr, v) }, vdraft);
      if (problem) { say(policy.policyKey, 'critical', problem.message); draw(); return; } // nothing sent, the row stays open
      const steps = variantSavePlan(policy, v, { enabled: v.enabled === true, fields: variantFields(pr, v) }, vdraft,
        writable ? (pr?.profileId ?? v.profileId ?? null) : null, { viaVariant: viaVariant() });
      if (!steps.length) { editingVariant.delete(id); draw(); return; }
      save.disabled = true; cancel.disabled = true;
      say(policy.policyKey, 'info', null);
      const ok = await send(policy.policyKey, steps);
      if (ok) { editingVariant.delete(id); say(policy.policyKey, 'good', `${v.label || v.variantKey} saved.`); }
      draw();
    });
    return el('div', { class: 'inset st-variant is-editing' + (v.isDefault ? ' is-default' : ''), dataset: { variant: v.variantKey } },
      head,
      el('div', { class: 'st-kv st-kv-edit' }, ctl, el('label', { class: 'check' }, enabledBox, 'enabled')),
      el('div', { class: 'st-foot' }, save, cancel));
  }

  // "+ Add variant": a row; its form an inset. NEW: harness (required) · key · model · effort · copy
  // from — no name box, the server derives the label. ATTACH keeps the legacy path (fold a roster entry in).
  function addVariant(policy) {
    const key = policy.policyKey;
    const attachable = attachableProfiles(current, roster);
    const variants = Array.isArray(policy.variants) ? policy.variants : [];
    const taken = new Set(variants.map((x) => x.variantKey));
    const modes = [];
    if (viaVariant() && variantApi.create) modes.push({ value: 'new', label: 'New variant' });
    if (attachable.length) modes.push({ value: 'attach', label: 'Attach a roster entry…' });
    if (!modes.length) return null;
    const draft = adding.get(key);
    if (!draft) {
      const btn = el('button', { class: 'btn btn-small', type: 'button', 'aria-label': `Add variant: ${key}` }, '+ Add variant');
      btn.addEventListener('click', () => {
        adding.set(key, { mode: modes[0].value, copy: '', harness: '', variantKey: '', keyTouched: false, model: '', effort: '', endpointId: '', permissionMode: '', note: '', label: '' });
        draw();
      });
      return el('div', { class: 'row st-add' }, btn, el('span', { class: 'field-help' }, ADD_VARIANT_HELP));
    }
    if (!modes.some((m) => m.value === draft.mode)) draft.mode = modes[0].value;
    const how = el('select', { 'aria-label': `Add variant how: ${key}` }, modes.map((m) => option(m.value, m.label)));
    how.value = draft.mode;
    how.addEventListener('change', () => { draft.mode = how.value; draw(); });
    const parts = [how];
    if (draft.mode === 'attach') {
      const entry = el('select', { 'aria-label': `Attach roster entry: ${key}` }, option('', 'Attach a roster entry…'), attachable.map((c) => option(c.name, c.name)));
      entry.value = draft.label;
      entry.addEventListener('change', () => { draft.label = entry.value; });
      parts.push(entry);
    } else {
      const source = variants.find((x) => x.variantKey === draft.copy) ?? null;
      const copy = el('select', { 'aria-label': `Copy from: ${key}`, title: 'Copies the model, effort and settings of a variant on the same harness; across harnesses only the instruction mode carries.' },
        option('', 'Start empty'), variants.map((x) => option(x.variantKey, `Copy from ${x.label || x.variantKey} (${x.variantKey})`)));
      copy.value = draft.copy;
      copy.addEventListener('change', () => {
        draft.copy = copy.value;
        const picked = variants.find((x) => x.variantKey === draft.copy);
        if (picked) applyAddCopy(draft, picked, taken); // the harness is the source's EFFECTIVE one
        draw();
      });
      const harness = el('select', { 'aria-label': `Harness: ${key}`, required: true,
        title: 'Required — a variant always runs on one harness. A harness the instance has not enabled is greyed with the reason.' },
      option('', 'Choose a harness…'),
      harnessChoicesFor(harnesses).map((c) => el('option', { value: c.value, disabled: c.disabled }, c.label)));
      harness.value = draft.harness;
      harness.addEventListener('change', () => { applyAddHarness(draft, harness.value, taken, source?.harness ?? null); draw(); });
      parts.push(copy, harness);
      const vkey = el('input', { type: 'text', value: draft.variantKey, placeholder: 'variant key (a-z, 0-9, -)', 'aria-label': `New variant key: ${key}` });
      vkey.addEventListener('input', () => { draft.variantKey = vkey.value; draft.keyTouched = true; });
      const listId = `st-add-models-${datalistSeq += 1}`;
      const model = el('input', { type: 'text', value: draft.model, placeholder: 'model', 'aria-label': `New variant model: ${key}`, list: listId });
      model.addEventListener('input', () => { draft.model = model.value.trim(); });
      const suggestions = el('datalist', { id: listId }, draft.harness ? modelSuggestions(draft.harness, codexModels).map((m) => option(m, m)) : null);
      const effort = el('select', { 'aria-label': `New variant effort: ${key}` },
        (draft.harness ? effortOptionsFor(draft.harness, draft.effort, advertisedCodexEfforts(codexModels, draft.model)) : [{ value: '', label: 'Default effort' }])
          .map((o) => option(o.value, o.label)));
      effort.value = draft.effort;
      effort.addEventListener('change', () => { draft.effort = effort.value; });
      const claudeOnly = harnessFamily(draft.harness) === 'codex';
      const eps = Array.isArray(endpoints) ? endpoints : [];
      const endpoint = el('select', { 'aria-label': `New variant endpoint: ${key}`, disabled: claudeOnly }, option('', 'Ambient default'),
        eps.map((e) => option(e.endpointId, `${endpointLabel(e.endpointId, eps)} · ${endpointBadge(e).label}${e.metered === true ? ' · metered' : ''}`)),
        draft.endpointId && !eps.some((e) => e.endpointId === draft.endpointId) ? option(draft.endpointId, endpointLabel(draft.endpointId, eps, source?.endpointLabel)) : null);
      endpoint.value = draft.endpointId;
      endpoint.addEventListener('change', () => { draft.endpointId = endpoint.value; });
      const perm = el('select', { 'aria-label': `New variant permission: ${key}`, disabled: claudeOnly },
        option('', "CLI's own default"), PERMISSION_MODES.map((x) => option(x, x)));
      perm.value = draft.permissionMode;
      perm.addEventListener('change', () => { draft.permissionMode = perm.value; });
      parts.push(vkey, endpoint, model, suggestions, effort, perm);
    }
    if (draft.mode === 'attach') {
      const vkey = el('input', { type: 'text', value: draft.variantKey, placeholder: 'variant key (a-z, 0-9, -)', 'aria-label': `New variant key: ${key}` });
      vkey.addEventListener('input', () => { draft.variantKey = vkey.value; });
      parts.push(vkey);
    }
    const create = el('button', { class: 'btn btn-small btn-primary', type: 'button', 'aria-label': `Create variant: ${key}`,
      title: 'Adds the variant to this role, disabled — enable it from its row when it is ready.' }, 'Add variant');
    const cancel = el('button', { class: 'btn btn-small', type: 'button', 'aria-label': `Cancel add variant: ${key}` }, 'Cancel');
    cancel.addEventListener('click', () => { adding.delete(key); say(key, 'info', null); draw(); });
    create.addEventListener('click', async () => {
      const variantKey = draft.variantKey.trim();
      if (draft.mode === 'attach' && (!draft.label || !variantKey)) {
        say(key, 'warning', 'Pick a roster entry and give the new variant a key.');
        draw();
        return;
      }
      if (draft.mode === 'new' && !draft.harness) {
        say(key, 'warning', 'Pick a harness — a variant always runs on one.');
        draw();
        return;
      }
      if (draft.mode === 'new' && !variantKey) {
        say(key, 'warning', 'Give the new variant a key.');
        draw();
        return;
      }
      if (!isSlug(variantKey)) {
        say(key, 'warning', 'The variant key is a lowercase slug: a-z, 0-9 and -.');
        draw();
        return;
      }
      create.disabled = true; cancel.disabled = true;
      say(key, 'info', null);
      if (draft.mode === 'attach') {
        if (await send(key, [{ kind: 'act', key, payload: attachPayload(draft.label, variantKey) }])) {
          adding.delete(key);
          say(key, 'good', `${draft.label} attached as variant ${variantKey} — disabled until you enable it.`);
        }
        draw();
        return;
      }
      try {
        const source = variants.find((x) => x.variantKey === draft.copy);
        const result = await variantApi.create(key, newVariantBody({
          harness: draft.harness, variantKey, model: draft.model.trim(), effort: draft.effort,
          endpointId: draft.endpointId, permissionMode: draft.permissionMode, copyFrom: source?.variantId ?? draft.copy }));
        if (Array.isArray(result?.policies)) current = result.policies;
        adding.delete(key);
        say(key, 'good', `${result?.label ?? variantKey} added as variant ${variantKey} (${draft.harness}) — disabled until you enable it.`);
      } catch (e) {
        say(key, 'critical', e?.message || 'The request failed.');
      }
      await refresh();
      draw();
    });
    const labelPreview = draft.mode === 'new' && draft.variantKey.trim()
      ? el('span', { class: 'muted small st-derived-label' }, `label: ${policy.displayName || key} · ${draft.variantKey.trim()}`) : null;
    return el('div', { class: 'inset st-add-form', dataset: { adding: key } },
      el('div', { class: 'st-add' }, parts),
      draft.note ? el('div', { class: 'field-help st-note' }, draft.note) : null,
      el('div', { class: 'st-foot' }, create, cancel, labelPreview,
        el('span', { class: 'field-help' }, draft.mode === 'attach'
          ? 'folds that roster entry in; refused unless it matches this role on every policy field'
          : 'the label is derived from the role and the key; the variant arrives disabled')));
  }

  // ---- the card ------------------------------------------------------------------------

  function policySection(policy) {
    const key = policy.policyKey;
    const draft = editing.get(key) ?? null;
    const st = inheritState(policy, current);
    const pr = policyProfile(policy, roster);
    const applyBtn = el('button', { class: 'btn btn-small', type: 'button', 'aria-label': `Apply to running sessions: ${key}`,
      title: 'Re-pin sessions already running under this policy to its current revision.' }, 'Apply to running');
    applyBtn.addEventListener('click', async () => {
      if (askConfirm) {
        const ok = await askConfirm({
          title: `Apply "${key}" to running sessions?`,
          body: `Sessions already running under ${key} will be re-pinned to revision ${policy.policyRevision}.`,
          confirmLabel: 'Apply',
        });
        if (!ok) return;
      }
      applyBtn.disabled = true;
      run(key, applyToRunningPayload(), (result) => say(key, 'good', applyToRunningSummary(result, key)));
    });

    let headCtl;
    if (draft) {
      const save = el('button', { class: 'btn btn-small btn-primary', type: 'button', 'aria-label': `Save role: ${key}`, disabled: busy.has(key) }, 'Save');
      const cancel = el('button', { class: 'btn btn-small', type: 'button', 'aria-label': `Cancel edit: ${key}`, disabled: busy.has(key) }, 'Cancel');
      cancel.addEventListener('click', () => { editing.delete(key); draw(); });
      save.addEventListener('click', async () => {
        const steps = roleSavePlan(policy, roleTruth(policy), draft, pr?.profileId ?? null, { viaPolicy: viaPolicy() });
        if (!steps.length) { editing.delete(key); draw(); return; }
        busy.add(key);
        say(key, 'info', null);
        draw();
        const ok = await send(key, steps);
        busy.delete(key);
        if (ok) { editing.delete(key); say(key, 'good', 'Saved. Running sessions keep their revision until you apply it.'); }
        draw();
      });
      headCtl = [badge('info', 'editing'), save, cancel];
    } else {
      const edit = el('button', { class: 'btn btn-small', type: 'button', 'aria-label': `Edit role: ${key}`,
        title: 'Edit this role\'s policy, where it comes from and its default variant — nothing is saved until Save.' }, 'Edit');
      edit.addEventListener('click', () => {
        const t = roleTruth(policy);
        editing.set(key, { ...t, fields: { ...t.fields } });
        draw();
      });
      headCtl = [edit];
    }

    const variants = Array.isArray(policy.variants) ? policy.variants : [];
    const enabledCount = variants.filter((v) => v.enabled).length;
    const def = variants.find((v) => v.isDefault === true);
    const name = policy.displayName || key;
    const open = !collapsed.has(key);
    const chev = el('button', { class: 'chev st-chev', type: 'button', 'aria-expanded': open ? 'true' : 'false', 'aria-label': chevLabel(name, open),
      dataset: { chev: key } }, '▸');
    chev.addEventListener('click', () => {
      if (collapsed.has(key)) collapsed.delete(key); else collapsed.add(key);
      store?.set(writeCollapsed(collapsed));
      refocus = { attr: 'chev', key };
      draw();
    });
    const head = el('div', { class: 'st-line st-role-head' },
      chev,
      el('h3', {}, name),
      el('span', { class: 'chip mono' }, key),
      policy.category && policy.category !== name && policy.category !== key ? el('span', { class: 'chip' }, policy.category) : null,
      policy.gateBearing ? badge('warning', 'gate-bearing') : null,
      policy.permissionCeiling ? el('span', { class: 'chip' }, `ceiling: ${policy.permissionCeiling}`) : null,
      st.inheritsFrom ? el('span', { class: 'chip ref', dataset: { inherits: st.inheritsFrom.policyKey } }, inheritChipText(st.inheritsFrom)) : null,
      st.sharedWith.length ? el('span', { class: 'chip ref', dataset: { sharedWith: st.sharedWith.join('|') } }, sharedWithChipText(st.sharedWith)) : null,
      el('span', { class: 'muted small st-meta' }, roleMeta(policy, pr)),
      el('span', { class: 'st-line-end' }, headCtl, applyBtn));
    const cls = 'card st-role' + (policy.gateBearing ? ' is-gate' : '') + (draft ? ' is-editing' : '');
    if (!open) return el('section', { class: cls, dataset: { policy: key, state: 'collapsed' } }, head);
    const picker = variants.length
      ? variantPick({
        chips: variantChipSpecs(variants),
        value: draft ? draft.defaultVariant : (def?.variantKey ?? ''),
        label: `Default variant: ${key}`,
        readOnly: !draft,
        title: draft ? null : 'Edit the role to change its default variant.',
        onPick: (k) => { if (draft) draft.defaultVariant = k; },
      })
      : null;
    return el('section', { class: cls, dataset: { policy: key, state: 'expanded' } },
      head,
      policy.gateBearing ? el('p', { class: 'field-help' }, GATE_NOTE) : null,
      policyBlock(policy, draft),
      historyApi?.list ? kids.historyCard(policy) : null,
      previewApi?.get ? kids.previewCard(policy) : null,
      el('h4', {}, 'Variants', el('span', { class: 'n' }, `${enabledCount} of ${variants.length} enabled`)),
      variants.map((v) => variantInset(policy, v)),
      addVariant(policy),
      picker ? el('h4', {}, 'Default variant', el('span', { class: 'n' }, draft ? 'pick, then Save' : 'what a launch uses when nothing names one')) : null,
      picker,
      messages.get(key) ?? null);
  }

  function draw() {
    replace(host, current.length
      ? current.map(policySection)
      : el('p', { class: 'muted' }, 'No role policies in this workspace yet.'));
    if (refocus) {
      // a keyboard toggle keeps its place: the redrawn chevron of that role takes the focus back
      const { attr, key } = refocus;
      refocus = null;
      const find = (n) => (n.dataset?.[attr] === key ? n : (n.childNodes ? [...n.childNodes].map(find).find(Boolean) : null));
      find(host)?.focus?.();
    }
  }

  draw();
  if (historyTarget?.policyKey && historyApi?.list) {
    const target = current.find((p) => p.policyKey === historyTarget.policyKey);
    if (target) openHistory(target, Number.isFinite(historyTarget.revision) ? historyTarget.revision : null);
  }
  return {
    node: host,
    setPolicies(list) { current = Array.isArray(list) ? list : []; draw(); },
    setProfiles(list) { roster = Array.isArray(list) ? list : []; draw(); },
  };
}
