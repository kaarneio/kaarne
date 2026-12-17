// SPDX-License-Identifier: AGPL-3.0-or-later
// The Settings "Local models" panel, admin only.
// READ-ONLY by construction: its only request is GET /api/local-models (+ GET /api/status for the roles strip). It
// has no download button, no start button and no form: "Start the model host on this device" SHOWS the command to
// run in a terminal on that device, "Detect again" re-reads the same route. A download needs a yes typed on the
// device itself, so a pending request is listed here and nothing more.
//
// Shape of GET /api/local-models: see web/mock/local-models.json.
// Sections: the "This Kaarne runs as" strip, one card per host (device, servers as child cards, store models,
// pending requests, the fit table), the endpoints that point at a host, and the commands that start one.

import { api, friendlyMessage, MOCK } from '../../api.js';
import { el, replace, notice, badge, codeBlock } from '../../dom.js';
import { dataTable } from '../../ui/list.js';
import { subPanel, sectionCard } from './subPanel.js'; // header bar above, one titleless card in the body
import {
  num, gbText, tokensText, hostFitRows, placementText, localModelsSummary, contextMatch,
} from './localModelsFit.js';

// ---- model store mount: the model store child mount — import --------------------------------------
import { createStoreState, mountModelStore, schedulePoll } from './localModelsStore.js';
// ---- end model store mount ------------------------------------------------------------------------
// ---- runtime settings mount: the per-model runtime settings section — import ----------------------
import { createSettingsState, invalidateSettings, mountModelSettings } from './localModelsSettings.js';
// ---- end runtime settings mount -------------------------------------------------------------------

export const LOCAL_MODELS_PATH = '/api/local-models';
export const STATUS_PATH = '/api/status';

// The commands this page shows and never runs.
export const CMD_SETUP_MODEL_HOST = 'kaarne setup --role model-host';
export const CMD_DESKTOP = 'kaarne desktop';
export const CMD_START_HOST = 'kaarne model-host run --detach';

export const FOREIGN_WORDING = 'not started by a kaarne host — kaarne cannot change it';

const SERVER_KIND_LABEL = { ollama: 'Ollama', llama_server: 'llama-server' };
const STATE_TONE = { running: 'good', starting: 'info', stopped: 'neutral', failed: 'critical', unreachable: 'critical' };

const kindLabel = (kind) => SERVER_KIND_LABEL[kind] ?? String(kind ?? 'server');
const mono = (text) => el('span', { class: 'mono' }, text);
const muted = (text) => el('span', { class: 'muted' }, text);

/** The role names of "This Kaarne runs as": /api/status `roles` (strings) when the daemon sends them, else just the daemon itself. */
export function rolesFromStatus(status) {
  const roles = Array.isArray(status?.roles) ? status.roles.filter((r) => typeof r === 'string' && r) : [];
  return roles.length ? roles : ['server'];
}

function rolesStrip(status) {
  const roles = rolesFromStatus(status);
  return el('div', { class: 'local-models-roles rolebar' },
    el('span', { class: 'field-help' }, 'This kaarne runs as'),
    el('span', { class: 'chip-row' }, roles.map((r) => el('span', { class: 'badge badge-info local-models-role', 'data-role': r }, r))),
    roles.includes('model-host') ? null : el('span', { class: 'field-help' }, 'no model host role on this kaarne'));
}

function kv(rows) {
  return el('dl', { class: 'kv local-models-kv' }, rows.filter(Boolean).map(([label, ...value]) =>
    // A space between the pieces of one value ("128 GB", "96 GB free", a badge): the page has no gap rule of its own.
    [el('dt', {}, label), el('dd', {}, ...value.flat(Infinity).filter(Boolean).flatMap((v, i) => (i ? [' ', v] : [v])))]));
}

function ramText(device) {
  if (num(device?.ramTotalBytes) == null) return [muted('not reported')];
  const out = [mono(gbText(device.ramTotalBytes))];
  if (num(device.ramFreeBytes) != null) out.push(muted(`${gbText(device.ramFreeBytes)} free`));
  if (num(device.ramBudgetGb) != null) out.push(badge('info', `budget ${device.ramBudgetGb} GB`));
  return out;
}

function gpuText(device) {
  const gpus = Array.isArray(device?.gpu) ? device.gpu : [];
  if (!gpus.length) return [muted(device?.gpu === null ? 'none reported' : 'not reported')];
  return gpus.flatMap((g) => [
    mono(`${g.name} · ${gbText(g.vramTotalBytes)} VRAM`),
    num(g.vramFreeBytes) != null ? muted(`${gbText(g.vramFreeBytes)} free`) : null,
  ]);
}

