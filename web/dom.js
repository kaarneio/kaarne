// SPDX-License-Identifier: AGPL-3.0-or-later
// DOM construction helpers.
//
// Rule: memory bodies, search results and every other
// piece of server data are agent-authored and therefore untrusted. Everything
// is rendered through createElement/createTextNode — nothing in this file or
// in any caller touches innerHTML. Keep it that way.

export function el(tag, attrs = {}, ...children) {
  const node = document.createElement(tag);
  for (const [k, v] of Object.entries(attrs)) {
    if (v == null || v === false) continue;
    if (k === 'class') node.className = v;
    else if (k === 'dataset') Object.assign(node.dataset, v);
    else if (k.startsWith('on') && typeof v === 'function') {
      node.addEventListener(k.slice(2).toLowerCase(), v);
    } else if (k === 'style') applyStyle(node, v);
    else if (k === 'value') node.value = v;
    else if (k === 'checked') node.checked = v === true;
    else if (k === 'disabled') node.disabled = v === true;
    else node.setAttribute(k, v === true ? '' : v);
  }
  append(node, children);
  return node;
}

// The dashboard CSP is `style-src 'self'`: a style ATTRIBUTE (setAttribute('style', …), or markup carrying one)
// is blocked, but the CSSOM is not. A string goes through style.cssText, an object through setProperty per key
// (custom properties like '--x' and kebab-case names work as written; null/false/'' values are skipped).
function applyStyle(node, v) {
  if (typeof v === 'string') { node.style.cssText = v; return; }
  if (typeof v !== 'object') return;
  for (const [name, value] of Object.entries(v)) {
    if (value == null || value === false || value === '') continue;
    node.style.setProperty(name, String(value));
  }
}

function append(node, children) {
  for (const c of children.flat(Infinity)) {
    if (c == null || c === false) continue;
    node.append(c instanceof Node ? c : document.createTextNode(String(c)));
  }
}

export function clear(node) {
  while (node.firstChild) node.removeChild(node.firstChild);
}

export function replace(node, ...children) {
  clear(node);
  append(node, children);
}

// Generic keyed list reconciliation. sessionStore.js's
// consumers (orchestratorBar.js, orchestratorBoard.js) do not rebuild their
// whole row/section list from scratch on every poll, which would force
// app.js's paintShellFromTabs into a full shell repaint just to reflect one
// row's status changing. This patches `container`'s
// direct children in place instead: a key already present gets `update()`
// called on its EXISTING node (never recreated), a new key gets `create()`
// and is inserted, and a key no longer present is removed — reordering
// repositions the existing node via insertBefore rather than tearing it
// down. `keyFn(item)` must return a stable, unique string/number per item.
// `update(node, item)` is called for every item still present, including
// ones whose content didn't change (cheap idempotent writes — same
// contract React's own reconciliation asks of a component). Keys are
// tracked via a `data-rkey` attribute on each direct child, so `container`
// must not otherwise be touched by caller code between reconcile() calls.
export function reconcileChildren(container, items, keyFn, { create, update }) {
  const existing = new Map();
  for (const child of [...container.children]) {
    if (child.dataset.rkey != null) existing.set(child.dataset.rkey, child);
  }
  let cursor = container.firstChild;
  for (const item of items) {
    const key = String(keyFn(item));
    let node = existing.get(key);
    if (node) {
      existing.delete(key);
      update(node, item);
    } else {
      node = create(item);
      node.dataset.rkey = key;
    }
    if (cursor !== node) container.insertBefore(node, cursor);
    cursor = node.nextSibling;
  }
  for (const leftover of existing.values()) leftover.remove();
}

// --- formatting ------------------------------------------------------------

export function fmtCount(n) {
  if (n == null) return '—';
  if (n < 10_000) return n.toLocaleString('en-US');
  if (n < 1_000_000) return (n / 1000).toFixed(1).replace(/\.0$/, '') + 'K';
  return (n / 1_000_000).toFixed(1).replace(/\.0$/, '') + 'M';
}

