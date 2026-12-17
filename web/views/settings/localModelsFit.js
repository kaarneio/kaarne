// SPDX-License-Identifier: AGPL-3.0-or-later
// The pure half of the Settings "Local models" panel: the "what fits, and how fast"
// rows from ONE host block of GET /api/local-models (the device / store / servers blocks of
// model-host-status.json, section 2.3). No DOM, no fetch.
//
// HONESTY RULE: Kaarne measures nothing here yet. Every speed in this table is an ESTIMATE
// from weight size and offload share (about +/-40 %), and the row says so with the badge 'estimate'. A row carries
// 'measured' only when its server entry has a `measured.tokensPerSecond` number.
//
// Host block fields used (everything optional; a missing number reads as unknown, never as zero):
//   device  { ramTotalBytes, ramFreeBytes, ramBudgetGb?, gpu: [{ name, vramTotalBytes, vramFreeBytes }] | null }
//   store   { models: [{ name, sizeBytes, quant?, state: 'ready'|'downloading'|'unusable'|'card-invalid', reason? }] }
//   servers [{ id, kind, state, managed, endpointName?,
//              models: [{ name, contextTokens, kvBytesPerToken?, activeFraction? }],
//              measured?: { tokensPerSecond } }]

export const GIB = 1024 ** 3;
const GPU_BANDWIDTH = 500e9; // bytes/s the estimate assumes for VRAM reads (a mid-range card)
const RAM_BANDWIDTH = 40e9; // bytes/s the estimate assumes for system RAM reads
const SPEED_SPREAD = 0.4; // the +/-40 % the mock-up promises

/** A finite number, or null: null / undefined / '' / NaN all read as "unknown" (Number(null) is 0, which would read as a size). */
export function num(v) {
  if (v == null || v === '') return null;
  const n = Number(v);
  return Number.isFinite(n) ? n : null;
}

/** 17_300_000_000 -> "16.1 GB"; null -> "—". Binary GB, one decimal under 100, as the rest of Settings reads sizes. */
export function gbText(bytes) {
  const n = num(bytes);
  if (n == null || n < 0) return '—';
  const gb = n / GIB;
  if (gb >= 100) return `${Math.round(gb)} GB`;
  if (gb >= 0.95) return `${gb.toFixed(1)} GB`;
  return `${Math.round(n / 1024 ** 2)} MB`;
}

/** 4096 -> "4 096" (narrow no-break thousands, the mock-up's reading). */
export function tokensText(n) {
  if (num(n) == null) return '—';
  return Number(n).toLocaleString('en-US').replace(/,/g, ' ');
}

/** The GPU the weights are offloaded to: the one with the most free VRAM (null when the device reports none). */
export function primaryGpu(device) {
  const gpus = Array.isArray(device?.gpu) ? device.gpu : [];
  let best = null;
  for (const g of gpus) {
    const free = num(g?.vramFreeBytes ?? g?.vramTotalBytes);
    if (free == null) continue;
    if (!best || free > best.free) best = { name: g.name ?? 'GPU', free, total: num(g.vramTotalBytes) };
  }
  return best;
}

/** The RAM the local models may take: the device's budget (GB) when set, else what is free, else unknown (null). */
export function ramAllowanceBytes(device) {
  const budget = num(device?.ramBudgetGb);
  if (budget != null && budget >= 1) return budget * GIB;
  return num(device?.ramFreeBytes);
}

/** tokens/s for `weights` bytes read per token, `gpuBytes` of them from VRAM, the rest from RAM. */
export function estimateTokensPerSecond(gpuBytes, cpuBytes) {
  const seconds = gpuBytes / GPU_BANDWIDTH + cpuBytes / RAM_BANDWIDTH;
  return seconds > 0 ? 1 / seconds : null;
}

function speedRange(tps) {
  if (!Number.isFinite(tps)) return null;
  const lo = Math.max(0.1, tps * (1 - SPEED_SPREAD));
  const hi = tps * (1 + SPEED_SPREAD);
  const f = (v) => (v >= 10 ? String(Math.round(v)) : v.toFixed(1).replace(/\.0$/, ''));
  return { lo, hi, text: `~${f(lo)}–${f(hi)} tok/s` };
}

/**
 * One fit row: the weights + KV cache of `model` at `contextTokens` against the host's device.
 * Returns { weightsBytes, kvBytes, totalBytes, gpuBytes, ramBytes, fits: true|false|null, reason, speed, speedKind }.
 *   speedKind: 'measured' when `measured.tokensPerSecond` is a number, else 'estimate' (or null with no speed at all).
 *   fits null = the numbers needed are not known (no device block / no size), so the page does not guess.
 */