function deviceBlock(host) {
  const d = host.device ?? {};
  const store = d.store;
  return kv([
    ['RAM', ...ramText(d)],
    ['GPU', ...gpuText(d)],
    ['CPU', num(d.cpuThreads) != null ? mono(`${d.cpuThreads} threads`) : muted('not reported')],
    ['Model store', ...(store
      ? [mono(store.path), muted(`${gbText(store.usedBytes)} used · ${gbText(store.freeBytes)} free · ${store.models ?? 0} model${store.models === 1 ? '' : 's'}`)]
      : [muted('no model store set on this host')])],
  ]);
}

// ---- servers: the Running-now child cards --------------------------------------------------------------------

function serverContextLine(server) {
  const configured = server.configuredContextTokens;
  const effective = server.effectiveContextTokens;
  const match = contextMatch(configured, effective);
  const served = (server.models ?? []).map((m) => m.name);
  const nodes = [];
  if (served.length) nodes.push(mono(served.join(' · ')));
  if (num(effective) != null) nodes.push(mono(`${tokensText(effective)} ctx`));
  if (match === 'below') {
    const ep = server.endpointName ? ` on endpoint "${server.endpointName}"` : '';
    nodes.push(badge('critical', `below the ${tokensText(configured)} configured${ep}`));
  }
  return nodes.length ? nodes : [muted('nothing loaded')];
}

function serverCard(server) {
  const foreign = server.managed === false;
  const state = server.state ?? 'stopped';
  const head = el('div', { class: 'local-models-server-head chip-row' },
    badge(STATE_TONE[state] ?? 'neutral', state),
    el('strong', {}, kindLabel(server.kind)),
    server.baseUrl ? mono(server.baseUrl) : null,
    server.location ? badge('neutral', server.location) : null,
    foreign ? badge('warning', `foreign — ${FOREIGN_WORDING.split(' — ')[0]}`) : null);
  const rows = [
    ['Loaded', ...serverContextLine(server)],
    Array.isArray(server.pulled) && server.pulled.length ? ['Pulled', mono(server.pulled.join(' · '))] : null,
    ['Can kaarne change it?', foreign
      ? el('span', { class: 'local-models-foreign' }, `No — ${FOREIGN_WORDING}.`)
      : el('span', {}, 'Yes — this device\'s model host starts it from model-host.json and restarts it when its settings change.')],
    server.note ? ['Note', muted(server.note)] : null,
  ];
  return el('div', { class: 'local-models-server child', 'data-server': server.id, 'data-managed': foreign ? 'false' : 'true' },
    head, kv(rows));
}

// ---- store models + pending requests -------------------------------------------------------------------------

function storeModelState(m) {
  if (m.state === 'ready') return badge('good', 'ready');
  if (m.state === 'downloading') {
    const part = num(m.downloadedBytes);
    const total = num(m.sizeBytes);
    const pct = part != null && total != null && total > 0 ? ` ${Math.round((part / total) * 100)}%` : '';
    return badge('info', `downloading${pct}`);
  }
  return badge('critical', m.state === 'card-invalid' ? 'card invalid' : 'unusable');
}

function storeTable(host) {
  const models = host.store?.models ?? [];
  return dataTable({
    rows: models,
    emptyText: 'No model in this host\'s store yet.',
    columns: [
      { label: 'Model', render: (m) => el('span', {}, el('strong', {}, m.name), m.quant ? [' ', muted(m.quant)] : null) },
      { label: 'Size', className: 'num', headerClassName: 'num', render: (m) => gbText(m.sizeBytes) },
      { label: 'Max context', className: 'num', headerClassName: 'num', render: (m) => (m.maxContext ? tokensText(m.maxContext) : '—') },
      { label: 'State', render: (m) => el('span', {}, storeModelState(m), m.reason ? [' ', muted(m.reason)] : null) },
    ],
  });
}

function pendingBlock(host) {
  const pending = host.pendingDownloads ?? [];
  if (!pending.length) return null;
  return el('div', { class: 'local-models-pending', 'data-pending': String(pending.length) },
    el('h3', {}, 'Waiting for a yes'),
    el('p', { class: 'field-help' },
      'A download starts only after a yes typed on that device. This page cannot give it and starts nothing.'),
    dataTable({
      rows: pending,
      columns: [
        { label: 'Model', render: (p) => el('span', {}, el('strong', {}, p.name), ' ', mono(p.link)) },
        { label: 'Size', className: 'num', headerClassName: 'num', render: (p) => gbText(p.sizeBytes) },
        { label: 'Asked by', render: (p) => p.requestedBy ?? '—' },
        { label: 'State', render: () => badge('warning', 'pending yes') },
      ],
    }));
}

