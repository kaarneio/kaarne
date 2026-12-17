// SPDX-License-Identifier: AGPL-3.0-or-later
// Split out of the old monolithic settings.js. The
// per-workspace tier: role defaults, the agent-profile roster, and the
// workspace's own session_default row (relabelled from the old page's
// "Instance fallback" — it was always a per-workspace routing row, never
// instance-wide; the old name predates this split and was simply wrong).
//
// Repos are registered on the workspace's own page (#/workspaces/:slug); this page links there from its header (the
// former "Repos" section, one sentence and one button, is gone).
//
// The route
// is drawn on the row-card kit -- header actions Import… and + New role, the strip (Roles, Variants, Metered, Running now,
// Auxiliary roles), then one panel per section, each box starting with its tools row (no title inside a box). Two stacks from a
// 1900 px window (style.css CONFIGURE-STACKS): Auxiliary model roles, Session default and Task rules beside
// the roles. The EMBEDDED use (the workspace page's Agents panel: `hosts` null) is gone with its tests:
// renderWorkspaceSettings fills the hosts it is given, and only those -- the workspace page mounts it for its History deep link.
//
// `endpoints` is passed in from settings/index.js (already fetched once for
// the Instance tier) rather than re-fetched here — endpoints are
// instance-level and don't change per workspace.

import { api, friendlyMessage } from '../../api.js';
import { el, replace, notice, badge } from '../../dom.js';
import { panelPage, PAGE_WIDE_FROM_PX, PAGE_STACKS_MIN_PX } from '../../ui/page.js';
import { glance } from '../../ui/glance.js'; // The kit's strip
import { endpointLabel } from '../../ui/endpointLabel.js'; // An endpoint is its label, never its id
import { mountPage } from '../workPagePanels.js';
import { providerPicker, EFFORT_LEVELS, PERMISSION_MODES } from '../providerPicker.js';
import { form, field, createCard, editableCard, fieldError } from '../../ui/form.js';
import { keyedList } from '../../ui/list.js';
import { confirm, toast } from '../../ui/dialog.js';
import { notify } from '../../ui/notices.js'; // UX-NOTICES
import { contextPolicyControls, contextPolicyLabel } from './contextPolicy.js';
import { harnessPicker, harnessName, effectiveHarnessKey } from '../harnessPicker.js';
import { rolePoliciesCard } from './rolePolicies.js';
import { canApplyPolicies } from './rolePolicyTransfer.js'; // Who sees Import / Apply diff
import { rolesPage, hasRolesPage, rolesSummary, rolesKindSummary, runningByPolicy } from './rolesPage.js'; // The merged roles page: the policy/variant controls
import { loadTaskRulesCard } from './workspaceRules.js'; // The Task rules card: refuse self-close of tasks

// Never a schema-level enum (EndpointStore.hpp's own comment on why) —
// this is the UI's own known catalog of auxiliary roles, editable data
// underneath every one of them. session_default is handled separately
// below (it carries endpoint/effort/permission fields the others don't).
//
// `unconsumed: true` marks a role nothing in the server reads yet (verified
// against src/: only embeddings, summarization and memory_distillation are
// resolved through resolve_role_provider). The row stays editable — the
// assignment is stored and will take effect when a consumer lands — but it is
// labelled so the table does not imply it works today.
export const AUX_ROLES = [
  { role: 'embeddings', label: 'Embeddings' },
  { role: 'summarization', label: 'Session/transcript summarization' },
  { role: 'wiki_generation', label: 'Wiki generation', unconsumed: true },
  { role: 'commit_messages', label: 'Commit message drafting', unconsumed: true },
  { role: 'memory_distillation', label: 'Memory distillation' },
];
export const UNCONSUMED_ROLE_NOTE = 'Not consumed yet — nothing in kaarne reads this assignment today; it is stored for when a feature does.';

// The embeddings row's "Embed existing rows" button starts the
// whole-index backfill (POST /api/embeddings/backfill) for the provider the
// server is using NOW; this turns its answer into the row message. Rows of an
// older model are reported, never deleted here (purge is a separate,
// explicitly confirmed action once the backfill completes).
export const EMBED_BACKFILL_LABEL = 'Embed existing rows';
export function embedBackfillSummary(result) {
  const job = result?.job ?? {};
  const pending = (kind) => job.kinds?.[kind]?.pendingAtStart ?? 0;
  let summary = `${result?.alreadyRunning ? 'A backfill is already running' : 'Backfill started'} for model ${job.model ?? 'unknown'}: `
    + `${pending('symbol')} symbol, ${pending('memory')} memory, ${pending('work')} work row(s) to embed.`;
  if ((job.otherModelRowCount ?? 0) > 0) {
    summary += ` ${job.otherModelRowCount} row(s) of another model are kept; purge them only after this completes.`;
  }
  return summary;
}

// The state of an auxiliary role, as the table's State column says it: assigned and read by kaarne = "in use"; assigned but
// read by nothing yet = "stored, unused"; nothing assigned = "unassigned".
export function auxRoleState(roleDef, current) {
  const assigned = Boolean(current?.endpointId || current?.model);
  if (!assigned) return 'unassigned';
  return roleDef?.unconsumed ? 'stored, unused' : 'in use';
}

// the tools row at the top of a box (the box starts with it, no title inside the box) -- the kit's markup
const hintOf = (text) => el('span', { class: 'ppr-tx ppr-hint', 'data-one': '', title: text }, text);
const toolsRow = (hint, ...right) => el('div', { class: 'ppr-bar cf-tools' }, hintOf(hint), right.filter(Boolean).length ? [el('span', { class: 'ppr-sp' }), right] : null);