export function fmtBytes(n) {
  if (n == null) return '—';
  const units = ['B', 'KB', 'MB', 'GB', 'TB'];
  let i = 0;
  let v = n;
  while (v >= 1024 && i < units.length - 1) { v /= 1024; i++; }
  return (i === 0 ? v : v.toFixed(1)) + ' ' + units[i];
}

export function fmtDate(iso) {
  if (!iso) return '—';
  const d = new Date(iso);
  return d.toLocaleDateString('en-US', { year: 'numeric', month: 'short', day: 'numeric' });
}

// A compact session-scope label — "ws:kaarne |
// rp:core" when a session is bound to one repo checkout, or bare
// "ws:kaarne" when it's genuinely workspace-scoped (no repo binding,
// ideal for a large-scale/cross-cutting agent session). One shared,
// unambiguous format stands in for per-page fallbacks ("no repo", "—", or
// nothing shown at all) — the workspace is
// ALWAYS shown, since a session with no repo is still emphatically
// scoped to some workspace, never truly scope-free.
export function scopeLabel(workspace, repoKey) {
  return repoKey ? `ws:${workspace} | rp:${repoKey}` : `ws:${workspace}`;
}

export function fmtDateTime(iso) {
  if (!iso) return '—';
  const d = new Date(iso);
  return d.toLocaleString('en-US', {
    year: 'numeric', month: 'short', day: 'numeric',
    hour: 'numeric', minute: '2-digit',
  });
}

// A fresh tool-call timestamp must not render "3 hours
// ago" in a zone ahead of UTC: SQLite's `datetime('now')` writes a bare
// "YYYY-MM-DD HH:MM:SS" (UTC, no zone marker at all), and `new Date(...)`
// parses that non-ISO, space-separated shape as LOCAL time, not UTC — so a
// row that landed seconds ago would be silently reinterpreted zone-hours
// in the past before this function ever subtracted anything. Every server
// timestamp is therefore ALWAYS emitted as a proper Z-suffixed (or offset-
// bearing) ISO-8601 string (see kaarne/Mcp/AgentSessionToolCall.hpp's own
// tool_call_timestamp_json/ApiRoutes.cpp's own iso_or_null for the backend
// half of this).
//
// This does not THROW on
// a bad timestamp: it returns null. Throwing would surface a server-side
// regression loudly, but at the wrong altitude:
// fmtAgo() is a SHARED helper with ~30 call sites across the whole
// dashboard, and app.js's own route-level error boundary turns an uncaught
// exception from any one of them into a full-page crash. Defense in depth:
// the build-job emitter is converted as well (see ApiRoutes.cpp's own build_job_row_json_http
// comment), AND this function does not trust that it, or any other
// emitter nobody has found yet, always will be. A console.warn is loud
// enough to catch during development/testing without being able to bring
// down a production page the way an uncaught throw in a 30-call-site
// shared helper can.
export function parseServerTime(iso) {
  if (typeof iso === 'string' && /(?:Z|[+-]\d{2}:?\d{2})$/.test(iso)) {
    const ms = new Date(iso).getTime();
    if (!Number.isNaN(ms)) return ms;
  }
  console.warn(
    `parseServerTime: expected a Z-suffixed or offset-bearing ISO-8601 timestamp, got ${JSON.stringify(iso)} — ` +
    'this is a server-side regression (a bare, zone-less timestamp reaching the client is the exact A8 bug class); ' +
    'rendering a fallback instead of throwing.');
  return null;
}

export function fmtAgo(iso) {
  if (!iso) return '—';
  const ms = parseServerTime(iso);
  // Fails soft, not hard: an unparseable/bare timestamp shows the raw
  // value (still SOME information, and still visibly "off" enough to spot
  // in review) rather than propagating an exception a route-level catch
  // would otherwise turn into a blank/broken page for every OTHER row on
  // it too.
  if (ms == null) return typeof iso === 'string' ? iso : '—';
  const s = (Date.now() - ms) / 1000;
  if (s < 0) return fmtDateTime(iso);
  if (s < 60) return 'just now';
  if (s < 3600) return Math.floor(s / 60) + ' min ago';
  if (s < 172800) {
    const h = Math.floor(s / 3600);
    return h < 48 ? h + (h === 1 ? ' hour ago' : ' hours ago') : fmtDate(iso);
  }
  return fmtDate(iso);
}

