// SPDX-License-Identifier: AGPL-3.0-or-later
// The runtime{} knob table the per-model settings
// screen (localModelsSettings.js) and the endpoint card (endpointDetail.js) share. PURE: no DOM, no request.
//
// What is mirrored here, and what pins it:
//  - KNOB_TABLE            = src/kaarne/ModelHost/Runtime.cpp `kKnobs` (key, llama flag, second llama flag, Ollama env,
//                            Modelfile PARAMETER), same rows, same order.
//  - OLLAMA_NO_RESTART_KEYS = the keys restart_required() neutralises for an Ollama server (sampling-only changes load with
//                            the derived model, everything else restarts; llama-server restarts on ANY change).
//  web/settingsLocalModelsSettings.test.mjs parses the C++ source for both and fails when this file drifts.
// The validators below use the words of Runtime.cpp parse_runtime / check_runtime_for_kind, so a client-side refusal reads
// like the server's 400.

/** [key, llama-server flag, second llama-server flag, Ollama env var, Modelfile PARAMETER] — Runtime.cpp kKnobs, in order. */
export const KNOB_TABLE = [
  ['temperature', '--temp', '', '', 'temperature'],
  ['topP', '--top-p', '', '', 'top_p'],
  ['topK', '--top-k', '', '', 'top_k'],
  ['minP', '--min-p', '', '', 'min_p'],
  ['repeatPenalty', '--repeat-penalty', '', '', 'repeat_penalty'],
  ['numPredict', '--n-predict', '', '', 'num_predict'],
  ['gpuLayers', '-ngl', '', '', 'num_gpu'],
  ['threads', '-t', '', '', 'num_thread'],
  ['kvCacheType', '--cache-type-k', '--cache-type-v', 'OLLAMA_KV_CACHE_TYPE', ''],
  ['flashAttention', '--flash-attn', '', 'OLLAMA_FLASH_ATTENTION', ''],
  ['keepAlive', '', '', 'OLLAMA_KEEP_ALIVE', ''],
];

/** Runtime.cpp restart_required(): on an Ollama server these keys change without a restart (Modelfile of the derived model). */
export const OLLAMA_NO_RESTART_KEYS = ['temperature', 'topP', 'topK', 'minP', 'repeatPenalty', 'numPredict'];

export const KV_CACHE_TYPES = ['f16', 'q8_0', 'q4_0'];
const INT_MAX = 2147483647;
export const CONTEXT_MESSAGE = '"contextTokens" must be an integer 1..2147483647';

/** The form type of each key: number (float range) · int · count (int or "auto") · select · bool · duration. */
export const KNOB_FORM = {
  temperature: { label: 'Temperature', type: 'number', min: 0, max: 2, step: 0.05, rule: 'a number 0..2', float: true },
  topP: { label: 'top_p', type: 'number', min: 0, max: 1, step: 0.01, rule: 'a number 0..1', float: true },
  topK: { label: 'top_k', type: 'int', min: 0, step: 1, rule: 'an integer >= 0' },
  minP: { label: 'min_p', type: 'number', min: 0, max: 1, step: 0.01, rule: 'a number 0..1', float: true },
  repeatPenalty: { label: 'Repeat penalty', type: 'number', min: 0, max: 1e6, step: 0.01, rule: 'a number >= 0', float: true },
  numPredict: { label: 'Max output tokens', type: 'int', min: -1, step: 1, rule: 'an integer >= -1', help: '-1 = model limit' },
  gpuLayers: { label: 'GPU layers', type: 'count', min: 0, rule: 'an integer >= 0 or "auto"', help: 'auto = as many as fit' },
  threads: { label: 'CPU threads', type: 'count', min: 1, rule: 'an integer >= 1 or "auto"' },
  kvCacheType: { label: 'KV cache type', type: 'select', options: KV_CACHE_TYPES, rule: '"f16", "q8_0" or "q4_0"', help: 'q8_0 halves a long cache vs f16' },
  flashAttention: { label: 'Flash attention', type: 'bool', rule: 'true or false' },
  keepAlive: { label: 'Keep loaded', type: 'duration', rule: 'a duration like "30m" (digits then s, m or h) or -1', help: 'Ollama only', placeholder: '30m' },
};
export const KNOB_KEYS = KNOB_TABLE.map((row) => row[0]);

const knobRow = (key) => KNOB_TABLE.find((row) => row[0] === key);

// ---- static per-kind text: "runtime name · how it is applied" --------------------------------------------------------

