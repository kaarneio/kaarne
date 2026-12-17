// SPDX-License-Identifier: AGPL-3.0-or-later
// Per-model runtime settings on the Local models panel.
//
// One card per endpoint the panel lists (one endpoint = one model on one runtime). The table: setting ·
// CONFIGURED (a form input typed per key) · EFFECTIVE (read back from the host's status runtime.applied[key].effective;
// "unknown" + the honest note when the runtime does not report it) · the runtime's own name and how it is applied (static text
// per kind, runtimeKnobs.js). Presets fill the form; Save = PATCH /api/endpoints/:id {runtime, contextTokens}; Apply =
// POST /api/endpoints/:id/apply-context (the existing route) with a "will restart the server" notice when a restart-forcing
// key changes; "Use <derived model> on this endpoint" = PATCH defaultModel; a FOREIGN server (an endpoint no Kaarne host
// manages) has Apply disabled and renders the by-hand commands — the key never: apiKeyRef's NAME only.
//
// Data: GET /api/endpoints (the rows with `runtime`, and `modelHost.status.runtime` = {configured, applied,
// derivedModel}). Pure helpers live in runtimeKnobs.js; this file is the DOM and the two writes.

import { api, friendlyMessage } from '../../api.js';
import { el, replace, notice, badge, codeBlock } from '../../dom.js';
import { fieldError } from '../../ui/form.js';
import { tokenCountInput } from '../../ui/tokenCountInput.js';
import { TOKEN_HELP } from '../../lib/tokenCount.js';
import { tokensText, num } from './localModelsFit.js';
import { subPanel, sectionCard } from './subPanel.js';
import {
  KNOB_KEYS, KNOB_FORM, PRESETS, kindLabel, knobHow, contextHow, parallelHow, bindHow, NOT_REPORTED,
  presetRuntime, matchPreset, draftFromRuntime, validateDraft, runtimeEquals, applyPlan, RESTART_NOTICE,
  derivedModelOffer, derivedModelWhy, renderByHand, appliedSummary, appliedSummaryText,
} from './runtimeKnobs.js';

export const ENDPOINTS_PATH = '/api/endpoints';
export const endpointPath = (id) => `${ENDPOINTS_PATH}/${encodeURIComponent(id)}`;
export const applyPath = (id) => `${endpointPath(id)}/apply-context`;
export const FOREIGN_APPLY_WHY = 'No kaarne model host started this server — nothing here can restart it. Use the by-hand commands.';
export const UNSAVED_APPLY_WHY = 'Save first: Apply sends the saved settings, not the unsaved form.';
export const NO_CONTEXT_APPLY_WHY = 'Set a context first — Apply sends the endpoint\'s configured context.';

// CSSOM, not a style attribute (the dashboard CSP is style-src 'self'): one width for every configured-column field.
const INPUT_STYLE = { width: '9.5rem' };
const mono = (text) => el('span', { class: 'mono' }, text);
const muted = (text) => el('span', { class: 'muted' }, text);

// ---- state: rows from /api/endpoints, one editing record per endpoint ---------------------------------------------------

export function createSettingsState() {
  return { rows: null, loading: null, error: null, eps: new Map(), host: null };
}

/** Forget the cached rows (the panel re-read the hosts): the next mount re-fetches, the drafts stay. */
export function invalidateSettings(state) {
  state.rows = null;
  state.error = null;
}

async function ensureRows(state) {
  if (state.rows) return;
  if (!state.loading) {
    state.loading = (async () => {
      try {
        const list = await api.get(ENDPOINTS_PATH, { fresh: true });
        state.rows = new Map((Array.isArray(list) ? list : []).map((r) => [String(r.endpointId), r]));
        state.error = null;
      } catch (e) {
        state.rows = new Map();
        state.error = friendlyMessage(e);
      } finally {
        state.loading = null;
      }
    })();
  }
  await state.loading;
}

// ---- pure: which endpoints get a card, and what each one shows ----------------------------------------------------

const hostServer = (doc, ep) => {
  for (const h of doc?.hosts ?? []) {
    const s = (h.servers ?? []).find((x) => x.id === ep.serverId && (!ep.hostRunnerId || h.runnerId === ep.hostRunnerId));
    if (s) return { host: h, server: s };
  }
  return { host: null, server: null };
};