export function fmtDuration(seconds) {
  if (seconds == null) return '—';
  const d = Math.floor(seconds / 86400);
  const h = Math.floor((seconds % 86400) / 3600);
  const m = Math.floor((seconds % 3600) / 60);
  if (d > 0) return `${d}d ${h}h`;
  if (h > 0) return `${h}h ${m}m`;
  return `${m}m`;
}

// A running test job's
// "phase casesDone/casesTotal (+ETA)" from GET /api/build-jobs' casesDone /
// casesTotal / phaseEtaSec / phase fields (the job log's `[n/total]` lines).
// '' when the job carries no counter yet (queued, finished, not a test job, or
// the first case of the phase has not started).
export function fmtCaseProgress(job) {
  if (!job || job.casesDone == null || job.casesTotal == null) return '';
  const phase = job.phase ? `${job.phase} ` : '';
  let eta = '';
  if (job.phaseEtaSec != null) {
    const s = Math.max(0, Math.round(job.phaseEtaSec));
    eta = s >= 90 ? ` (~${Math.round(s / 60)}m left)` : ` (~${s}s left)`;
  }
  return `${phase}${job.casesDone}/${job.casesTotal}${eta}`;
}

// --- icons -------------------------------------------------------------------
//
// The sidebar's groups and items needed real icons, not
// placeholder glyphs. Path data is Google's Material Icons (Apache License
// 2.0), google/material-design-icons at commit 10ecc147, file
// src/<category>/<name>/materialicons/24px.svg (clock: materialiconsoutlined),
// unmodified; only the visible path data is kept, as one string (an icon
// drawn with several paths has them joined by a space), and each source
// SVG's inert `fill="none"` background is dropped. SVG elements need the SVG namespace —
// `el()` in this file always uses `document.createElement`, which silently
// produces a non-rendering element for `<svg>`/`<path>`, so this stays a
// separate small helper rather than a special case bolted onto `el()`.

const SVG_NS = 'http://www.w3.org/2000/svg';