// ---- the fit table -------------------------------------------------------------------------------------------

function fitsCell(row) {
  if (row.fits === true) return el('span', { class: 'local-models-fits' }, badge('good', 'fits'));
  if (row.fits === false) return el('span', { class: 'local-models-fits' }, badge('critical', row.unusable ? 'unusable' : 'does not fit'), ' ', muted(row.reason ?? ''));
  return el('span', { class: 'local-models-fits' }, badge('neutral', 'unknown'), row.reason ? [' ', muted(row.reason)] : null);
}

function speedCell(row) {
  if (!row.speed) return muted('—');
  return el('span', { class: 'local-models-speed' }, row.speed, ' ',
    badge(row.speedKind === 'measured' ? 'good' : 'neutral', row.speedKind === 'measured' ? 'measured' : 'estimate'));
}

function fitTable(host) {
  const rows = hostFitRows(host);
  return el('div', { class: 'local-models-fit' },
    el('h3', {}, 'What fits, and how fast'),
    dataTable({
      rows,
      emptyText: 'Nothing is served or being added on this host, so there is nothing to size.',
      columns: [
        { label: 'Model', render: (r) => el('span', {}, el('strong', {}, r.model), r.quant ? [' ', muted(r.quant)] : null) },
        { label: 'Runtime', render: (r) => (r.runtime ? kindLabel(r.runtime) : '—') },
        { label: 'Weights', className: 'num', headerClassName: 'num', render: (r) => gbText(r.weightsBytes) },
        { label: 'Context', className: 'num', headerClassName: 'num', render: (r) => (r.contextTokens ? tokensText(r.contextTokens) : '—') },
        { label: 'KV cache', className: 'num', headerClassName: 'num', render: (r) => gbText(r.kvBytes) },
        { label: 'Where it sits', render: (r) => placementText(r) },
        { label: 'Expected speed', render: speedCell },
        { label: 'Fits?', render: fitsCell },
      ],
    }),
    el('p', { class: 'field-help' },
      'Speeds are estimates from weight size and offload share (about ±40 %). Kaarne measures nothing here yet; a row says "measured" only once the host reports a measured number.'));
}

// ---- one host card -------------------------------------------------------------------------------------------

function hostCard(host) {
  const state = host.state ?? 'stopped';
  const servers = host.servers ?? [];
  const body = [
    el('h3', {}, 'Device'), deviceBlock(host),
    el('h3', {}, 'Servers'),
    servers.length ? servers.map(serverCard) : el('p', { class: 'muted' }, 'No server entry on this host.'),
    el('h3', {}, 'Model store'), storeTable(host),
    pendingBlock(host),
    fitTable(host),
  ];
  const card = sectionCard('local-models-host', el('div', { class: 'local-models-host-body' }, body));
  card.setAttribute('data-host', host.runnerId);
  return subPanel({
    key: `local-models-${host.runnerId}`, title: host.label ?? host.runnerId,
    summary: [host.device?.os, host.sameMachine ? 'this device' : 'another device'].filter(Boolean).join(' · '),
    actions: el('span', { class: 'chip-row' },
      badge(STATE_TONE[state] ?? 'neutral', `model host ${state}`),
      host.sameMachine ? badge('info', 'this device') : null),
    body: card,
  }).element;
}

// ---- endpoints that point at a host --------------------------------------------------------------------------

function endpointsCard(doc) {
  const endpoints = doc.endpoints ?? [];
  if (!endpoints.length) return null;
  const hostLabel = new Map((doc.hosts ?? []).map((h) => [h.runnerId, h.label ?? h.runnerId]));
  const table = dataTable({
    rows: endpoints,
    columns: [
      { label: 'Endpoint', render: (e) => e.name },
      { label: 'Kind', render: (e) => kindLabel(e.kind) },
      { label: 'Configured ctx', className: 'num', headerClassName: 'num', render: (e) => (e.contextTokens ? tokensText(e.contextTokens) : '—') },
      { label: 'Effective', className: 'num', headerClassName: 'num', render: (e) => {
        if (num(e.effectiveContextTokens) == null) return muted('—');
        return contextMatch(e.contextTokens, e.effectiveContextTokens) === 'below'
          ? badge('critical', tokensText(e.effectiveContextTokens))
          : tokensText(e.effectiveContextTokens);
      } },
      { label: 'Managed by', render: (e) => (e.managedBy ? `${hostLabel.get(e.managedBy) ?? e.managedBy}'s host` : muted('nobody')) },
    ],
  });
  return subPanel({
    key: 'local-models-endpoints', title: 'Endpoints on these hosts', summary: 'configure them on the Endpoints panel',
    body: sectionCard('local-models-endpoints', el('div', {}, table,
      el('a', { class: 'btn btn-small', href: '#/settings/endpoints' }, 'Endpoints →'))),
  }).element;
}

