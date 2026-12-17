// SPDX-License-Identifier: AGPL-3.0-or-later
// The Work pages and the one scope (ui/scope.js).
//
// Work rows (plans, goals, tasks, questions, the ledger) belong to ONE workspace each and carry
// no repo column, so the three scope shapes read like this on every Work list page:
//
//   workspace  'tooling'        one read per feed with ?workspace=tooling — the page as it was
//   repo       'tooling/mcp'    the same rows as the workspace, plus the hint notice REPO_HINT
//                               (nothing in the rows can be narrowed to a repo)
//   all        'all'            GET /api/workspaces, then the same reads once per visible
//                               workspace; the page draws one section per workspace,
//                               a workspace with no rows collapsed to its heading
//   (none)     nothing known    one unfiltered read, as before the scope existed
//
// Repainting when the scope changes needs nothing here: the tree and the picker (app.js
// setScope) either navigate to the page with the new `?scope=` or store 'all' and call route(),
// and route() renders the view again — the view just asks readScope() when it renders.
//
// Kit-ish glue: reads (api.js) and DOM (dom.js), no view import.

import { api } from '../api.js';
import { el, notice } from '../dom.js';
import { errorNotice } from '../ui/states.js';
import { readScope, scopeWorkspace } from '../ui/scope.js';
import { pinnedScope } from '../ui/tabRoute.js';

export const REPO_HINT = 'Repo scope narrows nothing here — work is per workspace';

const enc = encodeURIComponent;

// The scope in force for the route being drawn. The router has already completed the address, so
// this only reads (address:false: no history write from a view).
export function workScope() {
  // A pinned tab has its own scope (never read from, nor written to, the shared slot).
  const pinned = pinnedScope();
  if (pinned) return pinned.scope;
  return readScope(typeof location !== 'undefined' ? location.hash : '', { address: false });
}

// 'all' | 'workspace' | 'repo' | 'none'
export function scopeShape(scope) {
  if (!scope) return 'none';
  return scope.kind === 'all' ? 'all' : scope.kind;
}

// path + ?workspace=<slug> (or &workspace= when the path already has a query); no slug: unchanged.
export function withWorkspace(path, ws) {
  if (!ws) return path;
  return `${path}${path.includes('?') ? '&' : '?'}workspace=${enc(ws)}`;
}

// The hint under a repo scope, else null.
export function repoHint(scope) {
  return scope?.kind === 'repo' ? notice('info', REPO_HINT) : null;
}

// loadSections(scope, read) -> { shape, sections: [{ slug, label, data, error? }] }
//   read(ws) -> Promise<data>; ws is the slug to pass as ?workspace=, or null for no narrowing.
//   workspace/repo/none: ONE section; a failing read throws (the router shows it, as it always did).
//   all: one section per visible workspace; a failing read is that section's `error`, the others
//   still draw.
export async function loadSections(scope, read) {
  const shape = scopeShape(scope);
  if (shape !== 'all') {
    const ws = scopeWorkspace(scope);
    return { shape, sections: [{ slug: ws, label: ws, data: await read(ws) }] };
  }
  const workspaces = await api.get('/api/workspaces');
  const sections = await Promise.all((workspaces ?? []).map(async (w) => {
    try {
      return { slug: w.slug, label: w.label || w.slug, data: await read(w.slug) };
    } catch (error) {
      return { slug: w.slug, label: w.label || w.slug, data: null, error };
    }
  }));
  return { shape, sections };
}

// allSections(loaded, { build, isEmpty }) -> { element, destroy }
// The 'all' shape's body: a heading per workspace. A workspace with nothing in it is only its
// heading (collapsed); one whose read failed shows the error; the others get build(section)
// -> { element, destroy }.
export function allSections(loaded, { build, isEmpty }) {
  const wrap = el('div', { class: 'work-ws-sections' });
  const built = [];
  for (const sec of loaded.sections) {
    const holder = el('div', { class: 'work-ws-section', 'data-ws': sec.slug });
    const empty = !sec.error && isEmpty(sec.data);
    holder.append(el('h2', { class: 'work-ws-heading' }, sec.label,
      el('span', { class: 'hint' }, sec.error ? 'could not be read' : empty ? 'nothing here yet' : '')));
    if (empty) holder.classList.add('is-empty');
    else if (sec.error) holder.append(errorNotice(sec.error));
    else {
      const part = build(sec);
      built.push(part);
      holder.append(part.element);
    }
    wrap.append(holder);
  }
  return {
    element: wrap,
    destroy() { for (const part of built.splice(0)) { try { part.destroy?.(); } catch { /* already gone */ } } },
  };
}

// Every section's rows of one feed, in section order (cross-links and counts that must see all
// of them: the plan titles of a task list, the overview's tiles).
export const flatten = (loaded, key) => loaded.sections.flatMap((s) => s.data?.[key] ?? []);