/** A managed endpoint: linked to a model host that reported it. Anything else is foreign — Kaarne cannot change its numbers. */
export const isManaged = (row) => row?.managed === true && !!row?.modelHost;

function bindPort(row, server) {
  const status = row?.modelHost?.status;
  if (status?.bind && status?.port) return { bind: status.bind, port: status.port, source: 'host' };
  for (const url of [row?.baseUrl, server?.baseUrl]) {
    try {
      const u = new URL(url);
      return { bind: u.hostname, port: u.port ? Number(u.port) : (u.protocol === 'https:' ? 443 : 80), source: 'url' };
    } catch { /* next */ }
  }
  return { bind: null, port: null, source: null };
}

// ---- per-endpoint editing record -----------------------------------------------------------------------------------

function editing(state, row) {
  const id = String(row.endpointId);
  let ep = state.eps.get(id);
  if (!ep) {
    ep = {
      draft: draftFromRuntime(row.runtime), context: row.contextTokens != null ? String(row.contextTokens) : '',
      message: null, busy: false, byHand: false, errors: {}, serverError: null,
    };
    state.eps.set(id, ep);
  }
  return ep;
}

function currentCheck(row, ep) {
  const kind = row.serverKind ?? 'ollama';
  return validateDraft(kind, ep.draft, ep.context);
}

function isDirty(row, check) {
  if (!check.ok) return true;
  if (!runtimeEquals(check.runtime, row.runtime ?? {})) return true;
  return check.contextTokens != null && check.contextTokens !== row.contextTokens;
}

// ---- the table -----------------------------------------------------------------------------------------------------

function configuredInput(cardCtx, key) {
  const { row, ep } = cardCtx;
  const kind = row.serverKind ?? 'ollama';
  const form = KNOB_FORM[key];
  const value = ep.draft[key];
  if (key === 'numPredict') {
    // "Max output tokens" takes 4K / 1M; -1 stays the model-limit sentinel.
    const ctl = tokenCountInput({
      label: form.label, value, min: form.min, allowMinusOne: true, allowBlank: true, blankText: 'not set',
      dataKey: key, ariaLabel: form.label, placeholder: '-1 = model limit', help: TOKEN_HELP,
    });
    const onTokens = () => { ep.draft[key] = ctl.integerText(); cardCtx.update(); };
    ctl.input.addEventListener('input', onTokens);
    ctl.input.addEventListener('change', onTokens);
    return ctl.node;
  }
  let input;
  if (form.type === 'select' || form.type === 'bool') {
    const options = form.type === 'bool'
      ? [['', '— not set'], ['true', 'on'], ['false', 'off']]
      : [['', '— not set'], ...form.options.map((o) => [o, o])];
    input = el('select', { class: 'field local-models-knob', style: INPUT_STYLE, 'data-key': key, 'aria-label': form.label },
      options.map(([v, label]) => el('option', { value: v }, label)));
    input.value = value;
  } else if (form.type === 'number' || form.type === 'int') {
    input = el('input', { class: 'field local-models-knob mono', type: 'number', style: INPUT_STYLE, 'data-key': key, 'aria-label': form.label, step: form.step ?? 1, min: form.min, max: Number.isFinite(form.max) ? form.max : null, value });
  } else {
    input = el('input', { class: 'field local-models-knob mono', type: 'text', style: INPUT_STYLE, 'data-key': key, 'aria-label': form.label, placeholder: form.type === 'count' ? 'auto' : form.placeholder ?? '', value });
  }
  if (key === 'keepAlive' && kind !== 'ollama') {
    // llama-server has no keep-alive; the host refuses the key. Shown, not editable.
    input.disabled = true;
  }
  const onChange = () => { ep.draft[key] = input.value; cardCtx.update(); };
  input.addEventListener('input', onChange);
  input.addEventListener('change', onChange);
  return input;
}

function effectiveContext(row, ep, endpointEntry) {
  const status = row.modelHost?.status ?? null;
  return num(row.modelHost?.effectiveContextTokens) ?? num(status?.effectiveContextTokens) ?? num(endpointEntry?.effectiveContextTokens);
}