export const KIND_LABEL = { ollama: 'Ollama', llama_server: 'llama-server' };
export const kindLabel = (kind) => KIND_LABEL[kind] ?? String(kind ?? 'server');
export const OLLAMA_NOT_REPORTED = 'Ollama does not report it';
export const NOT_REPORTED = {
  ollama: OLLAMA_NOT_REPORTED,
  llama_server: 'llama-server does not report it',
};

/** True when changing `key` restarts the server of `kind` (llama-server: every key; Ollama: all but the sampling keys). */
export function keyRestarts(kind, key) {
  if (kind !== 'ollama') return true;
  return !OLLAMA_NO_RESTART_KEYS.includes(key);
}

/** { name, how, restarts, supported } for one runtime key on one server kind. */
export function knobHow(kind, key) {
  const row = knobRow(key);
  if (!row) return { name: key, how: '', restarts: true, supported: false };
  const [, flag, flag2, env, param] = row;
  const restarts = keyRestarts(kind, key);
  if (kind === 'ollama') {
    if (env) return { name: env, how: `server env at start${key === 'kvCacheType' ? ' (needs flash attention)' : ''} — restarts the server`, restarts, supported: true };
    return {
      name: param,
      how: restarts ? `Modelfile PARAMETER ${param} on the derived model — restarts the server` : `Modelfile PARAMETER ${param} on the derived model — loads at the next load, no restart`,
      restarts, supported: true,
    };
  }
  if (!flag) return { name: '—', how: 'not supported by llama-server — refused, not dropped', restarts, supported: false };
  const names = flag2 ? `${flag} + ${flag2}` : flag;
  return { name: names, how: 'at start — restarts the server', restarts, supported: true };
}

/** The rows that are not runtime{} keys: context, parallel, bind/port. */
export function contextHow(kind) {
  return kind === 'ollama'
    ? { name: 'OLLAMA_CONTEXT_LENGTH', how: 'server env at start, and PARAMETER num_ctx on the derived model; per request only on native routes — the compat routes the harnesses use cannot carry it' }
    : { name: '--ctx-size', how: '= context × parallel, at start; read back from /props' };
}
export function parallelHow(kind) {
  return kind === 'ollama'
    ? { name: 'OLLAMA_NUM_PARALLEL', how: 'server env at start' }
    : { name: '--parallel', how: 'at start (context is divided across slots)' };
}
export function bindHow(kind) {
  return kind === 'ollama'
    ? { name: 'OLLAMA_HOST', how: 'env at start; no API key exists (LAN only with a key → llama-server, or a proxy)' }
    : { name: '--host --port --api-key', how: 'at start; the key is read from the env var named by apiKeyRef' };
}

// ---- presets (static JSON applied into the form; "Custom" = anything else) -------------------------------

/** keepAlive is left out of the llama-server form (the host refuses it there). */
export const PRESETS = [
  {
    id: 'agent', label: 'Agent · 150K, temp 0.6', contextTokens: 150000,
    runtime: { temperature: 0.6, topP: 0.95, topK: 20, minP: 0, repeatPenalty: 1.05, numPredict: -1, kvCacheType: 'q8_0', flashAttention: true, keepAlive: '30m' },
  },
  {
    id: 'chat', label: 'Chat · 32K, temp 0.7', contextTokens: 32768,
    runtime: { temperature: 0.7, topP: 0.8, topK: 40, minP: 0, repeatPenalty: 1.0, numPredict: -1, keepAlive: '5m' },
  },
  { id: 'embeddings', label: 'Embeddings', contextTokens: 8192, runtime: {} },
  { id: 'custom', label: 'Custom', contextTokens: null, runtime: null },
];

/** The preset's runtime as this kind can hold it (llama-server has no keepAlive). */
export function presetRuntime(preset, kind) {
  const out = { ...(preset?.runtime ?? {}) };
  if (kind !== 'ollama') delete out.keepAlive;
  return out;
}

const sameValue = (a, b) => a === b;

export function runtimeEquals(a, b) {
  const ka = Object.keys(a ?? {}).sort();
  const kb = Object.keys(b ?? {}).sort();
  if (ka.length !== kb.length) return false;
  return ka.every((k, i) => k === kb[i] && sameValue(a[k], b[k]));
}

/** The preset whose context and runtime equal the given pair, else 'custom'. */
export function matchPreset(kind, contextTokens, runtime) {
  for (const p of PRESETS) {
    if (p.runtime == null) continue;
    if (p.contextTokens === contextTokens && runtimeEquals(presetRuntime(p, kind), runtime ?? {})) return p.id;
  }
  return 'custom';
}