const ICON_PATHS = {
  code: 'M9.4 16.6L4.8 12l4.6-4.6L8 6l-6 6 6 6 1.4-1.4zm5.2 0l4.6-4.6-4.6-4.6L16 6l6 6-6 6-1.4-1.4z',
  book: 'M18 2H6c-1.1 0-2 .9-2 2v16c0 1.1.9 2 2 2h12c1.1 0 2-.9 2-2V4c0-1.1-.9-2-2-2zM6 4h5v8l-2.5-1.5L6 12V4z',
  group: 'M16 11c1.66 0 2.99-1.34 2.99-3S17.66 5 16 5c-1.66 0-3 1.34-3 3s1.34 3 3 3zm-8 0c1.66 0 2.99-1.34 2.99-3S9.66 5 8 5C6.34 5 5 6.34 5 8s1.34 3 3 3zm0 2c-2.33 0-7 1.17-7 3.5V19h14v-2.5c0-2.33-4.67-3.5-7-3.5zm8 0c-.29 0-.62.02-.97.05 1.16.84 1.97 1.97 1.97 3.45V19h6v-2.5c0-2.33-4.67-3.5-7-3.5z',
  folder: 'M20 6h-8l-2-2H4c-1.1 0-1.99.9-1.99 2L2 18c0 1.1.9 2 2 2h16c1.1 0 2-.9 2-2V8c0-1.1-.9-2-2-2zm0 12H4V8h16v10z',
  hub: 'M17 16l-4-4V8.82C14.16 8.4 15 7.3 15 6c0-1.66-1.34-3-3-3S9 4.34 9 6c0 1.3.84 2.4 2 2.82V12l-4 4H3v5h5v-3.05l4-4.2 4 4.2V21h5v-5h-4z',
  search: 'M15.5 14h-.79l-.28-.27C15.41 12.59 16 11.11 16 9.5 16 5.91 13.09 3 9.5 3S3 5.91 3 9.5 5.91 16 9.5 16c1.61 0 3.09-.59 4.23-1.57l.27.28v.79l5 4.99L20.49 19l-4.99-5zm-6 0C7.01 14 5 11.99 5 9.5S7.01 5 9.5 5 14 7.01 14 9.5 11.99 14 9.5 14z',
  history: 'M13 3c-4.97 0-9 4.03-9 9H1l3.89 3.89.07.14L9 12H6c0-3.87 3.13-7 7-7s7 3.13 7 7-3.13 7-7 7c-1.93 0-3.68-.79-4.94-2.06l-1.42 1.42C8.27 19.99 10.51 21 13 21c4.97 0 9-4.03 9-9s-4.03-9-9-9zm-1 5v5l4.28 2.54.72-1.21-3.5-2.08V8H12z',
  person: 'M12 12c2.21 0 4-1.79 4-4s-1.79-4-4-4-4 1.79-4 4 1.79 4 4 4zm0 2c-2.67 0-8 1.34-8 4v2h16v-2c0-2.66-5.33-4-8-4z',
  // The Work group (clipboard = assignment, flag, check = done).
  clipboard: 'M19 3h-4.18C14.4 1.84 13.3 1 12 1c-1.3 0-2.4.84-2.82 2H5c-1.1 0-2 .9-2 2v14c0 1.1.9 2 2 2h14c1.1 0 2-.9 2-2V5c0-1.1-.9-2-2-2zm-7 0c.55 0 1 .45 1 1s-.45 1-1 1-1-.45-1-1 .45-1 1-1zm2 14H7v-2h7v2zm3-4H7v-2h10v2zm0-4H7V7h10v2z',
  flag: 'M14.4 6L14 4H5v17h2v-7h5.6l.4 2h7V6z',
  check: 'M9 16.17L4.83 12l-1.42 1.41L9 19 21 7l-1.41-1.41z',
  // The Questions board ("agents pose, humans rule").
  help: 'M12 2C6.48 2 2 6.48 2 12s4.48 10 10 10 10-4.48 10-10S17.52 2 12 2zm1 17h-2v-2h2v2zm2.07-7.75l-.9.92C13.45 12.9 13 13.5 13 15h-2v-.5c0-1.1.45-2.1 1.17-2.83l1.24-1.26c.37-.36.59-.86.59-1.41 0-1.1-.9-2-2-2s-2 .9-2 2H8c0-2.21 1.79-4 4-4s4 1.79 4 4c0 .88-.36 1.68-.93 2.25z',
  // The workspace Overview's own sidebar entry (a small grid of
  // tiles, the same "at a glance" shape the page itself renders).
  dashboard: 'M3 13h8V3H3v10zm0 8h8v-6H3v6zm10 0h8V11h-8v10zm0-18v6h8V3h-8z',
  // The Work board's stats strip: "blocked" wears a caution
  // triangle, distinct from the check/flag/help glyphs already in use.
  warning: 'M1 21h22L12 2 1 21zm12-3h-2v-2h2v2zm0-4h-2v-4h2v4z',
  // The Settings sidebar entry: a plain gear, distinct from
  // every glyph already in use (nothing else here reads as "configuration").
  settings: 'M19.14,12.94c0.04-0.3,0.06-0.61,0.06-0.94c0-0.32-0.02-0.64-0.07-0.94l2.03-1.58c0.18-0.14,0.23-0.41,0.12-0.61 l-1.92-3.32c-0.12-0.22-0.37-0.29-0.59-0.22l-2.39,0.96c-0.5-0.38-1.03-0.7-1.62-0.94L14.4,2.81c-0.04-0.24-0.24-0.41-0.48-0.41 h-3.84c-0.24,0-0.43,0.17-0.47,0.41L9.25,5.35C8.66,5.59,8.12,5.92,7.63,6.29L5.24,5.33c-0.22-0.08-0.47,0-0.59,0.22L2.74,8.87 C2.62,9.08,2.66,9.34,2.86,9.48l2.03,1.58C4.84,11.36,4.8,11.69,4.8,12s0.02,0.64,0.07,0.94l-2.03,1.58 c-0.18,0.14-0.23,0.41-0.12,0.61l1.92,3.32c0.12,0.22,0.37,0.29,0.59,0.22l2.39-0.96c0.5,0.38,1.03,0.7,1.62,0.94l0.36,2.54 c0.05,0.24,0.24,0.41,0.48,0.41h3.84c0.24,0,0.44-0.17,0.47-0.41l0.36-2.54c0.59-0.24,1.13-0.56,1.62-0.94l2.39,0.96 c0.22,0.08,0.47,0,0.59-0.22l1.92-3.32c0.12-0.22,0.07-0.47-0.12-0.61L19.14,12.94z M12,15.6c-1.98,0-3.6-1.62-3.6-3.6 s1.62-3.6,3.6-3.6s3.6,1.62,3.6,3.6S13.98,15.6,12,15.6z',
  // The Orchestrator sidebar entry: a terminal glyph, distinct
  // from Work's clipboard and Knowledge's book/hub/history set.
  terminal: 'M20,4H4C2.89,4,2,4.9,2,6v12c0,1.1,0.89,2,2,2h16c1.1,0,2-0.9,2-2V6C22,4.9,21.11,4,20,4z M20,18H4V8h16V18z M18,17h-6v-2 h6V17z M7.5,17l-1.41-1.41L8.67,13l-2.59-2.59L7.5,9l4,4L7.5,17z',
  // A plain bell, distinct from
  // every glyph already in use; nothing else here reads as "notifications".
  // The right rail's Inbox section (an envelope, so it reads
  // apart from the Notifications bell next to it).
  mail: 'M20 4H4c-1.1 0-1.99.9-1.99 2L2 18c0 1.1.9 2 2 2h16c1.1 0 2-.9 2-2V6c0-1.1-.9-2-2-2zm0 4l-8 5-8-5V6l8 5 8-5v2z',
  notifications: 'M12 22c1.1 0 2-.9 2-2h-4c0 1.1.89 2 2 2zm6-6v-5c0-3.07-1.64-5.64-4.5-6.32V4c0-.83-.67-1.5-1.5-1.5s-1.5.67-1.5 1.5v.68C7.63 5.36 6 7.92 6 11v5l-2 2v1h16v-1l-2-2z',
  // One icon per page: ten glyphs so that no
  // two rows of the side menu share one. Same Material filled single-path style.
  tune: 'M3 17v2h6v-2H3zM3 5v2h10V5H3zm10 16v-2h8v-2h-8v-2h-2v6h2zM7 9v2H3v2h4v2h2V9H7zm14 4v-2H11v2h10zm-6-4h2V7h4V5h-4V3h-2v6z',
  // The Jobs row of the Code area (Material "sync": a run that goes round).
  jobs: 'M12 4V1L8 5l4 4V6c3.31 0 6 2.69 6 6 0 1.01-.25 1.97-.7 2.8l1.46 1.46C19.54 15.03 20 13.57 20 12c0-4.42-3.58-8-8-8zm0 14c-3.31 0-6-2.69-6-6 0-1.01.25-1.97.7-2.8L5.24 7.74C4.46 8.97 4 10.43 4 12c0 4.42 3.58 8 8 8v3l4-4-4-4v3z',
  list: 'M3 13h2v-2H3v2zm0 4h2v-2H3v2zm0-8h2V7H3v2zm4 4h14v-2H7v2zm0 4h14v-2H7v2zM7 7v2h14V7H7z',
  org: 'M22 11V3h-7v3H9V3H2v8h7V8h2v10h4v3h7v-8h-7v3h-2V8h2v3z',
  diff: 'M9.01,14H2v2h7.01v3L13,15l-3.99-4V14z M14.99,13v-3H22V8h-7.01V5L11,9L14.99,13z',
  plan: 'M17 10H7v2h10v-2zm2-7h-1V1h-2v2H8V1H6v2H5c-1.11 0-1.99.9-1.99 2L3 19c0 1.1.89 2 2 2h14c1.1 0 2-.9 2-2V5c0-1.1-.9-2-2-2zm0 16H5V8h14v11zm-5-5H7v2h7v-2z',
  clock: 'M11.99 2C6.47 2 2 6.48 2 12s4.47 10 9.99 10C17.52 22 22 17.52 22 12S17.52 2 11.99 2zM12 20c-4.42 0-8-3.58-8-8s3.58-8 8-8 8 3.58 8 8-3.58 8-8 8zm.5-13H11v6l5.25 3.15.75-1.23-4.5-2.67z',
  memory: 'M15 9H9v6h6V9zm-2 4h-2v-2h2v2zm8-2V9h-2V7c0-1.1-.9-2-2-2h-2V3h-2v2h-2V3H9v2H7c-1.1 0-2 .9-2 2v2H3v2h2v2H3v2h2v2c0 1.1.9 2 2 2h2v2h2v-2h2v2h2v-2h2c1.1 0 2-.9 2-2v-2h2v-2h-2v-2h2zm-4 6H7V7h10v10z',
  wiki: 'M21,5c-1.11-0.35-2.33-0.5-3.5-0.5c-1.95,0-4.05,0.4-5.5,1.5c-1.45-1.1-3.55-1.5-5.5-1.5S2.45,4.9,1,6v14.65 c0,0.25,0.25,0.5,0.5,0.5c0.1,0,0.15-0.05,0.25-0.05C3.1,20.45,5.05,20,6.5,20c1.95,0,4.05,0.4,5.5,1.5c1.35-0.85,3.8-1.5,5.5-1.5 c1.65,0,3.35,0.3,4.75,1.05c0.1,0.05,0.15,0.05,0.25,0.05c0.25,0,0.5-0.25,0.5-0.5V6C22.4,5.55,21.75,5.25,21,5z M21,18.5 c-1.1-0.35-2.3-0.5-3.5-0.5c-1.7,0-4.15,0.65-5.5,1.5V8c1.35-0.85,3.8-1.5,5.5-1.5c1.2,0,2.4,0.15,3.5,0.5V18.5z M17.5,10.5c0.88,0,1.73,0.09,2.5,0.26V9.24C19.21,9.09,18.36,9,17.5,9c-1.7,0-3.24,0.29-4.5,0.83v1.66 C14.13,10.85,15.7,10.5,17.5,10.5z M13,12.49v1.66c1.13-0.64,2.7-0.99,4.5-0.99c0.88,0,1.73,0.09,2.5,0.26V11.9c-0.79-0.15-1.64-0.24-2.5-0.24 C15.8,11.66,14.26,11.96,13,12.49z M17.5,14.33c-1.7,0-3.24,0.29-4.5,0.83v1.66c1.13-0.64,2.7-0.99,4.5-0.99c0.88,0,1.73,0.09,2.5,0.26v-1.52 C19.21,14.41,18.36,14.33,17.5,14.33z',
  apps: 'M4 8h4V4H4v4zm6 12h4v-4h-4v4zm-6 0h4v-4H4v4zm0-6h4v-4H4v4zm6 0h4v-4h-4v4zm6-10v4h4V4h-4zm-6 4h4V4h-4v4zm6 6h4v-4h-4v4zm0 6h4v-4h-4v4z',
  // Reserved for lane gitworks-web's Git row (last row of Code); nothing in
  // MENU-C uses it. Material "fork_right": a branch.
  git: 'M14.59,15.59L16,17l4-4l-4-4l-1.41,1.41L16.17,12c-1.51-0.33-3.73,0.08-5.17,1.36l0-6.53l1.59,1.59L14,7l-4-4L6,7 l1.41,1.41L9,6.83V21l2,0v-4c0.73-2.58,3.07-3.47,5.17-3L14.59,15.59z',
};

