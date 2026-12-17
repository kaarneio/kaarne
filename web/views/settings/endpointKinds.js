// SPDX-License-Identifier: AGPL-3.0-or-later
// The endpoint "kind" surface shared by the
// Endpoints list (endpoints.js: create card, edit card, Test button) and the
// per-endpoint detail page (endpointDetail.js: Overview tab). One module so
// the two forms cannot drift on what the kinds are, which presets prefill
// what, or how a probe's structured `detail` is rendered.
//
// The API shape rendered here is what L1 and L4 merged
// (ApiRoutes.cpp endpoint_row_json + the /probe route):
//   endpoint  { serverKind: ollama|llama_server|generic, contextTokens: int|null,
//               lastProbeDetail: object|null, protocols incl. openai-responses, ... }
//   probe     { ok, message, models[], detail? }  — detail is also what is
//             persisted as the row's lastProbeDetail.
// Detail fields (all optional; absent = the server did not report them):
//   serverKind, state (ok|partial|down|unhealthy|loading|error), error, version,
//   versionError, psError, propsError, modelsError, showTruncatedAt,
//   effectiveContext, focusModel, contextBelowThreshold, thresholdTokens, remedy,
//   models: ollama -> [{name, loaded, loadedContext?, contextLength?, numCtx?,
//                       capabilities?, tools?, showError?, effectiveContext?,
//                       effectiveContextSource: loaded|modelfile|unknown}]
//           llama_server / generic -> [name, ...]
//   props (llama_server) {nCtxPerSlot, totalSlots, totalSlotsReported, modelAlias, modelPath, buildInfo}

import { el, badge, notice } from '../../dom.js';
import { field } from '../../ui/form.js';
import { tokenCountInput } from '../../ui/tokenCountInput.js'; // 32K / 1M shorthand, exact integer beside it
import { parseTokenCount, TOKEN_HELP } from '../../lib/tokenCount.js';

// The closed protocol vocabulary (v39 CHECK + v94's openai-responses).
export const PROTOCOLS = [
  { value: 'anthropic-messages', label: 'Anthropic Messages' },
  { value: 'openai-chat', label: 'OpenAI Chat' },
  { value: 'openai-responses', label: 'OpenAI Responses' },
  { value: 'ollama-native', label: 'Ollama native' },
];

export const SERVER_KINDS = [
  { value: 'generic', label: 'Generic / hosted API', help: 'Any other endpoint (hosted API, gateway, another OpenAI-compatible server). The probe lists /v1/models; it cannot learn the context window, so set it below if you know it. Enter the host only (e.g. https://api.anthropic.com), no /v1 path.' },
  { value: 'ollama', label: 'Ollama', help: 'The probe reads the Ollama version, every pulled model\'s context length and tool support, and the context a loaded model actually runs with.' },
  { value: 'llama_server', label: 'llama-server (llama.cpp)', help: 'The probe reads /health, /props and /v1/models; the per-slot context is --ctx-size / --parallel.' },
];

export function serverKindLabel(kind) {
  return SERVER_KINDS.find((k) => k.value === kind)?.label ?? kind ?? 'Generic / hosted API';
}

// "Start from" presets of the create card: they prefill the label (when still
// empty), base URL, kind and protocols — nothing is sent until the form is
// submitted. Protocols are the ones each server really serves; openai-responses
// is left for the admin to tick (it depends on the server build).
export const ENDPOINT_PRESETS = [
  {
    key: 'local-ollama', label: 'Local Ollama', serverKind: 'ollama', baseUrl: 'http://localhost:11434',
    protocols: ['anthropic-messages', 'openai-chat', 'ollama-native'],
  },
  {
    key: 'local-llama-server', label: 'Local llama-server', serverKind: 'llama_server', baseUrl: 'http://localhost:8080',
    protocols: ['anthropic-messages', 'openai-chat'],
  },
];

// One <label><input type=checkbox> per protocol. `set` lets a preset re-tick
// the boxes after the form was built.
export function protocolCheckboxes(selected) {
  const boxes = PROTOCOLS.map((proto) => {
    const input = el('input', { type: 'checkbox', class: 'protocol-check', value: proto.value, checked: selected.includes(proto.value) });
    return { proto, input, node: el('label', { class: 'check' }, input, proto.label) };
  });
  return {
    nodes: boxes.map((b) => b.node),
    value: () => boxes.filter((b) => b.input.checked).map((b) => b.proto.value),
    set: (values) => { for (const b of boxes) b.input.checked = values.includes(b.proto.value); },
  };
}

// The Kind <select>, its per-kind help line and the Context field. `onKind`
// fires when the user changes the kind (presets also call set()).
export function kindControls({ serverKind = 'generic', contextTokens = null, onKind = null } = {}) {
  const select = el('select', { class: 'endpoint-kind' },
    SERVER_KINDS.map((k) => el('option', { value: k.value }, k.label)));
  select.value = SERVER_KINDS.some((k) => k.value === serverKind) ? serverKind : 'generic';
  const help = el('p', { class: 'field-help' });
  const context = tokenCountInput({
    label: 'Context window (tokens — what sessions on this endpoint may assume)', value: contextTokens, min: 1,
    allowBlank: true, blankText: 'unknown', placeholder: 'tokens — leave blank if unknown', dataKey: 'contextTokens',
    ariaLabel: 'Context window (tokens)', help: TOKEN_HELP, className: 'endpoint-context',
  });
  const contextInput = context.input;
  function drawHelp() {
    help.textContent = SERVER_KINDS.find((k) => k.value === select.value)?.help ?? '';
  }
  select.addEventListener('change', () => { drawHelp(); onKind?.(select.value); });
  drawHelp();
  return {
    nodes: [
      field('Kind', select),
      help,
      context.node,
    ],
    select,
    contextInput,
    kind: () => select.value,
    setKind: (kind) => { select.value = kind; drawHelp(); },
  };
}