// ---- the form draft <-> runtime{} ----------------------------------------------------------------------------------

/** Draft strings from a runtime object: '' = not set, booleans as 'true'/'false'. */
export function draftFromRuntime(runtime) {
  const draft = {};
  for (const key of KNOB_KEYS) {
    const v = runtime?.[key];
    draft[key] = v === undefined || v === null ? '' : String(v);
  }
  return draft;
}

const NUMERIC = /^[+-]?(\d+\.?\d*|\.\d+)(e[+-]?\d+)?$/i;

function parseKnob(key, raw) {
  const form = KNOB_FORM[key];
  const text = String(raw ?? '').trim();
  if (text === '') return { unset: true };
  const bad = { error: `"${key}" must be ${form.rule}` };
  switch (form.type) {
    case 'number': {
      if (!NUMERIC.test(text)) return bad;
      const n = Number(text);
      return Number.isFinite(n) && n >= form.min && n <= form.max ? { value: n } : bad;
    }
    case 'int': {
      if (!/^[+-]?\d+$/.test(text)) return bad;
      const n = Number(text);
      return Number.isSafeInteger(n) && n >= form.min && n <= INT_MAX ? { value: n } : bad;
    }
    case 'count': {
      if (text.toLowerCase() === 'auto') return { value: 'auto' };
      if (!/^[+-]?\d+$/.test(text)) return bad;
      const n = Number(text);
      return Number.isSafeInteger(n) && n >= form.min && n <= INT_MAX ? { value: n } : bad;
    }
    case 'select':
      return form.options.includes(text) ? { value: text } : bad;
    case 'bool':
      return text === 'true' ? { value: true } : (text === 'false' ? { value: false } : bad);
    case 'duration':
      return text === '-1' || (text.length >= 2 && text.length <= 10 && /^\d+[smh]$/.test(text)) ? { value: text } : bad;
    default:
      return bad;
  }
}

/** Runtime.cpp check_runtime_for_kind(), by key: { key: message } for the cross-field refusals of `kind`. */
export function kindErrors(kind, runtime) {
  const out = {};
  if (kind === 'ollama') {
    if (runtime.kvCacheType && runtime.kvCacheType !== 'f16' && runtime.flashAttention !== true) {
      out.kvCacheType = `"kvCacheType" ${runtime.kvCacheType} needs "flashAttention": true on an ollama server (Ollama ignores a quantised cache without it)`;
    }
  } else if (runtime.keepAlive !== undefined) {
    out.keepAlive = '"keepAlive" is not supported by llama_server (it has no such setting; refused rather than dropped)';
  }
  return out;
}

/** The context field: '' = leave the endpoint's context alone, else an integer 1..INT_MAX. */
export function parseContext(raw) {
  const text = String(raw ?? '').trim();
  if (text === '') return { unset: true };
  if (!/^\d+$/.test(text)) return { error: CONTEXT_MESSAGE };
  const n = Number(text);
  return Number.isSafeInteger(n) && n >= 1 && n <= INT_MAX ? { value: n } : { error: CONTEXT_MESSAGE };
}

/**
 * Validate a draft ({ <key>: string }, plus `contextTokens: string`) for a server kind.
 * → { runtime (only the set keys, typed), contextTokens (number|null), errors: { <key|contextTokens>: message }, ok }.
 */
export function validateDraft(kind, draft, contextRaw = '') {
  const runtime = {};
  const errors = {};
  for (const key of KNOB_KEYS) {
    const parsed = parseKnob(key, draft?.[key]);
    if (parsed.error) errors[key] = parsed.error;
    else if (!parsed.unset) runtime[key] = parsed.value;
  }
  Object.assign(errors, Object.fromEntries(Object.entries(kindErrors(kind, runtime)).filter(([k]) => !errors[k])));
  const ctx = parseContext(contextRaw);
  if (ctx.error) errors.contextTokens = ctx.error;
  return { runtime, contextTokens: ctx.value ?? null, errors, ok: Object.keys(errors).length === 0 };
}

// ---- restart-forcing (Runtime.cpp restart_required, mirrored) -------------------------------------------------------

/** Runtime.cpp merge(): the patch's set keys win. */
export const mergeRuntime = (base, patch) => ({ ...(base ?? {}), ...(patch ?? {}) });