export function icon(name, size = 16) {
  const svg = document.createElementNS(SVG_NS, 'svg');
  svg.setAttribute('viewBox', '0 0 24 24');
  svg.setAttribute('width', String(size));
  svg.setAttribute('height', String(size));
  svg.setAttribute('fill', 'currentColor');
  svg.setAttribute('aria-hidden', 'true');
  svg.classList.add('icon');
  const path = document.createElementNS(SVG_NS, 'path');
  path.setAttribute('d', ICON_PATHS[name] ?? '');
  svg.append(path);
  return svg;
}

// --- shared components -----------------------------------------------------

// Status is never carried by color alone: glyph + label, always (dataviz rule).
// 'info': the "being worked right now" state —
// light blue, so active can never read as done's green.
const STATUS_GLYPH = { good: '✓', warning: '⚠', serious: '⚠', critical: '✕', neutral: '●', info: '▸', parked: '⏸' };

export function badge(status, label) {
  return el('span', { class: `badge badge-${status}` },
    el('span', { class: 'badge-glyph', 'aria-hidden': 'true' }, STATUS_GLYPH[status] ?? ''),
    label);
}

// The shared 4-point chip: a closed 0–3 enum
// rendered as dot + label — never color alone. Task priority is the first
// consumer; memory importance reuses it with its own
// labels. One component, two consumers — whichever doc landed first built it.
export const PRIORITY_LABELS = ['low', 'normal', 'high', 'critical'];