function effectiveKnob(cardCtx, key) {
  const { row } = cardCtx;
  const kind = row.serverKind ?? 'ollama';
  if (!knobHow(kind, key).supported) return el('span', { class: 'local-models-effective', 'data-state': 'na' }, muted('n/a'));
  const applied = row.modelHost?.status?.runtime?.applied?.[key];
  const eff = applied?.effective;
  if (eff !== undefined && eff !== null) {
    const configured = row.runtime?.[key];
    const differs = configured !== undefined && configured !== eff;
    return el('span', { class: 'local-models-effective', 'data-state': differs ? 'differs' : 'ok' },
      mono(String(eff)), differs ? [' ', badge('warning', 'differs')] : null);
  }
  return el('span', { class: 'local-models-effective', 'data-state': 'unknown' },
    muted('unknown'), ' ', el('span', { class: 'field-help' }, NOT_REPORTED[kind] ?? 'the server does not report it'));
}

function howCell(info) {
  return el('span', {}, mono(info.name), ' · ', info.how);
}

function settingsTable(cardCtx) {
  const { row, endpointEntry, server, managed } = cardCtx;
  const kind = row.serverKind ?? 'ollama';
  const status = row.modelHost?.status ?? null;
  const bp = bindPort(row, server);
  const rows = [];

  // Context
  const effCtx = effectiveContext(row, cardCtx.ep, endpointEntry);
  // 32K / 150K shorthand; the draft keeps the canonical integer digits.
  const ctxField = tokenCountInput({ label: 'Context tokens', value: cardCtx.ep.context, min: 1, allowBlank: true, blankText: 'not set',
    dataKey: 'contextTokens', ariaLabel: 'Context tokens', className: 'local-models-context', help: TOKEN_HELP });
  const ctxInput = ctxField.input;
  const onCtx = () => { cardCtx.ep.context = ctxField.integerText(); cardCtx.update(); };
  ctxInput.addEventListener('input', onCtx);
  ctxInput.addEventListener('change', onCtx);
  const configuredCtx = row.contextTokens;
  rows.push({
    key: 'contextTokens', label: 'Context', help: 'tokens per request / slot',
    configured: ctxField.node,
    effective: effCtx == null
      ? el('span', { class: 'local-models-effective', 'data-state': 'unknown' }, muted('unknown'))
      : el('span', { class: 'local-models-effective', 'data-state': configuredCtx != null && configuredCtx !== effCtx ? 'differs' : 'ok' },
        mono(tokensText(effCtx)),
        configuredCtx != null && configuredCtx !== effCtx ? [' ', badge(effCtx < configuredCtx ? 'critical' : 'warning', 'differs')] : null),
    how: howCell(contextHow(kind)),
  });

  for (const key of KNOB_KEYS) {
    const form = KNOB_FORM[key];
    const info = knobHow(kind, key);
    rows.push({
      key, label: form.label, help: form.help,
      configured: configuredInput(cardCtx, key),
      effective: effectiveKnob(cardCtx, key),
      how: howCell(info),
    });
    if (key === 'numPredict') {
      // Parallel slots sit after the sampling keys.
      const par = status?.parallel;
      rows.push({
        key: 'parallel', label: 'Parallel slots', help: 'model-host.json',
        configured: par != null ? mono(String(par)) : muted('set in model-host.json'),
        effective: par != null ? mono(String(par)) : el('span', { class: 'local-models-effective', 'data-state': 'unknown' }, muted('unknown')),
        how: howCell(parallelHow(kind)),
      });
    }
  }

  rows.push({
    key: 'bind', label: 'Bind · port', help: managed ? 'model-host.json' : 'read from the endpoint URL',
    configured: bp.bind ? mono(`${bp.bind} : ${bp.port}`) : muted('unknown'),
    effective: bp.bind && managed ? mono(`${bp.bind}:${bp.port}`) : el('span', { class: 'local-models-effective', 'data-state': 'unknown' }, muted('unknown')),
    how: howCell(bindHow(kind)),
  });

  const cells = new Map();
  const body = rows.map((r) => {
    const cell = el('td', { class: 'in' }, r.configured);
    cells.set(r.key, cell);
    return el('tr', { 'data-setting': r.key },
      el('td', {}, el('strong', {}, r.label), r.help ? [' ', el('span', { class: 'field-help' }, r.help)] : null),
      cell,
      el('td', {}, r.effective),
      el('td', {}, r.how));
  });
  const table = el('table', { class: 'local-models-knobs' },
    el('thead', {}, el('tr', {},
      el('th', {}, 'Setting'), el('th', {}, 'Configured'), el('th', {}, 'Effective'),
      el('th', {}, `${kindLabel(kind)} name · how it is applied`))),
    el('tbody', {}, body));
  return { table, cells };
}