// The renderer draws the SECTIONS of the page -- roles (the merged roles page, rolesPage.js; on an older server the old role
// card, rolePolicies.js), profiles (the roster: an older server only), defaults (the auxiliary model roles), session (this
// workspace's session default), rules (workspaceRules.js) -- each into its own host: `hosts` ({ roles, profiles, defaults,
// session, rules } -> element; a key left out is not drawn, a key it does not know is left alone). Each section is a box that
// starts with its tools row; the panel header above it is the heading. There is no embedded form any more.
// Returns { summaries (one line per section), merged, agentsSummary, roles (the rolesPage: its header actions), policies }.
export async function renderWorkspaceSettings(container, ctx, workspace, endpoints, { hosts = null, historyTarget = null, prefetched = null, onRolesChanged = null } = {}) {
  if (!hosts || typeof hosts !== 'object') throw new Error('renderWorkspaceSettings: hosts is required (the embedded form is gone)');
  let roleDefaults;
  let agentProfiles;
  let harnesses = [];
  let codexModels = []; // GET /api/codex/models' `models` (the model suggestions of a Codex variant); best-effort
  let rolePolicies = null; // null = the server has no such route (older build / mock): the card is simply left out
  let me = null; // /api/me, best-effort -- who may apply a prompt change here (see canApply below)
  let rulesCard = null; // The Task rules card (a read failure is drawn inside it)
  try {
    [roleDefaults, agentProfiles, harnesses, rolePolicies, rulesCard, me] = await Promise.all([
      api.get(`/api/workspaces/${encodeURIComponent(workspace)}/role-defaults`),
      api.get(`/api/workspaces/${encodeURIComponent(workspace)}/agent-profiles`),
      // The harness registry + capability tokens + instance
      // gate — best-effort; without it the picker offers only "Instance default".
      api.get('/api/harnesses').catch(() => []),
      // role policies + their execution variants — best-effort too.
      prefetched ? prefetched.rolePolicies : api.get(`/api/workspaces/${encodeURIComponent(workspace)}/role-policies`).catch(() => null),
      loadTaskRulesCard(workspace),
      // /api/me's isAdmin and per-workspace canMaintain (role >= Maintainer, the floor the import / diff /
      // proposal routes enforce) decide who is OFFERED Import / Apply; the server's gate stays the authority.
      api.get('/api/me').catch(() => null),
    ]);
    // Only when Codex is usable on this instance: a cold catalogue is filled by spawning the codex app-server.
    if (Array.isArray(harnesses) && harnesses.some((h) => h?.key === 'codex' && h.enabled !== false && h.launchable !== false)) {
      codexModels = await api.get('/api/codex/models').then((res) => (Array.isArray(res?.models) ? res.models : [])).catch(() => []);
    }
  } catch (e) {
    const target = hosts.roles ?? Object.values(hosts).find(Boolean) ?? container;
    if (target) replace(target, notice('critical', friendlyMessage(e)));
    return null;
  }

  // ---- Role defaults ---------------------------------------------------------

  function roleDefaultRow(roleDef) {
    const current = roleDefaults.find((r) => r.role === roleDef.role) ?? { role: roleDef.role };
    const endpointSelect = el('select', { 'aria-label': `${roleDef.label} — endpoint` },
      el('option', { value: '' }, 'Unassigned'),
      endpoints.map((p) => el('option', { value: p.endpointId }, p.label)));
    endpointSelect.value = current.endpointId || '';
    const modelInput = el('input', { type: 'text', value: current.model || '', placeholder: 'model', 'aria-label': `${roleDef.label} — model` });
    const saveBtn = el('button', { class: 'btn btn-small', type: 'button' }, 'Save');
    const rowMessage = el('span', {});
    const stateCell = el('td', { class: 'st-aux-state', 'data-state-of': roleDef.role }, auxRoleState(roleDef, current));
    endpointSelect.addEventListener('change', () => replace(rowMessage));
    modelInput.addEventListener('input', () => replace(rowMessage));

    saveBtn.addEventListener('click', async () => {
      saveBtn.disabled = true;
      replace(rowMessage);
      try {
        await api.put(`/api/workspaces/${encodeURIComponent(workspace)}/role-defaults/${encodeURIComponent(roleDef.role)}`, {
          endpointId: endpointSelect.value,
          model: modelInput.value.trim(),
        });
        replace(stateCell, auxRoleState(roleDef, { endpointId: endpointSelect.value, model: modelInput.value.trim() }));
        replace(rowMessage, notice('good', 'Saved.'));
        notify('Role default saved.', { variant: 'success', id: 'settings-save' }); // UX-NOTICES
      } catch (e) {
        replace(rowMessage, notice('critical', friendlyMessage(e)));
        notify(friendlyMessage(e), { variant: 'error' }); // UX-NOTICES
      } finally {
        saveBtn.disabled = false;
      }
    });

    // embeddings only. No request until clicked.
    let backfillBtn = null;
    if (roleDef.role === 'embeddings') {
      backfillBtn = el('button', { class: 'btn btn-small', type: 'button',
        title: 'Embed every symbol, memory and work row that has no vector for the current model (a background job; starting again resumes).' },
      EMBED_BACKFILL_LABEL);
      backfillBtn.addEventListener('click', async () => {
        backfillBtn.disabled = true;
        replace(rowMessage);
        try {
          const result = await api.post('/api/embeddings/backfill', {});
          replace(rowMessage, notice('good', embedBackfillSummary(result)));
          notify(embedBackfillSummary(result), { variant: 'success' }); // UX-NOTICES
        } catch (e) {
          replace(rowMessage, notice('critical', friendlyMessage(e)));
        } finally {
          backfillBtn.disabled = false;
        }
      });
    }

    return el('tr', { 'data-aux': roleDef.role },
      el('td', {}, roleDef.label,
        roleDef.unconsumed ? el('span', { title: UNCONSUMED_ROLE_NOTE }, ' ', badge('neutral', 'not consumed yet')) : null),
      el('td', {}, endpointSelect),
      el('td', {}, modelInput),
      stateCell,
      el('td', {}, saveBtn, backfillBtn, rowMessage));
  }

  // ---- Agent profiles: the roster --------------------------------------------

  // A select box with 0-5 allowed (0 = no delegation allowed).
  // Shared by the create and edit
  // forms below so the option list/labels can't drift between the two.
  function maxDelegationDepthField() {
    return el('select', {},
      [0, 1, 2, 3, 4, 5].map((depth) =>
        el('option', { value: String(depth) }, depth === 0 ? '0 — no delegation allowed' : String(depth))));
  }

  function profileEndpointLabel(profile) {
    return endpointLabel(profile.endpointId, endpoints, profile.endpointLabel);
  }

  function removeProfileButton(profile) {
    const btn = el('button', { class: 'btn btn-small btn-danger', type: 'button' }, 'Remove');
    btn.addEventListener('click', async () => {
      const ok = await confirm({
        title: `Remove "${profile.name}" from the roster?`,
        body: `Sessions it already launched keep their own settings — this ` +
          `only stops FUTURE launch(role="${profile.role}") calls from finding it.`,
        confirmLabel: 'Remove', danger: true,
      });
      if (!ok) return;
      btn.disabled = true;
      try {
        await api.del(`/api/workspaces/${encodeURIComponent(workspace)}/agent-profiles/${encodeURIComponent(profile.profileId)}`);
        const idx = agentProfiles.indexOf(profile);
        if (idx !== -1) agentProfiles.splice(idx, 1);
        profileList.remove(profile.profileId);
        toast(`"${profile.name}" removed from the roster.`, { kind: 'good' });
      } catch (e) {
        replace(rosterMessage, notice('critical', friendlyMessage(e)));
        toast(`Could not remove "${profile.name}".`, { kind: 'critical' });
        btn.disabled = false;
      }
    });
    return btn;
  }

  function profileCard(profile) {
    return editableCard({
      renderView: (edit) => [
        el('div', { class: 'card-header-row' },
          el('h2', {}, profile.name),
          el('div', { class: 'actions' },
            el('button', { class: 'btn btn-small', type: 'button', onclick: edit }, 'Edit'),
            removeProfileButton(profile))),
        el('div', { class: 'chip-row' },
          el('span', { class: 'chip' }, profile.role),
          profile.canNotifyUsers ? badge('neutral', 'Can notify') : null,
          profile.maxDelegationDepth > 0 ? badge('neutral', `Delegates to depth ${profile.maxDelegationDepth}`) : null,
          profile.canBuildPrimaryCheckout ? badge('neutral', 'Can build primary checkout') : null,
          profile.canReadAllTranscripts ? badge('neutral', 'Can read all transcripts') : null,
          profile.canViewProcesses ? badge('neutral', 'Can view processes') : null,
          contextPolicyLabel(profile) ? badge('info', contextPolicyLabel(profile)) : null,
          profile.defaultBriefRef ? badge('info', `Rules: ${profile.defaultBriefRef}`) : null,
          // An explicit harness shows as a chip; an inheriting profile stays quiet.
          profile.harness ? badge('neutral', `Harness: ${harnessName(harnesses, effectiveHarnessKey(harnesses, { profileHarness: profile.harness }))}`) : null),
        el('p', {}, el('span', { class: 'muted' }, 'Endpoint: '), profileEndpointLabel(profile)),
        el('p', {},
          el('span', { class: 'muted' }, 'Model: '), profile.model || 'default',
          profile.permissionMode ? el('span', { class: 'muted' }, ` · Permission: ${profile.permissionMode}`) : null),
        el('p', {}, el('span', { class: 'muted' }, 'Instructions: '), profile.instructionMode || 'replace'),
      ],
      renderEdit: (cancel) => {
        const nameInput = el('input', { type: 'text', value: profile.name || '' });
        const roleInput = el('input', { type: 'text', value: profile.role || '' });
        const endpointSelect = el('select', {},
          el('option', { value: '' }, 'Ambient default'),
          endpoints.map((p) => el('option', { value: p.endpointId }, p.label)));
        endpointSelect.value = profile.endpointId || '';
        const modelInput = el('input', { type: 'text', value: profile.model || '' });
        const effortSelect = el('select', {},
          el('option', { value: '' }, 'Default effort'),
          EFFORT_LEVELS.map((lvl) => el('option', { value: lvl }, lvl[0].toUpperCase() + lvl.slice(1))));
        effortSelect.value = profile.effort || '';
        const permissionSelect = el('select', {},
          el('option', { value: '' }, "CLI's own default"),
          PERMISSION_MODES.map((mode) => el('option', { value: mode }, mode)));
        permissionSelect.value = profile.permissionMode || '';
        const systemPromptInput = el('textarea', { rows: '2', value: profile.systemPromptAppend || '' });
        const instructionModeSelect = el('select', {},
          el('option', { value: 'replace' }, 'Replace harness instructions'),
          el('option', { value: 'append' }, 'Keep base, append role'));
        instructionModeSelect.value = profile.instructionMode || 'replace';
        // '' = inherit the instance default harness; unsupported capabilities are greyed.
        const harnessCtl = harnessPicker(harnesses, { value: profile.harness || '', inheritLabel: 'Inherit instance default' });
        const canNotifyUsersCheck = el('input', { type: 'checkbox', checked: !!profile.canNotifyUsers });
        const canDelegateCheck = el('input', { type: 'checkbox', checked: !!profile.canDelegate });
        const maxDelegationDepthSelect = maxDelegationDepthField();
        maxDelegationDepthSelect.value = String(profile.maxDelegationDepth || 0);
        // Default false for every
        // profile, no exception baked in by name -- an admin flips this
        // explicitly, same as every other capability checkbox here.
        const canBuildPrimaryCheckoutCheck = el('input', { type: 'checkbox', checked: !!profile.canBuildPrimaryCheckout });
        // Same "default false, no
        // exception baked in by name" precedent canBuildPrimaryCheckout's
        // own comment just above documents; an admin flips this explicitly
        // per profile.
        const canReadAllTranscriptsCheck = el('input', { type: 'checkbox', checked: !!profile.canReadAllTranscripts });
        // Same "default false, no exception baked in by name" precedent as
        // canReadAllTranscriptsCheck just above; second capability_flags bit
        // (Storage::kCapabilityViewProcesses), same checkbox component.
        const canViewProcessesCheck = el('input', { type: 'checkbox', checked: !!profile.canViewProcesses });
        // Observer flag, mode, threshold.
        const contextPolicy = contextPolicyControls(profile);
        // The rule-set ref a
        // launch/handoff applies when it names no briefRef; blank = none.
        const defaultBriefRefInput = el('input', { type: 'text', value: profile.defaultBriefRef || '', placeholder: 'e.g. worker-rules@v2 (blank = none)' });
        const nameFieldNode = field('Name', nameInput);
        const roleFieldNode = field('Role', roleInput);
        const modalMessage = el('div', {});

        const formNode = form(
          [
            el('h2', {}, `Edit ${profile.name}`),
            el('div', { class: 'form-row' }, nameFieldNode, roleFieldNode),
            el('div', { class: 'form-row' }, field('Endpoint', endpointSelect), field('Model', modelInput)),
            el('div', { class: 'form-row' }, field('Effort', effortSelect), field('Permission mode', permissionSelect)),
            field('System prompt append', systemPromptInput),
            field('Instruction mode', instructionModeSelect),
            el('div', { class: 'field' }, el('span', {}, 'Harness'), harnessCtl.node),
            el('label', { class: 'check' }, canNotifyUsersCheck, 'Can notify users (may raise "needs you" notifications)'),
            el('label', { class: 'check' }, canDelegateCheck, 'Can delegate (may launch its own workers, depth 2+)'),
            field('Max delegation depth', maxDelegationDepthSelect),
            el('label', { class: 'check' }, canBuildPrimaryCheckoutCheck,
              'Can build the primary checkout (KAARNE_PROJECT_ROOT) — off by default, refused for every profile'),
            el('label', { class: 'check' }, canReadAllTranscriptsCheck,
              'Can read all transcripts (root sessions and its own subtree are already readable — this also allows ' +
              'reading any OTHER session\'s transcript/changes/summary, read-only, never send/stop/delete)'),
            el('label', { class: 'check' }, canViewProcessesCheck,
              'Can view processes (read-only orchestrator(action="processes") for session/machine scope — a ' +
              'delegating profile already has this, this grants it to a non-delegating role like a Verifier)'),
            ...contextPolicy.nodes,
            field('Default rule set (briefRef)', defaultBriefRefInput),
            modalMessage,
            el('div', { class: 'form-row' },
              el('button', { class: 'btn btn-primary', type: 'submit' }, 'Save'),
              el('button', { class: 'btn', type: 'button', onclick: cancel }, 'Cancel')),
          ],
          {
            onSubmit: async () => {
              fieldError(nameFieldNode, null);
              fieldError(roleFieldNode, null);
              const name = nameInput.value.trim();
              const role = roleInput.value.trim();
              if (!name) { fieldError(nameFieldNode, 'A profile needs a name.'); return; }
              if (!role) { fieldError(roleFieldNode, 'A profile needs a role.'); return; }
              fieldError(contextPolicy.thresholdField, null);
              let contextFields;
              try { contextFields = contextPolicy.read(); } catch (e) { fieldError(contextPolicy.thresholdField, e.message); return; }
              try {
                const updated = await api.patch(`/api/workspaces/${encodeURIComponent(workspace)}/agent-profiles/${encodeURIComponent(profile.profileId)}`, {
                  name, role,
                  endpointId: endpointSelect.value,
                  model: modelInput.value.trim(),
                  effort: effortSelect.value,
                  permissionMode: permissionSelect.value,
                  systemPromptAppend: systemPromptInput.value.trim(),
                  instructionMode: instructionModeSelect.value,
                  harness: harnessCtl.read(), // '' clears back to "inherit the instance default"
                  canNotifyUsers: canNotifyUsersCheck.checked,
                  canDelegate: canDelegateCheck.checked,
                  maxDelegationDepth: Number(maxDelegationDepthSelect.value),
                  canBuildPrimaryCheckout: canBuildPrimaryCheckoutCheck.checked,
                  canReadAllTranscripts: canReadAllTranscriptsCheck.checked,
                  canViewProcesses: canViewProcessesCheck.checked,
                  defaultBriefRef: defaultBriefRefInput.value.trim(),
                  ...contextFields,
                });
                Object.assign(profile, updated);
                profileList.upsert(profile);
                notify(`Profile “${profile.name}” saved.`, { variant: 'success', id: 'settings-save' }); // UX-NOTICES
              } catch (e) {
                replace(modalMessage, notice('critical', friendlyMessage(e)));
              }
            },
          });
        formNode.addEventListener('keydown', (ev) => { if (ev.key === 'Escape') cancel(); });
        return formNode;
      },
    });
  }

  const rosterMessage = el('div', {});
  const profilesListHost = el('div', {});
  const profileList = keyedList(profilesListHost, {
    key: (pr) => pr.profileId,
    renderItem: profileCard,
    emptyText: 'No profiles yet — use "+ New profile" above to add one.',
  });
  profileList.set(agentProfiles);

  const createProfileSlot = el('div', {});
  let createProfileOpen = false;
  function closeCreateProfile() { createProfileOpen = false; drawCreateProfile(); }
  function drawCreateProfile() {
    if (!createProfileOpen) { replace(createProfileSlot); return; }

    const nameInput = el('input', { type: 'text', placeholder: 'Implementer' });
    const roleInput = el('input', { type: 'text', placeholder: 'implementer' });
    const endpointSelect = el('select', {},
      el('option', { value: '' }, 'Ambient default'),
      endpoints.map((p) => el('option', { value: p.endpointId }, p.label)));
    const modelInput = el('input', { type: 'text', placeholder: 'model (optional)' });
    const effortSelect = el('select', {},
      el('option', { value: '' }, 'Default effort'),
      EFFORT_LEVELS.map((lvl) => el('option', { value: lvl }, lvl[0].toUpperCase() + lvl.slice(1))));
    const permissionSelect = el('select', {},
      el('option', { value: '' }, "CLI's own default"),
      PERMISSION_MODES.map((mode) => el('option', { value: mode }, mode)));
    const systemPromptInput = el('textarea', { rows: '2', placeholder: 'Appended to the endpoint\'s own system prompt, if any (optional)' });
    const instructionModeSelect = el('select', {},
      el('option', { value: 'replace' }, 'Replace harness instructions'),
      el('option', { value: 'append' }, 'Keep base, append role'));
    const harnessCtl = harnessPicker(harnesses, { inheritLabel: 'Inherit instance default' });
    const canNotifyUsersCheck = el('input', { type: 'checkbox' });
    const canDelegateCheck = el('input', { type: 'checkbox' });
    const maxDelegationDepthSelect = maxDelegationDepthField();
    const canBuildPrimaryCheckoutCheck = el('input', { type: 'checkbox' });
    const canReadAllTranscriptsCheck = el('input', { type: 'checkbox' });
    const canViewProcessesCheck = el('input', { type: 'checkbox' });
    const contextPolicy = contextPolicyControls(null); // Starts off, 300K
    const defaultBriefRefInput = el('input', { type: 'text', placeholder: 'e.g. worker-rules@v2 (blank = none)' });
    const nameFieldNode = field('Name', nameInput);
    const roleFieldNode = field('Role', roleInput);

    const cc = createCard({
      title: '+ New profile',
      submitLabel: 'Add profile',
      fields: [
        nameFieldNode, roleFieldNode,
        field('Endpoint', endpointSelect), field('Model', modelInput),
        field('Effort', effortSelect), field('Permission mode', permissionSelect),
        field('System prompt append', systemPromptInput),
        field('Instruction mode', instructionModeSelect),
        el('div', { class: 'field' }, el('span', {}, 'Harness'), harnessCtl.node),
        el('label', { class: 'check' }, canNotifyUsersCheck, 'Can notify users (may raise "needs you" notifications)'),
        el('label', { class: 'check' }, canDelegateCheck, 'Can delegate (may launch its own workers, depth 2+)'),
        field('Max delegation depth', maxDelegationDepthSelect),
        el('label', { class: 'check' }, canBuildPrimaryCheckoutCheck,
          'Can build the primary checkout (KAARNE_PROJECT_ROOT) — off by default, refused for every profile'),
        el('label', { class: 'check' }, canReadAllTranscriptsCheck,
          'Can read all transcripts (root sessions and its own subtree are already readable — this also allows ' +
          'reading any OTHER session\'s transcript/changes/summary, read-only, never send/stop/delete)'),
        el('label', { class: 'check' }, canViewProcessesCheck,
          'Can view processes (read-only orchestrator(action="processes") for session/machine scope — a ' +
          'delegating profile already has this, this grants it to a non-delegating role like a Verifier)'),
        ...contextPolicy.nodes,
        field('Default rule set (briefRef)', defaultBriefRefInput),
      ],
      onCancel: closeCreateProfile,
      onSubmit: async () => {
        fieldError(nameFieldNode, null);
        fieldError(roleFieldNode, null);
        const name = nameInput.value.trim();
        const role = roleInput.value.trim();
        if (!name) {
          const err = 'A profile needs a name.';
          fieldError(nameFieldNode, err);
          throw new Error(err);
        }
        if (!role) {
          const err = 'A profile needs a role.';
          fieldError(roleFieldNode, err);
          throw new Error(err);
        }
        fieldError(contextPolicy.thresholdField, null);
        let contextFields;
        try { contextFields = contextPolicy.read(); } catch (e) { fieldError(contextPolicy.thresholdField, e.message); throw e; }
        const created = await api.post(`/api/workspaces/${encodeURIComponent(workspace)}/agent-profiles`, {
          name, role,
          endpointId: endpointSelect.value,
          model: modelInput.value.trim(),
          effort: effortSelect.value,
          permissionMode: permissionSelect.value,
          systemPromptAppend: systemPromptInput.value.trim(),
          instructionMode: instructionModeSelect.value,
          harness: harnessCtl.read(),
          canNotifyUsers: canNotifyUsersCheck.checked,
          canDelegate: canDelegateCheck.checked,
          maxDelegationDepth: Number(maxDelegationDepthSelect.value),
          canBuildPrimaryCheckout: canBuildPrimaryCheckoutCheck.checked,
          canReadAllTranscripts: canReadAllTranscriptsCheck.checked,
          canViewProcesses: canViewProcessesCheck.checked,
          defaultBriefRef: defaultBriefRefInput.value.trim(),
          ...contextFields,
        });
        agentProfiles.push(created);
        profileList.upsert(created, true);
        notify(`Profile “${created.name}” created.`, { variant: 'success' }); // UX-NOTICES
        closeCreateProfile();
      },
    });
    replace(createProfileSlot, cc);
  }

  // ---- Role policies: variants, approval, default, ceiling -----
  // Grouped by policy; every action is one POST to .../role-policies/:key/actions
  // and a refusal is shown with the server's own text.
  const wsUrl = `/api/workspaces/${encodeURIComponent(workspace)}`;
  const policyUrl = (policyKey) => `${wsUrl}/role-policies/${encodeURIComponent(policyKey)}`;
  const roleApis = {
    act: (policyKey, payload) => api.post(`${policyUrl(policyKey)}/actions`, payload),
    // A variant is created / edited IN its role with an explicit harness.
    variantApi: {
      create: (policyKey, body) => api.post(`${policyUrl(policyKey)}/variants`, body),
      patch: (policyKey, variantKey, body) => api.patch(`${policyUrl(policyKey)}/variants/${encodeURIComponent(variantKey)}`, body),
      // The role's P fields -> one policy revision (used only when the GET row carries them).
      patchPolicy: (policyKey, body) => api.patch(policyUrl(policyKey), body),
      // Retire = DELETE the variant; "+ New role" = POST role-policies (the merged page only).
      retire: (policyKey, variantKey) => api.del(`${policyUrl(policyKey)}/variants/${encodeURIComponent(variantKey)}`),
      createRole: (body) => api.post(`${wsUrl}/role-policies`, body),
    },
    // A role as a document, its prompt as a unified diff, and the
    // proposals agents file. Reads are fresh (never a cached copy after an apply); every write is a Maintainer's apply.
    transfer: {
      exportDoc: (policyKey) => api.get(`${policyUrl(policyKey)}/export`, { fresh: true }),
      promptDoc: (policyKey) => api.get(`${policyUrl(policyKey)}/prompt`, { fresh: true }),
      importPreview: (document, create) => api.post(`${wsUrl}/role-policies/import`, { document, apply: false, create: create === true }),
      importApply: (document, { create, expectRevision }) => api.post(`${wsUrl}/role-policies/import`,
        { document, apply: true, create: create === true, ...(expectRevision == null ? {} : { expectRevision }) }),
      patchPreview: (policyKey, diff) => api.post(`${policyUrl(policyKey)}/prompt/patch`, { diff, apply: false }),
      patchApply: (policyKey, diff) => api.post(`${policyUrl(policyKey)}/prompt/patch`, { diff, apply: true }),
      proposals: (policyKey, status) => api.get(`${policyUrl(policyKey)}/prompt/proposals?status=${encodeURIComponent(status)}`, { fresh: true }),
      proposalApply: (policyKey, id) => api.post(`${policyUrl(policyKey)}/prompt/proposals/${encodeURIComponent(id)}/apply`, {}),
      proposalReject: (policyKey, id, note) => api.post(`${policyUrl(policyKey)}/prompt/proposals/${encodeURIComponent(id)}/reject`, note ? { note } : {}),
    },
    // The READ-ONLY revision history of a role -- list, one revision, diff. No write route.
    historyApi: {
      list: (policyKey) => api.get(`${wsUrl}/roles/${encodeURIComponent(policyKey)}/revisions`),
      get: (policyKey, n) => api.get(`${wsUrl}/roles/${encodeURIComponent(policyKey)}/revisions/${n}`),
      diff: (policyKey, a, b) => api.get(`${wsUrl}/roles/${encodeURIComponent(policyKey)}/revisions/${a}/diff/${b}`),
    },
    // The macro vocabulary (the engine's table) and the engine's own lint, for the picker + inline underline.
    macroApi: {
      list: () => api.get('/api/prompt-macros'),
      lint: (text, { scope, channel }) => api.post('/api/prompt-macros/lint', { text, scope, channel }),
    },
    // The "Preview resolved" card -- launch-payload's per-part macro report (a dry run, or a stored session).
    previewApi: {
      get: (query) => api.get(`${wsUrl}/launch-payload?${new URLSearchParams(query)}`, { fresh: true }),
      sessions: async () => {
        const rows = await api.get(`/api/agent-sessions?workspace=${encodeURIComponent(workspace)}&includeQuick=1&limit=30`);
        return (Array.isArray(rows) ? rows : (rows?.sessions ?? [])).map((s) => ({ sessionId: s.sessionId, title: `${s.role ?? ''} ${s.title ?? ''}`.trim() }));
      },
    },
  };
  const collapseKey = `kaarne.settings.roles.collapsed.${workspace}`; // the collapsed role cards, per workspace (web/ui/prefs.js)

  // A server whose role-policies rows carry the P fields gets the MERGED page -- one card per role,
  // its variants as rows, the grants live -- and the profile roster (with its create form) is gone. An older server keeps
  // today's sections: the roster, and the role card that writes through it.
  const merged = hasRolesPage(rolePolicies);
  const mergedRoles = merged
    ? rolesPage({ policies: rolePolicies, endpoints, harnesses, codexModels, ...roleApis, historyTarget, askConfirm: confirm, onChange: onRolesChanged,
        transfer: roleApis.transfer, canApply: canApplyPolicies(me, workspace), running: prefetched?.running ?? null })
    : null;
  // Grouped by policy; every action is one POST to .../role-policies/:key/actions and a refusal is shown
  // with the server's own text. The legacy card's Save writes through the roster entries.
  const policiesCard = Array.isArray(rolePolicies) && !merged
    ? rolePoliciesCard({
        policies: rolePolicies,
        profiles: agentProfiles,
        act: roleApis.act,
        profileApi: {
          list: () => api.get(`${wsUrl}/agent-profiles`),
          patch: (id, body) => api.patch(`${wsUrl}/agent-profiles/${encodeURIComponent(id)}`, body),
          policies: () => api.get(`${wsUrl}/role-policies`),
        },
        variantApi: roleApis.variantApi,
        historyApi: roleApis.historyApi,
        macroApi: roleApis.macroApi,
        previewApi: roleApis.previewApi,
        historyTarget, // { policyKey, revision } from a #/workspaces/<slug>?history=<key>:<rev> link, or null
        harnesses,
        codexModels,
        endpoints,
        onProfilesChanged: (list) => { agentProfiles.splice(0, agentProfiles.length, ...list); profileList.set(agentProfiles); },
        collapseKey,
        askConfirm: confirm,
      })
    : null;

  // ---- Session default: this workspace's own role_default('session_default')
  // row. Relabelled from the pre-split page's "Instance fallback" — it was
  // always workspace-scoped, never instance-wide; "instance fallback" only
  // ever meant "what a principal gets here if they haven't set their own
  // pick" (see me.js's "My defaults", which wins first).

  const sessionDefault = roleDefaults.find((r) => r.role === 'session_default') ?? {};
  let pendingSessionDefault = {
    endpointId: sessionDefault.endpointId || '',
    model: sessionDefault.model || '',
    effort: sessionDefault.effort || '',
    permissionMode: sessionDefault.permissionMode || '',
  };
  const sessionDefaultPicker = providerPicker(endpoints, sessionDefault, (next) => {
    pendingSessionDefault = next;
    replace(sessionDefaultMessage);
  });
  const sessionDefaultSaveBtn = el('button', { class: 'btn btn-small btn-primary', type: 'button' }, 'Save session default');
  const sessionDefaultMessage = el('div', {});
  sessionDefaultSaveBtn.addEventListener('click', async () => {
    sessionDefaultSaveBtn.disabled = true;
    replace(sessionDefaultMessage);
    try {
      await api.put(`/api/workspaces/${encodeURIComponent(workspace)}/role-defaults/session_default`, pendingSessionDefault);
      replace(sessionDefaultMessage, notice('good', 'Saved.'));
      notify('Workspace session default saved.', { variant: 'success', id: 'settings-save' }); // UX-NOTICES
    } catch (e) {
      replace(sessionDefaultMessage, notice('critical', friendlyMessage(e)));
      notify(friendlyMessage(e), { variant: 'error' }); // UX-NOTICES
    } finally {
      sessionDefaultSaveBtn.disabled = false;
    }
  });

  // ---- The sections: each a box that starts with its tools row; the panel header above it is the heading ----------
  const newProfileButton = el('button', {
    class: 'btn btn-primary btn-small', type: 'button',
    onclick: () => { createProfileOpen = true; drawCreateProfile(); },
  }, '+ New profile');
  const rolesHint = 'one line per role: what runs now · variants (★ default, $ metered) · ceiling · revision';
  const unconsumed = AUX_ROLES.filter((r) => r.unconsumed).length;

  const sections = {
    roles: mergedRoles
      ? el('div', { class: 'card st-box st-roles-box', dataset: { section: 'roles' } }, mergedRoles.node)
      : policiesCard
        // an older server: the old role card under the header (its role cards are leaf cards, so no box around them)
        ? el('div', { class: 'st-section st-roles-older', dataset: { section: 'roles' } },
          toolsRow('one card per role — variants, approval, default, ceiling · a refusal shows the reason the server gave, as-is'),
          policiesCard.node)
        : el('div', { class: 'card st-box st-roles-box', dataset: { section: 'roles' } },
          toolsRow(rolesHint),
          el('div', { class: 'st-empty', 'data-state': 'none' },
            el('strong', {}, 'This server lists no role policies for this workspace'),
            el('p', { class: 'muted' }, 'An older build: the roster of agent profiles is drawn instead, as today.'))),
    profiles: merged ? null : el('div', { class: 'st-section st-profiles', dataset: { section: 'profiles' } },
      toolsRow('the roster: what orchestrator(action="launch")\'s own role= may resolve to — the boundary a lead launches through, never raw model or endpoint args',
        newProfileButton),
      rosterMessage,
      createProfileSlot,
      profilesListHost),
    defaults: el('div', { class: 'card st-box st-aux', dataset: { section: 'defaults' } },
      toolsRow(`which endpoint and model does each background job use · editable data, not policy${unconsumed ? ' · a role marked "not consumed yet" is stored, but no kaarne feature reads it today' : ''}`),
      el('div', { class: 'cf-tblwrap' }, el('table', { class: 'st-table' },
        el('thead', {}, el('tr', {}, el('th', {}, 'Role'), el('th', {}, 'Endpoint'), el('th', {}, 'Model'), el('th', {}, 'State'), el('th', {}, ''))),
        el('tbody', {}, AUX_ROLES.map(roleDefaultRow))))),
    session: el('div', { class: 'card st-box st-session', dataset: { section: 'session' } },
      toolsRow('what a principal gets in this workspace when they set nothing under Me'),
      sessionDefaultPicker,
      sessionDefaultMessage,
      el('div', { class: 'st-foot' }, sessionDefaultSaveBtn, el('span', { class: 'field-help' }, '"My defaults" under Me wins over this.'))),
    rules: rulesCard, // form.card.st-card[data-section="rules"], its own tools row first
  };
  const plural = (n, one) => `${n} ${one}${n === 1 ? '' : 's'}`;
  const summaries = {
    roles: Array.isArray(rolePolicies) ? rolesKindSummary(rolePolicies) : 'none listed by this server',
    profiles: `${plural(agentProfiles.length, 'profile')} in the roster`,
    defaults: `${plural(AUX_ROLES.length, 'role')}${unconsumed ? ` · ${unconsumed} not consumed yet` : ''}`,
    session: 'endpoint · model · effort · permission',
    rules: '1 rule · self-close',
  };

  for (const [key, host] of Object.entries(hosts)) {
    if (!host || !Object.hasOwn(sections, key)) continue; // a host this renderer does not know is not its to draw
    replace(host, sections[key]);
  }
  return { summaries, merged, agentsSummary: Array.isArray(rolePolicies) ? rolesSummary(rolePolicies) : null, roles: mergedRoles, policies: rolePolicies };
}

