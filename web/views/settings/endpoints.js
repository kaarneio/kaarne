// SPDX-License-Identifier: AGPL-3.0-or-later
// The Endpoints panel of Settings. Endpoints are INSTANCE-level —
// fetched once regardless of which workspace is open. The
// endpointCard()/createCard() shape and the Test/Edit/Delete/Presets/Pool/Limits
// actions are here. Presets/Credential Pool/Access & Limits open as modals
// here; the per-endpoint detail page (endpointDetail.js) has them as tabs.
//
// Exports renderEndpoints(container, ctx, { onChange, onSummary, endpoints,
// ownNewButton }) rather than owning its own top-level route — settings/index.js
// mounts this as the Endpoints panel of its panelPage.
// `onChange(endpoints)` fires after every create/delete so the caller (whose
// role-default/agent-profile pickers also need the current endpoint list) can
// keep its own copy in sync without a second fetch. `onSummary({count,
// failing})` fires after every change a card can show (first draw, probe,
// edit, create, delete) so the panel's badge follows. `endpoints` is a list the
// page already fetched (no second GET; the page's array is then the one the
// cards edit in place). The list draws its own "+ New endpoint" button above
// itself unless `ownNewButton: false` (the page has one in the panel header and
// calls the returned `openCreate()`).
//
// Each endpoint is a kit stateCard (the dot, the edge and data-state follow the
// last probe: done / failed / idle) inside the in-place editableCard:
// Edit swaps the same node for the form, a save patches from the echoed row.

import { api, friendlyMessage } from '../../api.js';
import { el, replace, notice, openModal, fmtDateTime, fmtAgo } from '../../dom.js';
import { EFFORT_LEVELS, PERMISSION_MODES } from '../providerPicker.js';
import { form, field, createCard, editableCard, fieldError, routeFieldError } from '../../ui/form.js';
import { tokenCountInput } from '../../ui/tokenCountInput.js';
import { TOKEN_HELP } from '../../lib/tokenCount.js';
import { keyedList } from '../../ui/list.js';
import { stateCard } from '../../ui/card.js';
import { chip } from '../../ui/chips.js';
import { confirm, toast } from '../../ui/dialog.js';
import { notify } from '../../ui/notices.js'; // UX-NOTICES
import {
  ENDPOINT_PRESETS, protocolCheckboxes, kindControls, contextTokensPayload, probeOutcome, probeDetailNode, serverKindLabel, fmtTokens,
} from './endpointKinds.js';

// The card's state follows the last probe: ok -> done, failed -> failed, never
// tested -> idle. Pure, so the page and its test read the same rule.
export function endpointState(p) {
  if (p.lastProbeOk == null) return 'idle';
  return p.lastProbeOk ? 'done' : 'failed';
}

// {count, failing}: how many endpoints, and how many whose LAST probe failed
// (an endpoint never tested is not failing).
export function endpointsSummary(endpoints) {
  return { count: endpoints.length, failing: endpoints.filter((p) => p.lastProbeOk === false).length };
}

// The one badge that says what a card means for a launch.
//   local  — an ollama / llama_server kind (the kind chip names which; this says "on this machine's own server")
//   api    — any other endpoint with a non-empty base URL: a hosted override, launches on it get
//            ANTHROPIC_BASE_URL and bill that endpoint's credential
//   ambient — no base URL: no override, sessions inherit the machine's own login
// Pure, so the card and its test read the same rule. The words are the signal, the amber fill only helps.
export function endpointBadge(p) {
  const baseUrl = (p.baseUrl ?? '').trim();
  if (p.serverKind === 'ollama' || p.serverKind === 'llama_server' || (p.metered === false && baseUrl)) {
    return {
      kind: 'local', label: 'Local',
      title: baseUrl
        ? `A local model server at ${baseUrl} — launches on this endpoint talk to it directly.`
        : 'A local model server — launches on this endpoint talk to it directly.',
    };
  }
  if (baseUrl) {
    return { kind: 'api', label: 'API', title: `Launches on this endpoint send requests to ${baseUrl} with this endpoint's credential.` };
  }
  return { kind: 'ambient', label: 'Ambient', title: "No override — sessions use the machine's own login." };
}

