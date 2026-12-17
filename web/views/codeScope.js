// SPDX-License-Identifier: AGPL-3.0-or-later
// The Code and Knowledge pages and the one scope (ui/scope.js).
//
// The sibling of workScope.js for the pages that belong to ONE workspace and cannot sum
// workspaces up: Freshness, Journals, Atlas, the Code overview (under All they say "pick a
// workspace" with one button per visible workspace, they do not guess). Search, the Wiki and the
// Knowledge overview can read every workspace, so they only ask pageScope() what to narrow to.
//
//   pageScope(ctx) -> { scope, shape, workspace, repo, repoPath }
//     shape       'all' | 'workspace' | 'repo' | 'none'  (workScope.js scopeShape)
//     workspace   the scope's workspace slug, or null (under All, and with nothing picked)
//     repo        the repo key of a repo scope, else null
//     repoPath    'workspace/repoKey' of a repo scope (what the search route and /api/freshness call a repo), else null
//   A page opened with no scope at all (a bare address, nothing stored: only before a first pick) falls back
//   to the context's workspace, exactly as every page read it before the scope existed.
//
//   pickWorkspace(ctx, { text }) -> a node: emptyState with ONE control per visible workspace.
//   Choosing one makes it the scope (ctx.setScope, app.js) and the page repaints through route().
//
// Repainting needs nothing here (app.js setScope navigates with ?scope= or stores 'all' and calls route()).

import { api } from '../api.js';
import { el } from '../dom.js';
import { emptyState, errorNotice } from '../ui/states.js';
import { workspaceScope, withScopeInHash, stripScope } from '../ui/scope.js';
import { workScope, scopeShape } from './workScope.js';
import { routeHash } from '../ui/tabRoute.js';

export function pageScope(ctx) {
  const scope = workScope();
  const shape = scopeShape(scope);
  if (shape === 'none') return { scope: null, shape, workspace: ctx?.state?.workspace ?? null, repo: null, repoPath: null };
  if (shape === 'all') return { scope, shape, workspace: null, repo: null, repoPath: null };
  const repo = shape === 'repo' ? scope.repo : null;
  return { scope, shape, workspace: scope.ws, repo, repoPath: repo ? `${scope.ws}/${repo}` : null };
}

// The page's reply when it needs a workspace and the scope names none.
function pickTo(ctx, slug) {
  const next = workspaceScope(slug);
  if (!next) return;
  if (typeof ctx?.setScope === 'function') { ctx.setScope(next); return; }
  const raw = stripScope(routeHash() || '#/overview');
  ctx?.navigate?.(withScopeInHash(raw, next));
}

export async function pickWorkspace(ctx, { text = 'Pick a workspace — this page is per workspace.' } = {}) {
  let workspaces;
  try {
    workspaces = await api.get('/api/workspaces');
  } catch (e) {
    return errorNotice(e);
  }
  const buttons = (workspaces ?? []).map((w) => el('button', {
    class: 'btn btn-small', type: 'button', 'data-ws': w.slug, onclick: () => pickTo(ctx, w.slug),
  }, w.label || w.slug));
  return emptyState({
    icon: 'folder',
    text: buttons.length ? text : `${text} No workspace is visible to you yet.`,
    action: buttons.length ? el('div', { class: 'scope-pick' }, buttons) : null,
  });
}

// The repos (listAllRepos rows) a scope covers: a workspace or repo scope lists its workspace's repos; All and
// no scope list every repo. repoInScope picks the scope's own repo out of them (a repo scope), else null.
export function reposInScope(repos, sc) {
  return sc?.shape !== 'none' && sc?.workspace ? repos.filter((r) => r.wsSlug === sc.workspace) : repos;
}
export function repoInScope(repos, sc) {
  return sc?.repo ? (repos.find((r) => r.repoKey === sc.repo) ?? null) : null;
}