export function priorityChip(level, labels = PRIORITY_LABELS) {
  const n = Math.min(3, Math.max(0, Number(level) || 0));
  return el('span', { class: `chip chip-p${n}` },
    el('span', { class: 'chip-dot', 'aria-hidden': 'true' }),
    labels[n] ?? String(n));
}

// statTile() lives in web/ui/card.js: it's the kit's own 'tile' card variant, not a bare div
// here. Kept out of this file on purpose: card.js imports el/icon FROM
// dom.js, so dom.js calling back into card.js would be a circular import.
// Every caller imports statTile from '../ui/card.js'.

export function notice(kind, ...children) {
  return el('div', { class: `notice notice-${kind}` }, ...children);
}

// UX-NOTICES: the notice module imports this file, so it is reached lazily (and a failure to show
// a notice never breaks the copy itself).
export function copyNotice(message, variant) {
  return import('./ui/notices.js').then((m) => m.notify(message, { variant, id: 'copy' }), () => {});
}

export function copyButton(getText, label = 'Copy') {
  const btn = el('button', { class: 'btn btn-small', type: 'button' }, label);
  btn.addEventListener('click', async () => {
    try {
      await navigator.clipboard.writeText(typeof getText === 'function' ? getText() : getText);
      btn.textContent = 'Copied';
      setTimeout(() => { btn.textContent = label; }, 1500);
      copyNotice('Copied to the clipboard.', 'success'); // UX-NOTICES
    } catch {
      btn.textContent = 'Select and copy manually';
      setTimeout(() => { btn.textContent = label; }, 2500);
      copyNotice('Could not copy — select the text and copy it manually.', 'warning'); // UX-NOTICES
    }
  });
  return btn;
}

