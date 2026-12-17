// SPDX-License-Identifier: AGPL-3.0-or-later
// A real per-endpoint detail
// page with tabs, not button+modal, at #/settings/endpoints/:id. Tabs:
// Overview (the same fields endpoints.js's own inline edit form has —
// label/URL/protocols/capabilities/model/system prompt/token), Presets,
// Credential Pool, Access & Limits — the same three surfaces endpoints.js's
// endpointCard() used to open as modals, now real tab panels on this page
// instead. Reached via endpoints.js's card "Details" link (replacing the
// old "Edit"/"Presets"/"Pool"/"Limits" button row with a single link to
// here — endpoints.js keeps its own quick Test/Delete actions inline on the
// card; anything that needs more than one field lives here now).

import { api, friendlyMessage } from '../../api.js';
import { el, replace, notice, badge, fmtDateTime } from '../../dom.js';
import { EFFORT_LEVELS, PERMISSION_MODES } from '../providerPicker.js';
import { field, fieldError, routeFieldError } from '../../ui/form.js';
import { pageHeader, CARDS_V2_CLASSES } from '../../ui/page.js';
import { subPanel, sectionCard, formSection } from './subPanel.js'; // Header bar above, body under
import { confirm, toast } from '../../ui/dialog.js';
import { notify } from '../../ui/notices.js'; // UX-NOTICES
import { keepScroll } from '../../ui/scrollKeep.js'; // UX-NOTICES
import { unknownEndpointLabel } from '../../ui/endpointLabel.js';
import { protocolCheckboxes, kindControls, contextTokensPayload, probeOutcome, probeDetailNode, fmtTokens } from './endpointKinds.js';
import { tokenCountInput } from '../../ui/tokenCountInput.js';
import { TOKEN_HELP } from '../../lib/tokenCount.js';
// ---- the card's runtime summary + restart notice ------------------------------------
import { appliedSummary, appliedSummaryText, applyPlan, RESTART_NOTICE } from './runtimeKnobs.js';
// ---- end runtime summary ----------------------------------------------------------------------------------------------

const TABS = [
  { key: 'overview', label: 'Overview' },
  { key: 'presets', label: 'Presets' },
  { key: 'pool', label: 'Credential Pool' },
  { key: 'limits', label: 'Access & Limits' },
];

// ---- "Managed by model host" -----------------------------------------
//
// `p` is an endpoint row (GET /api/endpoints[/:id]): `managed`, `modelHost` {runnerId, server, label, revoked,
// stale, state, effectiveContextTokens, status}. `status` (the host's full servers[] entry: restarts, lastError…)
// is filled for admins only; the buttons are admin-only too (the routes are admin-only server-side).
// Pure view: the handlers and the in-flight/message state come from the caller.
const HOST_STATE_TONE = { ready: 'good', starting: 'warning', loading: 'warning', backoff: 'warning', failed: 'critical', stopped: 'neutral' };

// One label/value pair of the facts list: a <dt>/<dd> inside the shared `dl.kv` grid (label column + value
// column, style.css "key/value status rows"), so label and value never run together; `extra` (a badge) sits
// after the value inside the <dd>.
function factRow(label, value, extra) {
  return [el('dt', {}, label), el('dd', {}, el('span', { class: 'mono' }, value), extra ?? null)];
}

// ---- the card's runtime lines: "n knobs applied · m differ" and a link to Settings > Local models ------------
function runtimeFacts(p) {
  const summary = appliedSummary(p);
  return [
    el('dt', {}, 'Runtime'),
    el('dd', {},
      el('span', { class: 'mono mh-runtime-summary' }, appliedSummaryText(summary)),
      summary.differ ? badge('warning', 'differs from configured') : null,
      el('a', { class: 'mh-runtime-link', href: '#/settings/local-models' }, 'Runtime settings →')),
  ];
}
// ---- end runtime lines ---------------------------------------------------------------------------------------------------

// A titled box of this page is the kit's panel — the header bar above (chevron + title, the
// summary, the actions) and ONE titleless card of `body` under it. The header is the only collapse toggle (click, Enter, Space).
// `cls` goes on the section (the old card's own classes: the tests and the style sheet find the block by them); `bodyCls` on the body card.
function headed(key, title, { summary = null, actions = null, body, cls = '', bodyCls = '' }) {
  const section = subPanel({ key, title, summary, actions, body: sectionCard(bodyCls, ...(Array.isArray(body) ? body : [body]).filter((n) => n != null)) }).element;
  for (const c of cls.split(/\s+/).filter(Boolean)) section.classList.add(c);
  return section;
}