/** True when applying `next` over a running `current` restarts a server of `kind` (llama-server: any change). */
export function restartRequired(kind, current, next) {
  if (runtimeEquals(current, next)) return false;
  if (kind !== 'ollama') return true;
  const strip = (r) => Object.fromEntries(Object.entries(r ?? {}).filter(([k]) => !OLLAMA_NO_RESTART_KEYS.includes(k)));
  return !runtimeEquals(strip(current), strip(next));
}

/** The keys whose pending change would restart the server (for the notice's wording). */
export function restartingKeys(kind, current, next) {
  const merged = mergeRuntime(current, next);
  return KNOB_KEYS.filter((k) => !sameValue(current?.[k], merged[k]) && keyRestarts(kind, k));
}

/**
 * What "Apply" would do for an endpoint row: the saved row (contextTokens, runtime) merged over what the host runs now
 * (modelHost.status.runtime.configured + contextTokens). { restart, keys, contextChanged }.
 */
export function applyPlan(row) {
  const kind = row?.serverKind ?? row?.modelHost?.status?.kind ?? 'ollama';
  const status = row?.modelHost?.status ?? null;
  const current = status?.runtime?.configured ?? {};
  const desired = row?.runtime ?? {};
  const merged = mergeRuntime(current, desired);
  const contextChanged = row?.contextTokens != null && status?.contextTokens != null && row.contextTokens !== status.contextTokens;
  const keys = restartingKeys(kind, current, merged);
  return { restart: contextChanged || restartRequired(kind, current, merged), keys, contextChanged };
}

export const RESTART_NOTICE = 'Applying this will restart the server: running sessions on it are interrupted while it comes back.';

// ---- applied / effective (model-host-status runtime block) --------------------------------------------

/** { total, differ, rows[] } over status.runtime.applied: a knob "differs" when its read-back effective value is not the applied one. */
export function appliedSummary(row) {
  const applied = row?.modelHost?.status?.runtime?.applied;
  const rows = [];
  for (const [key, a] of Object.entries(applied && typeof applied === 'object' ? applied : {})) {
    const eff = a?.effective;
    rows.push({ key, value: a?.value, via: a?.via ?? null, effective: eff === undefined ? null : eff, differs: eff != null && !sameValue(eff, a?.value) });
  }
  return { total: rows.length, differ: rows.filter((r) => r.differs).length, rows };
}

export function appliedSummaryText(summary) {
  return `${summary.total} knob${summary.total === 1 ? '' : 's'} applied · ${summary.differ} differ`;
}

/** True when the endpoint's default model should switch to the derived model the host built. */
export function derivedModelOffer(row) {
  const derived = row?.modelHost?.status?.runtime?.derivedModel;
  return typeof derived === 'string' && derived !== '' && derived !== row?.defaultModel ? derived : null;
}

export const derivedModelWhy = 'Sampling defaults and GPU/thread numbers reach Ollama only inside this derived model — the harnesses talk to the compat routes, which cannot carry per-request options.';

// ---- the by-hand renderer: one flag table, same as the host's (ServerRecipe / Runtime.cpp) ---------------------------

