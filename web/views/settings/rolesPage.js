// SPDX-License-Identifier: AGPL-3.0-or-later
// The MERGED roles page: one ROLE per policy, its execution variants,
// the role's grants as live checkboxes. It replaces the profile roster: when the server's role-policies GET row
// carries the P fields (`capabilities`), settings/workspace.js mounts this page for the `roles` section and
// drops the `profiles` section and its create form; an older server keeps today's sections (rolePolicies.js).
//
// Drawn on the row-card kit (web/ui/rowCard.js): the box starts with its tools row (no title inside the box), the roles are GROUPS
// (Gate-bearing, Workers and planners, Assistant -- or one list by name), a role is ONE LINE (running count, name, its
// variants with the default and metered marks, ceiling and depth, revision) that opens in place into a child card:
//   band   rev · running · inherit chips | Edit · Apply to running · Export (= Download policy)
//   tabs   Policy     the facts, the grants (LIVE checkboxes, one PATCH each), the gate capabilities
//                     (code, read-only), the rules folds, the document / diff / proposals buttons and panel
//          Variants   one line per variant; a click opens it in place as a child card with its own band (Enable / Disable,
//                     Set default, Retire) and its fields editable there, Save in the card; '+ Add variant'
//          History    the history (rolePolicies.js historyPane), read when the tab first opens
//          Preview resolved  the preview (previewPane), run when the tab first opens
//   Edit   its own state: the Policy tab as a form, 'Save as rev N' and Cancel; the band says "editing · rev N → rev N+1".
// '+ New role' and 'Import…' are the PAGE HEADER's actions (`actions` below); the forms they open stand at the top of the box,
// each a kit child card whose band is its title. Every request is the one the old card sent.
//
// No fetch in here: the caller injects `act(policyKey, payload)` (POST .../actions) and `variantApi` ({create, patch,
// patchPolicy, retire, createRole}), `historyApi`, `previewApi`, `macroApi`, `transfer`. Server data is untrusted --
// everything goes through el().

import { el, replace, badge, notice } from '../../dom.js';
import { endpointLabel } from '../../ui/endpointLabel.js';
import { PERMISSION_MODES, effortOptionsFor, advertisedCodexEfforts } from '../providerPicker.js';
import { macroEditor } from '../../components/macroPicker.js';
import { variantKeyMismatch } from '../rolePolicyChoice.js';
import { endpointBadge } from './endpoints.js';
import { transferPanel, parseImportText, staleRefusal, unknownKeyRefusal, saveDownload } from './rolePolicyTransfer.js';
import { tokenCountInput } from '../../ui/tokenCountInput.js';
import { TOKEN_HELP } from '../../lib/tokenCount.js';
import { CONTEXT_MODES, DEFAULT_CONTEXT_THRESHOLD, MIN_CONTEXT_THRESHOLD, MAX_CONTEXT_THRESHOLD, RUN_CAP_FIELDS } from './contextPolicy.js';
import {
  CAPABILITIES, CEILINGS, DEPTHS, GATE_NOTE, POLICY_CAPABILITY_NAMES,
  hasPolicyFields, policyRowFields, policyPatchBody, roleSavePlan, variantSavePlan, variantDraftProblem, variantFields, variantActionPayload, applyToRunningPayload,
  applyEditHarness, applyAddHarness, applyAddCopy, newVariantBody, harnessChoicesFor, harnessFamily, modelSuggestions,
  inheritState, inheritCandidates, inheritChipText, sharedWithChipText, supportsPolicySharing, applyToRunningSummary,
  variantSummary, toggleAction, roleChildCards,
} from './rolePolicies.js';
import { notify } from '../../ui/notices.js'; // UX-NOTICES
import { rowCard, rowGroup } from '../../ui/rowCard.js'; // The row-card kit: the role and variant lines and their cards
import { harnessName } from '../harnessPicker.js';

// ---- the pieces this page adds ------------------------------------------------------------------------------------------

// The one new grant (can_launch_metered).
export const METERED_GRANT = { field: 'canLaunchMetered', label: 'may launch metered (API-billed) variants' };
export const GRANTS = [...CAPABILITIES, METERED_GRANT];

// Orchestrator/PolicyGates.hpp RoleCapability. The server decodes the mask itself (`gateCapabilityNames` on each variant row);
// this table is only the fallback for a row that carries the mask alone.
export const GATE_BITS = [
  [1, 'close task'], [2, 'close task after gate'], [4, 'write primary checkout'], [8, 'ff-merge primary'],
  [16, 'interrupt children'], [32, 'message users'], [64, 'interrupt lineage'], [128, 'own lane branch'],
];
export function gateNames(mask) {
  const m = Number.isInteger(mask) ? mask : 0;
  return GATE_BITS.filter(([bit]) => (m & bit) !== 0).map(([, name]) => name);
}
// The role's gate capabilities (code-set, the same for every variant of a policy key): the union of the variants' decoded names.
export function roleGateNames(policy) {
  const out = [];
  let mask = 0;
  for (const v of Array.isArray(policy?.variants) ? policy.variants : []) {
    if (Array.isArray(v.gateCapabilityNames)) for (const n of v.gateCapabilityNames) if (typeof n === 'string' && n && !out.includes(n)) out.push(n);
    if (Number.isInteger(v.gateCapabilities)) mask |= v.gateCapabilities;
  }
  if (!out.length) for (const n of gateNames(mask)) out.push(n);
  return out;
}

// Feature-detect: the merged page needs the P fields on the policy rows; an older server has none.
export const hasRolesPage = (policies) => Array.isArray(policies) && policies.some(hasPolicyFields);

// '<n> roles · <m> variants · <g> gate-bearing' -- the Agents panel's summary line.
export function rolesSummary(policies) {
  const list = Array.isArray(policies) ? policies : [];
  const variants = list.reduce((n, p) => n + (Array.isArray(p.variants) ? p.variants.length : 0), 0);
  const gates = list.filter((p) => p.gateBearing).length;
  return `${list.length} role${list.length === 1 ? '' : 's'} · ${variants} variant${variants === 1 ? '' : 's'} · ${gates} gate-bearing`;
}

export const grantValue = (policy, grant) => policy?.capabilities?.[POLICY_CAPABILITY_NAMES[grant.field]] === true;
export const grantPatch = (grant, on) => policyPatchBody({ [grant.field]: on });

const depthLabel = (n) => DEPTHS.find((d) => d.value === String(n))?.label ?? String(n);
const option = (value, label) => el('option', { value }, label);
const isSlug = (s) => /^[a-z0-9-]+$/.test(s);
// same DOM as rolePolicies.js rowOf
const rowOf = (label, ...ctl) => el('div', { class: 'row st-row' }, el('span', { class: 'lbl' }, label), el('span', { class: 'ctl' }, ...ctl));
const btn = (label, aria, title, onclick, cls = '', disabled = false) => el('button', { class: `btn btn-small${cls ? ` ${cls}` : ''}`, type: 'button', 'aria-label': aria, title, onclick, disabled }, label);
const ADD_VARIANT_NOTE = 'harness, key, endpoint (with its API / Ambient / Local badge), model, effort — a new variant arrives disabled until you enable it';
// the tools row at the top of the box (the box starts with it, no title inside the box) -- the kit's markup
const hintOf = (text) => el('span', { class: 'ppr-tx ppr-hint', 'data-one': '', title: text }, text);
const toolsRow = (hint, ...right) => el('div', { class: 'ppr-bar cf-tools' }, hintOf(hint), right.filter(Boolean).length ? [el('span', { class: 'ppr-sp' }), right] : null);

// ---- The groups, the lines and the counts of the page --------------------------------------------------------------

// The kind of a role, as drawn: gate-bearing first (it may close, merge or interrupt: set in code), then the assistant (the
// server's built-in Ask AI default carries category "assistant": src/kaarne/Mcp/AskAiDefault.hpp), then every other role.
export const ROLE_KINDS = [
  { key: 'gate', title: 'Gate-bearing', why: 'may close a task, merge or interrupt: set in code', dot: 'prov' },
  { key: 'work', title: 'Workers and planners', why: 'do the work, close nothing', dot: 'work' },
  { key: 'assistant', title: 'Assistant', why: 'answers a person, launches nothing', dot: '' },
];
export const roleKind = (p) => (p?.gateBearing ? 'gate' : String(p?.category ?? '').toLowerCase() === 'assistant' ? 'assistant' : 'work');