export function modelHostBlock(p, { isAdmin = false, busy = false, message = null, onApply, onRestart, onStop } = {}) {
  const host = p.managed ? p.modelHost : null;
  if (!p.managed || !host) {
    return headed('ep-model-host', 'Model host', {
      cls: 'ep-model-host ep-model-host-unmanaged',
      body: [
        el('p', { class: 'muted' }, 'This endpoint is not managed by a model host — kaarne does not start, stop or size its server.'),
        el('p', { class: 'field-help' }, 'To link it, run ', el('code', {}, 'kaarne model-host detect'), ' on the machine that runs the server.'),
      ],
    });
  }

  const status = host.status ?? null; // admins only
  const configured = p.contextTokens;
  const effective = host.effectiveContextTokens ?? status?.effectiveContextTokens ?? null;
  const state = host.state ?? (host.serverReported ? 'unknown' : null);
  const differs = configured != null && effective != null && configured !== effective;

  const noContext = configured == null;
  const unreachable = host.revoked === true;
  const applyWhy = unreachable
    ? 'The linked model host has been revoked — link another host first.'
    : (noContext ? 'This endpoint has no configured context to apply — set one on the Overview first.' : null);
  const stopWhy = unreachable ? 'The linked model host has been revoked — link another host first.' : null;
  function actionButton(label, handler, why, cls = 'btn btn-small') {
    const btn = el('button', { class: cls, type: 'button' }, label);
    const off = busy || Boolean(why);
    btn.disabled = off;
    if (why) btn.setAttribute('title', why);
    btn.addEventListener('click', () => { if (!btn.disabled) handler?.(); });
    return btn;
  }

  return headed('ep-model-host', `Managed by model host ${host.label ?? host.runnerId}`, {
    cls: 'ep-model-host',
    summary: el('span', { class: 'chip-row' },
      el('span', { class: 'chip' }, `server ${host.server}`),
      host.hostState ? el('span', { class: 'chip' }, `host ${host.hostState}`) : null),
    actions: el('span', { class: 'chip-row st-subpanel-actions' },
      state ? badge(HOST_STATE_TONE[state] ?? 'neutral', state) : badge('neutral', 'not reported yet')),
    body: [
    host.revoked ? notice('critical', 'This model host has been revoked — it will not receive commands.') : null,
    !host.revoked && host.stale ? notice('warning', `This model host is not reporting${host.lastSeenAt ? ` (last seen ${fmtDateTime(host.lastSeenAt)})` : ''} — what is shown may be out of date.`) : null,
    !host.serverReported && !host.revoked ? el('p', { class: 'field-help' }, `The host has not reported a server named "${host.server}" yet.`) : null,
    el('dl', { class: 'kv mh-facts' },
      ...factRow('Effective context', effective != null ? `${fmtTokens(effective)} tokens` : 'unknown',
        differs ? badge('warning', 'differs from configured') : null),
      ...factRow('Configured context', configured != null ? `${fmtTokens(configured)} tokens` : 'not set'),
      ...(status ? factRow('Restarts', String(status.restarts ?? 0)) : []),
      ...(status ? factRow('Last error', status.lastError ? String(status.lastError) : 'none') : []),
      // ---- runtime.applied summary + the link to the per-model settings screen ---------------------
      ...(status?.runtime ? runtimeFacts(p) : [])),
      // ---- end runtime.applied summary ---------------------------------------------------------------------------------------
    // ---- Apply restarts the server when a restart-forcing key (or the context) changed ------------
    isAdmin && applyPlan(p).restart ? notice('warning', el('strong', {}, 'Applying will restart the server. '), RESTART_NOTICE.replace(/^Applying this will restart the server: /, '')) : null,
    // ---- end Apply restart notice ---------------------------------------------------------------------------------------
    message ? notice(message.tone, message.text) : null,
    isAdmin
      ? el('div', { class: 'actions mh-actions' },
          actionButton('Apply context', onApply, applyWhy, 'btn btn-small btn-primary'),
          actionButton('Restart', onRestart, applyWhy),
          actionButton('Stop', onStop, stopWhy, 'btn btn-small btn-danger'))
      : null],
  });
}

