// SPDX-License-Identifier: AGPL-3.0-or-later
// The model store card of the Settings
// "Local models" panel: where the files live, "Add a model — paste a link", the resolve / download card, the models
// table with "Serve with…", and "Found elsewhere". One card per host block of GET /api/local-models.
//
// WHAT THIS PAGE MAY DO, and nothing else:
//   * queue   POST /api/runners/:runnerId/commands {kind:'model_pull', payload:{link}}            (one POST per click)
//   * confirm POST /api/runners/:runnerId/commands {kind:'model_pull_confirm', payload:{id, yes}}  (ONLY when allowed)
//   * serve   POST /api/runners/:runnerId/commands {kind:'model_serve', payload:{name, kind, port, contextTokens, …}}
// Every store mutation is a host COMMAND: the daemon never touches the store, the host does.
//
// THE TYPED YES: a download starts only after a yes typed on the device. The
// field exists on this page ONLY when the host row says sameMachine:true AND the API says the page is served to a
// loopback peer (`peerLoopback:true` at the top of the document) — the page never guesses either; any other case
// queues and says "waiting for a yes on <hostname>" with the device's own command.
//
// NO REMOVE here (removal is mark-for-deletion plus a 24 h reaper): a row shows the device line only.
// Private Hugging Face repos: a token by env-var NAME on the device (HF_TOKEN) — never pasted here, never rendered.
//
// CONTRACT ASSUMPTIONS (the host side does not exist yet; each is ONE constant or ONE field below):
//   CMD_CONFIRM          'model_pull_confirm' {id, yes}   — the host command that carries the dashboard's typed yes
//   doc.peerLoopback     boolean at the top of GET /api/local-models — "this page is served to a loopback peer"
//   host.commands        optional string[] of the command kinds the host/daemon accept; 'model_cancel' there turns the
//                        Cancel line into a button (the host may expose it); absent = Cancel is the rendered device line
//   pending[].{id,link,name,sizeBytes,maxContext?,requestedBy,requestedAt}
//   store.models[].{name,origin?,servesVia?,link?,state,downloadedBytes?,sizeBytes,quant,maxContext,reason?}
//   store.foreign[]      [{where, source?, models:[name], sizeBytes?}] — detect's foreign servers' models, read-only

import { api, friendlyMessage } from '../../api.js';
import { el, replace, badge } from '../../dom.js';
import { dataTable } from '../../ui/list.js';
import { tokenCountInput } from '../../ui/tokenCountInput.js';
import { TOKEN_HELP } from '../../lib/tokenCount.js';
import { num, gbText, tokensText, fitRow } from './localModelsFit.js';
import { subPanel, sectionCard } from './subPanel.js';

export const CMD_PULL = 'model_pull';
export const CMD_CONFIRM = 'model_pull_confirm';
export const CMD_SERVE = 'model_serve';
export const CMD_CANCEL = 'model_cancel';

export const commandsPath = (runnerId) => `/api/runners/${encodeURIComponent(runnerId)}/commands`;
/** Where the per-model settings live; that screen owns the route, this is the one seam to change. */
export const modelSettingsHref = (runnerId, name) => `#/settings/local-models/${encodeURIComponent(runnerId)}/${encodeURIComponent(name)}`;

export const HF_TOKEN_NOTE = 'Private repos: a token by env-var NAME on the device (HF_TOKEN) — never pasted here.';
export const REMOVE_ON_DEVICE = (name) => `remove on the device: kaarne model-host rm ${name}`;
export const CONFIRM_ON_DEVICE = (id) => `kaarne model-host pull --confirm ${id}`;
export const CANCEL_ON_DEVICE = 'cancel on the device: stop the pull in the terminal where `kaarne model-host pull` runs, or leave it unconfirmed';
export const waitingForYes = (hostname) => `waiting for a yes on ${hostname}`;

const POLL_MS = 3000;
const MIN_SAMPLE_GAP_MS = 1000;

const mono = (text) => el('span', { class: 'mono' }, text);
const muted = (text) => el('span', { class: 'muted' }, text);
const KIND_LABEL = { ollama: 'Ollama', llama_server: 'llama-server' };
const kindLabel = (k) => KIND_LABEL[k] ?? String(k ?? 'server');

// ---- pure: the link ------------------------------------------------------------------------------------------

const SECRET_LIKE = /\bhf_[A-Za-z0-9]{16,}|[?&](access_)?token=|\bBearer\s+\S|:\/\/[^/\s]*:[^/\s]*@/i;

/**
 * What the paste field accepts: an Ollama library name, `hf.co/<user>/<repo>[:<quant>]`, or an
 * https://huggingface.co/<user>/<repo> URL (rewritten to the hf.co form). A direct .gguf URL is refused in v1 (Ollama is
 * the only downloader). A token-looking string is refused WITHOUT being echoed. Returns { ok, link } | { ok:false, error }.
 */
