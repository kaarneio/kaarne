// SPDX-License-Identifier: AGPL-3.0-or-later
// web/ui/scopeRows.js — what the Sessions group (orchestrator board, bar, inbox,
// notifications, launch modal) asks of the scope.
//
// ui/scope.js owns the scope itself (shapes, address, storage). This file is the
// small part the session-shaped views share: which scope is in force for a view,
// and whether a row / thread / notification belongs to it.
//
//   all        every row
//   workspace  rows whose workspaceSlug is that workspace
//   repo       the workspace's rows narrowed on row.repo.repoKey — only sessions carry a
//              repo; a thread, a notification or a question has none, so a repo scope
//              shows its whole workspace for them
//
// A row without a workspaceSlug stays in view under a workspace scope (the board has
// always kept such a row: nothing says it belongs elsewhere). Kit-only: no DOM, no view.

import { scopeFromHash, storedScope, scopeWorkspace, workspaceScope, repoScope } from './scope.js';
import { routeHash, pinnedScope } from './tabRoute.js';

// currentScope(ctx) — the scope in force for a view, or null when none is known (which
// every consumer reads as 'all'). The app's ctx.getScope() is the answer (stored scope,
// else the one the in-memory context stands for). Without one — a test, a view mounted
// outside the router — the address's ?scope=, then storage, then state.workspace.
export function currentScope(ctx) {
  if (typeof ctx?.getScope === 'function') return ctx.getScope() ?? null;
  const pinned = pinnedScope();
  const found = pinned ? pinned.scope : (scopeFromHash(routeHash()) ?? storedScope());
  if (found) return found;
  const ws = ctx?.state?.workspace;
  if (!ws) return null;
  return (ctx.state.project && repoScope(ws, ctx.state.project.repoKey)) || workspaceScope(ws);
}

// The repo key of a repo scope, else null.
export function scopeRepoKey(scope) { return scope?.kind === 'repo' ? scope.repo : null; }

// "all workspaces" / "kaarne" / "kaarne / mcp" — the words a bar or an empty notice uses.
export function scopeWords(scope) {
  const ws = scopeWorkspace(scope);
  if (!ws) return 'all workspaces';
  return scope.kind === 'repo' ? `${ws} / ${scope.repo}` : ws;
}

// A workspace-carrying thing (thread, notification, question, section) under `scope`.
export function inScopeWorkspace(scope, slug) {
  const ws = scopeWorkspace(scope);
  return !ws || !slug || slug === ws;
}

// A session row under `scope`: its workspace, and under a repo scope its repo as well.
export function rowInScope(scope, row) {
  if (!inScopeWorkspace(scope, row?.workspaceSlug)) return false;
  const repo = scopeRepoKey(scope);
  return !repo || row?.repo?.repoKey === repo;
}

// A stable string for "has the scope this view painted changed" checks.
export function scopeKey(scope) {
  const ws = scopeWorkspace(scope);
  if (!ws) return 'all';
  return scope.kind === 'repo' ? `${ws}/${scope.repo}` : ws;
}