// '3 gate-bearing · 6 workers and planners · 1 assistant' -- the section's summary line (a kind with no role is left out).
export function rolesKindSummary(policies) {
  const list = Array.isArray(policies) ? policies : [];
  if (!list.length) return 'no role yet';
  const n = (k) => list.filter((p) => roleKind(p) === k).length;
  const words = { gate: (c) => `${c} gate-bearing`, work: (c) => `${c} worker${c === 1 ? '' : 's'} and planner${c === 1 ? '' : 's'}`, assistant: (c) => `${c} assistant${c === 1 ? '' : 's'}` };
  return ROLE_KINDS.map((k) => (n(k.key) ? words[k.key](n(k.key)) : null)).filter(Boolean).join(' · ');
}

// 'claude ★ · claude-api $ · codex' -- the variants of a role on its line (★ the default, $ metered).
export function variantMarks(policy) {
  const variants = Array.isArray(policy?.variants) ? policy.variants : [];
  return variants.length ? variants.map((v) => `${v.variantKey}${v.isDefault ? ' ★' : ''}${v.metered === true ? ' $' : ''}`).join(' · ') : 'no variant';
}

// 'ceiling accept edits · depth 0'
export const ceilingDepthText = (policy) =>
  `ceiling ${String(policy?.permissionCeiling || 'unset').replace(/_/g, ' ')} · depth ${Number.isInteger(policy?.maxDelegationDepth) ? policy.maxDelegationDepth : 0}`;

// The running sessions of the workspace, counted per policy key. A session row names its policy in `policyVariant`
// ("<policyKey>/<variantKey>"), else in `binding.policyKey`; a row with neither is matched by its roster
// `role` against a policy key or display name. Rows of no role are counted under null.
export function runningByPolicy(sessions, policies) {
  const rows = Array.isArray(sessions) ? sessions : (Array.isArray(sessions?.sessions) ? sessions.sessions : []);
  const list = Array.isArray(policies) ? policies : [];
  const byName = new Map();
  for (const p of list) {
    byName.set(String(p.policyKey).toLowerCase(), p.policyKey);
    if (p.displayName) byName.set(String(p.displayName).toLowerCase(), p.policyKey);
  }
  const counts = new Map();
  for (const s of rows) {
    if (s?.status && s.status !== 'running') continue;
    let key = typeof s?.policyVariant === 'string' && s.policyVariant.includes('/') ? s.policyVariant.slice(0, s.policyVariant.indexOf('/')) : null;
    if (!key && typeof s?.binding?.policyKey === 'string') key = s.binding.policyKey;
    if (!key && typeof s?.role === 'string' && s.role) key = byName.get(s.role.toLowerCase()) ?? s.role;
    counts.set(key ?? null, (counts.get(key ?? null) ?? 0) + 1);
  }
  return counts;
}

// The state of a variant on its line: one badge (★ default, $ metered, ✓ enabled, or why it is not), its left edge, and the
// server's own sentence (an unavailable reason verbatim, else its state and revision).
export function variantLineState(v) {
  const reasons = Array.isArray(v?.unavailableReasons) ? v.unavailableReasons : [];
  const usable = v?.enabled === true && v.available !== false && !reasons.length;
  const chip = v?.isDefault ? ['info', '★ default'] : v?.metered === true ? ['warning', '$ metered'] : usable ? ['good', '✓ enabled']
    : !v?.approved ? ['warning', 'not approved'] : v?.enabled ? ['warning', 'unavailable'] : ['neutral', 'disabled'];
  const sentence = reasons.length ? reasons.join(' · ')
    : [usable ? 'available' : v?.enabled ? 'enabled, unavailable' : v?.approved ? 'approved, disabled' : 'not approved yet',
      v?.variantRevision != null ? `variant rev ${v.variantRevision}` : null].filter(Boolean).join(' · ');
  return { chip, sentence, state: reasons.length ? 'blocked' : usable ? 'done' : 'idle' };
}

// ---- the page ---------------------------------------------------------------------------------------------------------------

