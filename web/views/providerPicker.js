// SPDX-License-Identifier: AGPL-3.0-or-later
// The harness/model/effort picker, built once and hostable twice: today as the Settings
// page's session-defaults editor (settings.js, this file's only caller so
// far), later reusable unmodified as the composer's per-session
// override. This component is deliberately built standalone, not
// wired into anything under an `orchestrator` route, so it's ready to be
// imported there.
//
// Reads the provider list handed to it; never fetches or edits providers
// itself — it reads the provider list + role defaults
// from the shared core and never edits providers itself.

import { el, clear } from '../dom.js';
import { endpointLabel, AMBIENT_ENDPOINT_LABEL } from '../ui/endpointLabel.js';

// A closed list on purpose (a picker needs finite options to render as a
// <select>) but not a schema-level enum anywhere — a harness's actual
// effort/permission vocabulary is a UI convenience, easy to extend here
// without touching Storage::RoleDefaultDraft's free-text effort/
// permission_mode columns (EndpointStore.hpp's own comment on why those
// columns carry no CHECK). Verified against `claude --help` directly,
// not against web docs: permission-mode's six real choices are acceptEdits,
// auto, bypassPermissions, manual, dontAsk, plan; there is no "default".
// Never offer it, and never pre-select it (see permissionSelect below):
// `--permission-mode default` is an argument `claude`
// rejects outright, so the spawned session dies before
// producing any output at all. Effort's values (low/medium/high/xhigh/
// max) were re-confirmed correct against the same --help output.
// Exported so settings.js's preset add form offers the
// same verified vocabulary instead of duplicating (and risking drifting
// from) this list.
export const EFFORT_LEVELS = ['low', 'medium', 'high', 'xhigh', 'max'];
// A Codex session's effort rides turn/start
// `effort`. This static four is only the FALLBACK for a model nothing is known
// about: the server accepts exactly the levels the selected model
// ADVERTISES (model/list supportedReasoningEfforts -- xhigh, max, ... where the
// model has them), and GET /api/codex/models hands those to the picker
// (effortOptionsFor's `advertised`). The launch form and Settings
// keep EFFORT_LEVELS (no harness).
export const CODEX_EFFORT_LEVELS = ['minimal', 'low', 'medium', 'high'];

// The advertised effort levels for `model` out of GET /api/codex/models'
// `models` ([{model, displayName, supportedReasoningEfforts[], ...}]): a slug
// match first, then a case-insensitive slug or display name (the server's own
// resolve_codex_model precedence). null = nothing known for that model (no
// list, no match, or the entry advertises no levels) -> the static fallback.
export function advertisedCodexEfforts(models, model) {
  const wanted = String(model ?? '').trim();
  if (!wanted || !Array.isArray(models)) return null;
  const lower = wanted.toLowerCase();
  const hit = models.find((m) => m?.model === wanted)
    ?? models.find((m) => String(m?.model ?? '').toLowerCase() === lower)
    ?? models.find((m) => m?.displayName && String(m.displayName).toLowerCase() === lower);
  const levels = hit?.supportedReasoningEfforts;
  return Array.isArray(levels) && levels.length ? levels.filter((l) => typeof l === 'string' && l) : null;
}

// The effort <select> options for a session on `harnessKey`: [{value, label}].
// Claude / unknown harness: "Default effort" + EFFORT_LEVELS, exactly as before.
// Codex: the model's ADVERTISED levels when `advertised` (an array, see
// advertisedCodexEfforts) is given, else the static four; "Default effort" is
// offered only while the session has none (a live Codex thread cannot return
// to the default — the server refuses it), and a stored value outside the list
// (a row saved before the server validated it, or a level the model does not
// advertise) is kept as an extra option so the card shows what is really
// stored instead of a blank that would force a pointless respawn. An
// ADVERTISED level is never labelled unsupported.
export function effortOptionsFor(harnessKey, currentEffort, advertised) {
  const cap = (lvl) => lvl[0].toUpperCase() + lvl.slice(1);
  if (String(harnessKey ?? '').trim().toLowerCase() !== 'codex') {
    return [{ value: '', label: 'Default effort' }, ...EFFORT_LEVELS.map((lvl) => ({ value: lvl, label: cap(lvl) }))];
  }
  const levels = Array.isArray(advertised) && advertised.length ? advertised : CODEX_EFFORT_LEVELS;
  const out = [];
  if (!currentEffort) out.push({ value: '', label: 'Default effort' });
  else if (!levels.includes(currentEffort)) out.push({ value: currentEffort, label: `${cap(currentEffort)} (unsupported)` });
  for (const lvl of levels) out.push({ value: lvl, label: cap(lvl) });
  return out;
}