export function classifyLink(input) {
  const raw = String(input ?? '').trim();
  if (!raw) return { ok: false, error: 'Paste a link first.' };
  if (SECRET_LIKE.test(raw)) {
    return { ok: false, error: 'That looks like it carries a token. A token goes on the device as an env-var NAME (HF_TOKEN), never into this page.' };
  }
  if (/\s/.test(raw)) return { ok: false, error: 'A link has no spaces.' };
  const web = /^https?:\/\/(?:www\.)?huggingface\.co\/([^/?#]+)\/([^/?#]+)(?:\/(.*))?$/i.exec(raw);
  if (web) {
    const rest = web[3] ?? '';
    if (/\.gguf(?:[?#].*)?$/i.test(rest) || /^resolve\//.test(rest)) return directGguf();
    return { ok: true, link: `hf.co/${web[1]}/${web[2]}` };
  }
  if (/^https?:\/\//i.test(raw)) return /\.gguf(?:[?#].*)?$/i.test(raw) ? directGguf() : { ok: false, error: 'Only Hugging Face repo links, hf.co references and Ollama library names are accepted.' };
  if (/^hf\.co\/[^/\s:]+\/[^/\s:]+(?::[A-Za-z0-9_.-]+)?$/i.test(raw)) return { ok: true, link: raw };
  if (/^[a-z0-9][a-z0-9._-]*(?:\/[a-z0-9][a-z0-9._-]*)?(?::[a-z0-9][a-z0-9._-]*)?$/i.test(raw) && !/\.gguf$/i.test(raw) && !/^hf\.co\b/i.test(raw)) {
    return { ok: true, link: raw };
  }
  return { ok: false, error: 'Not a link this page knows: use an Ollama library name (qwen3.6:27b) or hf.co/<user>/<repo>:<quant>.' };
}

function directGguf() {
  return { ok: false, error: 'A direct .gguf URL is not supported in v1: Ollama is the only downloader. Paste hf.co/<user>/<repo>:<quant> instead.' };
}

const sameLink = (a, b) => String(a ?? '').trim().toLowerCase() === String(b ?? '').trim().toLowerCase() && !!String(a ?? '').trim();

// ---- pure: the typed yes -------------------------------------------------------------------------------------

/** The typed-yes rule, as one function: the host says sameMachine:true AND the API says this page's peer is loopback. */
export function canTypeYes(host, doc) {
  return host?.sameMachine === true && doc?.peerLoopback === true;
}

export const isTypedYes = (text) => String(text ?? '').trim().toLowerCase() === 'yes';

// ---- pure: progress, rate, eta -------------------------------------------------------------------------------

/** Bytes/s from the last two samples [{t(ms), bytes}]; null with fewer than two, a gap under 1 s, or a counter that went back. */
export function rateFromSamples(samples) {
  if (!Array.isArray(samples) || samples.length < 2) return null;
  const a = samples[samples.length - 2];
  const b = samples[samples.length - 1];
  const dt = (b.t - a.t) / 1000;
  if (!(dt >= MIN_SAMPLE_GAP_MS / 1000) || !(b.bytes >= a.bytes)) return null;
  return (b.bytes - a.bytes) / dt;
}

export function rateText(bytesPerSecond) {
  if (bytesPerSecond == null) return 'measuring…';
  const mb = bytesPerSecond / 1e6;
  return `${mb >= 10 ? Math.round(mb) : mb.toFixed(1)} MB/s`;
}

export function etaText(remainingBytes, bytesPerSecond) {
  if (num(remainingBytes) == null || !(bytesPerSecond > 0)) return null;
  const s = Math.max(1, Math.round(remainingBytes / bytesPerSecond));
  if (s >= 3600) return `${Math.floor(s / 3600)} h ${Math.floor((s % 3600) / 60)} m`;
  if (s >= 60) return `${Math.floor(s / 60)} m ${String(s % 60).padStart(2, '0')} s`;
  return `${s} s`;
}

// ---- pure: the Serve with… form ------------------------------------------------------------------------------

/** Runtime presets the form offers (static, no schema). The per-model settings screen owns the full knob table. */
export const SERVE_PRESETS = {
  none: { label: 'No preset', contextTokens: null, runtime: null },
  agent: { label: 'Agent — 150K, temperature 0.6', contextTokens: 150000, runtime: { temperature: 0.6 } },
  chat: { label: 'Chat — 32K, temperature 0.7', contextTokens: 32000, runtime: { temperature: 0.7 } },
  embeddings: { label: 'Embeddings — 8K', contextTokens: 8192, runtime: {} },
};

// The host's own validator words these (ModelHostProcess.cpp parse_host_config: `"port" must be an integer 1..65535`);
// the page refuses the same values with the same sentence, before anything is posted.
export const PORT_MESSAGE = '"port" must be an integer 1..65535';
export const CONTEXT_MESSAGE = '"contextTokens" must be an integer 1..16777216';
export const PARALLEL_MESSAGE = '"parallel" must be an integer 1..256';
export const KIND_MESSAGE = '"kind" must be "ollama" or "llama_server"';

const SERVE_CONTEXT_MAX = 1 << 24; // the host's int_field("contextTokens", true, 1, 1 << 24)
const wholeNumber = (v) => /^\s*\d+\s*$/.test(String(v ?? '')) ? Number(String(v).trim()) : null;

/** { ok, payload } | { ok:false, errors:{field:message} }. `values` are the raw strings of the form. */
export function validateServe(name, values) {
  const errors = {};
  const kind = values.kind === 'llama-server' ? 'llama_server' : values.kind;
  if (kind !== 'ollama' && kind !== 'llama_server') errors.kind = KIND_MESSAGE;
  const port = wholeNumber(values.port);
  if (port == null || port < 1 || port > 65535) errors.port = PORT_MESSAGE;
  const ctx = wholeNumber(values.contextTokens);
  if (ctx == null || ctx < 1 || ctx > SERVE_CONTEXT_MAX) errors.contextTokens = CONTEXT_MESSAGE;
  let parallel = null;
  if (String(values.parallel ?? '').trim() !== '') {
    parallel = wholeNumber(values.parallel);
    if (parallel == null || parallel < 1 || parallel > 256) errors.parallel = PARALLEL_MESSAGE;
  }
  if (Object.keys(errors).length) return { ok: false, errors };
  const payload = { name, kind, port, contextTokens: ctx };
  if (parallel != null) payload.parallel = parallel;
  const preset = SERVE_PRESETS[values.preset]?.runtime;
  if (preset && Object.keys(preset).length) payload.runtime = { ...preset };
  return { ok: true, payload };
}

// ---- the per-render state (kept across the panel's repaints) -----------------------------------------------------

/**
 * One per renderLocalModels call. Holds what a repaint must not lose: requests this page queued, byte samples for
 * the download rate, the half-typed fields, and the poll timer. `now` / `schedule` / `pollMs` are test seams.
 */
export function createStoreState({ now = () => Date.now(), pollMs = POLL_MS, schedule = (fn, ms) => setTimeout(fn, ms), cancel = (t) => clearTimeout(t) } = {}) {
  return {
    now, pollMs, schedule, cancel,
    tracked: new Map(), // runnerId -> [{ link, commandId, seen }]
    samples: new Map(), // `${runnerId}:${name}` -> [{ t, bytes }]
    drafts: new Map(), // field key -> text
    open: new Set(), // serve forms that are open (`${runnerId}:${name}`)
    busy: new Set(), // in-flight POST keys
    errors: new Map(), // key -> message
    focused: 0,
    timer: null,
  };
}

function sample(state, host) {
  const t = state.now();
  for (const m of host.store?.models ?? []) {
    if (m.state !== 'downloading' || num(m.downloadedBytes) == null) continue;
    const key = `${host.runnerId}:${m.name}`;
    const list = state.samples.get(key) ?? [];
    const last = list[list.length - 1];
    if (last && t - last.t < MIN_SAMPLE_GAP_MS) continue;
    list.push({ t, bytes: num(m.downloadedBytes) });
    state.samples.set(key, list.slice(-2));
  }
}

const isActive = (host) => (host.pendingDownloads ?? []).length > 0 || (host.store?.models ?? []).some((m) => m.state === 'downloading');

function armPoll(state, hosts, reload) {
  if (state.timer != null) { state.cancel(state.timer); state.timer = null; }
  if (!(state.pollMs > 0) || !reload) return;
  const anyTracked = [...state.tracked.values()].some((l) => l.some((r) => !r.dismissed));
  if (!hosts.some(isActive) && !anyTracked) return;
  const tick = () => {
    state.timer = null;
    // Never repaint under a field the person is typing in.
    if (state.focused > 0 || state.busy.size > 0) { state.timer = state.schedule(tick, state.pollMs); return; }
    reload();
  };
  state.timer = state.schedule(tick, state.pollMs);
  state.timer?.unref?.();
}

// ---- one download request: the stage it is in ------------------------------------------------------------------

/**
 * Where a request for `link` is on `host`: queued (posted, the host has not reported it) -> waiting_yes (a
 * pendingDownloads entry) -> downloading (a store model carrying the link) -> ready. 'gone' = it was seen and then
 * disappeared from every list (cancelled on the device, or failed there).
 */
export function requestStage(host, link, seen = false) {
  const pending = (host.pendingDownloads ?? []).find((p) => sameLink(p.link, link));
  if (pending) return { stage: 'waiting_yes', pending };
  const model = (host.store?.models ?? []).find((m) => sameLink(m.link, link));
  if (model?.state === 'downloading') return { stage: 'downloading', model };
  if (model?.state === 'ready') return { stage: 'ready', model };
  if (model) return { stage: 'failed', model };
  return { stage: seen ? 'gone' : 'queued' };
}

const STAGE_BADGE = {
  queued: ['neutral', 'queued'],
  waiting_yes: ['warning', 'waiting for a yes'],
  downloading: ['info', 'downloading'],
  ready: ['good', 'ready'],
  gone: ['warning', 'no longer reported'],
  failed: ['critical', 'unusable'],
};

function fitCell(host, sizeBytes, maxContext) {
  if (num(sizeBytes) == null) return muted('resolving…');
  const row = fitRow({ device: host.device ?? null, weightsBytes: sizeBytes, contextTokens: maxContext ?? null });
  if (row.fits === true) return el('span', {}, badge('good', 'fits'), row.speed ? [' ', muted(`${row.speed} (estimate)`)] : null);
  if (row.fits === false) return el('span', {}, badge('critical', 'does not fit'), ' ', muted(row.reason ?? ''));
  return el('span', {}, badge('neutral', 'unknown'), row.reason ? [' ', muted(row.reason)] : null);
}

function progressBlock(state, host, model) {
  const done = num(model.downloadedBytes);
  const total = num(model.sizeBytes);
  const key = `${host.runnerId}:${model.name}`;
  const rate = rateFromSamples(state.samples.get(key));
  const pct = done != null && total ? Math.min(100, Math.round((done / total) * 100)) : null;
  const eta = etaText(total != null && done != null ? total - done : null, rate);
  return el('div', { class: 'local-models-progress', 'data-pct': pct ?? '' },
    el('div', { class: 'meter', role: 'progressbar', 'aria-valuenow': pct ?? '', 'aria-valuemin': '0', 'aria-valuemax': '100' },
      el('div', { class: 'meter-fill', style: { width: `${pct ?? 0}%` } })),
    el('span', { class: 'field-help local-models-progress-text' },
      done != null && total != null ? `${gbText(done)} / ${gbText(total)}` : 'size not reported',
      ' · ', rateText(rate), eta ? ` · ${eta} left` : ''));
}

// ---- the typed-yes block ------------------------------------------------------------------------------------

function yesBlock(state, host, doc, pending, ctx) {
  const hostname = host.device?.hostname ?? host.label ?? host.runnerId;
  if (!canTypeYes(host, doc)) {
    return el('div', { class: 'local-models-yes-wait', 'data-yes': 'queue-only' },
      el('p', { class: 'field-help' }, waitingForYes(hostname), '. Give it on that device:'),
      el('p', {}, mono(CONFIRM_ON_DEVICE(pending.id))));
  }
  const key = `yes:${host.runnerId}:${pending.id}`;
  const input = el('input', {
    type: 'text', class: 'local-models-yes mono', autocomplete: 'off', spellcheck: 'false', placeholder: 'type yes',
    'aria-label': `Type yes to start the download of ${pending.name ?? pending.link}`, value: state.drafts.get(key) ?? '',
  });
  const go = el('button', { class: 'btn btn-primary local-models-yes-go', type: 'button', disabled: !isTypedYes(input.value) },
    'Yes — start the download');
  input.addEventListener('input', () => {
    state.drafts.set(key, input.value);
    go.disabled = !isTypedYes(input.value) || state.busy.has(key);
  });
  trackFocus(state, input);
  go.addEventListener('click', async () => {
    if (!isTypedYes(input.value) || state.busy.has(key)) return;
    state.busy.add(key);
    go.disabled = true;
    state.errors.delete(key);
    try {
      await api.post(commandsPath(host.runnerId), { kind: CMD_CONFIRM, payload: { id: pending.id, yes: 'yes' } });
      state.drafts.delete(key);
    } catch (e) {
      state.errors.set(key, friendlyMessage(e));
    } finally {
      state.busy.delete(key);
    }
    ctx.reload?.();
  });
  return el('div', { class: 'local-models-yes-block', 'data-yes': 'field' },
    el('p', { class: 'field-help' }, `This is ${hostname}: type yes here to start the download. A yes typed on this device is the only thing that starts it.`),
    el('div', { class: 'chip-row' }, input, go),
    state.errors.has(key) ? el('p', { class: 'field-error' }, state.errors.get(key)) : null);
}

function trackFocus(state, input) {
  input.addEventListener('focus', () => { state.focused += 1; });
  input.addEventListener('blur', () => { state.focused = Math.max(0, state.focused - 1); });
}

function cancelBlock(state, host, pending, ctx) {
  if (Array.isArray(host.commands) && host.commands.includes(CMD_CANCEL)) {
    const key = `cancel:${host.runnerId}:${pending.id}`;
    const btn = el('button', { class: 'btn btn-small local-models-cancel', type: 'button' }, 'Cancel');
    btn.addEventListener('click', async () => {
      if (state.busy.has(key)) return;
      state.busy.add(key);
      btn.disabled = true;
      try { await api.post(commandsPath(host.runnerId), { kind: CMD_CANCEL, payload: { id: pending.id } }); } catch (e) { state.errors.set(key, friendlyMessage(e)); } finally { state.busy.delete(key); }
      ctx.reload?.();
    });
    return btn;
  }
  return el('p', { class: 'field-help local-models-cancel-line' }, CANCEL_ON_DEVICE);
}

// ---- the resolve / download card ------------------------------------------------------------------------------

function requestCard(state, host, doc, ctx, { link, name, stage, pending, model, askedBy, dismiss }) {
  const [tone, label] = STAGE_BADGE[stage] ?? ['neutral', stage];
  const hostname = host.device?.hostname ?? host.label ?? host.runnerId;
  const size = pending?.sizeBytes ?? model?.sizeBytes ?? null;
  const rows = [
    el('dt', {}, 'Link'), el('dd', {}, mono(link)),
    el('dt', {}, 'Size'), el('dd', {}, num(size) != null ? mono(gbText(size)) : muted('resolving…')),
    el('dt', {}, 'Fits here?'), el('dd', {}, fitCell(host, size, pending?.maxContext ?? model?.maxContext)),
    askedBy ? [el('dt', {}, 'Asked by'), el('dd', {}, askedBy)] : null,
  ];
  const body = [];
  if (stage === 'queued') {
    body.push(el('p', { class: 'field-help' }, host.state === 'running'
      ? 'Queued — the model host picks the request up on its next poll and asks for a yes.'
      : `Queued — the model host on ${hostname} is not running; it picks the request up when it starts.`));
  } else if (stage === 'waiting_yes') {
    body.push(yesBlock(state, host, doc, pending, ctx), cancelBlock(state, host, pending, ctx));
  } else if (stage === 'downloading') {
    body.push(progressBlock(state, host, model));
  } else if (stage === 'ready') {
    body.push(el('p', { class: 'field-help' }, 'In the store — see the table below.'));
  } else if (stage === 'gone') {
    body.push(el('p', { class: 'field-help' }, 'The host no longer reports this request: it was cancelled or failed on the device.'));
  } else if (stage === 'failed') {
    body.push(el('p', { class: 'field-help' }, model?.reason ?? 'The host reports this model as unusable.'));
  }
  const card = el('div', { class: 'local-models-resolve child', 'data-stage': stage, 'data-link': link },
    el('div', { class: 'local-models-server-head chip-row' }, badge(tone, label), el('strong', {}, name ?? link),
      stage === 'waiting_yes' ? badge('warning', waitingForYes(hostname)) : null),
    el('dl', { class: 'kv local-models-kv' }, rows), body);
  if (dismiss) {
    const x = el('button', { class: 'btn btn-small local-models-dismiss', type: 'button' }, 'Dismiss');
    x.addEventListener('click', () => { dismiss(); ctx.repaint?.(); });
    card.append(x);
  }
  return card;
}

function requestCards(state, host, doc, ctx) {
  const tracked = (state.tracked.get(host.runnerId) ?? []).filter((r) => !r.dismissed);
  const cards = [];
  const shown = new Set();
  for (const r of tracked) {
    const s = requestStage(host, r.link, r.seen);
    if (s.stage !== 'queued' && s.stage !== 'gone') r.seen = true;
    shown.add(r.link.toLowerCase());
    cards.push(requestCard(state, host, doc, ctx, {
      link: r.link, name: s.pending?.name ?? s.model?.name ?? null, ...s, askedBy: s.pending?.requestedBy ?? 'this page',
      dismiss: s.stage === 'ready' || s.stage === 'gone' || s.stage === 'queued' || s.stage === 'failed' ? () => { r.dismissed = true; } : null,
    }));
  }
  // Requests nobody on this page made (an agent session's) still wait for the same yes.
  for (const p of host.pendingDownloads ?? []) {
    if (shown.has(String(p.link ?? '').toLowerCase())) continue;
    cards.push(requestCard(state, host, doc, ctx, { link: p.link, name: p.name, stage: 'waiting_yes', pending: p, askedBy: p.requestedBy ?? null }));
  }
  return cards;
}

// ---- Add a model ---------------------------------------------------------------------------------------------

function addBlock(state, host, ctx) {
  const key = `link:${host.runnerId}`;
  const hostname = host.device?.hostname ?? host.label ?? host.runnerId;
  const hasStore = !!host.device?.store;
  const input = el('input', {
    type: 'text', class: 'local-models-link mono', autocomplete: 'off', spellcheck: 'false',
    placeholder: 'hf.co/unsloth/Qwen3-Coder-30B-A3B-Instruct-GGUF:Q4_K_M or qwen3.6:27b',
    'aria-label': 'Model link', value: state.drafts.get(key) ?? '', disabled: !hasStore,
  });
  const error = el('p', { class: 'field-error local-models-link-error' });
  error.hidden = true;
  const showError = (msg) => { error.textContent = msg ?? ''; error.hidden = !msg; };
  if (state.errors.has(key)) showError(state.errors.get(key));
  const go = el('button', { class: 'btn btn-primary local-models-download', type: 'button', disabled: !hasStore }, 'Download');
  input.addEventListener('input', () => { state.drafts.set(key, input.value); showError(null); });
  trackFocus(state, input);
  go.addEventListener('click', async () => {
    if (state.busy.has(key)) return;
    const link = classifyLink(input.value);
    if (!link.ok) { showError(link.error); return; }
    state.busy.add(key);
    go.disabled = true;
    state.errors.delete(key);
    try {
      const res = await api.post(commandsPath(host.runnerId), { kind: CMD_PULL, payload: { link: link.link } });
      const list = state.tracked.get(host.runnerId) ?? [];
      list.push({ link: link.link, commandId: res?.commandId ?? null, seen: false });
      state.tracked.set(host.runnerId, list);
      state.drafts.delete(key);
    } catch (e) {
      state.errors.set(key, friendlyMessage(e));
    } finally {
      state.busy.delete(key);
    }
    ctx.reload?.();
  });
  return el('div', { class: 'local-models-add' },
    el('h3', {}, 'Add a model — paste a link'),
    el('div', { class: 'chip-row' }, input, go),
    error,
    hasStore ? null : el('p', { class: 'field-help' }, `${hostname} has no model store set, so nothing can be added to it yet.`),
    el('p', { class: 'field-help' },
      'Accepted: an Ollama library name (qwen3.6:27b), a hf.co/<user>/<repo>:<quant> reference or a huggingface.co repo link. ',
      `Nothing is fetched until a yes is typed on ${hostname}. `, HF_TOKEN_NOTE));
}

// ---- where the files live --------------------------------------------------------------------------------------

function storeFacts(host) {
  const store = host.device?.store ?? null;
  const downloading = (host.store?.models ?? []).filter((m) => m.state === 'downloading');
  const inFlight = downloading.reduce((n, m) => n + (num(m.sizeBytes) ?? 0), 0);
  const disk = store
    ? [`${gbText(store.usedBytes)} used · ${gbText(store.freeBytes)} free`, inFlight > 0 ? ` · ${gbText(inFlight)} downloading` : '']
    : null;
  return el('dl', { class: 'kv local-models-kv' },
    el('dt', {}, 'Store folder'), el('dd', {}, store ? mono(store.path) : muted('no model store set on this host')),
    el('dt', {}, 'Layout'), el('dd', {}, mono('blobs/sha256-…'), muted(' the GGUF bytes, one copy'), ' · ', mono('manifests/…'), muted(' name → blob'), ' · ', mono('kaarne/<model>.json'), muted(' kaarne\'s card')),
    store ? [el('dt', {}, 'Disk'), el('dd', {}, disk)] : null);
}

// ---- the models table -------------------------------------------------------------------------------------------

/** Endpoints that serve `modelName` through one of this host's servers ("used by"). */
export function usedByEndpoints(doc, host, modelName) {
  const serving = new Set((host.servers ?? []).filter((s) => (s.models ?? []).some((m) => m.name === modelName)).map((s) => s.id));
  return (doc.endpoints ?? []).filter((e) => e.hostRunnerId === host.runnerId && serving.has(e.serverId)).map((e) => e.name);
}

function modelState(state, host, m) {
  if (m.state === 'ready') return badge('good', 'ready');
  if (m.state === 'downloading') return el('div', {}, badge('info', 'downloading'), progressBlock(state, host, m));
  return el('span', {}, badge('critical', m.state === 'card-invalid' ? 'card invalid' : 'unusable'), m.reason ? [' ', muted(m.reason)] : null);
}

function serveForm(state, host, m, ctx) {
  const key = `${host.runnerId}:${m.name}`;
  const via = (Array.isArray(m.servesVia) && m.servesVia.length ? m.servesVia : ['ollama', 'llama_server']);
  const get = (f, d) => state.drafts.get(`serve:${key}:${f}`) ?? d;
  const set = (f, v) => state.drafts.set(`serve:${key}:${f}`, v);
  const kind = el('select', { class: 'local-models-serve-kind', 'aria-label': 'Runtime' },
    via.map((k) => el('option', { value: k, selected: get('kind', via[0]) === k }, kindLabel(k))));
  const port = el('input', { type: 'text', inputmode: 'numeric', class: 'local-models-serve-port mono', 'aria-label': 'Port', value: get('port', '8080'), autocomplete: 'off' });
  // 32K / 150K shorthand; validateServe() receives the canonical integer digits and still enforces
  // 1..1<<24 on submit; the widget carries the same cap so "17M" shows its error inline as typed, not only on submit.
  const contextField = tokenCountInput({ label: 'Context', value: get('contextTokens', String(Math.min(num(m.maxContext) ?? 32768, 32768))),
    min: 1, max: SERVE_CONTEXT_MAX, allowBlank: true, blankText: '', ariaLabel: 'Context tokens', className: 'local-models-serve-context', help: TOKEN_HELP });
  const context = contextField.input;
  const preset = el('select', { class: 'local-models-serve-preset', 'aria-label': 'Runtime preset' },
    Object.entries(SERVE_PRESETS).map(([id, p]) => el('option', { value: id, selected: get('preset', 'none') === id }, p.label)));
  const errors = el('div', { class: 'local-models-serve-errors' });
  const submit = el('button', { class: 'btn btn-primary local-models-serve-go', type: 'button' }, 'Add server entry');
  for (const [f, node] of [['kind', kind], ['port', port], ['contextTokens', context], ['preset', preset]]) {
    node.addEventListener('input', () => {
      set(f, f === 'contextTokens' ? contextField.integerText() : node.value);
      if (f === 'preset') {
        const p = SERVE_PRESETS[node.value];
        if (p?.contextTokens) { context.value = String(p.contextTokens); set('contextTokens', context.value); contextField.read(); } // redraw the preview
      }
    });
    node.addEventListener('change', () => node.dispatchEvent(new Event('input')));
    trackFocus(state, node);
  }
  const showErrors = (list) => replace(errors, list.map((msg) => el('p', { class: 'field-error' }, msg)));
  if (state.errors.has(`serve:${key}`)) showErrors([state.errors.get(`serve:${key}`)]);
  submit.addEventListener('click', async () => {
    const busyKey = `serve:${key}`;
    if (state.busy.has(busyKey)) return;
    const check = validateServe(m.name, { kind: kind.value, port: port.value, contextTokens: contextField.integerText(), preset: preset.value });
    if (!check.ok) { showErrors(Object.values(check.errors)); return; }
    showErrors([]);
    state.busy.add(busyKey);
    submit.disabled = true;
    try {
      await api.post(commandsPath(host.runnerId), { kind: CMD_SERVE, payload: check.payload });
      state.open.delete(key);
      for (const f of ['kind', 'port', 'contextTokens', 'preset']) state.drafts.delete(`serve:${key}:${f}`);
      state.errors.delete(busyKey);
    } catch (e) {
      state.errors.set(busyKey, friendlyMessage(e));
    } finally {
      state.busy.delete(busyKey);
    }
    ctx.reload?.();
  });
  return el('div', { class: 'local-models-serve child', 'data-model': m.name },
    el('strong', {}, `Serve ${m.name} with…`),
    el('div', { class: 'chip-row' },
      el('label', { class: 'field' }, el('span', {}, 'Runtime'), kind),
      el('label', { class: 'field' }, el('span', {}, 'Port'), port),
      contextField.node,
      el('label', { class: 'field' }, el('span', {}, 'Preset'), preset)),
    errors, submit,
    el('p', { class: 'field-help' }, 'Writes a server entry into the host\'s model-host.json; the host starts it. Nothing is downloaded.'));
}

function modelsTable(state, host, doc, ctx) {
  const models = host.store?.models ?? [];
  const serveForms = [];
  const table = dataTable({
    rows: models,
    emptyText: 'No model in this host\'s store yet.',
    columns: [
      { label: 'Model', render: (m) => el('span', {}, el('strong', {}, m.name)) },
      { label: 'Origin', render: (m) => m.origin ?? muted('—') },
      { label: 'Size', className: 'num', headerClassName: 'num', render: (m) => gbText(m.sizeBytes) },
      { label: 'Quant', render: (m) => m.quant ?? '—' },
      { label: 'Max ctx', className: 'num', headerClassName: 'num', render: (m) => (m.maxContext ? tokensText(m.maxContext) : '—') },
      { label: 'Serves via', render: (m) => (Array.isArray(m.servesVia) && m.servesVia.length ? el('span', { class: 'chip-row' }, m.servesVia.map((k) => badge('info', kindLabel(k)))) : muted('—')) },
      { label: 'Used by endpoints', render: (m) => { const u = usedByEndpoints(doc, host, m.name); return u.length ? u.join(', ') : muted('—'); } },
      { label: 'State', render: (m) => modelState(state, host, m) },
      { label: '', render: (m) => modelActions(state, host, m, ctx, serveForms) },
    ],
  });
  return el('div', { class: 'local-models-store-models' }, table, serveForms);
}

function modelActions(state, host, m, ctx, serveForms) {
  const key = `${host.runnerId}:${m.name}`;
  const out = [];
  if (m.state === 'ready') {
    out.push(el('a', { class: 'btn btn-small local-models-model-settings', href: modelSettingsHref(host.runnerId, m.name) }, 'Settings'));
    const serve = el('button', { class: 'btn btn-small local-models-serve-open', type: 'button', 'aria-expanded': state.open.has(key) ? 'true' : 'false' }, 'Serve with…');
    serve.addEventListener('click', () => {
      if (state.open.has(key)) state.open.delete(key); else state.open.add(key);
      ctx.repaint?.();
    });
    out.push(' ', serve);
    if (state.open.has(key)) serveForms.push(serveForm(state, host, m, ctx));
  }
  // No Remove button in v1: the device line only.
  out.push(el('div', { class: 'field-help local-models-remove-line' }, REMOVE_ON_DEVICE(m.name)));
  return out;
}

// ---- found elsewhere ---------------------------------------------------------------------------------------------

/** Foreign servers' models, read-only: host.store.foreign when the host reports it, else the unmanaged servers' pulled lists. */
export function foreignRows(host) {
  const reported = Array.isArray(host.store?.foreign) ? host.store.foreign : [];
  if (reported.length) {
    return reported.map((f) => ({ where: f.where, source: f.source ?? null, models: f.models ?? [], sizeBytes: f.sizeBytes ?? null }));
  }
  return (host.servers ?? []).filter((s) => s.managed === false).map((s) => ({
    where: `${kindLabel(s.kind)}${s.location ? ` · ${s.location}` : ''}`,
    source: s.baseUrl ?? null,
    models: [...new Set([...(s.pulled ?? []), ...(s.models ?? []).map((m) => m.name)])],
    sizeBytes: null,
  })).filter((r) => r.models.length);
}

function foreignBlock(host) {
  const rows = foreignRows(host);
  if (!rows.length) return null;
  return el('div', { class: 'local-models-foreign-models' },
    el('h3', {}, 'Found elsewhere, not in the store'),
    dataTable({
      rows,
      columns: [
        { label: 'Where', render: (r) => el('span', {}, mono(r.where), r.source ? [' ', badge('neutral', r.source)] : null) },
        { label: 'Models', render: (r) => r.models.join(' · ') },
        { label: 'Size', className: 'num', headerClassName: 'num', render: (r) => gbText(r.sizeBytes) },
      ],
    }),
    el('p', { class: 'field-help' }, 'Read-only. These belong to a server kaarne did not start; kaarne lists them and changes nothing.'));
}

// ---- the card ----------------------------------------------------------------------------------------------------

/**
 * The model store card of one host. ctx: { doc, state, reload() (re-GET + repaint), repaint() (repaint, no GET) }.
 * Records one byte sample per downloading model (the rate needs two) and arms the poll while anything is in flight.
 */
export function mountModelStore(host, ctx) {
  const { doc, state } = ctx;
  sample(state, host);
  const hostname = host.device?.hostname ?? host.label ?? host.runnerId;
  const summary = (() => {
    const models = host.store?.models ?? [];
    const dl = models.filter((m) => m.state === 'downloading').length;
    return `${models.length} model${models.length === 1 ? '' : 's'}${dl ? ` · ${dl} downloading` : ''}`;
  })();
  const card = sectionCard('local-models-store',
    el('div', { class: 'local-models-store-body' },
      storeFacts(host),
      addBlock(state, host, ctx),
      requestCards(state, host, doc, ctx),
      el('h3', {}, 'Models in the store'),
      modelsTable(state, host, doc, ctx),
      el('p', { class: 'field-help local-models-remove-help' },
        'Models are removed on the device, not from this page: each row names the command to run there.'),
      foreignBlock(host)));
  card.setAttribute('data-store-host', host.runnerId);
  // "Model store" and its hint are the header bar above (the count is its action chip); the card below has no title.
  return subPanel({
    key: `local-models-store-${host.runnerId}`, title: 'Model store', summary: `${hostname} · one list of models, whichever runtime serves them`,
    actions: el('span', { class: 'chip-row' }, muted(summary)), body: card,
  }).element;
}

/** (Re)arm the poll after a paint. Called once per paint by the panel with every host block. */
export function schedulePoll(state, hosts, reload) {
  armPoll(state, hosts, reload);
}