// opts: { policies, endpoints, harnesses, codexModels, act(policyKey, payload) -> response,
//         variantApi: { create(policyKey, body), patch(policyKey, vkey, body), patchPolicy(policyKey, body), retire(policyKey, vkey), createRole(body) },
//         historyApi?, historyTarget?, macroApi?, previewApi?, askConfirm?({title, body, confirmLabel}),
//         transfer?, canApply?, download?,
//         running?  Map policyKey -> running sessions (runningByPolicy); null = not read (no count is drawn),
//         onChange?(policies) -- called with the fresh roster after every write (the panel's summary line follows it) }
// Returns { node, actions: [Import…?, + New role], setPolicies(list), setRunning(map), openNewRole(), openImport() }.
// collapseKey / collapseStore are accepted and unused (a role is a row, closed until opened).
export function rolesPage({ policies = [], endpoints = [], harnesses = [], codexModels = [], act, variantApi, historyApi = null, historyTarget = null,
  macroApi = null, previewApi = null, askConfirm = null, onChange = null, running = null,
  transfer = null, canApply = false, download = saveDownload } = {}) {
  let current = Array.isArray(policies) ? policies : [];
  let runningMap = running instanceof Map ? running : null;
  const messages = new Map(); // policyKey -> notice node
  const editing = new Map(); // policyKey -> the role editor draft
  const editingVariant = new Map(); // `${policyKey}/${variantKey}` -> the variant draft (made when its card first opens)
  const adding = new Map(); // policyKey -> the add-variant draft
  const busy = new Set(); // policyKeys with a request in flight
  const transfers = new Map(); // policyKey -> the open document / diff / proposals panel state
  const openRoles = new Set(); // policyKeys whose row is open
  const openVariants = new Set(); // `${policyKey}/${variantKey}` whose line is open
  const tabOf = new Map(); // policyKey -> the tab last shown
  let order = 'kind'; // 'kind' (the groups) | 'name' (one list)
  let newRole = null; // the "+ New role" draft, or null
  let pageMessage = null;
  const host = el('div', { class: 'role-policies st-roles st-roles-page' });
  let refocus = null;
  let datalistSeq = 0;
  let vocabulary = null;
  const loadVocabulary = () => { vocabulary ??= Promise.resolve(macroApi.list()).catch((e) => { vocabulary = null; throw e; }); return vocabulary; };
  const kids = roleChildCards({ historyApi, previewApi, profileName: () => '', redraw: () => draw(),
    setRefocus: (r) => { refocus = r; }, onOpen: (key) => { openRoles.add(key); } });
  const endpointOf = (v) => endpoints.find((e) => e.endpointId === v.endpointId) ?? null;
  const runningOf = (key) => (runningMap ? runningMap.get(key) ?? 0 : null);

  function say(policyKey, kind, text) {
    messages.set(policyKey, text == null ? null : notice(kind, text));
    // UX-NOTICES: the card's own line stays; a success also reaches the page-level notice (a refusal is already on the card).
    if (text != null && typeof text === 'string' && kind === 'good') notify(text, { variant: 'success', id: 'role-policy' });
  }
  // Take a server answer: the fresh roster (every write answers `policies`) replaces what is drawn.
  const take = (result) => {
    if (Array.isArray(result?.policies)) { current = result.policies; onChange?.(current); }
    return result;
  };

  // One request for a role; success redraws from the fresh roster, a refusal shows the server's text verbatim and redraws
  // from the unchanged truth (the UI never invents a reason, never enables anything on its own).
  async function run(policyKey, request, okText = null) {
    say(policyKey, 'info', null);
    busy.add(policyKey);
    draw(); // the role's buttons go quiet while the request is in flight
    try {
      const result = take(await request());
      if (okText) say(policyKey, 'good', typeof okText === 'function' ? okText(result) : okText);
      return true;
    } catch (e) {
      say(policyKey, 'critical', e?.message || 'The request failed.');
      return false;
    } finally {
      busy.delete(policyKey);
      draw();
    }
  }

  // The role Save's ordered steps (roleSavePlan): the inherit change, the ceiling, the changed P fields (one PATCH .../role-policies/:key).
  async function send(policyKey, steps) {
    say(policyKey, 'info', null);
    busy.add(policyKey);
    try {
      for (const s of steps) {
        if (s.kind === 'act') take(await act(s.key, s.payload));
        else if (s.kind === 'policy-patch') take(await variantApi.patchPolicy(s.key, s.body));
        else if (s.kind === 'variant-patch') take(await variantApi.patch(s.policyKey, s.variantKey, s.body));
      }
      return true;
    } catch (e) {
      say(policyKey, 'critical', e?.message || 'The request failed.');
      return false;
    } finally {
      busy.delete(policyKey);
    }
  }

  // ---- POLICY rows -------------------------------------------------------------------------------------------------------

  function grantsRow(policy, st) {
    const key = policy.policyKey;
    const locked = Boolean(st.inheritsFrom) || busy.has(key);
    const boxes = GRANTS.map((g) => {
      const box = el('input', { type: 'checkbox', checked: grantValue(policy, g), disabled: locked, dataset: { grant: `${key}/${g.field}` }, 'aria-label': `${g.label}: ${key}`,
        title: st.inheritsFrom ? `${st.inheritsFrom.name}'s policy: edit the grants on that role, or Edit → Own policy to detach.` : null });
      box.addEventListener('change', () => {
        const on = box.checked;
        refocus = { attr: 'grant', key: `${key}/${g.field}` };
        run(key, () => variantApi.patchPolicy(key, grantPatch(g, on)), `${g.label}: ${on ? 'granted' : 'revoked'} (a new policy revision; running sessions keep theirs until applied).`);
      });
      return el('label', { class: `check${g.field === METERED_GRANT.field ? ' st-grant-metered' : ''}` }, box, g.label);
    });
    return rowOf('Grants', boxes);
  }

  function ruleRows(policy) {
    const text = typeof policy.systemPromptAppend === 'string' ? policy.systemPromptAppend : '';
    const tools = Array.isArray(policy.allowedTools) ? policy.allowedTools : null;
    return [
      rowOf('Delegation & rules',
        el('span', { class: 'st-val' }, `depth ${depthLabel(policy.maxDelegationDepth ?? 0)}`),
        policy.defaultBriefRef
          ? el('span', { class: 'st-brief' }, 'rules ', el('code', {}, policy.defaultBriefRef))
          : el('span', { class: 'muted small' }, 'no default brief ref')),
      el('details', { class: 'st-fold row' },
        el('summary', {}, el('span', { class: 'lbl' }, 'System prompt append'), el('span', { class: 'chip st-rules' }, `${text.length.toLocaleString('en-US')} chars`)),
        el('pre', { class: 'st-fold-body mono' }, text.slice(0, 600) + (text.length > 600 ? ' …' : ''))),
      el('details', { class: 'st-fold row' },
        el('summary', {}, el('span', { class: 'lbl' }, 'Allowed tools'), el('span', { class: 'chip st-rules' }, tools ? `${tools.length} tools` : 'all tools')),
        el('div', { class: 'st-fold-body' }, tools ? tools.map((t) => el('span', { class: 'chip mono' }, String(t))) : el('span', { class: 'muted small' }, 'no restriction (the harness default)'))),
    ];
  }

  // Edit mode of the role: ceiling · inherit-from · depth · system prompt · brief ref (the grants stay live above).
  function editRows(policy, draft, st) {
    const key = policy.policyKey;
    const ceiling = el('select', { 'aria-label': `Ceiling: ${key}`, title: 'The highest permission class any variant of this role may run with (a new policy revision).' },
      CEILINGS.map((c) => option(c.value, c.label)));
    ceiling.value = draft.ceiling;
    ceiling.addEventListener('change', () => { draft.ceiling = ceiling.value; });
    const rows = [];
    if (supportsPolicySharing(current)) {
      const candidates = inheritCandidates(current, policy);
      const select = el('select', { 'aria-label': `Inherit policy from: ${key}`, title: "Take another role's policy as this role's own." },
        option('', 'Own policy (this role only)'), candidates.map((c) => option(c.value, `Inherit policy from ${c.label}`)));
      select.value = candidates.some((c) => c.value === draft.inheritFrom) ? draft.inheritFrom : '';
      select.addEventListener('change', () => { draft.inheritFrom = select.value; draw(); });
      rows.push(rowOf('Policy source', select, el('span', { class: 'field-help' }, st.sharedWith.length
        ? `${st.sharedWith.join(' · ')} inherit${st.sharedWith.length === 1 ? 's' : ''} this role's policy — a shared policy never chains, so they take their own policy first.`
        : 'Inherit: this role takes that role\'s policy and cannot set its own until you pick Own policy.')));
    }
    rows.push(rowOf('Permission ceiling', ceiling));
    if (draft.inheritFrom) {
      rows.push(rowOf('Delegation & rules', el('span', { class: 'muted small' }, "read-only — the source role's policy")));
      return rows;
    }
    const depth = el('select', { 'aria-label': `Max delegation depth: ${key}` }, DEPTHS.map((d) => option(d.value, d.label)));
    depth.value = String(draft.fields.maxDelegationDepth);
    depth.addEventListener('change', () => { draft.fields.maxDelegationDepth = Number(depth.value); });
    let prompt;
    if (macroApi) {
      prompt = macroEditor({ value: draft.fields.systemPromptAppend, ariaLabel: `System prompt append: ${key}`, rows: 4, field: 'system', scope: 'role',
        macroApi, loadMacros: loadVocabulary, onInput: (v) => { draft.fields.systemPromptAppend = v; } }).node;
    } else {
      prompt = el('textarea', { rows: '4', 'aria-label': `System prompt append: ${key}`, value: draft.fields.systemPromptAppend });
      prompt.addEventListener('input', () => { draft.fields.systemPromptAppend = prompt.value; });
    }
    const brief = el('input', { type: 'text', value: draft.fields.defaultBriefRef, placeholder: 'brief ref, e.g. worker-rules@v2 (blank = none)',
      'aria-label': `Default brief ref: ${key}` });
    brief.addEventListener('input', () => { draft.fields.defaultBriefRef = brief.value.trim(); });
    rows.push(rowOf('Max delegation depth', depth),
      el('div', { class: 'row st-row st-rules-edit' }, el('span', { class: 'lbl' }, 'Rules', el('span', { class: 'field-help' }, 'system prompt append · default brief ref')),
        el('span', { class: 'ctl' }, prompt, brief)));
    return rows;
  }

  // ---- VARIANTS: one line each; a click opens it in place as a child card ------------------------------------

  function variantStateBadges(v) {
    const reasons = Array.isArray(v.unavailableReasons) ? v.unavailableReasons : [];
    const out = [];
    if (v.enabled && v.available !== false && !reasons.length) out.push(badge('good', 'enabled'));
    if (!v.approved) out.push(badge('warning', 'not approved yet'));
    else if (!v.enabled) out.push(badge('neutral', 'approved · disabled'));
    if (v.isDefault) out.push(badge('info', 'default'));
    return out;
  }

  // 'Claude Code · sonnet · high · auto · Anthropic' -- what a variant runs on, one line.
  function variantRest(v) {
    const kv = variantSummary(v, null, endpoints);
    return [v.harness ? harnessName(harnesses, v.harness) : null, ...kv.map(([, val]) => String(val))].filter(Boolean).join(' · ');
  }

  function variantLine(policy, v) {
    const key = policy.policyKey;
    const id = `${key}/${v.variantKey}`;
    const ep = endpointOf(v);
    const claudeFamily = harnessFamily(v.harness) !== 'codex';
    const metered = v.metered === true;
    const mismatch = variantKeyMismatch(v);
    const ls = variantLineState(v);
    const locked = busy.has(key);
    // the endpoint badge as endpoints.js draws it; a metered row without its endpoint in the list still reads API
    const mark = !claudeFamily ? null : metered && !ep ? { kind: 'api', label: 'API', title: 'A metered (API-billed) endpoint: launches on it bill its credential.' } : endpointBadge(ep ?? {});
    const chips = [
      v.harness ? el('span', { class: 'chip', dataset: { harness: v.harness } }, v.harness) : null,
      mark ? el('span', { class: `chip ep-badge ep-badge-${mark.kind}`, title: mark.title }, mark.label)
        : el('span', { class: 'muted small', title: 'A Codex variant has no endpoint override.' }, '—'),
      metered ? el('span', { class: 'chip st-metered', dataset: { metered: 'true' }, 'aria-label': `Metered (API-billed): ${id}`,
        title: 'Metered: launches on this endpoint bill API credit. An agent launches it only when its own role holds "may launch metered variants"; never a default or a task preference.' }, '$ metered') : null,
      mismatch ? el('span', { class: 'chip st-mismatch', dataset: { mismatch: mismatch.runs }, title: 'Set the harness below and Save.' }, `⚠ ${mismatch.text}`) : null,
      ...variantStateBadges(v),
    ];
    const actions = [
      btn(toggleAction(v) === 'enable' ? 'Enable' : 'Disable', `${toggleAction(v) === 'enable' ? 'Enable' : 'Disable'} variant: ${id}`,
        'Enabling is your approval; a gate-bearing variant on a harness with no recorded protection parity is refused.', () => {
          const action = toggleAction(v);
          refocus = { attr: 'rc', key: `v-${id}` };
          run(key, () => act(key, variantActionPayload(action, v.variantKey)), `${v.variantKey} ${action}d.`);
        }, '', locked),
      v.isDefault ? null : btn('Set default', `Set default variant: ${id}`, 'The workspace default for this role; a metered variant is refused.', () => {
        run(key, () => act(key, variantActionPayload('set-default', v.variantKey)), `${v.variantKey} is now the default variant of ${key}.`);
      }, '', locked),
      btn('Retire', `Retire variant: ${id}`, 'Removes this variant from the role; refused for the last live variant or one with running sessions.', async () => {
        if (askConfirm) {
          const ok = await askConfirm({ title: `Retire variant "${v.variantKey}"?`, body: `${key} loses this variant. Running sessions on it block the retire.`, confirmLabel: 'Retire' });
          if (!ok) return;
        }
        run(key, () => variantApi.retire(key, v.variantKey), `${v.variantKey} retired.`);
      }, '', locked),
    ];
    const rc = rowCard({
      id: `v-${id}`,
      title: v.variantKey,
      rest: variantRest(v),
      line: ls.sentence,
      chip: badge(ls.chip[0], ls.chip[1]),
      when: v.variantRevision != null ? `rev ${v.variantRevision}` : '',
      state: ls.state,
      open: openVariants.has(id),
      onToggle: (isOpen) => {
        if (isOpen) { openVariants.add(id); return; }
        // closed: the typed values go (nothing was sent); the line opens fresh from the server's truth next time
        openVariants.delete(id);
        editingVariant.delete(id);
        refocus = { attr: 'rc', key: `v-${id}` };
        draw();
      },
      card: { chips, actions, body: () => variantBody(policy, v) },
    });
    rc.element.dataset.variant = v.variantKey;
    rc.element.classList.add('st-variant-item'); // not .st-variant: the settings inset rules (stripe, spacing) are the old card's
    if (v.isDefault) rc.element.classList.add('is-default');
    if (!v.enabled || v.available === false) rc.element.classList.add('is-off');
    if (metered) rc.element.classList.add('is-metered');
    return rc.element;
  }

  // The opened variant: the server's reasons (verbatim), the run caps' note, then its fields editable, Save in the card.
  function variantBody(policy, v) {
    const key = policy.policyKey;
    const id = `${key}/${v.variantKey}`;
    if (!editingVariant.has(id)) editingVariant.set(id, { enabled: v.enabled === true, fields: variantFields(null, v), note: '' });
    const reasons = Array.isArray(v.unavailableReasons) ? v.unavailableReasons : [];
    const inert = RUN_CAP_FIELDS.some((f) => Object.hasOwn(v, f.field)) && policy.capabilities?.contextObserver !== true
      ? el('p', { class: 'muted small', dataset: { runCapsInert: id }, title: 'Nothing wakes a sleeping worker, so the daemon only ends the runs of leads.' }, 'the run caps have no effect on this role: only a context observer is put to sleep')
      : null;
    return [reasons.map((r) => notice('warning', r)), inert, variantEditor(policy, v, editingVariant.get(id))];
  }

  function variantEditor(policy, v, vdraft) {
    const key = policy.policyKey;
    const id = `${key}/${v.variantKey}`;
    const harnessKey = vdraft.fields.harness;
    const codex = harnessFamily(harnessKey) === 'codex';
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
    const perm = el('select', { 'aria-label': `Permission: ${id}`, disabled: codex,
      title: codex ? 'Codex takes its approval policy / sandbox from .codex/config.toml.' : null },
    option('', "CLI's own default"), PERMISSION_MODES.map((x) => option(x, x)));
    perm.value = vdraft.fields.permissionMode;
    perm.addEventListener('change', () => { vdraft.fields.permissionMode = perm.value; });
    const eps = Array.isArray(endpoints) ? endpoints : [];
    const endpoint = el('select', { 'aria-label': `Endpoint: ${id}`, disabled: codex }, option('', 'Ambient default'),
      eps.map((e) => option(e.endpointId, `${endpointLabel(e.endpointId, eps)} · ${endpointBadge(e).label}${e.metered === true ? ' · metered' : ''}`)),
      vdraft.fields.endpointId && !eps.some((e) => e.endpointId === vdraft.fields.endpointId)
        ? option(vdraft.fields.endpointId, endpointLabel(vdraft.fields.endpointId, eps, v.endpointLabel)) : null);
    endpoint.value = vdraft.fields.endpointId;
    endpoint.addEventListener('change', () => { vdraft.fields.endpointId = endpoint.value; });
    const instr = el('select', { 'aria-label': `Instructions: ${id}` }, option('replace', 'replace'), option('append', 'append'));
    instr.value = vdraft.fields.instructionMode;
    instr.addEventListener('change', () => { vdraft.fields.instructionMode = instr.value; });
    const ctl = [
      el('label', { class: 'st-field' }, el('b', {}, 'key'), el('span', { class: 'chip mono', title: 'The key cannot be changed.' }, `${v.variantKey} · read-only`)),
      el('label', { class: 'st-field' }, el('b', {}, 'harness'), harness),
      el('label', { class: 'st-field' }, el('b', {}, 'model'), model, suggestions),
      el('label', { class: 'st-field' }, el('b', {}, 'effort'), effort),
      el('label', { class: 'st-field' }, el('b', {}, 'permission'), perm),
      el('label', { class: 'st-field' }, el('b', {}, 'endpoint'), endpoint),
      el('label', { class: 'st-field' }, el('b', {}, 'instructions'), instr),
    ];
    if (Object.hasOwn(v, 'contextMode')) {
      const prompts = el('input', { type: 'checkbox', checked: vdraft.fields.enablePermissionPrompts, disabled: codex, 'aria-label': `Permission prompts: ${id}` });
      prompts.addEventListener('change', () => { vdraft.fields.enablePermissionPrompts = prompts.checked; });
      const context = el('select', { 'aria-label': `Context mode: ${id}`, disabled: codex }, CONTEXT_MODES.map((m) => option(m.value, m.label)));
      context.value = vdraft.fields.contextMode;
      context.addEventListener('change', () => { vdraft.fields.contextMode = context.value; });
      // 300K / 1.5M shorthand; an unparsed value is stored as NaN, never guessed -- Save refuses it
      // (variantDraftProblem). The typed text rides on the draft so a redraw shows it, not "NaN".
      const threshold = tokenCountInput({ label: 'context threshold', value: vdraft.thresholdText ?? vdraft.fields.contextThresholdTokens ?? DEFAULT_CONTEXT_THRESHOLD,
        min: MIN_CONTEXT_THRESHOLD, max: MAX_CONTEXT_THRESHOLD, allowBlank: false, disabled: codex,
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
    // text it cannot read is NaN, never guessed -- Save refuses it (variantDraftProblem).
    for (const f of RUN_CAP_FIELDS) {
      if (!Object.hasOwn(vdraft.fields, f.field)) continue;
      const box = el('input', { type: 'text', inputmode: 'numeric', value: String(vdraft.capText?.[f.field] ?? vdraft.fields[f.field]),
        'aria-label': `${f.label}: ${id}`, title: f.help, dataset: { runCap: f.field } });
      box.addEventListener('input', () => {
        const text = box.value.trim();
        vdraft.capText = { ...vdraft.capText, [f.field]: box.value };
        vdraft.fields[f.field] = /^[0-9]+$/.test(text) ? Number(text) : Number.NaN;
      });
      ctl.push(el('label', { class: 'st-field' }, el('b', {}, f.label), box));
    }
    if (vdraft.note) ctl.push(el('span', { class: 'field-help st-note' }, vdraft.note));
    // Save sits in the variant's card; closing the line drops what was typed. Enable / Disable stay the band's
    // own actions, so a Save never sends one: the truth's `enabled` rides the draft.
    const save = el('button', { class: 'btn btn-small btn-primary', type: 'button', 'aria-label': `Save variant: ${id}`, disabled: busy.has(key) }, 'Save');
    save.addEventListener('click', async () => {
      const truth = { enabled: v.enabled === true, fields: variantFields(null, v) };
      const draft = { ...vdraft, enabled: truth.enabled };
      const problem = variantDraftProblem(truth, draft);
      if (problem) { say(key, 'critical', problem.message); draw(); return; } // nothing sent, the card stays open
      const steps = variantSavePlan(policy, v, truth, draft, null, { viaVariant: true });
      if (!steps.length) { say(key, 'info', `${v.variantKey}: nothing changed, nothing sent.`); draw(); return; }
      save.disabled = true;
      refocus = { attr: 'rc', key: `v-${id}` };
      const ok = await send(key, steps);
      if (ok) { editingVariant.delete(id); say(key, 'good', `${v.variantKey} saved.`); }
      draw();
    });
    return [el('div', { class: 'st-kv st-kv-edit' }, ctl),
      el('div', { class: 'st-foot' }, save, el('span', { class: 'field-help' }, 'Nothing is sent until Save; closing the line drops what you typed.'))];
  }

  // "+ Add variant": harness (required) · key · copy-from · endpoint · model · effort · permission -- POST .../variants; arrives disabled.
  function addVariantRow(policy) {
    const key = policy.policyKey;
    const draft = adding.get(key);
    if (!draft) {
      return el('div', { class: 'row st-add' },
        btn('+ Add variant', `Add variant: ${key}`, 'harness · key · endpoint · model · effort -- a new variant arrives disabled.', () => {
          adding.set(key, { copy: '', harness: '', variantKey: '', keyTouched: false, model: '', effort: '', endpointId: '', permissionMode: '', note: '' });
          draw();
        }),
        el('span', { class: 'field-help' }, ADD_VARIANT_NOTE));
    }
    const variants = Array.isArray(policy.variants) ? policy.variants : [];
    const taken = new Set(variants.map((x) => x.variantKey));
    const source = variants.find((x) => x.variantKey === draft.copy) ?? null;
    const copy = el('select', { 'aria-label': `Copy from: ${key}`, title: 'Copies the model, effort and settings of a variant on the same harness; across harnesses only the instruction mode carries.' },
      option('', 'Start empty'), variants.map((x) => option(x.variantKey, `Copy from ${x.variantKey}`)));
    copy.value = draft.copy;
    copy.addEventListener('change', () => {
      draft.copy = copy.value;
      const picked = variants.find((x) => x.variantKey === draft.copy);
      if (picked) applyAddCopy(draft, picked, taken);
      draw();
    });
    const harness = el('select', { 'aria-label': `Harness: ${key}`, required: true, title: 'Required — a variant always runs on one harness.' },
      option('', 'Choose a harness…'), harnessChoicesFor(harnesses).map((c) => el('option', { value: c.value, disabled: c.disabled }, c.label)));
    harness.value = draft.harness;
    harness.addEventListener('change', () => { applyAddHarness(draft, harness.value, taken, source?.harness ?? null); draw(); });
    const vkey = el('input', { type: 'text', value: draft.variantKey, placeholder: 'variant key (a-z, 0-9, -)', 'aria-label': `New variant key: ${key}` });
    vkey.addEventListener('input', () => { draft.variantKey = vkey.value; draft.keyTouched = true; });
    const listId = `st-add-models-${datalistSeq += 1}`;
    const model = el('input', { type: 'text', value: draft.model, placeholder: 'model', 'aria-label': `New variant model: ${key}`, list: listId });
    model.addEventListener('input', () => { draft.model = model.value.trim(); });
    const suggestions = el('datalist', { id: listId }, draft.harness ? modelSuggestions(draft.harness, codexModels).map((m) => option(m, m)) : null);
    const effort = el('select', { 'aria-label': `New variant effort: ${key}` },
      (draft.harness ? effortOptionsFor(draft.harness, draft.effort, advertisedCodexEfforts(codexModels, draft.model)) : [{ value: '', label: 'Default effort' }]).map((o) => option(o.value, o.label)));
    effort.value = draft.effort;
    effort.addEventListener('change', () => { draft.effort = effort.value; });
    const codex = harnessFamily(draft.harness) === 'codex';
    const eps = Array.isArray(endpoints) ? endpoints : [];
    const endpoint = el('select', { 'aria-label': `New variant endpoint: ${key}`, disabled: codex }, option('', 'Ambient default'),
      eps.map((e) => option(e.endpointId, `${endpointLabel(e.endpointId, eps)} · ${endpointBadge(e).label}${e.metered === true ? ' · metered' : ''}`)));
    endpoint.value = draft.endpointId;
    endpoint.addEventListener('change', () => { draft.endpointId = endpoint.value; });
    const perm = el('select', { 'aria-label': `New variant permission: ${key}`, disabled: codex }, option('', "CLI's own default"), PERMISSION_MODES.map((x) => option(x, x)));
    perm.value = draft.permissionMode;
    perm.addEventListener('change', () => { draft.permissionMode = perm.value; });
    const create = el('button', { class: 'btn btn-small btn-primary', type: 'button', 'aria-label': `Create variant: ${key}`,
      title: 'Adds the variant to this role, disabled — enable it from its row when it is ready.' }, 'Add variant');
    const cancel = el('button', { class: 'btn btn-small', type: 'button', 'aria-label': `Cancel add variant: ${key}` }, 'Cancel');
    cancel.addEventListener('click', () => { adding.delete(key); say(key, 'info', null); draw(); });
    create.addEventListener('click', async () => {
      const variantKey = draft.variantKey.trim();
      const refuse = !draft.harness ? 'Pick a harness — a variant always runs on one.'
        : !variantKey ? 'Give the new variant a key.'
          : !isSlug(variantKey) ? 'The variant key is a lowercase slug: a-z, 0-9 and -.' : null;
      if (refuse) { say(key, 'warning', refuse); draw(); return; }
      const ok = await run(key, () => variantApi.create(key, newVariantBody({ harness: draft.harness, variantKey, model: draft.model.trim(), effort: draft.effort,
        endpointId: draft.endpointId, permissionMode: draft.permissionMode, copyFrom: source?.variantId ?? draft.copy })),
      (r) => `${r?.label ?? variantKey} added as variant ${variantKey} (${draft.harness}) — disabled until you enable it.`);
      if (ok) adding.delete(key);
      draw();
    });
    return el('div', { class: 'row st-add-form', dataset: { adding: key } },
      el('div', { class: 'st-add' }, copy, harness, vkey, endpoint, model, suggestions, effort, perm),
      draft.note ? el('div', { class: 'field-help st-note' }, draft.note) : null,
      el('div', { class: 'st-foot' }, create, cancel, el('span', { class: 'field-help' }, 'the label is derived from the role and the key; the variant arrives disabled')));
  }

  // ---- DOCUMENT / PROMPT DIFF / PROPOSALS -------------------------------------------
  // Every call goes through `transfer` (the workspace's api). The server's answer is the truth: a success redraws from
  // its `policies`; a refusal is shown verbatim in the panel, and a stale base (409 stale_revision) offers Re-preview.
  // Nothing is applied unless the user presses Apply on a preview; an agent never reaches this code (its only route is
  // the proposal the server files).
  const tOf = (key) => {
    let t = transfers.get(key);
    if (!t) { t = { mode: null, diffText: '' }; transfers.set(key, t); }
    return t;
  };
  const errOf = (e) => ({ message: e?.message || 'The request failed.', stale: staleRefusal(e) });

  function transferHandlers(policy) {
    const key = policy.policyKey;
    const t = tOf(key);
    const T = transfer;
    const previewImport = async (create = false) => {
      t.create = create; t.preview = null; t.importError = null; t.unknownKey = false; t.notice = null; t.busy = true; draw();
      try {
        t.preview = await T.importPreview(t.doc, create);
      } catch (e) {
        if (!create && unknownKeyRefusal(e)) t.unknownKey = true;
        t.importError = errOf(e);
      } finally {
        t.busy = false; draw();
      }
    };
    const pickImport = async (file) => {
      t.doc = null; t.docName = ''; t.preview = null; t.unknownKey = false; t.importError = null; t.notice = null;
      if (!file) { draw(); return; }
      let body;
      try { body = await file.text(); } catch (e) { t.importError = { message: 'The file could not be read.', stale: false }; draw(); return; }
      const parsed = parseImportText(body);
      if (!parsed.ok) { t.importError = { message: parsed.message, stale: false }; draw(); return; }
      t.doc = parsed.document; t.docName = file.name || ''; draw();
      await previewImport(false);
    };
    const applyImport = async () => {
      const p = t.preview;
      if (!p) return;
      t.busy = true; t.importError = null; draw();
      try {
        // Pinned to the revision the preview showed (a create has no base to pin).
        const result = take(await T.importApply(t.doc, { create: t.create === true, expectRevision: t.create ? undefined : p.currentRevision }));
        t.doc = null; t.docName = ''; t.preview = null; t.unknownKey = false;
        t.notice = `${result?.key ?? key} applied as revision ${result?.policyRevision ?? '?'}.`;
        notify(t.notice, { variant: 'success', id: 'role-policy' }); // UX-NOTICES
      } catch (e) {
        const err = errOf(e);
        t.importError = err;
        if (err.stale) t.preview = null;
      } finally {
        t.busy = false; draw();
      }
    };
    const setDiff = (value) => { t.diffText = value; };
    const pickDiff = async (file) => {
      t.diffPreview = null; t.diffError = null; t.notice = null;
      if (!file) { draw(); return; }
      try { t.diffText = await file.text(); } catch (e) { t.diffError = { message: 'The file could not be read.', stale: false }; }
      draw();
    };
    const previewDiff = async (value) => {
      t.diffText = value; t.diffPreview = null; t.diffError = null; t.notice = null; t.busy = true; draw();
      try {
        t.diffPreview = await T.patchPreview(key, value);
        t.previewedDiff = value;
      } catch (e) {
        t.diffError = errOf(e);
      } finally {
        t.busy = false; draw();
      }
    };
    const applyDiff = async () => {
      // The text that was PREVIEWED, never whatever the box holds now.
      const value = t.previewedDiff;
      if (value == null) return;
      t.busy = true; t.diffError = null; draw();
      try {
        const result = take(await T.patchApply(key, value));
        t.diffPreview = null; t.previewedDiff = null; t.diffText = '';
        t.notice = `${key} applied as revision ${result?.policyRevision ?? '?'}.`;
        notify(t.notice, { variant: 'success', id: 'role-policy' }); // UX-NOTICES
      } catch (e) {
        const err = errOf(e);
        t.diffError = err;
        if (err.stale) t.diffPreview = null;
      } finally {
        t.busy = false; draw();
      }
    };
    // keepError: a refused decision keeps its refusal on screen through the reload that follows it.
    const loadProposals = async (keepError = false) => {
      if (!keepError) t.proposalsError = null;
      t.busy = true; draw();
      try {
        const r = await T.proposals(key, 'pending');
        t.proposals = Array.isArray(r?.proposals) ? r.proposals : [];
        t.pendingCount = t.proposals.length; t.countState = 'done';
      } catch (e) {
        t.proposalsError = errOf(e).message;
        t.proposals = t.proposals ?? [];
      } finally {
        t.busy = false; draw();
      }
    };
    const decide = async (request) => {
      t.busy = true; t.proposalsError = null; t.notice = null; draw();
      try {
        const r = await request();
        take(r);
        return r;
      } catch (e) {
        t.proposalsError = errOf(e).message;
        return null;
      } finally {
        t.busy = false; draw();
      }
    };
    const applyProposal = async (id) => {
      const r = await decide(() => T.proposalApply(key, id));
      if (r) { t.notice = `Proposal ${id} applied as revision ${r?.policyRevision ?? '?'}.`; notify(t.notice, { variant: 'success', id: 'role-policy' }); } // UX-NOTICES
      await loadProposals(!r);
    };
    const rejectProposal = async (id, note) => {
      const r = await decide(() => T.proposalReject(key, id, note?.trim() || undefined));
      if (r) { t.notice = `Proposal ${id} rejected.`; notify(t.notice, { variant: 'success', id: 'role-policy' }); } // UX-NOTICES
      await loadProposals(!r);
    };
    const close = () => { t.mode = null; t.notice = null; t.importError = null; t.diffError = null; t.proposalsError = null; draw(); };
    return { close, pickImport, previewImport, applyImport, setDiff, pickDiff, previewDiff, applyDiff, loadProposals, applyProposal, rejectProposal };
  }

  function openTransfer(policy, mode) {
    const t = tOf(policy.policyKey);
    if (t.mode === mode) { t.mode = null; draw(); return; }
    t.mode = mode; t.notice = null; t.importError = null; t.diffError = null; t.proposalsError = null;
    if (mode === 'proposals') { t.proposals = null; draw(); transferHandlers(policy).loadProposals(); return; }
    draw();
  }

  // The footer buttons: the two downloads for everyone; Import and Apply diff for a Maintainer (or admin) only; the
  // proposals list for everyone (read) -- its Apply and Reject are shown to the same Maintainers.
  // Download policy is the band's Export (exportButton); the rest stand at the foot of the Policy tab.
  function exportButton(policy) {
    const key = policy.policyKey;
    return btn('Export', `Download policy: ${key}`, 'The role as a kaarne.role-policy/1 document (no credentials): edit it and Import it back.', async () => {
      try {
        const doc = await transfer.exportDoc(key);
        download(`${key}.role-policy.json`, JSON.stringify(doc, null, 2), 'application/json');
      } catch (e) { say(key, 'critical', errOf(e).message); draw(); }
    });
  }

  function transferButtons(policy) {
    const key = policy.policyKey;
    const t = tOf(key);
    const pending = busy.has(key) || Boolean(t.busy);
    const downloadPrompt = async () => {
      try {
        const r = await transfer.promptDoc(key);
        download(r.filename || `${key}.prompt`, String(r.prompt ?? ''), 'text/plain');
      } catch (e) { say(key, 'critical', errOf(e).message); draw(); }
    };
    const out = [
      btn('Download prompt', `Download prompt: ${key}`, 'The prompt text, named <key>@<revision>.prompt: the base of a unified diff.', downloadPrompt),
    ];
    if (canApply) {
      out.push(btn('Import…', `Import role file: ${key}`, 'Pick a role document: a preview with its diff comes first; nothing is written until you Apply.',
        () => openTransfer(policy, 'import'), '', pending));
      out.push(btn('Apply diff…', `Apply prompt diff: ${key}`, 'Paste or pick a unified diff of the prompt: a preview comes first; Apply is pinned to the revision it names.',
        () => openTransfer(policy, 'diff'), '', pending));
    }
    // The pending count is read once per role when its card is first drawn (the badge shows
    // before the list is opened); opening the list or deciding a proposal refreshes it. A failed count read shows none.
    if (t.countState === undefined) loadPendingCount(key, t);
    const count = Number.isInteger(t.pendingCount) ? ` (${t.pendingCount})` : '';
    out.push(btn(`Proposals${count}`, `Proposals: ${key}`, 'Pending prompt proposals: agents propose a change with a rationale; a Maintainer applies or rejects it.',
      () => openTransfer(policy, 'proposals'), t.pendingCount > 0 ? 'st-has-pending' : '', pending));
    return out;
  }

  async function loadPendingCount(key, t) {
    t.countState = 'loading';
    try {
      const r = await transfer.proposals(key, 'pending');
      if (t.countState !== 'loading') return; // the list was opened meanwhile and set the count itself
      t.pendingCount = Array.isArray(r?.proposals) ? r.proposals.length : undefined;
      t.countState = 'done';
    } catch {
      if (t.countState === 'loading') t.countState = 'failed';
      return;
    }
    draw();
  }

  // ---- page-level Import (the page's + New role area) -------------------------------------------
  // The same import panel as a card's, under a key no policy can have (a policy key is a slug: no space). A document naming
  // an existing role previews against it; an unknown key offers the explicit Create confirmation.
  const PAGE_IMPORT_KEY = 'new role';
  const pageImportPolicy = { policyKey: PAGE_IMPORT_KEY };

  function pageImportPanel() {
    const t = transfers.get(PAGE_IMPORT_KEY);
    if (!transfer || !canApply || !t?.mode) return null;
    return transferPanel({ key: PAGE_IMPORT_KEY, t, canApply, h: transferHandlers(pageImportPolicy) });
  }

  function transferPanelFor(policy) {
    const t = transfers.get(policy.policyKey);
    if (!transfer || !t?.mode) return null;
    return transferPanel({ key: policy.policyKey, t, canApply, h: transferHandlers(policy) });
  }

  // ---- the role: a line that opens into its card ---------------------------------------------------------------------

  const fact = (k, v) => el('div', { class: 'ppr-fact', 'data-fact': k }, el('span', { class: 'ppr-k' }, k), el('div', { class: 'ppr-v' }, v));
  const gateRow = (gates) => rowOf('Gate capabilities (code)', gates.length ? gates.map((g) => el('span', { class: 'chip' }, g)) : el('span', { class: 'muted small' }, 'none: this role closes, merges and interrupts nothing'),
    gates.length ? el('span', { class: 'field-help' }, 'set in code by policy key; the same for every variant, read-only') : null);

  // Policy: at rest the facts, the live grants, the gate capabilities, the rules folds and the document buttons; in Edit the
  // same tab is the form, with 'Save as rev N' and Cancel at its foot (nothing is sent until Save).
  function policyPane(policy, st, draft) {
    const key = policy.policyKey;
    const gates = roleGateNames(policy);
    const rev = policy.policyRevision;
    if (draft) {
      const next = Number.isInteger(rev) ? rev + 1 : null;
      const n = runningOf(key);
      const save = el('button', { class: 'btn btn-small btn-primary', type: 'button', 'aria-label': `Save role: ${key}`, disabled: busy.has(key) }, next != null ? `Save as rev ${next}` : 'Save');
      const cancel = el('button', { class: 'btn btn-small', type: 'button', 'aria-label': `Cancel edit: ${key}`, disabled: busy.has(key) }, 'Cancel');
      cancel.addEventListener('click', () => { editing.delete(key); refocus = { attr: 'rc', key: `role-${key}` }; draw(); });
      save.addEventListener('click', async () => {
        const truth = { inheritFrom: st.inheritsFrom?.policyKey ?? '', ceiling: policy.permissionCeiling || '', fields: draft.truthFields, defaultVariant: '' };
        const steps = roleSavePlan(policy, truth, { ...draft, defaultVariant: '' }, null, { viaPolicy: true });
        if (!steps.length) { editing.delete(key); draw(); return; }
        const ok = await send(key, steps);
        if (ok) { editing.delete(key); say(key, 'good', 'Saved. Running sessions keep their revision until you apply it.'); }
        draw();
      });
      return [
        el('div', { class: 'rows st-rows st-role-form' }, editRows(policy, draft, st), gateRow(gates), grantsRow(policy, st)),
        el('div', { class: 'st-foot st-role-foot' }, save, cancel,
          el('span', { class: 'field-help' }, `Nothing is sent until Save.${n ? ` ${n} running session${n === 1 ? '' : 's'} keep${n === 1 ? 's' : ''} rev ${rev} until "Apply to running".` : ''} The grants are written at once, one tick each.`)),
      ];
    }
    const source = st.inheritsFrom ? `rev ${rev ?? '?'} · ${inheritChipText(st.inheritsFrom)}` : `rev ${rev ?? '?'} · own policy`;
    return [
      el('div', { class: 'ppr-facts st-facts' },
        fact('Permission ceiling', String(policy.permissionCeiling || '—').replace(/_/g, ' ')),
        fact('Max delegation depth', depthLabel(policy.maxDelegationDepth ?? 0)),
        fact('Default brief', policy.defaultBriefRef ? el('code', {}, policy.defaultBriefRef) : 'none'),
        fact('Policy', st.sharedWith.length ? `${source} · ${sharedWithChipText(st.sharedWith)}` : source)),
      policy.gateBearing ? el('p', { class: 'field-help' }, GATE_NOTE) : null,
      el('div', { class: 'rows st-rows' }, grantsRow(policy, st), gateRow(gates), ...ruleRows(policy).slice(1)),
      transfer ? el('div', { class: 'row st-footlinks' }, transferButtons(policy)) : null,
      transferPanelFor(policy),
    ];
  }

  function variantsPane(policy) {
    const variants = Array.isArray(policy.variants) ? policy.variants : [];
    const enabledCount = variants.filter((v) => v.enabled).length;
    return [
      variants.length ? el('div', { class: 'st-variant-lines' }, variants.map((v) => variantLine(policy, v))) : el('p', { class: 'muted small' }, 'No variant yet.'),
      el('p', { class: 'muted small st-variants-n' }, `${enabledCount} of ${variants.length} enabled · a variant opens in place: its fields, Save; Enable, Set default and Retire in its band`),
      addVariantRow(policy),
    ];
  }

  function roleRow(policy) {
    const key = policy.policyKey;
    const name = policy.displayName || key;
    const draft = editing.get(key) ?? null;
    const st = inheritState(policy, current);
    const variants = Array.isArray(policy.variants) ? policy.variants : [];
    const n = runningOf(key);
    const rev = policy.policyRevision;
    const locked = busy.has(key);
    const chips = [
      draft
        ? el('span', { class: 'chip st-editing', dataset: { editing: key } }, `editing · rev ${rev ?? '?'} → rev ${Number.isInteger(rev) ? rev + 1 : '?'}`)
        : el('span', { class: 'chip', dataset: { rev: key } }, `rev ${rev ?? '?'}`),
      n ? el('span', { class: 'chip st-running', dataset: { running: key } }, `${n} running`) : null,
      policy.gateBearing ? badge('warning', 'gate-bearing') : null,
      st.inheritsFrom ? el('span', { class: 'chip ref', dataset: { inherits: st.inheritsFrom.policyKey } }, inheritChipText(st.inheritsFrom)) : null,
      st.sharedWith.length ? el('span', { class: 'chip ref', dataset: { sharedWith: st.sharedWith.join('|') } }, sharedWithChipText(st.sharedWith)) : null,
    ];
    const applyBtn = btn('Apply to running', `Apply to running sessions: ${key}`, 'Re-pin sessions already running under this policy to its current revision.', async () => {
      if (askConfirm) {
        const ok = await askConfirm({ title: `Apply "${key}" to running sessions?`,
          body: `Sessions already running under ${key} will be re-pinned to revision ${rev}.`, confirmLabel: 'Apply' });
        if (!ok) return;
      }
      run(key, () => act(key, applyToRunningPayload()), (r) => applyToRunningSummary(r, key));
    }, '', locked);
    const editBtn = btn('Edit', `Edit role: ${key}`, "Opens the Policy tab as a form: ceiling, where its policy comes from, delegation depth and rules — nothing is saved until Save.", () => {
      const all = policyRowFields(policy);
      const fields = { maxDelegationDepth: all.maxDelegationDepth, systemPromptAppend: all.systemPromptAppend, defaultBriefRef: all.defaultBriefRef };
      editing.set(key, { inheritFrom: st.inheritsFrom?.policyKey ?? '', ceiling: policy.permissionCeiling || '', fields: { ...fields }, truthFields: fields });
      tabOf.set(key, 'policy');
      draw();
    }, 'btn-primary', locked);
    const actions = draft ? [] : [editBtn, applyBtn, transfer ? exportButton(policy) : null];
    const ceilingText = ceilingDepthText(policy);
    const rc = rowCard({
      id: `role-${key}`,
      ord: n ? String(n) : '',
      title: name,
      rest: name !== key ? key : null,
      line: variantMarks(policy),
      chip: el('span', { class: 'ppr-tx', 'data-one': '', title: ceilingText }, ceilingText),
      when: rev != null ? `rev ${rev}` : '',
      state: n ? 'live' : null,
      open: openRoles.has(key) || Boolean(draft),
      onToggle: (isOpen) => { if (isOpen) openRoles.add(key); else openRoles.delete(key); },
      card: {
        rest: [key, policy.category && policy.category !== name && policy.category !== key ? policy.category : null].filter(Boolean).join(' · '),
        chips,
        actions,
        body: () => [
          st.inheritsFrom ? el('div', { class: 'st-ref', dataset: { policyRef: st.inheritsFrom.policyKey } },
            el('span', { class: 'muted small' }, "its policy fields follow that role — edit them there, or Edit → Own policy to detach")) : null,
          messages.get(key) ?? null,
        ],
        tabs: [
          { key: 'policy', label: 'Policy', build: () => policyPane(policy, st, draft) },
          { key: 'variants', label: 'Variants', count: variants.length, build: () => variantsPane(policy) },
          historyApi?.list ? { key: 'history', label: 'History', count: kids.historyCount(key), build: () => kids.historyPane(policy) } : null,
          previewApi?.get ? { key: 'preview', label: 'Preview resolved', build: () => kids.previewPane(policy) } : null,
        ].filter(Boolean),
        tab: draft ? 'policy' : (tabOf.get(key) ?? 'policy'),
        onTab: (k) => { tabOf.set(key, k); },
      },
    });
    rc.element.dataset.policy = key;
    rc.element.classList.add('st-role-item'); // not .st-role: the settings card rules (the 3px gate edge) are the old card's
    if (policy.gateBearing) rc.element.classList.add('is-gate');
    if (draft) rc.element.classList.add('is-editing');
    return rc.element;
  }

  // ---- "+ New role" (the page header's action): a kit child card at the top of the box --------------------------------------

  let childSeq = 0;
  function childCard(kind, title, body) {
    childSeq += 1;
    const bodyId = `st-child-${kind}-${childSeq}`;
    const cbody = el('div', { class: 'ppr-cbody', id: bodyId }, body);
    const node = el('div', { class: 'ppr-open ppr-child st-child-card', 'data-state': 'expanded', 'data-child': kind });
    const chev = el('button', { class: 'ppr-chev', type: 'button', 'aria-expanded': 'true', 'aria-controls': bodyId, 'aria-label': `Collapse ${title}`, title: 'Collapse or expand this card' },
      el('span', { 'aria-hidden': 'true' }, '▸'));
    chev.addEventListener('click', () => {
      const open = chev.getAttribute('aria-expanded') !== 'true';
      chev.setAttribute('aria-expanded', open ? 'true' : 'false');
      chev.setAttribute('aria-label', `${open ? 'Collapse' : 'Expand'} ${title}`);
      cbody.hidden = !open;
      if (open) cbody.removeAttribute?.('hidden'); else cbody.setAttribute('hidden', '');
      node.setAttribute('data-state', open ? 'expanded' : 'collapsed');
    });
    node.append(el('div', { class: 'ppr-chead' }, chev, el('div', { class: 'ppr-ctitle' }, el('span', { class: 'ppr-tx', 'data-one': '' }, el('b', {}, title)))), cbody);
    return node;
  }

  function newRoleForm() {
    if (!newRole) return null;
    const d = newRole;
    const nameInput = el('input', { type: 'text', value: d.displayName, placeholder: 'role name, e.g. Reviewer', 'aria-label': 'New role name' });
    nameInput.addEventListener('input', () => { d.displayName = nameInput.value; });
    const harness = el('select', { 'aria-label': 'New role harness', required: true }, option('', 'Choose a harness…'),
      harnessChoicesFor(harnesses).map((c) => el('option', { value: c.value, disabled: c.disabled }, c.label)));
    harness.value = d.harness;
    harness.addEventListener('change', () => { d.harness = harness.value; if (!d.keyTouched) d.variantKey = harnessFamily(d.harness) === 'codex' ? 'codex' : (d.harness ? 'claude' : ''); draw(); });
    const vkey = el('input', { type: 'text', value: d.variantKey, placeholder: 'first variant key', 'aria-label': 'New role first variant key' });
    vkey.addEventListener('input', () => { d.variantKey = vkey.value; d.keyTouched = true; });
    const model = el('input', { type: 'text', value: d.model, placeholder: 'model', 'aria-label': 'New role model' });
    model.addEventListener('input', () => { d.model = model.value.trim(); });
    const create = el('button', { class: 'btn btn-small btn-primary', type: 'button', 'aria-label': 'Create role' }, 'Create role');
    const cancel = el('button', { class: 'btn btn-small', type: 'button', 'aria-label': 'Cancel new role' }, 'Cancel');
    cancel.addEventListener('click', () => { newRole = null; pageMessage = null; draw(); });
    create.addEventListener('click', async () => {
      const displayName = d.displayName.trim();
      const variantKey = d.variantKey.trim();
      const refuse = !displayName ? 'Give the role a name.' : !d.harness ? 'Pick a harness — the first variant runs on one.'
        : variantKey && !isSlug(variantKey) ? 'The variant key is a lowercase slug: a-z, 0-9 and -.' : null;
      if (refuse) { pageMessage = notice('warning', refuse); draw(); return; }
      create.disabled = true; cancel.disabled = true;
      const body = { displayName, harness: d.harness };
      if (variantKey) body.variantKey = variantKey;
      if (d.model) body.model = d.model;
      try {
        const result = take(await variantApi.createRole(body));
        newRole = null;
        pageMessage = notice('good', `${displayName} created${result?.policyKey ? ` (${result.policyKey})` : ''} — its first variant is disabled until you enable it.`);
        notify(`Role ${displayName} created.`, { variant: 'success', id: 'role-policy' }); // UX-NOTICES
        if (result?.policyKey) openRoles.add(result.policyKey);
      } catch (e) {
        pageMessage = notice('critical', e?.message || 'The request failed.');
      }
      draw();
    });
    const card = childCard('new-role', '+ New role', [
      el('div', { class: 'st-add' }, nameInput, harness, vkey, model),
      el('p', { class: 'field-help' }, 'A role is a policy with one first variant (disabled until you enable it). Grants, rules and further variants are set when its line opens.'),
      el('div', { class: 'st-foot' }, create, cancel)]);
    card.dataset.newRole = 'open';
    card.classList.add('st-new-role');
    return card;
  }

  // ---- the header's actions (made once; draw() keeps their state) -----------------------------------------------------------

  function openNewRole() {
    if (newRole) return;
    newRole = { displayName: '', harness: '', variantKey: '', keyTouched: false, model: '' };
    pageMessage = null;
    refocus = { attr: 'newRoleName', key: 'open' };
    draw();
  }
  const openImport = () => { if (transfer && canApply) openTransfer(pageImportPolicy, 'import'); };
  const newRoleBtn = btn('+ New role', 'New role', 'Create a role: a policy with its first variant (disabled until you enable it).', openNewRole, 'btn-primary');
  newRoleBtn.dataset.act = 'new-role';
  const importBtn = transfer && canApply
    ? btn('Import…', 'Import role file', 'Import a kaarne.role-policy/1 document: a new role (after an explicit Create) or the role it names. A preview comes first; nothing is written until you Apply.', openImport)
    : null;
  if (importBtn) importBtn.dataset.act = 'import-role';

  // ---- the box ---------------------------------------------------------------------------------------------------------------

  const closedGroups = new Set();
  const byRunningThenName = (a, b) => ((runningOf(b.policyKey) ?? 0) - (runningOf(a.policyKey) ?? 0))
    || String(a.displayName || a.policyKey).localeCompare(String(b.displayName || b.policyKey));
  const byName = (a, b) => String(a.displayName || a.policyKey).localeCompare(String(b.displayName || b.policyKey));

  function orderButtons() {
    const seg = (value, label) => {
      const b = el('button', { class: 'ppr-seg-btn', type: 'button', 'aria-pressed': order === value ? 'true' : 'false', dataset: { order: value } }, label);
      b.addEventListener('click', () => { if (order !== value) { order = value; refocus = { attr: 'order', key: value }; draw(); } });
      return b;
    };
    return el('span', { class: 'ppr-seg cf-seg st-order', role: 'group', 'aria-label': 'Order of the roles' }, seg('kind', 'by kind'), seg('name', 'by name'));
  }

  function roleList() {
    if (!current.length) return el('p', { class: 'muted' }, 'No role policies in this workspace yet.');
    if (order === 'name') return el('div', { class: 'st-byname' }, [...current].sort(byName).map(roleRow));
    return ROLE_KINDS.map((k) => {
      const list = current.filter((p) => roleKind(p) === k.key).sort(byRunningThenName);
      if (!list.length) return null;
      const total = runningMap ? list.reduce((sum, p) => sum + (runningOf(p.policyKey) ?? 0), 0) : null;
      const g = rowGroup({ key: k.key, title: k.title, count: list.length, why: k.why, right: total != null ? `${total} running` : null, dot: k.dot,
        open: !closedGroups.has(k.key), rows: list.map(roleRow) });
      g.addEventListener('toggle', () => { if (g.open) closedGroups.delete(k.key); else closedGroups.add(k.key); });
      return g;
    });
  }

  function draw() {
    newRoleBtn.disabled = Boolean(newRole);
    if (importBtn) importBtn.disabled = Boolean(transfers.get(PAGE_IMPORT_KEY)?.busy);
    replace(host,
      toolsRow('one line per role: what runs now · variants (★ default, $ metered) · ceiling · revision', orderButtons()),
      pageImportPanel(),
      newRoleForm(),
      pageMessage,
      roleList());
    if (refocus) {
      const { attr, key } = refocus;
      refocus = null;
      const hit = (n) => (attr === 'rc' ? n.getAttribute?.('data-rc') === key
        : attr === 'newRoleName' ? n.getAttribute?.('aria-label') === 'New role name' : n.dataset?.[attr] === key);
      const find = (n) => (hit(n) ? n : (n.childNodes ? [...n.childNodes].map(find).find(Boolean) : null));
      find(host)?.focus?.();
    }
  }

  draw();
  if (historyTarget?.policyKey && historyApi?.list) {
    const target = current.find((p) => p.policyKey === historyTarget.policyKey);
    if (target) {
      openRoles.add(target.policyKey);
      tabOf.set(target.policyKey, 'history');
      kids.openHistory(target, Number.isFinite(historyTarget.revision) ? historyTarget.revision : null);
    }
  }
  return {
    node: host,
    actions: [importBtn, newRoleBtn].filter(Boolean),
    openNewRole,
    openImport,
    setPolicies(list) { current = Array.isArray(list) ? list : []; draw(); },
    setRunning(map) { runningMap = map instanceof Map ? map : null; draw(); },
  };
}