export async function render(container, ctx) {
  const endpointId = ctx.params[0];
  const isAdmin = !!ctx.state?.me?.isAdmin;
  const ask = ctx.confirm ?? confirm; // ctx.confirm: the tests' seam for the Stop / Restart confirmation

  // No GET /api/endpoints/:id route exists (ApiRoutes.cpp only has PATCH
  // and DELETE at that path) — the same list route every other endpoint
  // surface uses, filtered client-side to this one row, same as
  // endpoints.js's own keyedList already does implicitly.
  let endpoints;
  let principals;
  try {
    [endpoints, principals] = await Promise.all([
      api.get('/api/endpoints'),
      api.get('/api/principals'),
    ]);
  } catch (e) {
    replace(container, notice('critical', friendlyMessage(e)));
    return;
  }
  const p = endpoints.find((e) => String(e.endpointId) === String(endpointId));
  if (!p) {
    replace(container, notice('warning', `No endpoint found (${unknownEndpointLabel(endpointId)}) — it may have been deleted.`));
    return;
  }

  function principalLabel(principalId) {
    return principals.find((pr) => pr.principalId === principalId)?.slug ?? `#${principalId}`;
  }

  const tabPanel = el('div', {});
  let activeTab = 'overview';

  // ---- The "Managed by model host" block (Overview). It redraws on its own (an action must not
  // reset a half-edited form below it), re-reading GET /api/endpoints/:id after every action.
  //
  // Routes (the control channel API): Apply = POST /api/endpoints/:id/apply-context;
  // Stop = POST /api/runners/:modelHostRunnerId/commands {kind:'model_stop', payload:{server}}. There is NO
  // dedicated restart route, so Restart composes the two documented ones: model_stop, then apply-context. The
  // host claims commands oldest-first, so the stop is processed before the apply, whose per-entry restart
  // (model_apply merges the endpoint's configured context onto the entry and restarts that server) brings the
  // server back up; if the stop is refused nothing is applied. Apply alone needs no stop first.
  const mhHost = el('div', { class: 'ep-model-host-host' });
  let mhBusy = false;
  let mhMessage = null;
  function drawModelHost() {
    replace(mhHost, modelHostBlock(p, {
      isAdmin, busy: mhBusy, message: mhMessage,
      onApply: () => runHostAction('Apply context queued — the host applies it on its next poll.', applyContext),
      onRestart: () => confirmThen('Restart', runHostAction.bind(null, 'Restart queued — the host stops the server, then starts it with the configured context.', async () => { await stopServer(); await applyContext(); })),
      onStop: () => confirmThen('Stop', runHostAction.bind(null, 'Stop queued — the host stops this server.', stopServer)),
    }));
  }
  function applyContext() {
    return api.post(`/api/endpoints/${encodeURIComponent(p.endpointId)}/apply-context`, {});
  }
  function stopServer() {
    return api.post(`/api/runners/${encodeURIComponent(p.modelHost?.runnerId ?? p.modelHostRunnerId)}/commands`,
      { kind: 'model_stop', payload: { server: p.modelHost?.server ?? p.modelHostServer } });
  }
  async function confirmThen(label, go) {
    const ok = await ask({
      title: `${label} server "${p.modelHost?.server ?? p.modelHostServer}"?`,
      body: label === 'Stop'
        ? 'Sessions using this endpoint lose their model until it is applied or restarted again.'
        : 'The server is stopped and started again with the configured context; running sessions on it are interrupted.',
      confirmLabel: label, danger: true,
    });
    if (ok) await go();
  }
  async function runHostAction(queuedText, action) {
    mhBusy = true; mhMessage = null; drawModelHost();
    try {
      await action();
      mhMessage = { tone: 'good', text: queuedText };
    } catch (e) {
      mhMessage = { tone: 'critical', text: friendlyMessage(e) };
    }
    // The command is only queued; re-read the row so the block shows whatever the host has reported since.
    try {
      const fresh = await api.get(`/api/endpoints/${encodeURIComponent(p.endpointId)}`);
      for (const key of ['managed', 'modelHostRunnerId', 'modelHostServer', 'modelHost']) p[key] = fresh[key];
    } catch (e) {
      mhMessage = { tone: 'warning', text: `${mhMessage?.text ?? ''} Could not refresh: ${friendlyMessage(e)}`.trim() };
    }
    mhBusy = false; drawModelHost();
  }

  function tabButton(t) {
    const btn = el('button', {
      class: 'btn btn-small' + (t.key === activeTab ? ' btn-primary' : ''),
      type: 'button',
      'aria-pressed': t.key === activeTab ? 'true' : 'false',
    }, t.label);
    btn.addEventListener('click', () => { activeTab = t.key; drawTabs(); drawPanel(); });
    return btn;
  }

  // The tabs are a strip (toolbar family, V2-BASE rule 9) on the page, not a row of cards;
  // the buttons keep their frame, the pressed one is the primary.
  const tabsHost = el('div', { class: 'chip-row ep-tabs ui-filter-row', role: 'group', 'aria-label': 'Endpoint sections' });
  function drawTabs() { replace(tabsHost, TABS.map(tabButton)); }

  function drawPanel() {
    if (activeTab === 'overview') return drawOverview();
    if (activeTab === 'presets') return drawPresets();
    if (activeTab === 'pool') return drawPool();
    if (activeTab === 'limits') return drawLimits();
  }

  // ---- Overview: label/URL/protocols/capabilities/model/system prompt/token

  function drawOverview() {
    const labelInput = el('input', { type: 'text', value: p.label });
    const endpointInput = el('input', { type: 'text', value: p.baseUrl || '' });
    const editProtocols = protocolCheckboxes(p.protocols ?? []);
    const editKind = kindControls({ serverKind: p.serverKind, contextTokens: p.contextTokens });
    const canAgentCheck = el('input', { type: 'checkbox', checked: !!p.canAgent });
    const canRawCheck = el('input', { type: 'checkbox', checked: !!p.canRaw });
    const dimensionsInput = el('input', {
      type: 'number', min: '0', placeholder: 'only for an embeddings-capable endpoint',
      value: p.dimensions != null ? String(p.dimensions) : '',
    });
    // 25M / 1B shorthand; the payload stays the integer (or null for no limit).
    const budget = tokenCountInput({
      label: 'Daily token budget (blank = no limit)', value: p.dailyTokenBudget, min: 1, allowBlank: true,
      blankText: 'no limit', dataKey: 'dailyTokenBudget', ariaLabel: 'Daily token budget (tokens)', help: TOKEN_HELP,
    });
    const modelInput = el('input', { type: 'text', value: p.defaultModel || '' });
    const systemPromptInput = el('textarea', {
      rows: '4', placeholder: 'Leave blank to use the harness\'s own default system prompt.', value: p.systemPrompt || '',
    });
    const allowRemoteCheck = el('input', { type: 'checkbox', checked: !!p.allowRemote });
    const tokenInput = el('input', {
      type: 'password', autocomplete: 'off', placeholder: p.tokenSet ? '(unchanged — leave blank)' : 'no token set',
    });
    const clearTokenCheck = el('input', { type: 'checkbox' });
    const labelFieldNode = field('Label', labelInput);
    const message = el('div', {});

    const healthBadgeNode = p.lastProbeOk == null ? badge('neutral', 'not tested yet') : (p.lastProbeOk ? badge('good', 'connected') : badge('critical', 'failed'));
    const testBtn = el('button', { class: 'btn btn-small', type: 'button' }, 'Test connection');
    testBtn.addEventListener('click', async () => {
      testBtn.disabled = true;
      testBtn.textContent = 'Testing…';
      try {
        const result = await api.post(`/api/endpoints/${encodeURIComponent(p.endpointId)}/probe`);
        Object.assign(p, probeOutcome(result));
        drawOverview();
      } catch (e) {
        replace(message, notice('critical', friendlyMessage(e)));
        testBtn.disabled = false;
        testBtn.textContent = 'Test connection';
      }
    });

    const probeBox = probeDetailNode(p);
    if (probeBox) probeBox.className += ' inset'; // the probe box is the card's one quiet inset (R5)
    // The below-threshold context notice, on a managed endpoint, links to the Apply button below.
    if (probeBox && isAdmin && p.managed && p.lastProbeDetail?.contextBelowThreshold) {
      const link = el('button', { class: 'btn btn-small ep-apply-link', type: 'button' }, 'Apply the configured context via the model host ↓');
      link.addEventListener('click', () => mhHost.scrollIntoView?.({ block: 'start' }));
      probeBox.append(link);
    }
    // The Overview is ONE leaf card; its fields sit on a two-column grid (.st-grid), the
    // long ones (protocols, system prompt) across both columns.
    // The header bar carries Test connection, the health badge and Save (the <form> wraps the whole section, so Save still
    // submits it); the body is the one titleless card of fields.
    const { form: formNode } = formSection({
      key: 'ep-overview', title: 'Overview', formClass: 'ep-overview', novalidate: false,
      save: el('span', { class: 'chip-row st-subpanel-actions' }, testBtn, healthBadgeNode, el('button', { class: 'btn btn-primary', type: 'submit' }, 'Save')),
      children: [
      probeBox,
      el('div', { class: 'st-grid' },
        labelFieldNode,
        field('Endpoint URL', endpointInput),
        ...editKind.nodes,
        field('Default model', modelInput),
        field('Embedding dimensions (only if this endpoint serves the embeddings role)', dimensionsInput),
        budget.node,
        el('div', { class: 'field st-span' }, el('span', {}, 'Protocols this endpoint speaks'), ...editProtocols.nodes),
        el('div', { class: 'form-row st-span' },
          el('label', { class: 'check' }, canAgentCheck, 'Agent (a harness can drive sessions against it)'),
          el('label', { class: 'check' }, canRawCheck, 'Raw (direct model access for embeddings/distill/compose)'),
          el('label', { class: 'check' }, allowRemoteCheck, 'Allow a non-loopback endpoint')),
        el('div', { class: 'st-span' },
          field('System prompt override (advanced — replaces the default entirely, only ever for local models)', systemPromptInput)),
        field('New token', tokenInput),
        p.tokenSet ? el('label', { class: 'check st-check' }, clearTokenCheck, 'Clear the stored token') : null),
      message],
    });

    formNode.addEventListener('submit', async (ev) => {
      ev.preventDefault();
      fieldError(labelFieldNode, null);
      const label = labelInput.value.trim();
      if (!label) {
        const err = 'An endpoint needs a label.';
        fieldError(labelFieldNode, err);
        replace(message, notice('critical', err));
        return;
      }
      const context = contextTokensPayload(editKind.contextInput.value, p.contextTokens);
      if (!context.ok) {
        replace(message, notice('critical', context.error));
        return;
      }
      const dailyBudget = budget.read();
      if (!dailyBudget.ok) {
        replace(message, notice('critical', `Daily token budget: ${dailyBudget.message}`));
        return;
      }
      const body = {
        label,
        serverKind: editKind.kind(),
        protocols: editProtocols.value(),
        canAgent: canAgentCheck.checked,
        canRaw: canRawCheck.checked,
        defaultModel: modelInput.value.trim(),
        systemPrompt: systemPromptInput.value.trim(),
        baseUrl: endpointInput.value.trim(),
        allowRemote: allowRemoteCheck.checked,
      };
      if (context.value !== undefined) body.contextTokens = context.value;
      body.dailyTokenBudget = dailyBudget.value;
      const dimensionsRaw = dimensionsInput.value.trim();
      if (dimensionsRaw !== '') body.dimensions = Number(dimensionsRaw);
      if (clearTokenCheck.checked) body.clearToken = true;
      else if (tokenInput.value) body.token = tokenInput.value;
      try {
        const updated = await api.patch(`/api/endpoints/${encodeURIComponent(p.endpointId)}`, body);
        Object.assign(p, updated);
        replace(message, notice('good', 'Saved.'));
        notify('Saved.', { variant: 'success', id: 'settings-save' }); // UX-NOTICES
      } catch (e) {
        if (!routeFieldError(e, { bad_request: labelFieldNode, label_taken: labelFieldNode })) { // label_taken: v117
          replace(message, notice('critical', friendlyMessage(e)));
        }
      }
    });
    drawModelHost();
    replace(tabPanel, mhHost, formNode);
  }

  // ---- Presets --------------------------------------------------------------

  function drawPresets() {
    function presetRow(preset) {
      const del = el('button', { class: 'btn btn-small btn-danger', type: 'button' }, 'Remove');
      del.addEventListener('click', async () => {
        const ok = await confirm({ title: `Remove preset "${preset.label}"?`, confirmLabel: 'Remove' });
        if (!ok) return;
        try {
          await api.del(`/api/endpoints/${encodeURIComponent(p.endpointId)}/presets/${encodeURIComponent(preset.presetId)}`);
          p.presets = (p.presets ?? []).filter((x) => x.presetId !== preset.presetId);
          drawPresets();
          toast(`Preset "${preset.label}" removed.`, { kind: 'good' });
        } catch (e) {
          replace(message, notice('critical', friendlyMessage(e)));
          toast(`Could not remove "${preset.label}".`, { kind: 'critical' });
        }
      });
      return el('tr', {},
        el('td', {}, preset.label),
        el('td', {}, [preset.model, preset.effort, preset.permissionMode].filter(Boolean).join(' · ') || '—'),
        el('td', {}, el('span', { class: 'field-help' }, `#${preset.authorId ?? '—'} · ${fmtDateTime(preset.updatedAt)}`)),
        el('td', { class: 'actions' }, del));
    }

    const presets = p.presets ?? [];
    const listContainer = presets.length
      ? el('table', {},
          el('thead', {}, el('tr', {}, el('th', {}, 'Label'), el('th', {}, 'Fields'), el('th', {}, 'Added'), el('th', {}, ''))),
          el('tbody', {}, presets.map(presetRow)))
      : el('p', { class: 'muted' }, 'No presets yet — try "Opus - thorough" or "Sonnet - fast".');

    const labelInput = el('input', { type: 'text', placeholder: 'Opus - thorough' });
    const presetModelInput = el('input', { type: 'text', placeholder: p.defaultModel || 'model' });
    const presetEffortSelect = el('select', {},
      el('option', { value: '' }, 'Default effort'),
      EFFORT_LEVELS.map((lvl) => el('option', { value: lvl }, lvl[0].toUpperCase() + lvl.slice(1))));
    const presetPermissionSelect = el('select', {},
      el('option', { value: '' }, "CLI's own default"),
      PERMISSION_MODES.map((mode) => el('option', { value: mode }, mode)));
    const message = el('div', {});

    const addForm = el('form', {},
      el('div', { class: 'form-row' },
        el('label', { class: 'field' }, el('span', {}, 'Label'), labelInput),
        el('label', { class: 'field' }, el('span', {}, 'Model'), presetModelInput)),
      el('div', { class: 'form-row' },
        el('label', { class: 'field' }, el('span', {}, 'Effort'), presetEffortSelect),
        el('label', { class: 'field' }, el('span', {}, 'Permission mode'), presetPermissionSelect)),
      message,
      el('button', { class: 'btn btn-small btn-primary', type: 'submit' }, 'Add preset'));

    addForm.addEventListener('submit', async (ev) => {
      ev.preventDefault();
      replace(message);
      try {
        const created = await api.post(`/api/endpoints/${encodeURIComponent(p.endpointId)}/presets`, {
          label: labelInput.value.trim(),
          model: presetModelInput.value.trim(),
          effort: presetEffortSelect.value,
          permissionMode: presetPermissionSelect.value,
        });
        p.presets = [...(p.presets ?? []), created];
        notify('Preset added.', { variant: 'success' }); // UX-NOTICES
        drawPresets();
      } catch (e) {
        replace(message, notice('critical', friendlyMessage(e)));
      }
    });

    replace(tabPanel, headed('ep-presets', 'Presets', { bodyCls: 'ep-presets', body: [listContainer, el('h4', {}, 'Add a preset'), addForm] }));
  }

  // ---- Credential Pool --------------------------------------------------------

  // UX-NOTICES: every save / revoke here redraws the panel through a 'Loading…' step; the page keeps its scroll position.
  function drawPool() { return keepScroll(drawPoolBody); }
  async function drawPoolBody() {
    replace(tabPanel, el('p', { class: 'muted' }, 'Loading…'));
    let credentials;
    let assignments;
    try {
      [credentials, assignments] = await Promise.all([
        api.get(`/api/endpoints/${encodeURIComponent(p.endpointId)}/credentials`),
        api.get(`/api/endpoints/${encodeURIComponent(p.endpointId)}/pool-assignments`),
      ]);
    } catch (e) {
      replace(tabPanel, notice('critical', friendlyMessage(e)));
      return;
    }
    if (activeTab !== 'pool') return;

    const poolable = credentials.filter((c) => c.storageKind === 'server_held');

    function memberRow(c) {
      const poolInput = el('input', { type: 'text', value: c.credentialPoolId || '', placeholder: 'not pooled', 'aria-label': `Pool for ${c.label}` });
      const saveBtn = el('button', { class: 'btn btn-small', type: 'button' }, 'Save');
      const rowMessage = el('span', {});
      poolInput.addEventListener('input', () => replace(rowMessage));
      saveBtn.addEventListener('click', async () => {
        saveBtn.disabled = true;
        try {
          await api.patch(`/api/credentials/${encodeURIComponent(c.credentialId)}`, { credentialPoolId: poolInput.value.trim() });
          replace(rowMessage, notice('good', 'Saved.'));
          notify('Saved.', { variant: 'success', id: 'settings-save' }); // UX-NOTICES
        } catch (e) {
          replace(rowMessage, notice('critical', friendlyMessage(e)));
        } finally {
          saveBtn.disabled = false;
        }
      });
      return el('tr', {}, el('td', {}, c.label), el('td', {}, poolInput), el('td', {}, saveBtn, rowMessage));
    }

    function assignmentRow(a) {
      const credentialSelect = el('select', { 'aria-label': `Assigned key for ${principalLabel(a.principalId)}` }, poolable.map((c) => el('option', { value: c.credentialId }, c.label)));
      credentialSelect.value = a.credentialId;
      const saveBtn = el('button', { class: 'btn btn-small', type: 'button' }, 'Reassign');
      const revokeBtn = el('button', { class: 'btn btn-small btn-danger', type: 'button' }, 'Revoke');
      const rowMessage = el('span', {});
      saveBtn.addEventListener('click', async () => {
        saveBtn.disabled = true;
        try {
          await api.put(`/api/endpoints/${encodeURIComponent(p.endpointId)}/pool-assignments/${a.principalId}`, { credentialId: credentialSelect.value });
          replace(rowMessage, notice('good', 'Saved.'));
          notify('Saved.', { variant: 'success', id: 'settings-save' }); // UX-NOTICES
        } catch (e) {
          replace(rowMessage, notice('critical', friendlyMessage(e)));
        } finally {
          saveBtn.disabled = false;
        }
      });
      revokeBtn.addEventListener('click', async () => {
        const ok = await confirm({
          title: `Revoke ${principalLabel(a.principalId)}'s standing assignment?`,
          body: "They'll be freshly (re-)assigned on next use.",
          confirmLabel: 'Revoke',
        });
        if (!ok) return;
        try {
          await api.del(`/api/endpoints/${encodeURIComponent(p.endpointId)}/pool-assignments/${a.principalId}`);
          drawPool();
          toast(`Assignment for ${principalLabel(a.principalId)} revoked.`, { kind: 'good' });
        } catch (e) {
          replace(rowMessage, notice('critical', friendlyMessage(e)));
          toast('Could not revoke the assignment.', { kind: 'critical' });
        }
      });
      return el('tr', {}, el('td', {}, principalLabel(a.principalId)), el('td', {}, credentialSelect), el('td', {}, saveBtn, revokeBtn, rowMessage));
    }

    const addLabelInput = el('input', { type: 'text', placeholder: 'Team key C' });
    const addPoolInput = el('input', { type: 'text', placeholder: 'pool-anthropic' });
    const addSecretInput = el('input', { type: 'password', autocomplete: 'off', placeholder: 'secret' });
    const addMessage = el('div', {});
    const addForm = el('form', {},
      el('div', { class: 'form-row' },
        el('label', { class: 'field' }, el('span', {}, 'Label'), addLabelInput),
        el('label', { class: 'field' }, el('span', {}, 'Pool'), addPoolInput)),
      el('label', { class: 'field' }, el('span', {}, 'Secret'), addSecretInput),
      addMessage,
      el('button', { class: 'btn btn-small btn-primary', type: 'submit' }, 'Add key to pool'));
    addForm.addEventListener('submit', async (ev) => {
      ev.preventDefault();
      replace(addMessage);
      try {
        await api.post(`/api/endpoints/${encodeURIComponent(p.endpointId)}/credentials`, {
          storageKind: 'server_held', label: addLabelInput.value.trim(), credentialPoolId: addPoolInput.value.trim(), secret: addSecretInput.value,
        });
        notify('Server-held key added.', { variant: 'success' }); // UX-NOTICES
        drawPool();
      } catch (e) {
        replace(addMessage, notice('critical', friendlyMessage(e)));
      }
    });

    replace(tabPanel, headed('ep-pool', 'Credential Pool', { bodyCls: 'ep-pool', body: [
      el('h4', {}, 'Server-held keys'),
      poolable.length
        ? el('table', {}, el('thead', {}, el('tr', {}, el('th', {}, 'Label'), el('th', {}, 'Pool'), el('th', {}, ''))), el('tbody', {}, poolable.map(memberRow)))
        : el('p', { class: 'muted' }, 'No server-held keys yet — add one below.'),
      addForm,
      el('h4', {}, 'Standing assignments'),
      assignments.length
        ? el('table', {}, el('thead', {}, el('tr', {}, el('th', {}, 'Principal'), el('th', {}, 'Assigned key'), el('th', {}, ''))), el('tbody', {}, assignments.map(assignmentRow)))
        : el('p', { class: 'muted' }, 'No one has used a pooled key here yet — the first BYOK use auto-assigns one.')] }));
  }

  // ---- Access & Limits --------------------------------------------------------

  function drawLimits() { return keepScroll(drawLimitsBody); }
  async function drawLimitsBody() {
    replace(tabPanel, el('p', { class: 'muted' }, 'Loading…'));
    let grants;
    try {
      grants = await api.get(`/api/endpoints/${encodeURIComponent(p.endpointId)}/grants`);
    } catch (e) {
      replace(tabPanel, notice('critical', friendlyMessage(e)));
      return;
    }
    if (activeTab !== 'limits') return;

    const presetModels = [...new Set((p.presets ?? []).map((preset) => preset.model).filter(Boolean))];

    function grantRow(g) {
      const del = el('button', { class: 'btn btn-small btn-danger', type: 'button' }, 'Remove');
      del.addEventListener('click', async () => {
        const ok = await confirm({
          title: `Lift the restriction on ${principalLabel(g.principalId)}?`,
          body: 'They become unrestricted under BYOK on this endpoint.',
          confirmLabel: 'Lift restriction',
        });
        if (!ok) return;
        try {
          await api.del(`/api/endpoints/${encodeURIComponent(p.endpointId)}/grants/${g.principalId}`);
          drawLimits();
          toast(`Restriction on ${principalLabel(g.principalId)} lifted.`, { kind: 'good' });
        } catch (e) {
          replace(message, notice('critical', friendlyMessage(e)));
          toast('Could not lift the restriction.', { kind: 'critical' });
        }
      });
      return el('tr', {}, el('td', {}, principalLabel(g.principalId)), el('td', {}, g.allowedModels.join(', ')), el('td', { class: 'actions' }, del));
    }

    const principals2 = principals; // captured for the picker below
    const principalSelect = el('select', {}, principals2.map((pr) => el('option', { value: pr.principalId }, pr.slug)));
    const modelChecks = presetModels.map((model) => {
      const input = el('input', { type: 'checkbox', value: model });
      return { model, input, node: el('label', { class: 'check' }, input, model) };
    });
    const extraModelsInput = el('input', { type: 'text', placeholder: 'other-model-id, comma-separated' });
    const message = el('div', {});
    const addForm = el('form', {},
      el('label', { class: 'field' }, el('span', {}, 'Principal'), principalSelect),
      modelChecks.length
        ? el('div', { class: 'field' }, el('span', {}, 'Allowed models (from this endpoint\'s presets)'), ...modelChecks.map((m) => m.node))
        : null,
      el('label', { class: 'field' }, el('span', {}, 'Additional allowed models'), extraModelsInput),
      message,
      el('button', { class: 'btn btn-small btn-primary', type: 'submit' }, 'Set restriction'));
    addForm.addEventListener('submit', async (ev) => {
      ev.preventDefault();
      replace(message);
      const allowedModels = [
        ...modelChecks.filter((m) => m.input.checked).map((m) => m.model),
        ...extraModelsInput.value.split(',').map((s) => s.trim()).filter(Boolean),
      ];
      if (!allowedModels.length) {
        replace(message, notice('critical', 'Choose at least one allowed model — an empty restriction has no effect (use Remove instead).'));
        return;
      }
      try {
        await api.put(`/api/endpoints/${encodeURIComponent(p.endpointId)}/grants`, { principalId: Number(principalSelect.value), allowedModels });
        notify('Restriction saved.', { variant: 'success' }); // UX-NOTICES
        drawLimits();
      } catch (e) {
        replace(message, notice('critical', friendlyMessage(e)));
      }
    });

    replace(tabPanel, headed('ep-limits', 'Access & Limits', {
      bodyCls: 'ep-limits',
      summary: 'BYOK-only — a principal\'s own subscription login is never restricted this way. No row here means unrestricted.',
      body: [
      grants.length
        ? el('table', {}, el('thead', {}, el('tr', {}, el('th', {}, 'Principal'), el('th', {}, 'Allowed models'), el('th', {}, ''))), el('tbody', {}, grants.map(grantRow)))
        : el('p', { class: 'muted' }, 'No restrictions set — every principal is unrestricted under BYOK here.'),
      addForm],
    }));
  }

  drawTabs();
  drawPanel();

  // The page is on the card ladder without a panel host (the contract for a
  // view not on panelPage: CARDS_V2_CLASSES on its own root) — the page header, the tab strip (toolbar family,
  // rule 9: a strip on the page, its buttons keep their frame) and the active tab's ONE leaf card. One tab is
  // shown at a time, so an L1 panel around it would only repeat the tab's name. Same forms, same requests.
  replace(container,
    el('div', { class: `ui-panel-page ${CARDS_V2_CLASSES} st-page ep-page` },
      pageHeader(ctx, {
        title: p.label,
        sub: p.baseUrl || '(ambient — no override)',
        crumbs: [{ label: 'Settings', href: '#/settings' }, { label: 'Endpoints', href: '#/settings/endpoints' }, { label: p.label }],
      }),
      tabsHost,
      tabPanel));
}