// ---- the strip: Roles, Variants, Metered, Running now, Auxiliary roles -----------------------------------------------

const HARNESS_WORDS = { claude_code: 'Claude Code', 'claude-code': 'Claude Code', codex: 'Codex' };
const nameOf = (p) => p?.displayName || p?.policyKey || '?';
const listWords = (names) => (names.length <= 1 ? names.join('') : `${names.slice(0, -1).join(', ')} and ${names.at(-1)}`);

/** The five tiles, from the role-policies read (null: not served), the running sessions read (null: not read) and AUX_ROLES. */
export function wsSettingsGlance({ policies = null, sessions = null } = {}) {
  const list = Array.isArray(policies) ? policies : null;
  const variants = list ? list.flatMap((p) => (Array.isArray(p.variants) ? p.variants : [])) : [];
  const gates = list ? list.filter((p) => p.gateBearing) : [];
  const byHarness = new Map();
  for (const v of variants) {
    const word = HARNESS_WORDS[v.harness] ?? (v.harness || 'no harness');
    byHarness.set(word, (byHarness.get(word) ?? 0) + 1);
  }
  const metered = variants.filter((v) => v.metered === true);
  const mayLaunchMetered = list ? list.filter((p) => p.capabilities?.launchMetered === true).map(nameOf) : [];
  const rows = Array.isArray(sessions) ? sessions : (Array.isArray(sessions?.sessions) ? sessions.sessions : null);
  const running = rows ? runningByPolicy(rows, list ?? []) : null;
  const runningTotal = running ? [...running.values()].reduce((a, b) => a + b, 0) : null;
  const runningWords = running
    ? ([...running.entries()].sort((a, b) => b[1] - a[1])
      .map(([key, n]) => `${n} ${key == null ? '(no role)' : nameOf(list?.find((p) => p.policyKey === key) ?? { policyKey: key })}`).join(' · ') || 'none')
    : 'not read';
  const unconsumed = AUX_ROLES.filter((r) => r.unconsumed).length;
  return [
    { key: 'roles', label: 'Roles', value: list ? String(list.length) : '—', of: list ? `${gates.length} gate-bearing` : 'not served',
      detail: !list ? 'this server lists no role policies' : gates.length ? `${listWords(gates.map(nameOf))} may close, merge or interrupt` : 'no role may close, merge or interrupt' },
    { key: 'variants', label: 'Variants', value: list ? String(variants.length) : '—', of: list ? `${variants.filter((v) => v.enabled).length} enabled` : null,
      detail: list ? ([...byHarness.entries()].map(([w, n]) => `${n} on ${w}`).join(' · ') || 'none yet') : null },
    { key: 'metered', label: 'Metered', value: list ? String(metered.length) : '—', of: 'API-billed', tone: metered.length ? 'warn' : '',
      detail: !list ? null : mayLaunchMetered.length ? `only ${listWords(mayLaunchMetered)} may launch them` : 'no role may launch them' },
    { key: 'running', label: 'Running now', value: runningTotal == null ? '—' : String(runningTotal), of: runningTotal == null ? null : 'sessions', detail: runningWords },
    { key: 'aux', label: 'Auxiliary roles', value: String(AUX_ROLES.length), of: unconsumed ? `${unconsumed} not consumed` : null, detail: AUX_ROLES.map((r) => r.label).join(' · ') },
  ];
}
const countsLine = (policies, sessions) => {
  const t = wsSettingsGlance({ policies, sessions });
  const get = (k) => t.find((x) => x.key === k).value;
  return `${get('roles')} roles · ${get('variants')} variants · ${get('running')} sessions running under them`;
};

