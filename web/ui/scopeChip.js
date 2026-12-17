// SPDX-License-Identifier: AGPL-3.0-or-later
// web/ui/scopeChip.js — the one scope chip.
//
// A page says what it is about: the whole 'Instance' (the pages that do not belong to one
// workspace: Overview, a single session, Settings, Configure, Members, Workspaces, Status),
// 'All workspaces', one workspace ('kaarne') or one repo of it ('kaarne / mcp') — the scope of
// ui/scope.js. pageHeader() (ui/page.js) draws the chip on every page
// from the route; nothing else builds a `.ui-scope-chip`. In a header the chip is the button that
// opens the scope picker (ctx.openScopePicker, a no-op until it exists). The panel header chips on Overview
// ("All workspaces") come through scopeChip() with ALL_SCOPE: the same builder,
// another scope. test: scopeChip.test.mjs fails if any other file builds the chip.
//
// Kit-only: imports dom.js's el and nothing from a view. routeScope() is pure.

import { el } from '../dom.js';
import { scopeFromHash, storedScope, repoScope, workspaceScope } from './scope.js';
import { pinnedScope } from './tabRoute.js';

export const INSTANCE_LABEL = 'Instance';
export const ALL_WORKSPACES_LABEL = 'All workspaces';

export const INSTANCE_SCOPE = Object.freeze({ kind: 'instance', label: INSTANCE_LABEL });
export const ALL_SCOPE = Object.freeze({ kind: 'all', label: ALL_WORKSPACES_LABEL });

// A route that carries its own workspace in the address.
const OWN_WORKSPACE = [
  /^\/workspaces\/([a-z0-9-]+)$/,
  /^\/settings\/workspace\/([a-z0-9-]+)$/,
];

// The routes that are about the whole instance (the side menu's Instance section, plus the
// admin pages and the status/kit/connect/team pages that have no workspace).
const INSTANCE_ROUTES = [
  /^\/overview$/,
  // one session; the board itself (#/orchestrator), the Inbox and the Agent sessions list
  // (#/orchestrator/sessions: its table is narrowed to the scope) read the scope
  /^\/orchestrator\/(?!sessions$)[^/]/,
  /^\/settings(\/|$)/,
  /^\/configure(\/|$)/,
  /^\/members$/,
  /^\/workspaces$/,
  /^\/status$/,
  /^\/team$/,
  /^\/kit$/,
  /^\/connect$/,
];

// The scope a workspace page stands in: the address's ?scope= (when the hash still carries
// it), else the stored one (kaarne.scope.v2: it is also where 'all' lives, which state.workspace
// does not say), else what the in-memory context holds.
function pickedScope(hash, state) {
  const pinned = pinnedScope(); // A pinned tab's chip says the tab's scope, not the shared slot's
  const found = pinned ? pinned.scope : (scopeFromHash(hash) ?? storedScope());
  if (found) return found;
  const ws = state?.workspace;
  if (!ws) return null;
  return (state.project && repoScope(ws, state.project.repoKey)) || workspaceScope(ws) || { kind: 'workspace', ws };
}

// routeScope(hash, state) -> { kind: 'instance'|'all'|'workspace'|'repo', label }
//   instance   a page for the whole instance
//   workspace  a page for one workspace: the one in the address, else the one picked
//   repo       a workspace page with a repo picked: 'kaarne / mcp'
//   all        a workspace page with no workspace picked (the feeds are then unfiltered)
export function routeScope(hash, state = null) {
  const path = String(hash ?? '').replace(/^#/, '').split(/[?#]/)[0] || '/overview';
  for (const re of OWN_WORKSPACE) {
    const m = path.match(re);
    if (m) return { kind: 'workspace', label: m[1] };
  }
  if (INSTANCE_ROUTES.some((re) => re.test(path))) return INSTANCE_SCOPE;
  const s = pickedScope(hash, state);
  if (s?.kind === 'repo') return { kind: 'repo', label: `${s.ws} / ${s.repo}` };
  if (s?.kind === 'workspace') return { kind: 'workspace', label: s.ws };
  return ALL_SCOPE;
}

const TITLES = {
  instance: 'This page is about the whole instance',
  all: 'This page covers every workspace',
};

// scopeChip(scope, onOpen?) -> the chip node. `scope` is a routeScope() result, or a bare label.
// With `onOpen` the chip is the button that opens the scope picker: aria-haspopup=dialog,
// aria-expanded (false; the picker sets it on the chip it was opened from), click -> onOpen(chip, event).
// Without one it is a plain label (the panel chips on Overview, which open nothing).
export function scopeChip(scope, onOpen = null) {
  const s = typeof scope === 'string' ? { kind: 'workspace', label: scope } : scope;
  const attrs = {
    class: 'chip ui-scope-chip mono',
    dataset: { scopeKind: s.kind },
    title: TITLES[s.kind] ?? (s.kind === 'repo' ? `This page is about the repo ${s.label}` : `This page is about the workspace ${s.label}`),
  };
  if (typeof onOpen !== 'function') return el('span', attrs, s.label);
  const chip = el('button', {
    ...attrs, type: 'button', 'aria-haspopup': 'dialog', 'aria-expanded': 'false',
    title: `${attrs.title} — change the scope`,
  }, s.label);
  chip.addEventListener('click', (ev) => onOpen(chip, ev));
  return chip;
}

// scopeChipForRoute(ctx) -> the chip for the page `ctx` belongs to. The hash comes from ctx
// (the router puts it there; a pinned tab carries its own), else the window's. Its click calls
// ctx.openScopePicker(chip) — looked up at click time, so a ctx that gains it later still works.
export function scopeChipForRoute(ctx) {
  const hash = ctx?.hash ?? globalThis.location?.hash ?? '';
  return scopeChip(routeScope(hash, ctx?.state), (chip, ev) => ctx?.openScopePicker?.(chip, ev));
}