// The context field -> request field. `previous` is the row's current
// contextTokens (edit) or null (create). Returns { ok, value, error }:
// value is undefined when nothing must be sent; the API clears a stored
// value with 0 (EndpointUpdate::context_tokens sentinel).
export function contextTokensPayload(raw, previous = null) {
  const text = String(raw ?? '').trim();
  if (text === '') return previous != null ? { ok: true, value: 0 } : { ok: true, value: undefined };
  const parsed = parseTokenCount(text, { min: 1 });
  if (!parsed.ok) {
    return { ok: false, error: `Context window must be a positive whole number of tokens (or blank if unknown), e.g. 32768, 32K or 1M. (${parsed.message})` };
  }
  return { ok: true, value: parsed.value === previous ? undefined : parsed.value };
}

// POST /probe response -> the row fields the card / detail page mirror.
export function probeOutcome(result) {
  return {
    lastProbeAt: new Date().toISOString(),
    lastProbeOk: result.ok,
    lastProbeMessage: result.message,
    lastProbeModels: result.models ?? [],
    lastProbeDetail: result.detail ?? null,
  };
}

// Exact, grouped numbers: 32,768 must not read as "32.8K" next to a remedy
// that says "set it to 32768".
export function fmtTokens(tokens) {
  return Number(tokens).toLocaleString('en-US');
}
function contextText(tokens) {
  return tokens == null ? 'unknown' : `${fmtTokens(tokens)} tokens`;
}

const SOURCE_LABEL = { loaded: 'loaded', modelfile: 'Modelfile num_ctx', unknown: 'not loaded' };

function ollamaModelRow(m) {
  const context = m.effectiveContext != null
    ? `${contextText(m.effectiveContext)} (${SOURCE_LABEL[m.effectiveContextSource] ?? m.effectiveContextSource ?? ''})`
    : 'unknown until it loads';
  const tools = m.showError
    ? el('span', { class: 'muted' }, `unknown (${m.showError})`)
    : (m.tools ? badge('good', 'tools') : badge('warning', 'no tools'));
  return el('tr', {},
    el('td', {}, el('span', { class: 'mono' }, m.name), m.loaded ? ' ' : null, m.loaded ? badge('neutral', 'loaded') : null),
    el('td', {}, m.contextLength != null ? `${fmtTokens(m.contextLength)} trained` : '—'),
    el('td', {}, context),
    el('td', {}, tools));
}

// The probe result block: summary chips (kind, state, version, effective
// context), the failure / below-threshold notices, per-model table. `compact`
// (the list card) leaves the table out.
export function probeDetailNode(p, { compact = false } = {}) {
  const detail = p.lastProbeDetail;
  const parts = [];
  if (p.lastProbeMessage) {
    parts.push(el('div', { class: 'field-help probe-message' },
      p.lastProbeMessage,
      !detail && p.lastProbeModels?.length ? ' — ' + p.lastProbeModels.join(', ') : null));
  }
  if (!detail) return parts.length ? el('div', { class: 'probe-detail' }, ...parts) : null;

  const chips = [];
  if (detail.state) {
    const tone = detail.state === 'ok' ? 'good' : (detail.state === 'partial' || detail.state === 'loading' ? 'warning' : 'critical');
    chips.push(badge(tone, `probe: ${detail.state}`));
  }
  if (detail.version) chips.push(el('span', { class: 'chip' }, `v${detail.version}`));
  if (detail.props?.modelAlias) chips.push(el('span', { class: 'chip' }, detail.props.modelAlias));
  if (detail.effectiveContext != null) chips.push(el('span', { class: 'chip' }, `context ${contextText(detail.effectiveContext)}`));
  if (detail.props) chips.push(el('span', { class: 'chip' }, `${detail.props.totalSlots} slot${detail.props.totalSlots === 1 ? '' : 's'}`));
  if (chips.length) parts.push(el('div', { class: 'chip-row' }, ...chips));

  // A failed probe: say what failed (the message above already names it; the
  // raw error is the server's own words).
  if (detail.error) parts.push(notice('critical', detail.error));
  for (const [key, label] of [
    ['versionError', 'Version unavailable'], ['psError', 'Loaded-model query failed'],
    ['propsError', '/props failed'], ['modelsError', 'Model list failed']]) {
    if (detail[key]) parts.push(el('div', { class: 'field-help' }, `${label}: ${detail[key]}`));
  }
  if (detail.contextBelowThreshold) {
    parts.push(notice('warning',
      `Context ${contextText(detail.effectiveContext)} is below the recommended ${fmtTokens(detail.thresholdTokens)} tokens` +
      (detail.remedy ? ` — ${detail.remedy}` : '')));
  }

  if (!compact && Array.isArray(detail.models) && detail.models.length) {
    if (typeof detail.models[0] === 'object') {
      parts.push(el('table', { class: 'probe-models' },
        el('thead', {}, el('tr', {}, el('th', {}, 'Model'), el('th', {}, 'Context'), el('th', {}, 'Effective context'), el('th', {}, 'Tool calling'))),
        el('tbody', {}, detail.models.map(ollamaModelRow))));
      if (detail.showTruncatedAt != null) {
        parts.push(el('div', { class: 'field-help' }, `Only the first ${detail.showTruncatedAt} models were inspected.`));
      }
    } else {
      parts.push(el('div', { class: 'field-help' }, 'Models: ', detail.models.join(', ')));
    }
  }
  return el('div', { class: 'probe-detail' }, ...parts);
}
