// SPDX-License-Identifier: AGPL-3.0-or-later
// The Deliverables section of an opened task card
// (web/views/workTaskRows.js draws it in the Brief pane): the files and folders a task declares as its handover list.
//
//   Declared      one row per deliverable: its title or file name, repo and path, size, and a state chip
//                 (present | changed since declared | missing | path only). A click opens the content viewer with the WHOLE list as its
//                 set (‹ n / N ›, the arrow keys step through it); a folder opens as a listing. A row Kaarne cannot open (path only) is not
//                 in the set and does not open. "Remove" on a row is the Contributor's.
//   Detected      below it, "Detected, not declared": the files a session on this task wrote that the task does not list yet, each with
//                 "Add" (the Contributor's; the write is `accept`, source "accepted"). Shown only when there is something to add.
//   Empty         one line of words, no box.
//
// The routes (src/kaarne/Mcp/ApiRoutes.cpp):
//   GET  /api/work/tasks/:id/deliverables   -> { taskId, deliverables: [{ path, kind: 'file'|'folder', state: 'present'|'changed'|'missing',
//                                               title?, repoId?, repo?, repoPath?, pathOnly, declared: {bytes?, entries?, modifiedAt?},
//                                               current?: {…}, source, declaredBy, declaredAt, ordinal }] }
//   POST /api/work/tasks/:id/deliverables   { declare?, accept?, remove? } -> 200 { taskId, deliverables } | 400 deliverables_refused | 403
//
//   GET  /api/work/tasks/:id/deliverable-candidates (same visibility as the list, unknown or invisible task = 404)
//        -> { taskId, total, candidates: [{ path (absolute, '/'), kind: 'file'|'folder', reason: 'outside_worktree'|'other_repo'|'evidence',
//             sessions: [ids] ([] for evidence), bytes? (file) | entries? (folder), modifiedAt }] }   capped at 200 (`total` = found), evidence first.
//        No repo / repoPath / writtenBy: a candidate row shows its absolute path, a short reason label and the sessions count.
// `readDetected` below is the only place that reads it; any failure (404, a server without the route) is "nothing detected", so the section
// stays out of the way.
//
// It fetches on its own (one GET of the list, one of the candidates) and keeps what it read in `ui.deliv` (workTaskRows.newRowsUi), so a
// repaint of the page (a pin, a store change, a session poll) draws the same rows again with NO request; a card opened again after
// DELIVERABLES_TTL_MS reads again. The viewer is opened through `openSet(refs, index)` (default: ui/viewer.js openViewer).

import { api as defaultApi, friendlyMessage } from '../api.js';
import { el, replace, fmtBytes } from '../dom.js';
import { notify } from '../ui/notices.js';
import { localRef, openViewer } from '../ui/viewer.js';

export const DELIVERABLES_TTL_MS = 30_000;
export const deliverablesPath = (taskId) => `/api/work/tasks/${encodeURIComponent(taskId)}/deliverables`;
export const detectedPath = (taskId) => `/api/work/tasks/${encodeURIComponent(taskId)}/deliverable-candidates`;

const str = (v) => (typeof v === 'string' ? v : v == null ? '' : String(v));
const arr = (v) => (Array.isArray(v) ? v : []);
const baseName = (p) => str(p).replace(/\\/g, '/').replace(/\/+$/, '').split('/').pop();

// ---- pure model ---------------------------------------------------------------------------------------------------------------

// The state chip of a row: { key, tone, text, title }. A path-only row (Kaarne cannot open it) says that, whatever the file's state is.
export function deliverableChip(d) {
  if (d?.pathOnly) return { key: 'pathonly', tone: '', text: 'path only', title: str(d.pathOnlyNote) || 'path only: Kaarne cannot open it' };
  switch (d?.state) {
    case 'present': return { key: 'present', tone: 'good', text: 'present', title: 'The file is as it was when it was declared' };
    case 'changed': return { key: 'changed', tone: 'warn', text: 'changed since declared', title: 'The file or folder differs from what was recorded when it was declared' };
    case 'missing': return { key: 'missing', tone: 'bad', text: 'missing', title: 'Nothing is at this path now' };
    default: return { key: str(d?.state) || 'unknown', tone: '', text: str(d?.state) || 'unknown', title: '' };
  }
}