// ---- the empty state and the start command -------------------------------------------------------------------

function emptyState() {
  return subPanel({
    key: 'local-models-empty', title: 'No model host on this device',
    body: sectionCard('local-models-empty',
      el('p', { class: 'field-help' },
        'A model host is the small kaarne process that starts and watches Ollama or llama-server for you. None has reported to this kaarne yet.'),
      el('p', {}, 'Add one with'), codeBlock(CMD_SETUP_MODEL_HOST, 'setup command'),
      el('p', {}, 'or start everything for desktop mode with'), codeBlock(CMD_DESKTOP, 'desktop command')),
  }).element;
}

/** True when no running model host reports on this device (none at all, or this device's is not running). */
export function needsHostStart(doc) {
  const hosts = doc?.hosts ?? [];
  const here = hosts.filter((h) => h.sameMachine);
  return here.length === 0 || here.every((h) => h.state !== 'running');
}

function startBlock() {
  // The command is only SHOWN; nothing here calls the daemon.
  const reveal = el('div', { class: 'local-models-start-command' },
    el('p', { class: 'field-help' }, 'Run this in a terminal on this device. This page never runs it.'),
    codeBlock(CMD_START_HOST, 'start command'));
  reveal.hidden = true;
  const button = el('button', { class: 'btn btn-primary local-models-start', type: 'button', 'aria-expanded': 'false' },
    'Start the model host on this device');
  button.addEventListener('click', () => {
    const open = reveal.hidden;
    reveal.hidden = !open;
    button.setAttribute('aria-expanded', open ? 'true' : 'false');
  });
  return el('div', { class: 'local-models-start-block' }, button, reveal);
}

// ---- the panel -----------------------------------------------------------------------------------------------

/**
 * Draw the Local models panel into `container`. `isAdmin` false draws nothing and requests nothing.
 * `onSummary(text)` gets "Local models · <n> hosts · <m> models".
 */
export async function renderLocalModels(container, {
  isAdmin = true, onSummary = null, storeOptions = {},
} = {}) {
  if (!isAdmin) { replace(container); return; }
  let doc = null;
  let status = null;
  let error = null;

  async function load() {
    try {
      doc = await api.get(LOCAL_MODELS_PATH, { fresh: true });
      error = null;
    } catch (e) {
      doc = null;
      error = friendlyMessage(e);
    }
    status = await api.get(STATUS_PATH).catch(() => null);
    invalidateSettings(settingsState); // The hosts were re-read, so the endpoint rows (effective values) are too
  }

  // ---- model store mount: the store card's per-render state (queued requests, byte samples, drafts, poll) ----
  const storeState = createStoreState({ pollMs: MOCK ? 0 : undefined, ...storeOptions });
  const reload = async () => { await load(); paint(); };
  // ---- end model store mount ----------------------------------------------------------------------------
  // ---- runtime settings mount: the section's state (rows from /api/endpoints, one editing record per endpoint) --
  const settingsState = createSettingsState();
  // ---- end runtime settings mount -----------------------------------------------------------------------

  const detect = el('button', { class: 'btn local-models-detect', type: 'button' }, 'Detect again');
  detect.addEventListener('click', async () => {
    detect.disabled = true;
    try { await load(); } finally { detect.disabled = false; }
    paint();
  });

  function paint() {
    onSummary?.(doc ? localModelsSummary(doc) : 'Local models · unavailable');
    if (!doc) {
      replace(container, notice('critical', `Local models: ${error}`), el('div', { class: 'actions' }, detect));
      return;
    }
    const hosts = doc.hosts ?? [];
    replace(container,
      rolesStrip(status),
      hosts.length ? hosts.map((h) => hostCard(h)) : emptyState(),
      // ---- model store mount: one model store card per host -----------------------------------------------
      hosts.map((h) => mountModelStore(h, { doc, state: storeState, reload, repaint: paint })),
      // ---- end model store mount --------------------------------------------------------------------------
      endpointsCard(doc),
      // ---- runtime settings mount: per-model runtime settings, configured vs effective ---------------------
      mountModelSettings({ doc, state: settingsState }),
      // ---- end runtime settings mount ---------------------------------------------------------------------
      el('div', { class: 'actions local-models-actions' },
        detect,
        needsHostStart(doc) ? startBlock() : null,
        el('span', { class: 'field-help' }, 'Detect again re-reads what the hosts report; it starts and downloads nothing.')));
    schedulePoll(storeState, hosts, reload);
  }

  await load();
  paint();
}
