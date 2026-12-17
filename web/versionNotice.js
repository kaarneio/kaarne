// SPDX-License-Identifier: AGPL-3.0-or-later
// "the server was updated".
//
// A tab or phone page left open across a redeploy runs OLD JavaScript against a NEW daemon, and until now
// nothing noticed. This module reads the page's ONE daemon feed (healthStore.js, GET /api/version) — it
// adds no timer and no request of its own — and keeps the FIRST answer's `web.fingerprint` and `commit`:
//
//   - a later answer with another `web.fingerprint`  -> one quiet bar: "The server was updated. Reload to get the new pages." + Reload;
//   - a later answer with another `commit` only      -> no bar; onCommit(fn) tells the footer to refresh its build label;
//   - an answer whose `api.version` is a number other than BUNDLE_API_VERSION
//                                                    -> the bar says the page is too old to work, Reload only;
//   - no `api` block (every older daemon), no `web` block, a failed request (404 from an older
//     server or the mock harness, offline) -> nothing.
//
// It NEVER reloads by itself: a half-typed message must not be lost. The bar is a button the person presses.
// Once shown the bar stays (latched), only its wording can go from "updated" to "too old".
//
// judgeVersion() is pure. createVersionNotice({ store, reload, bundleApi, classPrefix }) is for tests and for the
// phone shell; the dashboard uses the shared `versionNotice`. Strings are rendered through el() text nodes.

import { el, replace } from './dom.js';
import { healthStore } from './healthStore.js';

// The API number THIS bundle was built for. GET /api/version answers `api: { version: N }`;
// the day the daemon's N differs from this one the page is too old (or too new) to trust. Bump it, together with the
// daemon's number, when a route this bundle reads changes shape. Nothing reads it while the answer has no `api` block.
export const BUNDLE_API_VERSION = 1;

export const UPDATED_TEXT = 'The server was updated. Reload to get the new pages.';
export const TOO_OLD_TEXT = 'This page is too old to work with the server. Reload to get the new pages.';

const nonEmpty = (v) => (typeof v === 'string' && v !== '' ? v : null);
export const fingerprintOf = (v) => nonEmpty(v?.web?.fingerprint);
export const commitOf = (v) => nonEmpty(v?.commit);
// A number (or a numeric string) from the answer's `api.version`; null when there is no such block.
export function apiVersionOf(v) {
  const n = v?.api && typeof v.api === 'object' ? v.api.version : undefined;
  if (typeof n === 'number' && Number.isFinite(n)) return n;
  if (typeof n === 'string' && /^\d+$/.test(n)) return Number(n);
  return null;
}

// -> { baseline, mode: 'none'|'updated'|'too-old', commitChanged }. `baseline` is the first answer's
// { fingerprint, commit }; `answer` is the newest GET /api/version body (null = no usable answer).
export function judgeVersion(baseline, answer, bundleApi = BUNDLE_API_VERSION) {
  if (!answer || typeof answer !== 'object') return { baseline, mode: 'none', commitChanged: false };
  const base = baseline ?? { fingerprint: fingerprintOf(answer), commit: commitOf(answer) };
  const api = apiVersionOf(answer);
  const fp = fingerprintOf(answer);
  const commit = commitOf(answer);
  let mode = 'none';
  if (api !== null && api !== bundleApi) mode = 'too-old';
  else if (base.fingerprint && fp && fp !== base.fingerprint) mode = 'updated';
  const commitChanged = Boolean(base.commit && commit && commit !== base.commit);
  return { baseline: base, mode, commitChanged };
}

export function createVersionNotice({ store = healthStore, reload, bundleApi = BUNDLE_API_VERSION, classPrefix = 'version-notice' } = {}) {
  const doReload = () => (reload ? reload() : globalThis.location?.reload?.());
  let built = null;
  let unsub = null;
  let baseline = null;
  let mode = 'none'; // latched: 'none' -> 'updated' -> 'too-old', never back
  let lastCommit = null;
  const commitListeners = new Set();

  function build() {
    const text = el('span', { class: `${classPrefix}-text` });
    const button = el('button', { class: `btn btn-small ${classPrefix}-reload`, type: 'button', onclick: () => doReload() }, 'Reload');
    const root = el('div', { class: classPrefix, role: 'status', 'data-version-notice': 'none' }, text, button);
    root.hidden = true;
    built = { root, text, button };
  }

  function paint() {
    if (!built) build();
    const { root, text } = built;
    root.hidden = mode === 'none';
    root.setAttribute('data-version-notice', mode);
    replace(text, mode === 'too-old' ? TOO_OLD_TEXT : mode === 'updated' ? UPDATED_TEXT : '');
  }

  function onSnapshot(snap) {
    const answer = snap?.version ?? null;
    const r = judgeVersion(baseline, answer, bundleApi);
    baseline = r.baseline;
    if (r.mode === 'too-old' || (r.mode === 'updated' && mode === 'none')) {
      const before = mode;
      mode = r.mode;
      if (before !== mode) paint();
    }
    const commit = commitOf(answer);
    if (answer && commit && commit !== lastCommit) {
      const first = lastCommit === null;
      lastCommit = commit;
      if (!first || r.commitChanged) for (const fn of [...commitListeners]) { try { fn(answer); } catch { /* one listener's bug */ } }
    }
  }

  // The persistent element; the first call subscribes to the shared feed (which starts it when nobody else did).
  function node() {
    if (!built) { build(); paint(); }
    if (!unsub) unsub = store.subscribe(onSnapshot);
    return built.root;
  }

  // fn(answer) when the daemon's `commit` differs from the one it first answered with: refresh the footer's build label.
  function onCommit(fn) {
    if (typeof fn !== 'function') return () => {};
    commitListeners.add(fn);
    return () => commitListeners.delete(fn);
  }

  function destroy() { unsub?.(); unsub = null; }

  return { node, onCommit, destroy, mode: () => mode };
}

export const versionNotice = createVersionNotice();
