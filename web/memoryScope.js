// SPDX-License-Identifier: AGPL-3.0-or-later
// The memory page's rescope control, pure parts.
//
// A memory lives in exactly one scope: global (no workspace, no repo), a workspace, or a repo
// (a repo implies its workspace). The page shows the current scope on every row, lets an admin
// re-home one row or many, and filters on "global only" so the legacy global rows can be triaged.
// The server does the work (PATCH /api/memories/:id, POST /api/memories/rescope) — the value
// strings below are the select's option values:
//   'global'            -> both null
//   'ws:<slug>'         -> workspace=<slug>
//   'repo:<ws>/<key>'   -> repo=<ws>/<key>

export const GLOBAL_VALUE = 'global';

// The scope a GET /api/memories row sits in, as the select's value ('' when it cannot be named:
// a repo whose workspace the row does not carry).
export function scopeValueOf(row) {
  if (row.repo) return row.workspace ? `repo:${row.workspace}/${row.repo}` : '';
  if (row.workspace) return `ws:${row.workspace}`;
  return GLOBAL_VALUE;
}

// What the row shows in its Scope column.
export function scopeLabel(row) {
  if (row.repo) return row.workspace ? `${row.workspace}/${row.repo}` : row.repo;
  if (row.workspace) return row.workspace;
  return 'global';
}

export const isGlobalRow = (row) => !row.workspace && !row.repo;

// The request body for a chosen option value; null for a value that is not an option.
export function scopeBody(value) {
  if (value === GLOBAL_VALUE) return { workspace: null, repo: null };
  if (typeof value === 'string' && value.startsWith('ws:') && value.length > 3) return { workspace: value.slice(3) };
  if (typeof value === 'string' && value.startsWith('repo:') && value.includes('/')) return { repo: value.slice(5) };
  return null;
}

// The options of the control: global first, then every workspace, then every repo under it.
// `workspaces`: GET /api/workspaces rows; `reposByWorkspace`: slug -> GET /api/workspaces/:slug/repos rows.
export function scopeOptions(workspaces, reposByWorkspace = {}) {
  const options = [{ value: GLOBAL_VALUE, label: 'global (every workspace)' }];
  for (const w of workspaces) options.push({ value: `ws:${w.slug}`, label: `workspace: ${w.label || w.slug}` });
  for (const w of workspaces) {
    for (const r of reposByWorkspace[w.slug] ?? []) {
      options.push({ value: `repo:${w.slug}/${r.repoKey}`, label: `repo: ${w.slug}/${r.repoKey}` });
    }
  }
  return options;
}

// Every workspace's repos, read once. A workspace whose repo list fails to load contributes none.
export async function loadReposByWorkspace(api, workspaces) {
  const entries = await Promise.all(workspaces.map(async (w) => {
    try { return [w.slug, await api.get(`/api/workspaces/${encodeURIComponent(w.slug)}/repos`)]; }
    catch { return [w.slug, []]; }
  }));
  return Object.fromEntries(entries);
}

// "Moved 3 of 4 (1 already there)" — the bulk result line.
export function rescopeSummary(result) {
  const total = result?.rescoped?.length ?? 0;
  const moved = result?.moved ?? 0;
  const same = total - moved;
  return `Moved ${moved} of ${total}${same > 0 ? ` (${same} already there)` : ''}.`;
}
