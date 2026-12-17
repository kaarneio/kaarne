// SPDX-License-Identifier: AGPL-3.0-or-later
// Every /api/agent-sessions* route existed
// today, but nothing in the dashboard ever called POST /api/agent-sessions
// — the launch route was reachable only by hand-crafting an HTTP request.
// This is the "New session" affordance that actually calls it, per the
// three-origin model: a work item's own "New session"
// button seeds `originKind`/`originId`; the board's own button (no work
// item in scope) launches ad-hoc.
//
// The launch route itself requires admin (Mcp/ApiRoutes.cpp's own
// require_admin call) — this modal is never offered to a non-admin
// principal in the first place, rather than opening it and letting the
// POST 403.

import { api, listAllRepos, friendlyMessage } from '../api.js';
import { el, openModal, notice, replace } from '../dom.js';
import { providerPicker, permissionModeLockReason, setPermissionSelectLocked } from './providerPicker.js';
import { harnessPicker, effectiveHarnessKey } from './harnessPicker.js';
import { launchWarningPanel } from './launchWarnings.js';
import { notify } from '../ui/notices.js'; // UX-NOTICES
import { scopeWorkspace } from '../ui/scope.js';
import { currentScope, scopeRepoKey } from '../ui/scopeRows.js';
import { variantChoices, choicePrefill, pickerLockReason, variantHarnessKey, roleLaunchFields } from './rolePolicyChoice.js';

// origin — optional {kind, id, title} the session is launched FROM (a
// plan/task/question row's own "New session" button); omitted/null for
// the board's own ad-hoc launch. onLaunched(sessionId) fires once the
// POST succeeds — the caller decides what "opening" the new session
// means (this module has no opinion, so the same modal serves the board,
// a plan detail page, or a question row without modification).
// GET .../role-policies is read by Maintainers and administrators; for a
// viewer or contributor it answers 403. The dialog then says so, and the session still launches with the default.
const VARIANTS_REFUSED = Symbol('variants-refused');
export const VARIANTS_REFUSED_TEXT = 'Variants are shown to Maintainers; launching with the default.';