// The route #/settings/workspace/:slug (reachable from a 'Workspace settings' entry in the workspace section: the
// workspace page links here). It owns its header, fetches the endpoints, the role policies (whether the roster panel exists
// depends on what the rows carry) and the workspace's running sessions (the running count per role).
export async function render(container, ctx) {
  const workspace = ctx.params[0];
  let endpoints;
  try {
    endpoints = await api.get('/api/endpoints');
  } catch (e) {
    replace(container, notice('critical', friendlyMessage(e)));
    return;
  }
  const enc = encodeURIComponent(workspace);
  const [rolePolicies, sessions] = await Promise.all([
    api.get(`/api/workspaces/${enc}/role-policies`).catch(() => null),
    api.get(`/api/agent-sessions?workspace=${enc}&status=running&includeQuick=1`).catch(() => null),
  ]);
  const merged = hasRolesPage(rolePolicies);
  const hosts = { roles: el('div', {}), profiles: merged ? null : el('div', {}), defaults: el('div', {}), session: el('div', {}), rules: el('div', {}) };
  const panel = (id, title, icon) => ({ id, title, icon, keepMounted: true, mount(body) { replace(body, hosts[id]); } });
  const actionSlot = el('span', { class: 'st-head-actions' }); // the rolesPage's Import… and + New role, once it is drawn
  const counts = el('span', { class: 'muted st-head-counts' }, countsLine(rolePolicies, sessions));
  const page = panelPage({
    ctx, key: 'settings-workspace', v2: true,
    header: {
      crumbs: [{ label: 'Configure', href: '#/configure' }, { label: 'Settings', href: '#/settings' }, { label: workspace }],
      title: 'Workspace settings',
      sub: [badge('neutral', 'admin only'), ' ', counts,
        el('span', { class: 'st-head-what' }, ' · roles and their variants, the auxiliary model roles, this workspace\'s own session default and its task rules. '
          + 'A role is one row; it opens into its policy, its variants, its history. Repos are registered on '),
        el('a', { href: `#/workspaces/${enc}`, 'data-act': 'workspace-page' }, 'the workspace page'), '.'],
      actions: [actionSlot],
    },
    panels: [
      panel('roles', 'Roles & policies', 'group'),
      merged ? null : panel('profiles', 'Agent profiles', 'person'),
      panel('defaults', 'Auxiliary model roles', 'hub'),
      panel('session', 'Session default', 'terminal'),
      panel('rules', 'Task rules', 'check'),
    ].filter(Boolean),
    // TWO COLUMNS: the roles (and an older server's roster) the main stack; the auxiliary model roles,
    // the session default and the task rules the side one, from a 1900 px window while the page is at least 1200 px wide
    // (style.css CONFIGURE-STACKS). Under that one column in the drawn order, which is the stacks' own order here.
    columns: { detail: ['defaults', 'session', 'rules'], from: PAGE_WIDE_FROM_PX, minWidth: PAGE_STACKS_MIN_PX },
  });
  page.element.classList.add('st-page', 'configure-page', 'ws-settings-page', 'ui-stacks-main-side'); // st-page: the settings block's page-rule scope
  const glanceHost = el('div', { class: 'st-glance' }, glance(wsSettingsGlance({ policies: rolePolicies, sessions }), { label: `${workspace} settings at a glance` }));
  const bar = page.element.querySelector('.ui-panel-page-bar');
  page.element.insertBefore(glanceHost, bar);
  const teardown = mountPage(container, page);
  const running = Array.isArray(rolePolicies) && sessions ? runningByPolicy(sessions, rolePolicies) : null;
  const result = await renderWorkspaceSettings(null, ctx, workspace, endpoints, { hosts, prefetched: { rolePolicies, running },
    onRolesChanged: (list) => {
      page.setSummary('roles', rolesKindSummary(list));
      replace(glanceHost, glance(wsSettingsGlance({ policies: list, sessions }), { label: `${workspace} settings at a glance` }));
      replace(counts, countsLine(list, sessions));
    } });
  if (result?.roles?.actions?.length) replace(actionSlot, result.roles.actions);
  for (const [id, text] of Object.entries(result?.summaries ?? {})) if (hosts[id]) page.setSummary(id, text);
  return teardown;
}