export const isFolder = (d) => d?.kind === 'folder';

// "Title" or the file name (a folder's with its trailing slash).
export function deliverableName(d) {
  const title = str(d?.title).trim();
  if (title) return title;
  const name = baseName(d?.repoPath || d?.path) || str(d?.path);
  return isFolder(d) ? `${name}/` : name;
}

// Where it is: { repo, path } — the repository's name with the path inside it, else the absolute path alone.
export function deliverableWhere(d) {
  const repo = str(d?.repo) || (d?.repoId != null ? `repo ${d.repoId}` : '');
  if (repo && str(d?.repoPath)) return { repo, path: str(d.repoPath) };
  return { repo: '', path: str(d?.path) };
}

// "12.3 KB", "4 entries", or "—" when nothing was measured (a missing file shows what was declared).
export function deliverableSize(d) {
  const m = d?.current ?? d?.declared ?? {};
  const fallback = d?.declared ?? {};
  if (isFolder(d)) {
    const n = m.entries ?? fallback.entries;
    return n == null ? '—' : `${n} ${n === 1 ? 'entry' : 'entries'}`;
  }
  const bytes = m.bytes ?? fallback.bytes;
  return bytes == null ? '—' : fmtBytes(bytes);
}

// The viewer's set for a list: one local reference per row Kaarne can open (a path-only row is left out), a folder as a listing.
// -> { refs, indexOf(row) } — indexOf is -1 for a row that is not in the set.
export function viewerSet(rows) {
  const refs = [];
  const at = new Map();
  for (const d of arr(rows)) {
    if (d?.pathOnly) continue;
    const ref = localRef(str(d.path), { name: deliverableName(d).replace(/\/$/, ''), dir: isFolder(d) });
    if (!ref) continue;
    at.set(d, refs.length);
    refs.push(ref);
  }
  return { refs, indexOf: (d) => (at.has(d) ? at.get(d) : -1) };
}

// A task row -> may this caller change its deliverables? Contributor of the task's workspace or an admin (the server's own rule;
// /api/me carries canWrite per workspace). No `me` at all (a page that cannot say): not offered.
export function canChangeDeliverables(me, task) {
  if (!me) return false;
  if (me.isAdmin) return true;
  return Boolean(arr(me.workspaces).find((w) => w.slug === task?.workspace_id)?.canWrite);
}

// The candidates read -> rows ({ candidates: [...] } as the server answers it; a row with no path is dropped).
export function detectedRows(res) {
  return arr(res?.candidates).filter((c) => c && typeof c.path === 'string' && c.path !== '');
}

// Why a candidate is listed: { key, text, title } — a short label for the row; the longer reading and the sessions go in its tooltip.
const REASONS = {
  outside_worktree: ['outside worktree', "Written by a session of this task outside the task's own worktree"],
  other_repo: ['other repo', 'Written by a session of this task inside another repository'],
  evidence: ['evidence folder', "The task's evidence folder"],
};
export function candidateReason(c) {
  const key = str(c?.reason);
  const [text, what] = REASONS[key] ?? [key.replace(/_/g, ' ') || 'detected', 'Detected, not declared'];
  const ids = arr(c?.sessions);
  const n = ids.length;
  return { key, text, title: n ? `${what} (${n} ${n === 1 ? 'session' : 'sessions'}: ${ids.join(', ')})` : what };
}

// What the section keeps per task across a repaint (ui.deliv).
const newEntry = () => ({ rows: null, detected: [], error: null, at: 0, promise: null, paint: null });