// ---- one card -------------------------------------------------------------------------------------------------------

function presetSelect(cardCtx) {
  const { row, ep } = cardCtx;
  const kind = row.serverKind ?? 'ollama';
  const select = el('select', { class: 'field local-models-preset', 'aria-label': 'Preset' },
    PRESETS.map((p) => el('option', { value: p.id }, p.label)));
  const check = currentCheck(row, ep);
  select.value = check.ok ? matchPreset(kind, check.contextTokens ?? row.contextTokens ?? null, check.runtime) : 'custom';
  const onPreset = () => {
    const preset = PRESETS.find((p) => p.id === select.value);
    if (!preset || preset.runtime == null) return; // Custom = leave the form as it is
    ep.draft = draftFromRuntime(presetRuntime(preset, kind));
    ep.context = String(preset.contextTokens);
    ep.message = null;
    cardCtx.redraw();
  };
  select.addEventListener('input', onPreset);
  select.addEventListener('change', onPreset);
  return select;
}

async function saveCard(cardCtx) {
  const { row, ep } = cardCtx;
  const check = currentCheck(row, ep);
  if (!check.ok) { cardCtx.update(); return; } // blocked client-side; update() shows each message under its field
  const payload = { runtime: Object.keys(check.runtime).length ? check.runtime : null };
  if (check.contextTokens != null && check.contextTokens !== row.contextTokens) payload.contextTokens = check.contextTokens;
  ep.busy = true; ep.message = null; cardCtx.redraw();
  try {
    const saved = await api.patch(endpointPath(row.endpointId), payload);
    row.runtime = payload.runtime;
    if (payload.contextTokens != null) row.contextTokens = payload.contextTokens;
    if (saved && typeof saved === 'object' && saved.endpointId === row.endpointId) {
      if ('runtime' in saved) row.runtime = saved.runtime;
      if ('contextTokens' in saved) row.contextTokens = saved.contextTokens;
    }
    ep.draft = draftFromRuntime(row.runtime);
    ep.context = row.contextTokens != null ? String(row.contextTokens) : '';
    ep.message = { tone: 'good', text: isManaged(row) ? 'Saved on the endpoint. Apply pushes it to the server.' : 'Saved on the endpoint. Kaarne cannot change this server — use the by-hand commands to make it match.' };
  } catch (e) {
    ep.message = { tone: 'critical', text: friendlyMessage(e), server: true };
  }
  ep.busy = false;
  cardCtx.redraw();
}

async function applyCard(cardCtx) {
  const { row, ep } = cardCtx;
  const plan = applyPlan(row);
  ep.busy = true; ep.message = null; cardCtx.redraw();
  try {
    await api.post(applyPath(row.endpointId), {});
    ep.message = { tone: 'good', text: plan.restart ? 'Apply queued — the host restarts this server with the saved settings on its next poll.' : 'Apply queued — the host applies it on its next poll; nothing restarts.' };
    // The host reports on its next poll; re-read the rows now so the table shows what it has reported so far.
    invalidateSettings(cardCtx.state);
    await ensureRows(cardCtx.state);
  } catch (e) {
    ep.message = { tone: 'critical', text: friendlyMessage(e) };
  }
  ep.busy = false;
  cardCtx.redraw();
}

async function useDerived(cardCtx, derived) {
  const { row, ep } = cardCtx;
  ep.busy = true; ep.message = null; cardCtx.redraw();
  try {
    await api.patch(endpointPath(row.endpointId), { defaultModel: derived });
    row.defaultModel = derived;
    ep.message = { tone: 'good', text: `This endpoint now serves ${derived}.` };
  } catch (e) {
    ep.message = { tone: 'critical', text: friendlyMessage(e) };
  }
  ep.busy = false;
  cardCtx.redraw();
}