export const PERMISSION_MODES = ['manual', 'acceptEdits', 'plan', 'auto', 'dontAsk', 'bypassPermissions'];

// permissionMode is a Claude CLI flag only —
// a Codex session takes its approval policy / sandbox from .codex/config.toml
// (the session's `codexPolicy`), and the server refuses a mode change on a
// Codex row. Every surface that offers the control (the launch form, the
// session composer) disables it with this one-line reason for harness=codex.
export const CODEX_PERMISSION_MODE_REASON =
  'Codex uses approval policy / sandbox from .codex/config.toml — see codexPolicy';

// The reason the permission-mode control is unavailable for `harnessKey`
// ('codex' in any case; the registry key or a row's saved spelling), or ''
// when the control applies (Claude Code, unknown/empty harness).
export function permissionModeLockReason(harnessKey) {
  return String(harnessKey ?? '').trim().toLowerCase() === 'codex' ? CODEX_PERMISSION_MODE_REASON : '';
}

// `endpoints` — the full (instance-level) endpoint list;
// every kind is launchable through the one in-code harness now (the old
// "harness" vs "model_endpoint" kind split, and its "only harness rows
// are launchable" rule, doesn't exist anymore — an ollama-kind endpoint
// IS how you launch a session against a local model, same as before,
// just no longer gated on a kind string). `value` — the current
// {endpointId, model, effort, permissionMode, useTeamKey} snapshot;
// `onChange(next)` fires with the same shape, whole, on every edit — this
// component's one caller re-collects current values wholesale rather
// than diffing deltas, so a full snapshot is the simpler contract.
// `useTeamKey` is an INTENT flag only, never a resolved
// credentialId — this component never fetches (this file's own header
// comment), so turning the toggle on can't itself call
// POST .../resolve-credential; the caller does that at submit time, using
// `endpointId` + this flag, exactly the same way it already turns
// `endpointId`/`model` into the launch payload. Returns the container
// node; the caller mounts it wherever it likes.
// `pickerOptions.harness` (optional): the session's harness, so
// a Codex session offers the Codex effort list; omitted = the Claude list.
// `pickerOptions.codexModels` (optional): GET /api/codex/models'
// `models`; with it a Codex session's effort list is the typed model's
// advertised levels. It usually arrives AFTER the picker is built, so the
// returned node also carries `setCodexModels(models)`, which re-renders the
// effort options in place (keeping the selection), and the list re-renders
// whenever the model changes.
export function providerPicker(endpoints, value, onChange, pickerOptions) {
  const options = endpoints ?? [];
  const current = {
    endpointId: value?.endpointId ?? '',
    model: value?.model ?? '',
    effort: value?.effort ?? '',
    permissionMode: value?.permissionMode ?? '',
    useTeamKey: value?.useTeamKey ?? false,
  };

  // The v39 migration deliberately dissolved the old "Claude subscription"
  // endpoint row — ambient subscription auth needs no endpoint at all
  // (no base_url override; `claude` just uses whatever's logged in on
  // this machine), so there's nothing left to list for it. But leaving
  // this option worded as "Choose an endpoint…" reads as an unfulfilled
  // REQUIRED choice, hiding that blank IS Claude Code (the harness
  // itself is always claude-code regardless of this select — see
  // ApiRoutes.cpp's own hardcoded harness field at session creation;
  // this control only ever picks a network-target override on top of
  // it). Worded explicitly now so the default reads as a real, working
  // choice, not a blocked one.
  const harnessSelect = el('select', { class: 'picker-harness', 'aria-label': 'Endpoint' },
    el('option', { value: '' }, `${AMBIENT_ENDPOINT_LABEL} — Claude Code, this machine's subscription`),
    options.map((p) => el('option', { value: p.endpointId }, endpointLabel(p.endpointId, options))),
    // A bound endpoint this list does not hold reads "unknown endpoint <8>", never a silent swap to the default.
    current.endpointId && !options.some((p) => p.endpointId === current.endpointId)
      ? el('option', { value: current.endpointId }, endpointLabel(current.endpointId, options, value?.endpointLabel)) : null);
  harnessSelect.value = current.endpointId;

  // A shortcut INTO
  // the fields below, never a lockout: picking a preset fills model/
  // effort/permissionMode, all three stay editable after, and editing any
  // of them by hand drops this select back to "Custom" (the draft's own
  // rule). Repopulated from the newly-selected endpoint's own `presets`
  // array (riding the endpoint row — no separate fetch needed) every time harnessSelect changes;
  // hidden entirely for an endpoint with none, so an unconfigured
  // endpoint adds zero noise.
  const presetSelect = el('select', { class: 'picker-preset', 'aria-label': 'Preset' });

  function currentEndpoint() {
    return options.find((p) => p.endpointId === harnessSelect.value);
  }

  // null (the common case — no BYOK grant on this
  // endpoint for the signed-in principal) means unrestricted; a real
  // array is the allow-list a preset/manual model gets checked against.
  // Never applies to the ambient case at all —
  // moot here anyway since it's keyed off the SAME endpointId either way.
  function allowedModels() {
    return currentEndpoint()?.myAllowedModels ?? null;
  }

  function presetsForCurrentHarness() {
    const presets = currentEndpoint()?.presets ?? [];
    const allowed = allowedModels();
    return allowed ? presets.filter((p) => p.model && allowed.includes(p.model)) : presets;
  }

  function renderPresetOptions() {
    const presets = presetsForCurrentHarness();
    clear(presetSelect);
    presetSelect.append(el('option', { value: '' }, 'Custom'));
    for (const preset of presets) {
      presetSelect.append(el('option', { value: preset.presetId }, preset.label));
    }
    presetSelect.value = '';
    presetSelect.style.display = presets.length ? '' : 'none';
  }

  const modelInput = el('input', {
    type: 'text', class: 'picker-model', placeholder: 'model (e.g. claude-sonnet-5)', 'aria-label': 'Model', value: current.model,
  });
  // A courtesy check only — the real enforcement is
  // server-side at launch (ApiRoutes.cpp's own grant check), since a raw
  // API call could bypass this picker entirely. Only ever fires under an
  // active BYOK restriction; everyone else never sees this node populated.
  const modelRestrictionNotice = el('div', { class: 'field-help' });

  function checkModelRestriction() {
    const allowed = allowedModels();
    const typed = modelInput.value.trim();
    if (allowed && typed && !allowed.includes(typed)) {
      modelRestrictionNotice.textContent = `Your account is limited to: ${allowed.join(', ')}`;
    } else {
      modelRestrictionNotice.textContent = '';
    }
  }

  let codexModels = pickerOptions?.codexModels ?? null;
  const isCodexHarness = String(pickerOptions?.harness ?? '').trim().toLowerCase() === 'codex';
  const effortOptionNodes = (selected) =>
    effortOptionsFor(pickerOptions?.harness, selected, isCodexHarness ? advertisedCodexEfforts(codexModels, modelInput.value) : null)
      .map((o) => el('option', { value: o.value }, o.label));
  const effortSelect = el('select', { class: 'picker-effort', 'aria-label': 'Effort' }, effortOptionNodes(current.effort));
  effortSelect.value = current.effort;

  // Rebuild the Codex effort options (the selected model's
  // advertised levels) without losing what is selected.
  function renderEffortOptions() {
    if (!isCodexHarness) return;
    const selected = effortSelect.value;
    clear(effortSelect);
    effortSelect.append(...effortOptionNodes(selected));
    effortSelect.value = selected;
  }

  // Empty-first, same "nothing chosen = omit the flag entirely" contract
  // as effortSelect/harnessSelect above — never force a value the user
  // didn't actually pick. This is the fix for the invented "default"
  // value: an unselected picker now means claude runs with no
  // --permission-mode flag at all (the CLI's own built-in behavior),
  // not an invalid argument that kills the process before it starts.
  const permissionSelect = el('select', { class: 'picker-permission', 'aria-label': 'Permission mode' },
    el('option', { value: '' }, "CLI's own default"),
    PERMISSION_MODES.map((mode) => el('option', { value: mode }, mode)));
  permissionSelect.value = current.permissionMode;

  // Shown ONLY for an endpoint with a real credential
  // pool (hasCredentialPool) — for every other endpoint (the vast
  // majority) this renders nothing at all, zero noise. Defaults to the
  // subscription every time the selected endpoint changes, so a team key
  // is never silently spent when nobody asked for it — a principal without their own subscription
  // login for this endpoint can still switch it on explicitly.
  const subscriptionRadio = el('input', { type: 'radio', name: 'picker-auth-mode', value: 'subscription' });
  const teamKeyRadio = el('input', { type: 'radio', name: 'picker-auth-mode', value: 'teamKey' });
  const authModeToggle = el('div', { class: 'picker-auth-mode' },
    el('label', { class: 'check' }, subscriptionRadio, 'My subscription'),
    el('label', { class: 'check' }, teamKeyRadio, 'Team key (auto)'));

  function renderAuthModeToggle() {
    const hasPool = !!currentEndpoint()?.hasCredentialPool;
    authModeToggle.style.display = hasPool ? '' : 'none';
    if (!hasPool) {
      current.useTeamKey = false;
    }
    subscriptionRadio.checked = !current.useTeamKey;
    teamKeyRadio.checked = current.useTeamKey;
  }

  function emit() {
    checkModelRestriction();
    onChange({
      endpointId: harnessSelect.value,
      model: modelInput.value.trim(),
      effort: effortSelect.value,
      permissionMode: permissionSelect.value,
      useTeamKey: current.useTeamKey,
    });
  }
  harnessSelect.addEventListener('change', () => { current.useTeamKey = false; renderPresetOptions(); renderAuthModeToggle(); emit(); });
  modelInput.addEventListener('change', () => { presetSelect.value = ''; renderEffortOptions(); emit(); });
  modelInput.addEventListener('input', checkModelRestriction);
  effortSelect.addEventListener('change', () => { presetSelect.value = ''; emit(); });
  permissionSelect.addEventListener('change', () => { presetSelect.value = ''; emit(); });
  presetSelect.addEventListener('change', () => {
    const preset = presetsForCurrentHarness().find((p) => p.presetId === presetSelect.value);
    if (!preset) return; // "Custom" — leave the fields exactly as they are
    modelInput.value = preset.model ?? '';
    renderEffortOptions();
    effortSelect.value = preset.effort ?? '';
    permissionSelect.value = preset.permissionMode ?? '';
    emit();
  });
  subscriptionRadio.addEventListener('change', () => { current.useTeamKey = false; emit(); });
  teamKeyRadio.addEventListener('change', () => { current.useTeamKey = true; emit(); });

  renderPresetOptions();
  renderAuthModeToggle();
  checkModelRestriction();

  const node = el(
    'div', { class: 'provider-picker' },
    harnessSelect, authModeToggle, presetSelect, modelInput, modelRestrictionNotice, effortSelect, permissionSelect);
  node.setCodexModels = (models) => { codexModels = Array.isArray(models) ? models : null; renderEffortOptions(); };
  return node;
}

// Disable (reason non-empty) or re-enable (reason '') the picker's permission
// select. Used by the launch form, whose effective harness changes after the
// picker is built.
export function setPermissionSelectLocked(pickerNode, reason) {
  const select = pickerNode?.querySelector?.('.picker-permission');
  if (!select) return;
  select.disabled = reason !== '';
  select.title = reason;
}