// shell-safe: bare when it is only [A-Za-z0-9_@%+=:,./-], else single-quoted.
function shq(text) {
  const s = String(text);
  return /^[A-Za-z0-9_@%+=:,./-]+$/.test(s) ? s : `'${s.replace(/'/g, `'\\''`)}'`;
}

// Runtime.cpp number_text(): json(double).dump() prints 0.0 for a whole double, "0.6" otherwise.
function numberText(key, v) {
  if (typeof v !== 'number') return String(v);
  return KNOB_FORM[key]?.float && Number.isInteger(v) ? v.toFixed(1) : String(v);
}

/** Runtime.cpp set_items(): the set keys in table order → { key, value, text } where text null = emit nothing. */
function setItems(runtime) {
  const out = [];
  for (const key of KNOB_KEYS) {
    const v = runtime?.[key];
    if (v === undefined || v === null) continue;
    if (key === 'flashAttention') out.push({ key, value: v, text: v === true ? '1' : null });
    else if (v === 'auto') out.push({ key, value: v, text: null });
    else out.push({ key, value: v, text: numberText(key, v) });
  }
  return out;
}

/** Ollama server env pairs from runtime{} (Runtime.cpp ollama_runtime_env). */
export function ollamaRuntimeEnv(runtime) {
  const env = [];
  for (const { key, text } of setItems(runtime)) {
    const e = knobRow(key)[3];
    if (!e) continue;
    if (key === 'flashAttention') env.push([e, text ? '1' : '0']);
    else if (text !== null) env.push([e, text]);
  }
  return env;
}

/** Modelfile PARAMETER pairs from runtime{} (Runtime.cpp ollama_modelfile_parameters). */
export function ollamaModelfileParameters(runtime) {
  return setItems(runtime).filter(({ key, text }) => knobRow(key)[4] && text !== null).map(({ key, text }) => [knobRow(key)[4], text]);
}

/** llama-server flags from runtime{} (Runtime.cpp llama_server_runtime_args). */
export function llamaRuntimeArgs(runtime) {
  const args = [];
  for (const { key, text } of setItems(runtime)) {
    const [, flag, flag2] = knobRow(key);
    if (!flag || text === null) continue;
    if (key === 'flashAttention') { args.push(flag); continue; }
    args.push(flag, text);
    if (flag2) args.push(flag2, text);
  }
  return args;
}

// The derived-model suffix the host builds (OllamaAdmin.hpp kDerivedModelSuffix): `<model>-kaarne`.
export const DERIVED_SUFFIX = /-kaarne$/;

const ENV_NAME = /^[A-Za-z_][A-Za-z0-9_]*$/;

/**
 * The three by-hand blocks for a server Kaarne cannot change. Reads ONLY the fields named here — an apiKeyRef is rendered as
 * the env var NAME the shell expands (`--api-key "$NAME"`); no key value is ever passed in, held or printed.
 * input: { model, contextTokens, parallel = 1, bind = '127.0.0.1', port, runtime, modelStore?, apiKeyRef?, modelPath? }
 * → { env, modelfile, command, notes[] }.
 */
export function renderByHand(input) {
  const model = String(input?.model ?? '').trim() || '<model>';
  const base = model.replace(DERIVED_SUFFIX, '');
  const ctx = Number.isInteger(input?.contextTokens) && input.contextTokens > 0 ? input.contextTokens : null;
  const parallel = Number.isInteger(input?.parallel) && input.parallel > 0 ? input.parallel : 1;
  const bind = String(input?.bind || '127.0.0.1').replace(/^\[(.*)\]$/, '$1');
  const port = Number.isInteger(input?.port) ? input.port : null;
  const runtime = input?.runtime && typeof input.runtime === 'object' ? input.runtime : {};
  const hostPort = (b, p) => `${b.includes(':') ? `[${b}]` : b}:${p ?? '<port>'}`;
  const notes = [];

  // 1. Ollama: the server env line.
  const envPairs = [['OLLAMA_HOST', hostPort(bind, port ?? 11434)]];
  if (ctx) envPairs.push(['OLLAMA_CONTEXT_LENGTH', String(ctx)]);
  envPairs.push(['OLLAMA_NUM_PARALLEL', String(parallel)]);
  if (input?.modelStore) envPairs.push(['OLLAMA_MODELS', String(input.modelStore)]);
  envPairs.push(...ollamaRuntimeEnv(runtime));
  const env = `${envPairs.map(([k, v]) => `${k}=${shq(v)}`).join(' \\\n')} \\\nollama serve`;

  // 2. Ollama: the derived model (no restart for sampling).
  const lines = [`FROM ${base}`];
  for (const [name, value] of ollamaModelfileParameters(runtime)) lines.push(`PARAMETER ${name} ${value}`);
  if (ctx) lines.push(`PARAMETER num_ctx ${ctx}`);
  const modelfile = `ollama create ${shq(`${base}-kaarne`)} -f - <<'EOF'\n${lines.join('\n')}\nEOF`;

  // 3. llama-server: one command line (keepAlive has no flag — left out with a note, never silently).
  const { keepAlive, ...llamaRuntime } = runtime;
  if (keepAlive !== undefined) notes.push('keepAlive has no llama-server flag and is left out of the command.');
  const total = ctx ? ctx * parallel : null;
  const args = [
    'llama-server', '-m', input?.modelPath ? shq(input.modelPath) : '<path-to-model.gguf>',
    '--ctx-size', total ? String(total) : '<context × parallel>', '--parallel', String(parallel),
    '--host', shq(bind), '--port', port ? String(port) : '<port>',
  ];
  if (typeof input?.apiKeyRef === 'string' && ENV_NAME.test(input.apiKeyRef)) args.push('--api-key', `"$${input.apiKeyRef}"`);
  args.push('--jinja', ...llamaRuntimeArgs(llamaRuntime).map(shq));
  const command = args.join(' ');
  return { env, modelfile, command, notes };
}