function byHandBlock(cardCtx) {
  const { row, ep, server } = cardCtx;
  const check = currentCheck(row, ep);
  const bp = bindPort(row, server);
  const out = renderByHand({
    model: row.defaultModel,
    contextTokens: check.contextTokens ?? row.contextTokens,
    parallel: row.modelHost?.status?.parallel ?? 1,
    bind: bp.bind, port: bp.port,
    runtime: check.ok ? check.runtime : (row.runtime ?? {}),
    apiKeyRef: row.modelHost?.status?.apiKeyRef ?? null,
  });
  return el('div', { class: 'local-models-by-hand' },
    el('h3', {}, 'Ollama · server environment at start (needs a restart of `ollama serve`)'),
    codeBlock(out.env, 'Ollama environment'),
    el('h3', {}, 'Ollama · sampling defaults via a derived model (no restart; the endpoint then names the -kaarne model)'),
    codeBlock(out.modelfile, 'Ollama Modelfile'),
    el('h3', {}, 'llama-server · one command line'),
    codeBlock(out.command, 'llama-server command'),
    out.notes.map((n) => el('p', { class: 'field-help' }, n)),
    el('p', { class: 'field-help' }, 'The API key, if any, is read from the env var named by apiKeyRef and never shown here.'));
}

function card(state, doc, endpointEntry, row, paint) {
  const kind = row.serverKind ?? 'ollama';
  const managed = isManaged(row);
  const { server } = hostServer(doc, endpointEntry);
  const ep = editing(state, row);
  const model = row.defaultModel ?? '—';
  const cardCtx = { state, row, ep, endpointEntry, server, managed, redraw: paint, update: null };

  const { table, cells } = settingsTable(cardCtx);
  const preset = presetSelect(cardCtx);
  const unsavedSlot = el('span', { class: 'local-models-unsaved-slot' });
  const save = el('button', { class: 'btn btn-small local-models-save', type: 'button' }, 'Save');
  const applyBtn = el('button', { class: 'btn btn-small btn-primary local-models-apply', type: 'button' }, 'Apply via the model host');
  const applyWhy = el('span', { class: 'field-help local-models-apply-why' });
  const restartSlot = el('div', { class: 'local-models-restart-slot' });
  const messageSlot = el('div', { class: 'local-models-settings-message' });

  save.addEventListener('click', () => { if (!ep.busy) saveCard(cardCtx); });
  applyBtn.addEventListener('click', () => { if (!applyBtn.disabled) applyCard(cardCtx); });

  // Re-evaluates everything that depends on the form WITHOUT redrawing it (typing keeps the focus).
  cardCtx.update = () => {
    const check = currentCheck(row, ep);
    const dirty = isDirty(row, check);
    for (const [key, cell] of cells) fieldError(cell, check.errors[key] ?? null);
    replace(unsavedSlot, dirty ? badge('warning', 'unsaved changes') : null);
    save.disabled = ep.busy;
    let why = null;
    if (!managed) why = FOREIGN_APPLY_WHY;
    else if (dirty) why = UNSAVED_APPLY_WHY;
    else if (row.contextTokens == null) why = NO_CONTEXT_APPLY_WHY;
    else if (row.modelHost?.revoked) why = 'The linked model host has been revoked — link another host first.';
    applyBtn.disabled = ep.busy || why != null;
    if (why) applyBtn.setAttribute('title', why); else applyBtn.removeAttribute('title');
    applyWhy.textContent = why && !ep.busy ? why : '';
    // The restart notice: the form's valid values when they parse, else the saved row.
    const basis = check.ok
      ? { ...row, runtime: check.runtime, contextTokens: check.contextTokens ?? row.contextTokens }
      : row;
    replace(restartSlot, managed && applyPlan(basis).restart
      ? notice('warning', el('strong', {}, 'Will restart the server. '), RESTART_NOTICE.replace(/^Applying this will restart the server: /, ''))
      : null);
    preset.value = check.ok ? matchPreset(kind, check.contextTokens ?? row.contextTokens ?? null, check.runtime) : 'custom';
  };

  const offer = derivedModelOffer(row);
  const summary = appliedSummary(row);
  const byHandToggle = el('button', { class: 'btn btn-small local-models-by-hand-toggle', type: 'button', 'aria-expanded': ep.byHand ? 'true' : 'false' },
    'Render the by-hand commands');
  byHandToggle.addEventListener('click', () => { ep.byHand = !ep.byHand; paint(); });

  const messageNode = ep.message ? notice(ep.message.tone, ep.message.text) : null;
  if (messageNode && ep.message.server) messageNode.classList.add('local-models-server-error');
  replace(messageSlot, messageNode);

  const body = sectionCard('local-models-settings-card',
    managed ? null : notice('critical', el('strong', {}, 'This server was not started by a kaarne model host.'),
      ' Kaarne reads it but cannot change its numbers: context and the sampling defaults are fixed by whoever starts the server. ',
      'Make it managed with a model host on that machine, or apply the lines below by hand — this table keeps showing configured against effective so you see when it took.'),
    el('div', { class: 'row local-models-preset-row' }, el('span', { class: 'field-help' }, 'Preset'), preset),
    table,
    offer ? el('div', { class: 'local-models-derived child' },
      el('p', {}, 'The host built the derived model ', mono(offer), '. This endpoint still names ', mono(model), '.'),
      el('p', { class: 'field-help' }, derivedModelWhy),
      el('button', { class: 'btn btn-small btn-primary local-models-use-derived', type: 'button', disabled: ep.busy,
        onclick: () => useDerived(cardCtx, offer) }, `Use ${offer} on this endpoint`)) : null,
    restartSlot,
    messageSlot,
    el('div', { class: 'actions' }, save, applyBtn, managed ? null : byHandToggle, applyWhy),
    ep.byHand && !managed ? byHandBlock(cardCtx) : null,
    managed ? el('p', { class: 'field-help' }, 'Apply queues model_apply with the saved settings; the host merges them into its model-host.json entry and restarts that one server only when a restart-forcing key changed. Sampling keys on Ollama load with the derived model, no restart.') : null);
  for (const [name, value] of [['data-endpoint', row.endpointId], ['data-kind', kind], ['data-managed', managed ? 'true' : 'false'], ['data-model', model]]) body.setAttribute(name, value);
  // The title, the hint and the badges are the header bar above; the card below carries no title.
  const el_ = subPanel({
    key: `local-models-runtime-${row.endpointId}`, title: `Runtime settings — ${model}`, summary: `on endpoint "${row.label}" · ${kindLabel(kind)}`,
    actions: el('span', { class: 'chip-row' },
      managed ? badge('good', 'managed by a kaarne model host') : badge('warning', 'foreign'),
      summary.total ? badge(summary.differ ? 'warning' : 'info', appliedSummaryText(summary)) : null, unsavedSlot),
    body,
  }).element;

  cardCtx.update();
  return el_;
}