// Clickable trail: every crumb but the last is a link that
// truncates back to itself; the last is the current position, plain text.
//
// The trail is capped at CRUMB_DEPTH_CAP visible crumbs
// (collapseCrumbs) and every crumb carries title= with its full text — the
// CSS (style.css, BREADCRUMB-CLAMP) ellipsises each one to a max-width.
export const CRUMB_DEPTH_CAP = 4;

// Pure: more than `cap` crumbs -> the first, one { more: [...collapsed] } entry
// standing for the middle, and the last two (cap 4 = first + … + last 2).
export function collapseCrumbs(items, cap = CRUMB_DEPTH_CAP) {
  if (!Array.isArray(items) || items.length <= cap) return items ?? [];
  const tail = Math.max(1, cap - 2);
  return [items[0], { more: items.slice(1, items.length - tail) }, ...items.slice(items.length - tail)];
}

let closeCrumbMore = null;

// The "…" crumb: a click lists the collapsed crumbs in a small fixed popover (same shape as the
// search-scope picker's); each row runs that crumb's own onClick. title= names them all.
function crumbMore(hidden) {
  const btn = el('button', {
    class: 'crumb-link crumb-more', type: 'button', 'aria-haspopup': 'menu', 'aria-expanded': 'false',
    title: hidden.map((h) => h.label).join(' › '), 'aria-label': `${hidden.length} more in the trail`,
  }, '…');
  btn.addEventListener('click', (ev) => {
    ev.stopPropagation();
    if (closeCrumbMore) { const wasMine = btn.getAttribute('aria-expanded') === 'true'; closeCrumbMore(); if (wasMine) return; }
    const panel = el('div', { class: 'scope-picker-panel crumb-more-panel', role: 'menu' },
      el('ul', {}, hidden.map((h) => el('li', {},
        el('button', {
          class: 'scope-picker-row', type: 'button', role: 'menuitem', title: h.label,
          onclick: () => { close(); h.onClick?.(); },
        }, el('span', { class: 'crumb-more-label' }, h.label))))));
    const onDoc = (e) => { if (!panel.contains(e.target) && !btn.contains(e.target)) close(); };
    const onKey = (e) => { if (e.key === 'Escape') { close(); btn.focus(); } };
    function close() {
      panel.remove();
      btn.setAttribute('aria-expanded', 'false');
      document.removeEventListener('click', onDoc, true);
      document.removeEventListener('keydown', onKey);
      closeCrumbMore = null;
    }
    closeCrumbMore = close;
    const r = btn.getBoundingClientRect();
    panel.style.top = `${r.bottom + 6}px`;
    panel.style.left = `${Math.max(8, Math.min(r.left, window.innerWidth - 320))}px`;
    btn.setAttribute('aria-expanded', 'true');
    document.body.append(panel);
    document.addEventListener('click', onDoc, true);
    document.addEventListener('keydown', onKey);
    panel.querySelector('button')?.focus();
  });
  return btn;
}