export function openLaunchSessionModal(ctx, { origin = null } = {}) {
  // The modal shows the workspace and lets it be changed, defaulting to
  // the current one: reading ctx.state.workspace silently, never showing it,
  // would launch from anywhere into whatever workspace was last
  // BROWSED (localStorage leftover nav state), with no indication which
  // one that was. Repos/providers reload for whichever workspace is actually selected.
  //
  // The Orchestrator page is instance-level now and
  // reachable with NO workspace ever picked (first login, or the board's
  // own "focus" cleared) — this used to just `return` here, a silently
  // dead "New session" button with no explanation, once the caller could
  // no longer guarantee a workspace was already in context. `''` walks
  // the SAME stale-slug resync path below that already exists for "the
  // carried workspace doesn't exist anymore" — the dropdown populates
  // from the real workspace list and settles on its first entry, visible
  // and changeable before submit, same as that case already was. Still
  // never a SILENT default: nothing here submits until the human hits
  // Start session with whatever the (visible) dropdown says.
  //
  // The modal is PRE-FILLED from the scope — its workspace
  // is the scope's, and under a repo scope that repo is the one selected once the workspace's
  // repos are in. Both stay editable and an explicit choice overrides (picking another
  // workspace reloads its repos, and the scope's repo is only looked for in the scope's own
  // workspace); the scope itself is not locked or changed by launching. Under All (or no
  // scope) the workspace falls back to the last one in context, as before.
  const scope = currentScope(ctx);
  const scopeRepo = scopeRepoKey(scope);
  let workspace = scopeWorkspace(scope) ?? ctx.state?.workspace ?? '';
  // repoSelect's own value alone can't tell
  // "nothing to choose" from "explicitly chose General" at submit time —
  // both leave it at '' when the workspace has no repos, but only the
  // latter matters when it DOES (see the submit handler's own noRepo use).
  let reposAvailable = false;
  const wsSelect = el('select', { class: 'launch-workspace' }, el('option', { value: workspace }, workspace || 'Loading workspaces…'));
  const repoSelect = el('select', { class: 'launch-repo' }, el('option', { value: '' }, 'Loading repos…'));
  const workingDirInput = el('input', {
    type: 'text', class: 'launch-workdir mono', placeholder: 'or a raw path on this machine',
  });
  const worktreeCheckbox = el('input', { type: 'checkbox', class: 'launch-worktree-toggle' });
  const worktreeNameInput = el('input', { type: 'text', class: 'launch-worktree-name', placeholder: 'branch name (optional)', 'aria-label': 'Worktree branch name (optional)', disabled: true });
  // The launch-time opt-in (default OFF,
  // a real behavior change if this were silently on for everyone) — the
  // backend half (ClaudeHarness.cpp's enable_permission_prompts, the
  // enablePermissionPrompts POST field, the permission_prompt MCP tool,
  // the approve/deny transcript block) all shipped without ANY way to
  // actually turn it on from the dashboard until now; only reachable by
  // hand-crafting a request. Checked, this appends --permission-prompt-tool
  // to the spawn — the session then blocks on a dashboard approve/deny the
  // first time the CLI's own risk heuristic judges an action risky.
  const permissionPromptsCheckbox = el('input', { type: 'checkbox', class: 'launch-permission-prompts-toggle' });
  const titleInput = el('input', { type: 'text', class: 'launch-title', placeholder: 'A short label for this session (optional)' });
  // The same role=
  // capability boundary orchestrator(action="launch", role=X) already
  // gives an agent caller — a human using this modal previously had no
  // equivalent, only raw model/effort/permissionMode picking below.
  // Populated from GET /api/workspaces/:slug/role-policies (the
  // dialog no longer reads /agent-profiles -- the policy · variant rows are
  // the roster orchestrator(action="roster") resolves), reloaded on every
  // workspace switch same as repoSelect/pickerSlot. "Custom" (the
  // default, value '') keeps today's raw-picker behavior byte-identical —
  // selecting a real profile hides the picker and sends `role` instead,
  // resolved server-side exactly like the MCP tool's own launch.
  const roleSelect = el('select', { class: 'launch-role' }, el('option', { value: '' }, 'Custom — pick settings below'));
  // The
  // instruction mode and optional launch context. Picking a role seeds the
  // mode from that profile's own default; the value sent is always explicit.
  const instructionModeSelect = el('select', { class: 'launch-instruction-mode' },
    el('option', { value: 'replace' }, 'Replace harness instructions (default)'),
    el('option', { value: 'append' }, 'Keep base, append context and role'));
  const launchContextInput = el('textarea', {
    class: 'launch-context', rows: '3',
    placeholder: 'Optional context for this session, placed before the role instructions',
  });
  let policies = [];
  let selectedRole = '';
  // The policy · variant choices (GET .../role-policies). Empty
  // (an older daemon, a load failure, the mock) leaves "Custom" as the only
  // choice (no /agent-profiles fallback any more).
  let choices = [];
  const roleReason = el('div', { class: 'launch-role-reason muted' });
  // Said instead of the variant list when the role-policies read is refused (403) -- the launch itself goes on, "Custom".
  const roleRefusedNote = el('div', { class: 'launch-role-reason launch-role-refused muted' });
  // The variant row behind the selected choice (instruction mode / harness seeding: the row
  // carries instructionMode, an older server's row does not -> 'replace').
  const selectedVariant = () => {
    const choice = choices.find((c) => c.value === selectedRole);
    if (!choice) return null;
    const policy = policies.find((p) => p?.policyKey === choice.policyKey);
    return (Array.isArray(policy?.variants) ? policy.variants : []).find((v) => v?.variantKey === choice.variantKey) ?? null;
  };
  // Which harness
  // drives the session. '' (the default) sends nothing, so the server resolves
  // the selected profile's harness, else the instance default (Claude Code
  // unless an admin changed it). Codex stays listed but disabled until the
  // instance enables it; unsupported capabilities are greyed under the select.
  let harnesses = [];
  const harnessSlot = el('div', { class: 'launch-harness' });
  let harnessCtl = harnessPicker([], {});
  replace(harnessSlot, harnessCtl.node);
  const pickerSlot = el('div', {});
  // Why the fields below are read-only
  // for a gate-bearing pick.
  const pickerNote = el('div', { class: 'launch-picker-note muted' });
  const message = el('div', { class: 'launch-message' });
  const submitBtn = el('button', { class: 'btn btn-primary', type: 'submit' }, 'Start session');

  // permissionMode: '' — not the string "default", which isn't a real
  // --permission-mode value (see providerPicker.js's own header comment
  // on the bug this corrected: every launch was previously sending an
  // argument claude rejects outright, killing the process instantly).
  let picker = { endpointId: '', model: '', effort: '', permissionMode: '' };
  // The permission-mode select is a Claude
  // CLI flag. When the launch resolves to Codex (an explicit pick, else the
  // instance default) it is disabled with the reason and no permissionMode is
  // sent. A selected roster profile hides the picker and resolves everything
  // server-side, so only the Custom path matters here.
  const effectiveLaunchHarness = () => harnessCtl.read() || effectiveHarnessKey(harnesses);
  // non-empty while a gate-bearing variant is picked; every field is
  // read-only then, whatever the harness says.
  let gateLockReason = '';
  const syncPermissionLock = () =>
    setPermissionSelectLocked(pickerSlot, gateLockReason || permissionModeLockReason(effectiveLaunchHarness()));
  // "which model I like follows the person, not
  // the workspace" — until the principal's own resolved default loads
  // (or they touch the picker themselves, whichever comes first), this
  // stays the blank slate it always was.
  let pickerTouchedByUser = false;
  const setPicker = (next) => { picker = next; pickerTouchedByUser = true; };
  replace(pickerSlot, providerPicker([], picker, setPicker));

  // Picking a roster variant FILLS the fields below from it and
  // leaves them editable (gate-bearing policies: locked with a reason). The
  // Custom picker state is parked while a variant is picked and restored on
  // return to Custom; the endpoint list is kept so the picker can be re-rendered.
  let providers = [];
  let customPicker = null;
  let harnessLocked = false;
  let harnessBeforeLock = '';
  const pickedChoice = () => choices.find((c) => c.value === selectedRole && c.available);
  // The harness is the variant's own: defaults to it and locks, since a
  // different one would 400 at the launch binding (RoleBinding harness check).
  function syncHarnessLock(choice) {
    const key = choice ? variantHarnessKey(choice) : '';
    const option = key ? [...harnessCtl.select.options].find((o) => o.value === key && !o.disabled) : null;
    if (option) {
      if (!harnessLocked) harnessBeforeLock = harnessCtl.read();
      harnessCtl.select.value = key;
      harnessCtl.select.disabled = true;
      harnessCtl.select.title = `Fixed by the picked variant (${choice.value})`;
      harnessLocked = true;
    } else if (harnessLocked) {
      harnessCtl.select.disabled = false;
      harnessCtl.select.title = '';
      harnessCtl.select.value = harnessBeforeLock;
      harnessLocked = false;
    }
    harnessCtl.setProfileHarness(choice?.harness || '');
  }
  // Re-render the fields for the current selection. `prefill` re-seeds them from
  // the picked variant (a fresh pick); a workspace reload keeps the human's edits.
  function syncRoleFields({ prefill }) {
    const choice = pickedChoice();
    if (choice) {
      if (!customPicker) customPicker = picker;
      if (prefill) picker = { ...choicePrefill(choice), useTeamKey: false };
      pickerTouchedByUser = true; // a late session-default must not overwrite the pick
    } else if (customPicker) {
      picker = customPicker;
      customPicker = null;
    }
    replace(pickerSlot, providerPicker(providers, picker, setPicker));
    pickerSlot.style.display = selectedRole && !choice ? 'none' : '';
    gateLockReason = pickerLockReason(choice);
    syncHarnessLock(choice);
    syncPermissionLock();
    replace(pickerNote, gateLockReason);
    if (gateLockReason) {
      for (const node of pickerSlot.querySelectorAll('select, input')) { node.disabled = true; node.title = gateLockReason; }
    }
  }

  worktreeCheckbox.addEventListener('change', () => { worktreeNameInput.disabled = !worktreeCheckbox.checked; });
  wsSelect.addEventListener('change', () => {
    workspace = wsSelect.value;
    loadReposAndProviders(workspace);
  });
  roleSelect.addEventListener('change', () => {
    selectedRole = roleSelect.value;
    syncRoleFields({ prefill: true });
    instructionModeSelect.value = selectedVariant()?.instructionMode || 'replace';
    const choice = choices.find((c) => c.value === selectedRole);
    replace(roleReason, choice ? `Launches as ${choice.text} (${choice.title})` : '');
  });

  const form = el('form', { class: 'launch-session-form' },
    origin ? el('p', { class: 'muted' }, 'Launching from: ', el('strong', {}, origin.title || origin.id)) : null,
    el('label', { class: 'field' }, el('span', {}, 'Workspace'), wsSelect),
    el('label', { class: 'field' }, el('span', {}, 'Repository (optional — only for a session scoped to one checkout)'), repoSelect),
    el('label', { class: 'field' }, el('span', {}, 'Working directory (advanced, optional)'), workingDirInput),
    el('label', { class: 'check' },
      worktreeCheckbox, el('span', {}, 'Run in an isolated git worktree')),
    worktreeNameInput,
    el('label', {
      class: 'check', title: 'The session pauses and asks for approval in the dashboard before a risky action, instead of deciding on its own.',
    }, permissionPromptsCheckbox, el('span', {}, 'Ask before risky actions (interactive approval)')),
    el('label', { class: 'field' }, el('span', {}, 'Title'), titleInput),
    el('label', { class: 'field' }, el('span', {}, 'Launch as'), roleSelect),
    roleReason,
    roleRefusedNote,
    el('div', { class: 'field' }, el('span', {}, 'Harness'), harnessSlot),
    el('label', { class: 'field' }, el('span', {}, 'Instruction mode'), instructionModeSelect),
    el('label', { class: 'field' }, el('span', {}, 'Launch context (optional)'), launchContextInput),
    pickerSlot,
    pickerNote,
    message,
    el('div', { class: 'composer-actions' }, submitBtn));

  const close = openModal('New agent session', form);

  // Repos/providers are per-workspace — reloaded from scratch on the
  // initial open AND whenever wsSelect's change handler above picks a
  // different workspace, so the repo list never shows a stale workspace's
  // options.
  async function loadReposAndProviders(ws) {
    replace(repoSelect, el('option', { value: '' }, 'Loading repos…'));
    try {
      // Endpoints are instance-level now, open to any
      // signed-in principal to read — no longer gated on isAdmin or
      // reloaded per workspace, but fetched alongside repos here anyway
      // since this function already re-runs on every workspace switch.
      const [repos, endpointRows, resolvedDefault, harnessRows, policyRows] = await Promise.all([
        listAllRepos().then((all) => all.filter((r) => r.wsSlug === ws)),
        api.get('/api/endpoints').catch(() => []),
        // The principal's own resolved session-launch default (falls back
        // to the workspace's instance default when unset, ApiRoutes.cpp's
        // resolve_session_default) — best-effort: a load failure just
        // leaves the picker at its ordinary blank slate.
        api.get(`/api/workspaces/${encodeURIComponent(ws)}/me/session-default`).catch(() => null),
        // The in-code harness registry with its capability
        // tokens and the instance gate — best-effort; a load failure leaves
        // the picker on "Instance default" only.
        api.get('/api/harnesses').catch(() => []),
        // Every policy's variants with their availability.
        // The route is Maintainers' to read; a 403 is not a failure of the
        // dialog, it is the member's answer. Only a 403 says so below; any other failure stays the quiet [] it always was.
        api.get(`/api/workspaces/${encodeURIComponent(ws)}/role-policies`).catch((e) => (e?.status === 403 ? VARIANTS_REFUSED : [])),
      ]);
      const variantsRefused = policyRows === VARIANTS_REFUSED;
      replace(roleRefusedNote, variantsRefused ? VARIANTS_REFUSED_TEXT : '');
      // Only pre-fill from the resolved default if the picker hasn't
      // already been hand-edited this modal session — a workspace switch
      // mid-edit (wsSelect's own change handler re-runs this function)
      // must not clobber a choice the principal just made.
      if (resolvedDefault && !pickerTouchedByUser) {
        picker = {
          endpointId: resolvedDefault.endpointId || '',
          model: resolvedDefault.model || '',
          effort: resolvedDefault.effort || '',
          permissionMode: resolvedDefault.permissionMode || '',
        };
      }
      reposAvailable = repos.length > 0;
      replace(repoSelect,
        el('option', { value: '' }, repos.length ? 'General — no repo (runs in your home folder, no project context)' : 'No repos in this workspace'),
        repos.map((r) => el('option', { value: r.id }, r.repoKey)));
      // The "General" fallback
      // silently spawns the session in the OS home directory (this
      // route's own workingDir-empty default, ApiRoutes.cpp) — a real
      // trap for the common case, since most sessions launched from a
      // workspace that HAS repos are actually about one of them.
      // Defaulting the select to the first real repo (when any exist)
      // makes that the path of least resistance instead; "General" stays
      // one click away, now honestly labeled, for the genuine
      // cross-cutting/no-repo case.
      if (repos.length) {
        // The scope's repo, when this is the scope's workspace and the repo is registered there.
        const scoped = scopeRepo && ws === scopeWorkspace(scope) ? repos.find((r) => r.repoKey === scopeRepo) : null;
        repoSelect.value = String((scoped ?? repos[0]).id);
      }
      providers = endpointRows;
      // A workspace switch (roleSelect's own change handler doesn't fire
      // here — this is the wsSelect path re-running the same load) can
      // leave `selectedRole` naming a profile that doesn't exist on the
      // NEW workspace's roster; falls back to "Custom" rather than
      // silently submitting a role name that'll 400 at launch.
      policies = Array.isArray(policyRows) ? policyRows : []; // a refusal is no rows: Custom stays the one choice, the launch uses the default
      choices = variantChoices(policies);
      if (!choices.some((c) => c.value === selectedRole && c.available)) {
        selectedRole = '';
      }
      // One option per variant; an unavailable one stays
      // listed, disabled, with the reason (never silently swapped).
      replace(roleSelect, el('option', { value: '' }, 'Custom — pick settings below'),
        choices.map((c) => el('option', { value: c.value, disabled: !c.available, title: c.title }, c.text)));
      roleSelect.value = selectedRole;
      harnesses = Array.isArray(harnessRows) ? harnessRows : [];
      // The old harness picker is replaced below: carry the human's own choice
      // over, not the variant-locked value.
      const keptHarness = harnessLocked ? harnessBeforeLock : harnessCtl.read();
      harnessLocked = false;
      harnessCtl = harnessPicker(harnesses, {
        value: harnesses.some((h) => h.key === keptHarness) ? keptHarness : '',
        profileHarness: pickedChoice()?.harness || '',
        onChange: syncPermissionLock,
      });
      replace(harnessSlot, harnessCtl.node);
      syncRoleFields({ prefill: false });
    } catch (e) {
      replace(repoSelect, el('option', { value: '' }, 'Could not load repos'));
    }
  }

  loadReposAndProviders(workspace);
  api.get('/api/workspaces').then((all) => {
    if (!all.length) return;
    replace(wsSelect, all.map((w) => el('option', { value: w.slug }, w.label || w.slug)));
    wsSelect.value = workspace;
    // A stale/deleted workspace slug (no
    // carried workspace AT ALL — `workspace` starting '' since the global
    // Orchestrator page no longer requires one) matches no option: setting
    // `.value` to either leaves the <select> with nothing selected
    // (selectedIndex -1, `.value` reading back ''). Force it onto the
    // list's first real entry in that case — VISIBLE and still changeable
    // before submit, never silently sent — rather than leave the dropdown
    // looking blank.
    if (!wsSelect.value) wsSelect.selectedIndex = 0;
    // Re-sync the JS variable to whatever's ACTUALLY selected so
    // payload.workspace never disagrees with what the dropdown visibly
    // shows.
    if (wsSelect.value !== workspace) {
      workspace = wsSelect.value;
      loadReposAndProviders(workspace);
    }
  }).catch(() => {
    // Leave the single option already showing the current workspace —
    // an honest fallback (a picker that can't switch is still correct
    // about what it's about to launch into) rather than a broken empty
    // dropdown.
  });

  form.addEventListener('submit', async (ev) => {
    ev.preventDefault();
    const repoId = repoSelect.value;
    const workingDir = workingDirInput.value.trim();
    // Workspace is the only mandatory field — a repo is
    // for the exception (a session scoped to one specific checkout), not
    // the default. Leaving both blank is valid; the launch route itself
    // defaults to a general working directory rather than refusing.

    const payload = {
      workspace,
      title: titleInput.value.trim(),
    };
    if (workingDir) payload.workingDir = workingDir;
    else if (repoId) payload.repoId = Number(repoId);
    // repoId empty ALSO means "the repo
    // list was empty in the first place" — only send noRepo when the
    // picker genuinely offered repos and "General" was still chosen, so
    // the backend's own smart-fallback (ApiRoutes.cpp) can tell that
    // apart from "nothing to choose from" and skip straight to home.
    else if (reposAvailable) payload.noRepo = true;
    if (worktreeCheckbox.checked) {
      payload.useWorktree = true;
      if (worktreeNameInput.value.trim()) payload.worktreeName = worktreeNameInput.value.trim();
    }
    if (origin) {
      payload.originKind = origin.kind;
      payload.originId = origin.id;
    }
    // A selected profile resolves model/permissionMode/
    // effort/endpoint (and any system-prompt append) server-side, the
    // same way orchestrator(action="launch", role=X) already does — the
    // raw picker fields below are mutually exclusive with `role` (the
    // launch route 400s if both arrive), so "Custom" (selectedRole '')
    // is the ONLY path that still forwards them, byte-identical to
    // before this task.
    if (selectedRole) {
      // An explicit policy · variant choice (selected_by
      // "explicit"); the profile-name fallback keeps the legacy alias.
      // fields the human edited away from the variant's own go
      // along as raw overrides (never for a gate-bearing policy).
      const fields = roleLaunchFields(selectedRole, pickedChoice(), picker);
      if (fields.permissionMode && permissionModeLockReason(effectiveLaunchHarness())) delete fields.permissionMode;
      Object.assign(payload, fields);
    } else {
      // providerPicker.js's own harnessSelect
      // already tracks endpointId (the server-side wiring reads it,
      // ApiRoutes.cpp) — this modal is the ONLY caller that
      // never forwarded it, so there was no way to actually launch against
      // a non-default endpoint (e.g. an Ollama endpoint) from the dashboard
      // at all, only by hand-crafting a POST.
      if (picker.endpointId) payload.endpointId = picker.endpointId;
      if (picker.model) payload.model = picker.model;
      if (picker.permissionMode && !permissionModeLockReason(effectiveLaunchHarness())) payload.permissionMode = picker.permissionMode;
      if (picker.effort) payload.effort = picker.effort;
    }
    if (permissionPromptsCheckbox.checked) payload.enablePermissionPrompts = true;
    // Only an explicit pick is sent; '' lets the server resolve profile > instance default.
    if (harnessCtl.read() && !harnessLocked) payload.harness = harnessCtl.read();
    payload.instructionMode = instructionModeSelect.value;
    if (launchContextInput.value.trim()) payload.launchContext = launchContextInput.value.trim();

    submitBtn.disabled = true;
    replace(message);
    let heldForWarnings = false;
    try {
      // providerPicker.js's "Team key (auto)" toggle is
      // only ever an INTENT flag (it never fetches, by its own design) —
      // this is where that intent becomes the real credentialId, resolved
      // (and lazily pool-assigned, first use) right before launch rather
      // than on every picker edit. Never reached for a role-based launch
      // (no endpointId in payload above, see the mutual-exclusion note).
      if (payload.endpointId && picker.useTeamKey) {
        const resolved = await api.post(`/api/endpoints/${encodeURIComponent(picker.endpointId)}/resolve-credential`, {});
        if (resolved.credentialId) payload.credentialId = resolved.credentialId;
      }
      const result = await api.post('/api/agent-sessions', payload);
      notify('Session launched.', { variant: 'success', id: 'session-launch' }); // UX-NOTICES
      const open = () => {
        close();
        ctx.navigate(`#/orchestrator/${encodeURIComponent(result.sessionId)}`);
      };
      // A launch that succeeded WITH warnings (e.g. a
      // Codex session outside a Kaarne-provisioned worktree) stays on screen
      // until the warnings are read; no warnings = open straight away.
      const panel = launchWarningPanel(result, open);
      if (panel) {
        replace(message, panel);
        heldForWarnings = true; // already launched: never submit a second session
        return;
      }
      open();
    } catch (e) {
      replace(message, notice('critical', friendlyMessage(e)));
    } finally {
      if (!heldForWarnings) submitBtn.disabled = false;
    }
  });
}
