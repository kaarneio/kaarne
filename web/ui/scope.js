// SPDX-License-Identifier: AGPL-3.0-or-later
// web/ui/scope.js — the one scope of the dashboard.
//
// A scope is one of three shapes, written as a string in the address
// (`#/route?scope=…`) and in localStorage (`kaarne.scope.v2`):
//
//   'all'           { kind: 'all' }
//   'ws'            { kind: 'workspace', ws }
//   'ws/repoKey'    { kind: 'repo', ws, repo }
//
// It replaced the three older pre-v2 scope keys (web/README.md lists them);
// those are no longer read or written anywhere (one release
// after the migration shipped) -- kaarne.scope.v2 is the only stored key.
//
// Kit-only: no DOM, no view import. Every function takes an optional `env`
// ({ storage, location, history }) so a test can seed and observe them; the
// default is the page's own globals. Storage that throws (disabled, full) just
// means the scope does not persist.
import { readKey, writeKey, removeKey } from './prefs.js';

export const SCOPE_KEY = 'kaarne.scope.v2';

// Same shape the forms enforce for a workspace slug and a repo key (ui/form.js SLUG_RE).
const PART_RE = /^[a-z0-9][a-z0-9-]*$/;
const isPart = (v) => typeof v === 'string' && PART_RE.test(v);

export const ALL = Object.freeze({ kind: 'all' });

// 'all' is the scope word, so a workspace cannot be called that here.
const isWs = (ws) => isPart(ws) && ws !== 'all';
export function workspaceScope(ws) { return isWs(ws) ? { kind: 'workspace', ws } : null; }
export function repoScope(ws, repo) { return isWs(ws) && isPart(repo) ? { kind: 'repo', ws, repo } : null; }

// parseScope('all' | 'ws' | 'ws/repo') -> scope, or null for anything else
// (empty, non-string, extra segments, upper case, stray characters).
export function parseScope(str) {
  if (typeof str !== 'string') return null;
  if (str === 'all') return { kind: 'all' };
  const parts = str.split('/');
  if (parts.length === 1) return workspaceScope(parts[0]);
  if (parts.length === 2) return repoScope(parts[0], parts[1]);
  return null;
}

// formatScope(scope) -> the string parseScope reads back; null for a missing
// or malformed scope.
export function formatScope(s) {
  if (!s || typeof s !== 'object') return null;
  if (s.kind === 'all') return 'all';
  if (s.kind === 'workspace') return workspaceScope(s.ws) ? s.ws : null;
  if (s.kind === 'repo') return repoScope(s.ws, s.repo) ? `${s.ws}/${s.repo}` : null;
  return null;
}

export function sameScope(a, b) { return formatScope(a) === formatScope(b); }

// The workspace a scope stands in: the slug for workspace/repo scopes, null for
// 'all' and for no scope.
export function scopeWorkspace(s) { return s && (s.kind === 'workspace' || s.kind === 'repo') ? s.ws : null; }

// The `scope=` value in a hash's query string, or null. Only the part after the
// first '?' is read; a value that does not parse counts as absent.
export function scopeFromHash(hash) {
  const h = typeof hash === 'string' ? hash : '';
  const q = h.indexOf('?');
  if (q < 0) return null;
  const raw = new URLSearchParams(h.slice(q + 1)).get('scope');
  return raw == null ? null : parseScope(raw);
}

// The hash with its scope replaced (or added); scope null/malformed removes it.
export function withScopeInHash(hash, s) {
  const h = typeof hash === 'string' && hash ? hash : '#/';
  const q = h.indexOf('?');
  const path = q < 0 ? h : h.slice(0, q);
  const rest = (q < 0 ? '' : h.slice(q + 1)).split('&').filter((p) => p && !/^scope(=|$)/.test(p));
  const value = formatScope(s);
  if (value) rest.push(`scope=${value}`); // a scope string is [a-z0-9/-] only: nothing to escape
  return rest.length ? `${path}?${rest.join('&')}` : path;
}

// The hash without its `scope=` — what the router matches and the shell
// compares (most routes do not tolerate a query string). Unchanged when the
// hash carries no scope.
export function stripScope(hash) {
  const h = typeof hash === 'string' ? hash : '';
  return /[?&]scope=/.test(h) ? withScopeInHash(h, null) : h;
}

function envOf(env) {
  return {
    storage: env?.storage ?? (typeof localStorage !== 'undefined' ? localStorage : null),
    location: env?.location ?? (typeof location !== 'undefined' ? location : null),
    history: env?.history ?? (typeof history !== 'undefined' ? history : null),
  };
}

function storageGet(storage, key) {
  try { return storage ? readKey(key, { storage }) : null; } catch { return null; }
}

// The scope in storage (`kaarne.scope.v2`), or null.
export function storedScope(env) {
  return parseScope(storageGet(envOf(env).storage, SCOPE_KEY));
}

// True when the scope in force for a route ctx is "all" ("Show all workspaces"): ctx.getScope() (app.js), else the
// stored scope (a bare ctx without it). state.workspace is NOT that scope: under 'all' it stays the workspace the
// user came from.
export function isAllScope(ctx, env) {
  const scope = typeof ctx?.getScope === 'function' ? ctx.getScope() : storedScope(env);
  return scope?.kind === 'all';
}

function writeStorage(storage, s) {
  if (!storage) return;
  const value = formatScope(s);
  try {
    if (value) writeKey(SCOPE_KEY, value, { storage });
    else removeKey(SCOPE_KEY, { storage });
  } catch { /* storage disabled/full: the scope just doesn't persist */ }
}

function writeAddress(e, s) {
  if (!e.location || !e.history) return;
  const next = withScopeInHash(e.location.hash, s);
  if (next === e.location.hash) return;
  try { e.history.replaceState(null, '', next); } catch { /* no history: the address stays as it is */ }
}

// readScope(hash) — the scope in force for a route.
//   The address wins: a `?scope=` in `hash` is the scope, and it becomes the
//   stored one. A route without it is completed from storage and, unless `env.address === false`, the address is rewritten
//   with history.replaceState so a copied link carries the scope.
// Returns null when nothing is known (no address scope, nothing stored).
export function readScope(hash, env) {
  const e = envOf(env);
  const fromAddress = scopeFromHash(hash);
  if (fromAddress) {
    if (!sameScope(fromAddress, storedScope(e))) writeStorage(e.storage, fromAddress);
    return fromAddress;
  }
  const s = storedScope(e);
  if (s && env?.address !== false) writeAddress(e, s);
  return s;
}

// setScope(s) — make `s` the scope: writes kaarne.scope.v2 (null removes it)
// and, unless `env.address === false`, the address. Returns the scope written.
export function setScope(s, env) {
  const e = envOf(env);
  const value = formatScope(s) ? s : null;
  writeStorage(e.storage, value);
  if (env?.address !== false) writeAddress(e, value);
  return value;
}

// switchesWorkspace(prev, next) — true when moving from `prev` to `next` is a
// real change of workspace, the one thing app.js's onWorkspaceSwitched (cache
// clear + quick-chat reset) answers. Moving to 'all' is not one (the last
// picked workspace is still the one the cache holds); moving into a
// workspace/repo scope is one when its workspace differs from where `prev`
// stood. Moving between repos of one workspace is not.
export function switchesWorkspace(prev, next) {
  const to = scopeWorkspace(next);
  if (to == null) return false;
  return scopeWorkspace(prev) !== to;
}