export function breadcrumb(items) {
  const shown = collapseCrumbs(items);
  const nodes = [];
  shown.forEach((item, i) => {
    if (i > 0) nodes.push(el('span', { class: 'crumb-sep', 'aria-hidden': 'true' }, '›'));
    if (item.more) { nodes.push(crumbMore(item.more)); return; }
    const label = String(item.label ?? '');
    nodes.push(i < shown.length - 1
      ? el('button', { class: 'crumb-link', type: 'button', title: label, onclick: item.onClick }, item.label)
      : el('span', { class: 'crumb-current', title: label }, item.label));
  });
  return el('nav', { class: 'breadcrumb', 'aria-label': 'breadcrumb' }, nodes);
}

// The switcher's quick-create dialogs are this codebase's
// first modal; kept generic (content + close) rather than switcher-specific
// so anything else that needs one later reuses it instead of inventing a
// second overlay pattern. Backdrop click and Escape both close; focus moves
// into the dialog so the same keyboard flow works as a page ever did.
export function openModal(titleText, contentNode) {
  const closeBtn = el('button', { class: 'modal-close', type: 'button', 'aria-label': 'Close' }, '×');
  const dialog = el('div', { class: 'modal-dialog', role: 'dialog', 'aria-modal': 'true' },
    el('div', { class: 'modal-header' }, el('h2', {}, titleText), closeBtn),
    contentNode);
  const overlay = el('div', { class: 'modal-overlay' }, dialog);

  function close() {
    overlay.removeEventListener('keydown', onKeydown);
    overlay.remove();
  }
  function onKeydown(ev) { if (ev.key === 'Escape') close(); }

  overlay.addEventListener('click', (ev) => { if (ev.target === overlay) close(); });
  overlay.addEventListener('keydown', onKeydown);
  closeBtn.addEventListener('click', close);

  document.body.append(overlay);
  (dialog.querySelector('input, select, textarea, button:not(.modal-close)') ?? dialog).focus();
  return close;
}

// A read-only command/config block with a copy button. Content is set via
// textContent (see the rule at the top of this file).
export function codeBlock(text, ariaLabel) {
  return el('div', { class: 'code-block' },
    el('pre', { 'aria-label': ariaLabel ?? 'command' }, el('code', {}, text)),
    el('div', { class: 'code-block-actions' }, copyButton(text)));
}