// ---- the mount ----------------------------------------------------------------------------------------------------

/**
 * The runtime settings section of the Local models panel: one card per endpoint in `doc.endpoints`. Returns a persistent
 * element (state.host) so typing is not interrupted by the panel's own polling repaint: it is redrawn only when no field
 * inside it has the focus. `reload()` (optional) re-reads the panel after an Apply.
 */
export function mountModelSettings({ doc, state, reload = null }) {
  const entries = (doc?.endpoints ?? []).filter((e) => e && e.endpointId);
  if (!entries.length) return null;
  if (!state.host) state.host = el('div', { class: 'local-models-settings', 'data-section': 'runtime-settings' });
  const host = state.host;

  function draw() {
    if (state.rows == null) { replace(host); return; }
    const cards = entries.map((entry) => {
      const row = state.rows.get(String(entry.endpointId));
      if (!row) return null;
      const paint = () => draw();
      const c = card(state, doc, entry, row, paint);
      return c;
    }).filter(Boolean);
    replace(host,
      el('h3', { class: 'local-models-settings-title' }, 'Runtime settings — configured vs effective'),
      state.error ? notice('warning', `Runtime settings unavailable: ${state.error}`) : null,
      cards.length ? cards : (state.error ? null : el('p', { class: 'muted' }, 'No endpoint row to configure.')));
  }

  const typing = () => typeof document !== 'undefined' && !!document.activeElement && host.contains?.(document.activeElement) === true;
  if (state.rows != null) { if (!typing()) draw(); } else { ensureRows(state).then(() => { if (!typing()) draw(); }); }
  return host;
}