export function endpointBudget(p) {
  if (p.dailyTokenBudget == null) return null;
  const spent = (p.spendToday?.inputTokens ?? 0) + (p.spendToday?.outputTokens ?? 0);
  const short = (n) => n >= 1000000 ? `${Number((n / 1000000).toFixed(1))}M` : (n >= 1000 ? `${Number((n / 1000).toFixed(1))}K` : String(n));
  return { text: `today: ${short(spent)} / ${short(p.dailyTokenBudget)} tokens`, warning: spent >= p.dailyTokenBudget * 0.8 };
}

export async function renderEndpoints(container, ctx, { onChange, onSummary, endpoints: preloaded = null, ownNewButton = true } = {}) {
  const message = el('div', {});
  let endpoints;
  let principals;
  try {
    [endpoints, principals] = await Promise.all([
      preloaded ?? api.get('/api/endpoints'),
      api.get('/api/principals'),
    ]);
  } catch (e) {
    replace(container, notice('critical', friendlyMessage(e)));
    return { endpoints: [] };
  }

  function principalLabel(principalId) {
    return principals.find((p) => p.principalId === principalId)?.slug ?? `#${principalId}`;
  }
  function notifyChange() { onChange?.(endpoints); }

  function notifySummary() { onSummary?.(endpointsSummary(endpoints)); }

  // The probe result as a chip next to the state dot: the dot and the edge are the
  // state, the chip says it in words (state is never colour alone).
  function probeChip(p) {
    if (p.lastProbeOk == null) return chip('not tested yet', { tone: 'neutral' });
    return p.lastProbeOk ? chip('connected', { tone: 'good' }) : chip('probe failed', { tone: 'critical' });
  }
  // An endpoint served by a Kaarne model host says so on its card.
  function managedChip(p) {
    if (!p.managed) return null;
    return el('span', { class: 'chip ep-managed-chip', title: `Server "${p.modelHostServer ?? ''}" on model host ${p.modelHost?.label ?? p.modelHostRunnerId ?? ''}` }, `Managed by ${p.modelHost?.label ?? 'a model host'}`);
  }
  // ... and, where the below-threshold context notice is shown, links to the endpoint page whose
  // model-host block holds Apply (this card has no admin buttons of its own).
  function applyLink(p) {
    if (!p.managed || !p.lastProbeDetail?.contextBelowThreshold) return null;
    return el('a', { class: 'btn btn-small ep-apply-link', href: `#/settings/endpoints/${encodeURIComponent(p.endpointId)}`, title: 'Open the endpoint page: its model-host block applies the configured context' }, 'Apply context →');
  }
  function probeResultNode(p) {
    if (!p.lastProbeMessage) return null;
    return probeDetailNode(p, { compact: true });
  }
  // The line under the base URL: default model, protocols, context, token, and
  // when the endpoint was last probed.
  function endpointFoot(p) {
    const protocols = (p.protocols ?? []).length ? p.protocols.join(', ') : 'no protocols set';
    return [
      p.defaultModel || 'no default model',
      protocols,
      p.contextTokens != null ? `context ${fmtTokens(p.contextTokens)} tokens` : null,
      endpointBudget(p)?.text,
      p.tokenSet ? 'token set' : 'no token set',
      p.allowRemote ? 'remote allowed' : null,
      p.lastProbeAt ? `probed ${fmtAgo(p.lastProbeAt)}` : null,
    ].filter(Boolean).join(' · ');
  }
  function accessBadge(p) {
    const b = endpointBadge(p);
    return el('span', { class: `chip ep-badge ep-badge-${b.kind}`, title: b.title }, b.label);
  }
  function endpointStateCard(p) {
    return stateCard({
      state: endpointState(p),
      // An <h2> as the title keeps the endpoint's name a heading, as on the old card. Its reset is the
      // class rule .ep-title (style.css; no inline style — CSP).
      title: el('h2', { class: 'ep-title' }, p.label),
      chips: [
        accessBadge(p),
        el('span', { class: 'chip endpoint-kind-chip' }, serverKindLabel(p.serverKind)),
        p.canAgent ? chip('agent sessions', { tone: 'info', dot: false }) : null,
        p.canRaw ? chip('raw', { tone: 'neutral', dot: false }) : null,
        probeChip(p),
        managedChip(p),
        endpointBudget(p)?.warning ? chip('daily budget ≥ 80%', { tone: 'warning' }) : null,
      ],
      line: p.baseUrl || '(ambient — no override)',
      foot: endpointFoot(p),
    });
  }

  function testButton(p) {
    const btn = el('button', { class: 'btn btn-small', type: 'button' }, 'Test connection');
    btn.addEventListener('click', async () => {
      btn.disabled = true;
      btn.textContent = 'Testing…';
      try {
        const result = await api.post(`/api/endpoints/${encodeURIComponent(p.endpointId)}/probe`);
        Object.assign(p, probeOutcome(result));
        endpointList.upsert(p);
        notifySummary();
      } catch (e) {
        replace(message, notice('critical', friendlyMessage(e)));
        btn.disabled = false;
        btn.textContent = 'Test connection';
      }
    });
    return btn;
  }

  function deleteButton(p) {
    const btn = el('button', { class: 'btn btn-small btn-danger', type: 'button' }, 'Delete');
    btn.addEventListener('click', async () => {
      const ok = await confirm({
        title: `Delete endpoint "${p.label}"?`,
        body: 'Any role default routed to it will be unassigned.',
        confirmLabel: 'Delete', danger: true,
      });
      if (!ok) return;
      try {
        await api.del(`/api/endpoints/${encodeURIComponent(p.endpointId)}`);
        endpoints.splice(endpoints.indexOf(p), 1);
        endpointList.remove(p.endpointId);
        notifyChange();
        notifySummary();
        toast(`Endpoint "${p.label}" deleted.`, { kind: 'good' });
      } catch (e) {
        replace(message, notice('critical', friendlyMessage(e)));
        toast(`Could not delete "${p.label}".`, { kind: 'critical' });
      }
    });
    return btn;
  }

  function presetsButton(p) {
    const btn = el('button', { class: 'btn btn-small', type: 'button' }, 'Presets');
    btn.addEventListener('click', () => openPresetsModal(p));
    return btn;
  }

  function openPresetsModal(p) {
    const modalMessage = el('div', {});

    function presetRow(preset) {
      const del = el('button', { class: 'btn btn-small btn-danger', type: 'button' }, 'Remove');
      del.addEventListener('click', async () => {
        const ok = await confirm({ title: `Remove preset "${preset.label}"?`, confirmLabel: 'Remove' });
        if (!ok) return;
        try {
          await api.del(`/api/endpoints/${encodeURIComponent(p.endpointId)}/presets/${encodeURIComponent(preset.presetId)}`);
          p.presets = (p.presets ?? []).filter((x) => x.presetId !== preset.presetId);
          close();
          toast(`Preset "${preset.label}" removed.`, { kind: 'good' });
        } catch (e) {
          replace(modalMessage, notice('critical', friendlyMessage(e)));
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
    const addMessage = el('div', {});

    const addForm = el('form', {},
      el('div', { class: 'form-row' },
        el('label', { class: 'field' }, el('span', {}, 'Label'), labelInput),
        el('label', { class: 'field' }, el('span', {}, 'Model'), presetModelInput)),
      el('div', { class: 'form-row' },
        el('label', { class: 'field' }, el('span', {}, 'Effort'), presetEffortSelect),
        el('label', { class: 'field' }, el('span', {}, 'Permission mode'), presetPermissionSelect)),
      addMessage,
      el('button', { class: 'btn btn-small btn-primary', type: 'submit' }, 'Add preset'));

    addForm.addEventListener('submit', async (ev) => {
      ev.preventDefault();
      replace(addMessage);
      try {
        const created = await api.post(`/api/endpoints/${encodeURIComponent(p.endpointId)}/presets`, {
          label: labelInput.value.trim(),
          model: presetModelInput.value.trim(),
          effort: presetEffortSelect.value,
          permissionMode: presetPermissionSelect.value,
        });
        p.presets = [...(p.presets ?? []), created];
        notify('Preset added.', { variant: 'success' }); // UX-NOTICES
        close();
        openPresetsModal(p);
      } catch (e) {
        replace(addMessage, notice('critical', friendlyMessage(e)));
      }
    });

    const close = openModal(`Presets — ${p.label}`, el('div', {}, listContainer, modalMessage, addForm));
  }

  function poolButton(p) {
    const btn = el('button', { class: 'btn btn-small', type: 'button' }, 'Credential Pool');
    btn.addEventListener('click', () => openPoolModal(p));
    return btn;
  }

  async function openPoolModal(p) {
    const modalMessage = el('div', {});
    let credentials;
    let assignments;
    try {
      [credentials, assignments] = await Promise.all([
        api.get(`/api/endpoints/${encodeURIComponent(p.endpointId)}/credentials`),
        api.get(`/api/endpoints/${encodeURIComponent(p.endpointId)}/pool-assignments`),
      ]);
    } catch (e) {
      openModal(`Credential Pool — ${p.label}`, notice('critical', friendlyMessage(e)));
      return;
    }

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
      return el('tr', {},
        el('td', {}, c.label),
        el('td', {}, poolInput),
        el('td', {}, saveBtn, rowMessage));
    }

    function assignmentRow(a) {
      const credentialSelect = el('select', { 'aria-label': `Assigned key for ${principalLabel(a.principalId)}` },
        poolable.map((c) => el('option', { value: c.credentialId }, c.label)));
      credentialSelect.value = a.credentialId;
      const saveBtn = el('button', { class: 'btn btn-small', type: 'button' }, 'Reassign');
      const revokeBtn = el('button', { class: 'btn btn-small btn-danger', type: 'button' }, 'Revoke');
      const rowMessage = el('span', {});
      saveBtn.addEventListener('click', async () => {
        saveBtn.disabled = true;
        try {
          await api.put(`/api/endpoints/${encodeURIComponent(p.endpointId)}/pool-assignments/${a.principalId}`, {
            credentialId: credentialSelect.value,
          });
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
          close();
          openPoolModal(p);
          toast(`Assignment for ${principalLabel(a.principalId)} revoked.`, { kind: 'good' });
        } catch (e) {
          replace(modalMessage, notice('critical', friendlyMessage(e)));
          toast('Could not revoke the assignment.', { kind: 'critical' });
        }
      });
      return el('tr', {},
        el('td', {}, principalLabel(a.principalId)),
        el('td', {}, credentialSelect),
        el('td', {}, saveBtn, revokeBtn, rowMessage));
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
          storageKind: 'server_held',
          label: addLabelInput.value.trim(),
          credentialPoolId: addPoolInput.value.trim(),
          secret: addSecretInput.value,
        });
        notify('Server-held key added.', { variant: 'success' }); // UX-NOTICES
        close();
        openPoolModal(p);
      } catch (e) {
        replace(addMessage, notice('critical', friendlyMessage(e)));
      }
    });

    const close = openModal(`Credential Pool — ${p.label}`, el('div', {},
      el('h3', {}, 'Server-held keys'),
      poolable.length
        ? el('table', {},
            el('thead', {}, el('tr', {}, el('th', {}, 'Label'), el('th', {}, 'Pool'), el('th', {}, ''))),
            el('tbody', {}, poolable.map(memberRow)))
        : el('p', { class: 'muted' }, 'No server-held keys yet — add one below.'),
      addForm,
      el('h3', {}, 'Standing assignments'),
      assignments.length
        ? el('table', {},
            el('thead', {}, el('tr', {}, el('th', {}, 'Principal'), el('th', {}, 'Assigned key'), el('th', {}, ''))),
            el('tbody', {}, assignments.map(assignmentRow)))
        : el('p', { class: 'muted' }, 'No one has used a pooled key here yet — the first BYOK use auto-assigns one.'),
      modalMessage));
  }

  function limitsButton(p) {
    const btn = el('button', { class: 'btn btn-small', type: 'button' }, 'Access & Limits');
    btn.addEventListener('click', () => openLimitsModal(p));
    return btn;
  }

  async function openLimitsModal(p) {
    const modalMessage = el('div', {});
    let grants;
    try {
      grants = await api.get(`/api/endpoints/${encodeURIComponent(p.endpointId)}/grants`);
    } catch (e) {
      openModal(`Access & Limits — ${p.label}`, notice('critical', friendlyMessage(e)));
      return;
    }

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
          close();
          openLimitsModal(p);
          toast(`Restriction on ${principalLabel(g.principalId)} lifted.`, { kind: 'good' });
        } catch (e) {
          replace(modalMessage, notice('critical', friendlyMessage(e)));
          toast('Could not lift the restriction.', { kind: 'critical' });
        }
      });
      return el('tr', {},
        el('td', {}, principalLabel(g.principalId)),
        el('td', {}, g.allowedModels.join(', ')),
        el('td', { class: 'actions' }, del));
    }

    const principalSelect = el('select', {},
      principals.map((pr) => el('option', { value: pr.principalId }, pr.slug)));
    const modelChecks = presetModels.map((model) => {
      const input = el('input', { type: 'checkbox', value: model });
      return { model, input, node: el('label', { class: 'check' }, input, model) };
    });
    const extraModelsInput = el('input', { type: 'text', placeholder: 'other-model-id, comma-separated' });
    const addMessage = el('div', {});
    const addForm = el('form', {},
      el('label', { class: 'field' }, el('span', {}, 'Principal'), principalSelect),
      modelChecks.length
        ? el('div', { class: 'field' }, el('span', {}, 'Allowed models (from this endpoint\'s presets)'), ...modelChecks.map((m) => m.node))
        : null,
      el('label', { class: 'field' }, el('span', {}, 'Additional allowed models'), extraModelsInput),
      addMessage,
      el('button', { class: 'btn btn-small btn-primary', type: 'submit' }, 'Set restriction'));
    addForm.addEventListener('submit', async (ev) => {
      ev.preventDefault();
      replace(addMessage);
      const allowedModels = [
        ...modelChecks.filter((m) => m.input.checked).map((m) => m.model),
        ...extraModelsInput.value.split(',').map((s) => s.trim()).filter(Boolean),
      ];
      if (!allowedModels.length) {
        replace(addMessage, notice('critical', 'Choose at least one allowed model — an empty restriction has no effect (use Remove instead).'));
        return;
      }
      try {
        await api.put(`/api/endpoints/${encodeURIComponent(p.endpointId)}/grants`, {
          principalId: Number(principalSelect.value),
          allowedModels,
        });
        notify('Restriction saved.', { variant: 'success' }); // UX-NOTICES
        close();
        openLimitsModal(p);
      } catch (e) {
        replace(addMessage, notice('critical', friendlyMessage(e)));
      }
    });

    const close = openModal(`Access & Limits — ${p.label}`, el('div', {},
      el('p', { class: 'field-help' }, 'BYOK-only — a principal\'s own subscription login is never restricted this way. No row here means unrestricted.'),
      grants.length
        ? el('table', {},
            el('thead', {}, el('tr', {}, el('th', {}, 'Principal'), el('th', {}, 'Allowed models'), el('th', {}, ''))),
            el('tbody', {}, grants.map(grantRow)))
        : el('p', { class: 'muted' }, 'No restrictions set — every principal is unrestricted under BYOK here.'),
      addForm,
      modalMessage));
  }

  // The endpoint IS its
  // state card — the probe state its 3px edge — and the card holds the rest of the subject: the probe
  // box as a quiet inset (.probe-detail.inset — no bar inside it, its notices glyph lines, R5) and the
  // action row as its footer. The editableCard around it is the package (transparent, R2), so a control
  // reads one frame: the state card. Details → opens the endpoint page (its tabs hold presets, pool and
  // limits too); the three modal buttons stay so nothing that is saved moves.
  function endpointCard(p) {
    return editableCard({
      renderView: (edit) => {
        const card = endpointStateCard(p);
        const probe = probeResultNode(p);
        if (probe) probe.className += ' inset';
        card.append(...[
          probe,
          applyLink(p),
          el('div', { class: 'actions ep-actions' },
            testButton(p),
            el('button', { class: 'btn btn-small', type: 'button', onclick: edit }, 'Edit'),
            el('a', { class: 'btn btn-small', href: `#/settings/endpoints/${encodeURIComponent(p.endpointId)}`, title: 'The endpoint page: overview, presets, credential pool, access & limits' }, 'Details →'),
            presetsButton(p), poolButton(p), limitsButton(p), deleteButton(p)),
        ].filter(Boolean));
        return [card];
      },
      renderEdit: (cancel) => {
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
        const modalMessage = el('div', {});

        const formNode = el('form', {},
          el('h2', {}, `Edit ${p.label}`),
          labelFieldNode,
          field('Endpoint URL', endpointInput),
          ...editKind.nodes,
          el('div', { class: 'field' }, el('span', {}, 'Protocols this endpoint speaks'), ...editProtocols.nodes),
          el('div', { class: 'form-row' },
            el('label', { class: 'check' }, canAgentCheck, 'Agent (a harness can drive sessions against it)'),
            el('label', { class: 'check' }, canRawCheck, 'Raw (direct model access for embeddings/distill/compose)')),
          field('Embedding dimensions (only if this endpoint serves the embeddings role)', dimensionsInput),
          budget.node,
          field('Default model', modelInput),
          field('System prompt override (advanced — replaces the default entirely, only ever for local models)', systemPromptInput),
          el('label', { class: 'check' }, allowRemoteCheck, 'Allow a non-loopback endpoint'),
          field('New token', tokenInput),
          p.tokenSet ? el('label', { class: 'check' }, clearTokenCheck, 'Clear the stored token') : null,
          modalMessage,
          el('div', { class: 'form-row' },
            el('button', { class: 'btn btn-primary', type: 'submit' }, 'Save'),
            el('button', { class: 'btn', type: 'button', onclick: cancel }, 'Cancel')));

        formNode.addEventListener('submit', async (ev) => {
          ev.preventDefault();
          fieldError(labelFieldNode, null);
          const label = labelInput.value.trim();
          if (!label) {
            const err = 'An endpoint needs a label.';
            fieldError(labelFieldNode, err);
            replace(modalMessage, notice('critical', err));
            return;
          }
          const context = contextTokensPayload(editKind.contextInput.value, p.contextTokens);
          if (!context.ok) {
            replace(modalMessage, notice('critical', context.error));
            return;
          }
          const dailyBudget = budget.read();
          if (!dailyBudget.ok) {
            replace(modalMessage, notice('critical', `Daily token budget: ${dailyBudget.message}`));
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
            notify(`Endpoint “${p.label}” saved.`, { variant: 'success', id: 'settings-save' }); // UX-NOTICES
            endpointList.upsert(p);
            notifySummary();
          } catch (e) {
            if (!routeFieldError(e, { bad_request: labelFieldNode, label_taken: labelFieldNode })) { // label_taken: v117
              replace(modalMessage, notice('critical', friendlyMessage(e)));
            }
          }
        });
        formNode.addEventListener('keydown', (ev) => { if (ev.key === 'Escape') cancel(); });
        return formNode;
      },
    });
  }

  const endpointsListHost = el('div', {});
  const endpointList = keyedList(endpointsListHost, {
    key: (p) => p.endpointId,
    renderItem: endpointCard,
    emptyText: 'No endpoints registered yet — use "+ New endpoint" below to add one.',
  });
  endpointList.set(endpoints);
  notifySummary();

  const createEndpointSlot = el('div', {});
  let createEndpointOpen = false;
  function closeCreateEndpoint() { createEndpointOpen = false; drawCreateEndpoint(); }
  function drawCreateEndpoint() {
    if (!createEndpointOpen) { replace(createEndpointSlot); return; }

    const addLabelInput = el('input', { type: 'text', placeholder: 'Local Ollama' });
    const endpointInput = el('input', { type: 'text', placeholder: 'http://localhost:11434' });
    const addProtocols = protocolCheckboxes([]);
    const addKind = kindControls({});
    const presetSelect = el('select', { class: 'endpoint-preset' },
      el('option', { value: '' }, 'Custom endpoint'),
      ENDPOINT_PRESETS.map((pr) => el('option', { value: pr.key }, pr.label)));
    presetSelect.addEventListener('change', () => {
      const pr = ENDPOINT_PRESETS.find((x) => x.key === presetSelect.value);
      if (!pr) return;
      if (!addLabelInput.value.trim()) addLabelInput.value = pr.label;
      endpointInput.value = pr.baseUrl;
      addKind.setKind(pr.serverKind);
      addProtocols.set(pr.protocols);
    });
    const addCanAgentCheck = el('input', { type: 'checkbox', checked: true });
    const addCanRawCheck = el('input', { type: 'checkbox', checked: true });
    const addDimensionsInput = el('input', { type: 'number', min: '0', placeholder: 'only for an embeddings-capable endpoint' });
    const addModelInput = el('input', { type: 'text', placeholder: 'llama3' });
    const addSystemPromptInput = el('textarea', {
      rows: '3', placeholder: 'Advanced — replaces the harness\'s own default system prompt entirely. Leave blank for the default.',
    });
    const addAllowRemoteCheck = el('input', { type: 'checkbox' });
    const addTokenInput = el('input', { type: 'password', autocomplete: 'off' });
    const labelFieldNode = field('Label', addLabelInput);

    const cc = createCard({
      title: '+ New endpoint',
      submitLabel: 'Add endpoint',
      fields: [
        field('Start from', presetSelect, { help: 'Prefills the URL, kind and protocols — nothing is saved until you add the endpoint.' }),
        labelFieldNode,
        field('Endpoint URL', endpointInput),
        ...addKind.nodes,
        el('div', { class: 'field' }, el('span', {}, 'Protocols this endpoint speaks'), ...addProtocols.nodes),
        el('label', { class: 'check' }, addCanAgentCheck, 'Agent (a harness can drive sessions against it)'),
        el('label', { class: 'check' }, addCanRawCheck, 'Raw (direct model access for embeddings/distill/compose)'),
        field('Embedding dimensions (only for an embeddings-capable endpoint)', addDimensionsInput),
        field('Default model', addModelInput),
        field('System prompt override (advanced, local models only)', addSystemPromptInput),
        el('label', { class: 'check' }, addAllowRemoteCheck, 'Allow a non-loopback endpoint'),
        field('Token (optional — never shown again after saving)', addTokenInput),
      ],
      onCancel: closeCreateEndpoint,
      onSubmit: async () => {
        fieldError(labelFieldNode, null);
        const label = addLabelInput.value.trim();
        if (!label) {
          const err = 'An endpoint needs a label.';
          fieldError(labelFieldNode, err);
          throw new Error(err);
        }
        const context = contextTokensPayload(addKind.contextInput.value, null);
        if (!context.ok) throw new Error(context.error);
        const body = {
          label,
          serverKind: addKind.kind(),
          protocols: addProtocols.value(),
          canAgent: addCanAgentCheck.checked,
          canRaw: addCanRawCheck.checked,
          defaultModel: addModelInput.value.trim(),
          systemPrompt: addSystemPromptInput.value.trim(),
          baseUrl: endpointInput.value.trim(),
          allowRemote: addAllowRemoteCheck.checked,
        };
        if (context.value !== undefined) body.contextTokens = context.value;
        const addDimensionsRaw = addDimensionsInput.value.trim();
        if (addDimensionsRaw !== '') body.dimensions = Number(addDimensionsRaw);
        if (addTokenInput.value) body.token = addTokenInput.value;
        try {
          const created = await api.post('/api/endpoints', body);
          endpoints.push(created);
          notify(`Endpoint “${created.label}” created.`, { variant: 'success' }); // UX-NOTICES
          endpointList.upsert(created, true);
          closeCreateEndpoint();
          notifyChange();
          notifySummary();
        } catch (e) {
          routeFieldError(e, { bad_request: labelFieldNode, label_taken: labelFieldNode }); // label_taken: v117
          throw e;
        }
      },
    });
    replace(createEndpointSlot, cc);
  }

  // Either way the create card opens at the top of the list.
  const openCreate = () => { createEndpointOpen = true; drawCreateEndpoint(); };
  let ownNewRow = null;
  if (ownNewButton) {
    ownNewRow =el('div', { class: 'card-header-row' },
      el('span', {}),
      el('button', { class: 'btn btn-primary btn-small', type: 'button', onclick: openCreate }, '+ New endpoint'));
  }

  replace(container,
    message,
    ownNewRow,
    createEndpointSlot,
    endpointsListHost);

  return { endpoints, openCreate };
}