export function fitRow({ device, weightsBytes, contextTokens, kvBytesPerToken = null, activeFraction = 1, measured = null, unusable = null }) {
  const row = {
    weightsBytes: num(weightsBytes),
    kvBytes: null, totalBytes: null, gpuBytes: null, ramBytes: null, fits: null, reason: null, speed: null, speedKind: null,
  };
  if (unusable) return { ...row, fits: false, unusable: true, reason: unusable };
  if (row.weightsBytes == null) return { ...row, reason: 'size unknown' };
  if (num(kvBytesPerToken) != null && num(contextTokens) != null) {
    row.kvBytes = num(kvBytesPerToken) * num(contextTokens);
  }
  row.totalBytes = row.weightsBytes + (row.kvBytes ?? 0);
  const gpu = primaryGpu(device);
  const ram = ramAllowanceBytes(device);
  if (!device || (gpu == null && ram == null)) return { ...row, reason: 'no device numbers reported' };

  // Weights go to VRAM first (after the KV cache, which the runtime keeps on the GPU when it can); the rest spills to RAM.
  const vram = gpu ? gpu.free : 0;
  row.gpuBytes = Math.min(row.totalBytes, vram);
  row.ramBytes = row.totalBytes - row.gpuBytes;
  if (ram != null) {
    row.fits = row.ramBytes <= ram;
    if (!row.fits) row.reason = `would need ${gbText(row.ramBytes)} of RAM, ${gbText(ram)} allowed`;
  }
  // Speed: only the weights are read per token (MoE: only the active share); the offload share decides the mix.
  const readBytes = row.weightsBytes * Math.min(1, Math.max(0.01, Number(activeFraction) || 1));
  const gpuShare = row.totalBytes > 0 ? row.gpuBytes / row.totalBytes : 1;
  const tps = num(measured?.tokensPerSecond);
  if (tps != null) {
    row.speed = `${tps.toFixed(1).replace(/\.0$/, '')} tok/s`;
    row.speedKind = 'measured';
  } else {
    const range = speedRange(estimateTokensPerSecond(readBytes * gpuShare, readBytes * (1 - gpuShare)));
    row.speed = range ? range.text : null;
    row.speedKind = range ? 'estimate' : null;
  }
  return row;
}

/** "6.2 GB GPU + 11 GB RAM" — where a fit row sits. */
export function placementText(row) {
  if (row.gpuBytes == null) return '—';
  const parts = [];
  if (row.gpuBytes > 0) parts.push(`${gbText(row.gpuBytes)} GPU`);
  if (row.ramBytes > 0) parts.push(`${gbText(row.ramBytes)} RAM`);
  return parts.join(' + ') || '—';
}

/**
 * The fit table rows for one host block: one row per (server, served model), plus one per store model that is
 * unusable / downloading so the table says why it is not on offer. Never throws on a thin block.
 */
export function hostFitRows(host) {
  const device = host?.device ?? null;
  const storeModels = Array.isArray(host?.store?.models) ? host.store.models : [];
  const byName = new Map(storeModels.map((m) => [m.name, m]));
  const rows = [];
  const served = new Set();
  for (const server of Array.isArray(host?.servers) ? host.servers : []) {
    for (const m of Array.isArray(server.models) ? server.models : []) {
      served.add(m.name);
      const stored = byName.get(m.name) ?? null;
      const unusable = stored && (stored.state === 'unusable' || stored.state === 'card-invalid') ? (stored.reason || stored.state) : null;
      const fit = fitRow({
        device, weightsBytes: stored?.sizeBytes ?? m.sizeBytes, contextTokens: m.contextTokens,
        kvBytesPerToken: m.kvBytesPerToken, activeFraction: m.activeFraction, measured: server.measured ?? null, unusable,
      });
      rows.push({ key: `${server.id}:${m.name}`, model: m.name, quant: stored?.quant ?? null, runtime: server.kind, serverId: server.id,
        contextTokens: m.contextTokens ?? null, ...fit });
    }
  }
  for (const stored of storeModels) {
    if (served.has(stored.name)) continue;
    if (stored.state === 'ready') continue; // a ready model nothing serves has no fit to show until it is served
    const unusable = stored.state === 'downloading' ? null : (stored.reason || stored.state);
    rows.push({
      key: `store:${stored.name}`, model: stored.name, quant: stored.quant ?? null, runtime: null, serverId: null, contextTokens: null,
      weightsBytes: num(stored.sizeBytes), kvBytes: null, totalBytes: null,
      gpuBytes: null, ramBytes: null, fits: unusable ? false : null, unusable: !!unusable,
      reason: unusable ?? (stored.state === 'downloading' ? 'downloading' : null), speed: null, speedKind: null,
    });
  }
  return rows;
}

/** The panel summary: "Local models · 2 hosts · 5 models" (models = every distinct store model across the hosts). */
export function localModelsSummary(doc) {
  const hosts = Array.isArray(doc?.hosts) ? doc.hosts : [];
  const models = hosts.reduce((n, h) => n + (Array.isArray(h?.store?.models) ? h.store.models.length : 0), 0);
  const plural = (n, w) => `${n} ${w}${n === 1 ? '' : 's'}`;
  return `Local models · ${plural(hosts.length, 'host')} · ${plural(models, 'model')}`;
}

/** The context an endpoint was promised vs. what the server runs: 'ok' | 'below' | 'unknown'. */
export function contextMatch(configured, effective) {
  const c = num(configured);
  const e = num(effective);
  if (c == null || e == null) return 'unknown';
  return e < c ? 'below' : 'ok';
}