async function readDeliverables(api, taskId) {
  const res = await api.get(deliverablesPath(taskId), { fresh: true });
  return arr(res?.deliverables);
}
async function readDetected(api, taskId) {
  try { return detectedRows(await api.get(detectedPath(taskId), { fresh: true })); } catch { return []; }
}

// ---- the section --------------------------------------------------------------------------------------------------------------
// deliverablesSection(c) -> the section node.
//   c: { task, ui, canChange, now?, api?, openSet?(refs, index), onChanged?() }
export function deliverablesSection(c) {
  const { task } = c;
  const api = c.api ?? defaultApi;
  const id = task.task_id;
  const openSet = c.openSet ?? ((refs, index) => openViewer(refs[index], { set: refs, index }));
  if (!(c.ui.deliv instanceof Map)) c.ui.deliv = new Map();
  if (!c.ui.deliv.has(id)) c.ui.deliv.set(id, newEntry());
  const entry = c.ui.deliv.get(id);
  const nowMs = (c.now ?? new Date()).getTime?.() ?? Date.now();

  const count = el('span', { class: 'ppr-n ppr-dlv-n' });
  const body = el('div', { class: 'ppr-dlv-body' });
  const root = el('section', { class: 'ppr-dlv', 'data-deliverables': id, 'aria-label': 'Deliverables' },
    el('div', { class: 'ppr-k ppr-dlv-k' }, 'Deliverables', count), body);

  const busy = new Set(); // paths with a write in the air: their button is off
  const fail = (what, err) => notify(`${what}: ${friendlyMessage(err)}`, { variant: 'error', id: `deliv-${id}` });

  async function write(patch, what) {
    try {
      const res = await api.post(deliverablesPath(id), patch);
      entry.rows = arr(res?.deliverables);
      entry.at = nowMs;
      entry.error = null;
      return true;
    } catch (err) { fail(what, err); return false; }
  }
  async function remove(d) {
    if (busy.has(d.path)) return;
    busy.add(d.path);
    paint();
    const ok = await write({ remove: [d.path] }, `Could not remove ${deliverableName(d)}`);
    busy.delete(d.path);
    if (ok) entry.detected = await readDetected(api, id); // a file that was written may be detected again
    paint();
    if (ok) c.onChanged?.();
  }
  async function add(cand) {
    if (busy.has(cand.path)) return;
    busy.add(cand.path);
    paint();
    const ok = await write({ accept: [{ path: cand.path }] }, `Could not add ${baseName(cand.path)}`);
    busy.delete(cand.path);
    if (ok) entry.detected = entry.detected.filter((x) => x.path !== cand.path);
    paint();
    if (ok) c.onChanged?.();
  }

  function row(d, set) {
    const chip = deliverableChip(d);
    const where = deliverableWhere(d);
    const name = deliverableName(d);
    const at = set.indexOf(d);
    const openable = at >= 0;
    const node = el('div', {
      class: `ppr-dlv-row s-${chip.key}${openable ? ' ppr-dlv-openable' : ''}`, 'data-path': d.path, 'data-state': chip.key, 'data-kind': str(d.kind),
      role: 'listitem',
    },
      el('span', { class: 'ppr-dlv-name' }, openable
        ? el('button', { class: 'ppr-dlv-open', type: 'button', 'aria-label': `Open ${name}`, title: d.path }, tx(name, d.path, 'ppr-dlv-title'))
        : tx(name, d.path, 'ppr-dlv-title')),
      el('span', { class: 'ppr-dlv-where' }, where.repo ? el('span', { class: 'ppr-dlv-repo' }, where.repo) : null, tx(where.path, d.path, 'ppr-dlv-path')),
      el('span', { class: 'ppr-dlv-size' }, deliverableSize(d)),
      el('span', { class: 'ppr-dlv-state' }, el('span', { class: `ppr-chip ${chip.tone}`.trim(), title: chip.title }, chip.text)),
      el('span', { class: 'ppr-dlv-act' }, c.canChange
        ? el('button', {
            class: 'ppr-btn ppr-dlv-remove', type: 'button', 'aria-label': `Remove ${name} from the deliverables`, title: 'Remove from this task\'s deliverables (the file is not touched)',
            disabled: busy.has(d.path),
            onclick: (e) => { e.stopPropagation?.(); remove(d); },
          }, 'Remove')
        : null));
    if (openable) node.addEventListener('click', () => openSet(set.refs, at));
    return node;
  }

  function candidate(cand) {
    const where = deliverableWhere(cand);
    const name = deliverableName(cand);
    const size = deliverableSize({ ...cand, declared: { bytes: cand.bytes, entries: cand.entries } });
    const why = candidateReason(cand);
    return el('div', { class: 'ppr-dlv-row ppr-dlv-cand', 'data-path': cand.path, 'data-kind': str(cand.kind), 'data-reason': why.key, role: 'listitem' },
      el('span', { class: 'ppr-dlv-name' }, tx(name, cand.path, 'ppr-dlv-title')),
      el('span', { class: 'ppr-dlv-where' }, where.repo ? el('span', { class: 'ppr-dlv-repo' }, where.repo) : null, tx(where.path, cand.path, 'ppr-dlv-path')),
      el('span', { class: 'ppr-dlv-size' }, size),
      el('span', { class: 'ppr-dlv-state' }, tx(why.text, why.title, 'ppr-dlv-why ppr-muted ppr-small')),
      el('span', { class: 'ppr-dlv-act' }, c.canChange
        ? el('button', {
            class: 'ppr-btn ppr-dlv-add', type: 'button', 'aria-label': `Add ${name} to the deliverables`, title: 'Declare this file as a deliverable of this task',
            disabled: busy.has(cand.path), onclick: (e) => { e.stopPropagation?.(); add(cand); },
          }, 'Add')
        : null));
  }

  function paint() {
    const rows = entry.rows;
    replace(count, rows && rows.length ? String(rows.length) : '');
    if (rows === null) {
      replace(body, el('p', { class: 'ppr-muted ppr-small ppr-dlv-line' }, entry.error ? `Could not read the deliverables: ${entry.error}` : 'Reading the deliverables…'));
      return;
    }
    const set = viewerSet(rows);
    const parts = [];
    if (!rows.length) parts.push(el('p', { class: 'ppr-muted ppr-small ppr-dlv-line' }, 'No deliverables declared.'));
    else parts.push(el('div', { class: 'ppr-dlv-list', role: 'list' }, rows.map((d) => row(d, set))));
    if (entry.detected.length) {
      parts.push(el('div', { class: 'ppr-k ppr-dlv-k ppr-dlv-detk' }, 'Detected, not declared', el('span', { class: 'ppr-n' }, String(entry.detected.length))),
        el('div', { class: 'ppr-dlv-list ppr-dlv-detected', role: 'list' }, entry.detected.map(candidate)));
    }
    replace(body, parts);
  }

  entry.paint = paint; // the latest card of this task is the one a finished read paints
  paint();
  const stale = entry.at === 0 || nowMs - entry.at > DELIVERABLES_TTL_MS;
  if (stale && !entry.promise) {
    entry.promise = Promise.all([readDeliverables(api, id), readDetected(api, id)]).then(([rows, detected]) => {
      entry.rows = rows; entry.detected = detected; entry.error = null; entry.at = nowMs;
    }, (err) => {
      if (entry.rows === null) entry.error = friendlyMessage(err);
      entry.at = nowMs; // a failed read waits out the TTL too: a repaint is not a retry
    }).finally(() => { entry.promise = null; entry.paint?.(); });
  }
  return root;
}

// A one-line slot (workTaskRows' `one`, here so this file stands alone): cut with an ellipsis, the full text in the tooltip.
function tx(children, full, cls = '') {
  return el('span', { class: `ppr-tx ${cls}`.trim(), 'data-one': '', title: str(full) }, children);
}
