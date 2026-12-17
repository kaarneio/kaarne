// SPDX-License-Identifier: AGPL-3.0-or-later
// The documents page of a repository:
//   #/docs?repo=<id>&path=<relative path>&open=<folder>&open=<folder>…
// Left: a folder tree, read lazily — ONE GET /api/content/dir per folder the person opens, never the whole tree. Right: the
// content viewer (ui/viewer.js createViewer, the one reader there is) showing the picked file or folder. What is listed is
// what is on disk NOW (the dir route reads the disk and the dashboard asks with `fresh`), not what the index holds: a file
// written a minute ago and never indexed is there, and a picture or an HTML mock-up opens as itself.
//
// The address keeps the state: the picked path and the open folders (`open` repeats, one value per folder, so a name with
// any character in it needs no escape of its own). Picks and toggles rewrite the address in place (no navigation, no history
// entry); a reload or a pasted link opens the same folders and the same file.
//
// A repository with no folder on this machine (/api/content/roots names no localRoot for it) says so: the page has nothing
// to list there, and the Explorer (the index) is the way on.
//
// Layout, as in the Explorer: a list panel beside the viewer ("cd-split"), the viewer as the page's right side.
//
// The pure half (parseDocsHash, docsHash, relativeTo, createTreeModel) is exported for docs.test.mjs.

import { api, friendlyMessage, listAllRepos } from '../api.js';
import { el, replace, breadcrumb, notice } from '../dom.js';
import { pageHeader } from '../ui/page.js';
import { emptyState, errorNotice } from '../ui/states.js';
import { replaceHash, routeHash } from '../ui/tabRoute.js';
import { createViewer, localRef, contentDirUrl, CONTENT_ROOTS_URL, repoLocalPath } from '../ui/viewer.js';

// ---- the address -------------------------------------------------------------------------------

// "a//b/./c/" -> "a/b/c"; '' (the root) for nothing; null for a path that climbs out ("..") or is not text.
export function normalizeRelPath(raw) {
  if (raw == null) return '';
  if (typeof raw !== 'string') return null;
  const parts = [];
  for (const part of raw.replace(/\\/g, '/').split('/')) {
    if (!part || part === '.') continue;
    if (part === '..') return null;
    parts.push(part);
  }
  return parts.join('/');
}

// "a/b/c" -> ["a", "a/b"] (the folders above it, outermost first); [] for a name at the root.
export function ancestorsOf(rel) {
  const parts = String(rel ?? '').split('/').filter(Boolean);
  const out = [];
  for (let i = 1; i < parts.length; i += 1) out.push(parts.slice(0, i).join('/'));
  return out;
}

export const parentOf = (rel) => { const i = String(rel).lastIndexOf('/'); return i < 0 ? '' : rel.slice(0, i); };

// hash -> { repoId, path, open, extra }. repoId is null when the address names no repository (or none a number);
// path '' is the root of the repository; open is the folders the address keeps open (a path that climbs out is dropped);
// extra is every other parameter (the scope), carried over verbatim when the address is rewritten.
export function parseDocsHash(hash) {
  const h = String(hash ?? '');
  const q = h.indexOf('?');
  const params = new URLSearchParams(q < 0 ? '' : h.slice(q + 1));
  const id = Number(params.get('repo'));
  const open = [];
  for (const value of params.getAll('open')) {
    const rel = normalizeRelPath(value);
    if (rel && !open.includes(rel)) open.push(rel);
  }
  const extra = new URLSearchParams();
  for (const [k, v] of params) if (k !== 'repo' && k !== 'path' && k !== 'open') extra.append(k, v);
  return { repoId: Number.isInteger(id) && id > 0 ? id : null, path: normalizeRelPath(params.get('path')) ?? '', open, extra };
}

// The inverse: the address of a state. `open` is written in the order given; `extra` (a URLSearchParams) rides at the end.
export function docsHash({ repoId, path = '', open = [], extra = null }) {
  const params = new URLSearchParams();
  if (repoId != null) params.set('repo', String(repoId));
  if (path) params.set('path', path);
  for (const folder of open) params.append('open', folder);
  if (extra) for (const [k, v] of extra) params.append(k, v);
  return `#/docs?${params.toString()}`;
}

// An absolute path under `root` -> its path relative to it ('' for the root itself); null when it lies outside.
// A drive path folds case, as the content routes do.
export function relativeTo(root, abs) {
  const clean = (p) => String(p ?? '').replace(/\\/g, '/').replace(/\/+$/, '');
  const r = clean(root);
  const a = clean(abs);
  const fold = /^[A-Za-z]:/.test(r) ? (s) => s.toLowerCase() : (s) => s;
  if (fold(a) === fold(r)) return '';
  const prefix = r.endsWith('/') ? r : `${r}/`;
  return fold(a).startsWith(fold(prefix)) ? a.slice(prefix.length) : null;
}

// ---- the tree model ----------------------------------------------------------------------------

// One folder's entries as the tree draws them: folders first, then files, each by name.
export function sortEntries(entries) {
  const rows = (Array.isArray(entries) ? entries : []).filter((e) => e && typeof e.name === 'string' && e.name && !e.name.includes('/'));
  return rows
    .map((e) => ({ name: e.name, kind: e.kind === 'dir' ? 'dir' : 'file', bytes: typeof e.bytes === 'number' ? e.bytes : null }))
    .sort((a, b) => Number(b.kind === 'dir') - Number(a.kind === 'dir') || a.name.localeCompare(b.name));
}

// createTreeModel({ list, onChange }) -> the folder tree as data; no DOM.
//   list(rel)  -> Promise<{ entries, truncated }>   one read of the folder (rel '' = the root); a rejection is a folder that
//                                                   "could not be read" (the row says so, and a toggle tries again)
//   onChange() each time what rows() would answer changed
//   open       the Set of open folders (the root is always open and is not in it)
//   rows()     the visible rows, depth first: { path, name, depth, kind: 'dir' | 'file' | 'note', open, status, selected, bytes, note }
//              a 'note' row is a line under an open folder: loading, could not be read, empty, truncated
// Lazy: nothing is read until a folder is open; `ensure(rel)` reads it once (a second call shares the first), `refresh()`
// reads every open folder again.
export function createTreeModel({ list, onChange = () => {}, open = [], picked = '' } = {}) {
  const openSet = new Set(open);
  const dirs = new Map(); // rel -> { status: 'loading' | 'ready' | 'failed', entries, truncated, promise }
  let selected = picked;
  let generation = 0;

  function ensure(rel, { again = false } = {}) {
    const have = dirs.get(rel);
    if (have && !again && have.status !== 'failed') return have.promise;
    const my = generation;
    const slot = { status: 'loading', entries: have?.entries ?? [], truncated: false, promise: null };
    slot.promise = Promise.resolve().then(() => list(rel)).then((res) => {
      if (my !== generation) return;
      slot.entries = sortEntries(res?.entries);
      slot.truncated = Boolean(res?.truncated);
      slot.status = 'ready';
    }, () => {
      if (my !== generation) return;
      slot.status = 'failed';
    }).then(() => { if (my === generation) onChange(); });
    dirs.set(rel, slot);
    onChange();
    return slot.promise;
  }

  // Reads the root and every open folder (and the folders above the picked path, which a reload must show open).
  function start() { return Promise.all(['', ...openSet].map((rel) => ensure(rel))); }

  function setOpen(rel, on) {
    if (!rel) return Promise.resolve();
    if (on) openSet.add(rel); else openSet.delete(rel);
    onChange();
    return on ? ensure(rel) : Promise.resolve();
  }
  const toggle = (rel) => setOpen(rel, !openSet.has(rel));

  // Open every folder above `rel` (so it can be seen), reading each; resolves when they are read.
  function reveal(rel) {
    const above = ancestorsOf(rel);
    for (const a of above) openSet.add(a);
    onChange();
    return Promise.all(['', ...above].map((a) => ensure(a)));
  }

  function select(rel) { selected = rel; onChange(); }

  function refresh() {
    generation += 1;
    const targets = ['', ...openSet];
    dirs.clear();
    return Promise.all(targets.map((rel) => ensure(rel)));
  }

  // The entry named by `rel`, from its parent's listing; null while the parent is unread or does not list it.
  function entryOf(rel) {
    if (!rel) return { name: '', kind: 'dir', bytes: null };
    const parent = dirs.get(parentOf(rel));
    return parent?.status === 'ready' ? parent.entries.find((e) => e.name === rel.slice(parentOf(rel) ? parentOf(rel).length + 1 : 0)) ?? null : null;
  }

  function rows() {
    const out = [];
    const walk = (rel, depth) => {
      const slot = dirs.get(rel);
      if (!slot || slot.status === 'loading') { out.push({ path: rel, name: '', depth, kind: 'note', note: 'Loading…', status: 'loading' }); return; }
      if (slot.status === 'failed') { out.push({ path: rel, name: '', depth, kind: 'note', note: 'This folder could not be read.', status: 'failed' }); return; }
      if (!slot.entries.length) out.push({ path: rel, name: '', depth, kind: 'note', note: 'This folder is empty.', status: 'ready' });
      for (const e of slot.entries) {
        const path = rel ? `${rel}/${e.name}` : e.name;
        const isOpen = e.kind === 'dir' && openSet.has(path);
        out.push({ path, name: e.name, depth, kind: e.kind, open: isOpen, status: dirs.get(path)?.status ?? null, selected: path === selected, bytes: e.bytes });
        if (isOpen) walk(path, depth + 1);
      }
      if (slot.truncated) out.push({ path: rel, name: '', depth, kind: 'note', note: 'The listing stops here: the folder holds more than Kaarne lists.', status: 'ready' });
    };
    walk('', 0);
    return out;
  }

  return {
    open: openSet, rows, ensure, start, setOpen, toggle, reveal, select, refresh, entryOf,
    openList: () => [...openSet].sort(),
    picked: () => selected,
  };
}

// ---- the page ----------------------------------------------------------------------------------

const BYTES = (n) => (n == null ? '' : n < 1024 ? `${n} B` : n < 1048576 ? `${(n / 1024).toFixed(n < 10240 ? 1 : 0)} KB` : `${(n / 1048576).toFixed(1)} MB`);

function pageRoot(...children) { return el('div', { class: 'docs-page cards-v2 cards-v3' }, children); }

export async function render(container, ctx) {
  const start = parseDocsHash(ctx?.hash ?? routeHash());
  const crumbs = (name) => [{ label: 'Code', onClick: () => ctx.navigate('#/code') }, ...(name ? [{ label: name }] : []), { label: 'Documents' }];

  if (start.repoId == null) {
    replace(ctx.crumbSlot, breadcrumb(crumbs(null)));
    let repos = [];
    try { repos = await listAllRepos(); } catch (e) {
      replace(container, pageRoot(pageHeader(ctx, { title: 'Documents' }), errorNotice(e)));
      return undefined;
    }
    replace(container, pageRoot(
      pageHeader(ctx, { title: 'Documents', sub: 'Pick a repository to browse its folders as they are on disk.' }),
      repos.length
        ? el('ul', { class: 'docs-repo-list' }, repos.map((r) => el('li', {}, el('a', { href: docsHash({ repoId: r.id }) }, r.label || r.repoKey))))
        : emptyState({ text: 'No repository is registered yet.' })));
    return undefined;
  }

  const repoId = start.repoId;
  let repos;
  let roots;
  try {
    [repos, roots] = await Promise.all([listAllRepos(), api.get(CONTENT_ROOTS_URL, { fresh: true }).catch(() => null)]);
  } catch (e) {
    replace(container, pageRoot(pageHeader(ctx, { title: 'Documents', crumbs: crumbs(null) }), errorNotice(e)));
    return undefined;
  }
  const repo = repos.find((r) => r.id === repoId);
  if (!repo) {
    replace(container, pageRoot(pageHeader(ctx, { title: 'Documents', crumbs: crumbs(null) }), notice('critical', `No repository #${repoId}.`)));
    return undefined;
  }
  const name = repo.label || repo.repoKey;
  const header = pageHeader(ctx, { crumbs: crumbs(repo.repoKey), title: name, sub: 'Documents: the folders of this repository as they are on disk now — pictures, pages and text open as themselves, with no index run.' });
  const local = (Array.isArray(roots?.repos) ? roots.repos : []).find((r) => Number(r?.repoId) === repoId && r.localRoot);
  if (!local) {
    // The one honest line: there is no folder of this repository on the machine this Kaarne runs on.
    replace(container, pageRoot(header, emptyState({
      icon: 'folder',
      text: roots ? 'This repository has no folder on this machine, so there is nothing to browse here. Its indexed text is in the Explorer.' : 'Kaarne could not tell where this repository lies on this machine, so there is nothing to browse here.',
      action: el('a', { class: 'btn btn-small', href: `#/repos/${repoId}/browse` }, 'Open in the Explorer'),
    })));
    return undefined;
  }
  const root = String(local.localRoot).replace(/\\/g, '/').replace(/\/+$/, '');
  const absOf = (rel) => (rel ? repoLocalPath(root, rel) : root);

  let alive = true;
  let picked = start.path; // '' = the repository's root
  const extra = start.extra;

  const model = createTreeModel({
    open: [...start.open, ...ancestorsOf(picked)],
    picked,
    list: (rel) => api.get(contentDirUrl(absOf(rel)), { fresh: true }),
    onChange: () => { if (alive) paintTree(); },
  });

  // -- the address (replaceState: no navigation, no history entry) --
  const writeAddress = () => replaceHash(docsHash({ repoId, path: picked, open: model.openList(), extra }));

  // -- the viewer --
  const viewer = createViewer({
    inPlace: true,
    onShow: ({ ref }) => {
      // The viewer went somewhere itself (a folder or a file clicked in its listing, ‹ ›, the way back): follow it.
      if (!alive || ref?.kind !== 'local') return;
      const rel = relativeTo(root, ref.path);
      if (rel == null || rel === picked) return;
      picked = rel;
      model.select(rel);
      model.reveal(rel); // the folders above it are opened (and read), so the row can be seen
      writeAddress();
    },
  });
  viewer.node.classList.add('viewer-page', 'docs-viewer');

  function showPicked() {
    const entry = picked ? model.entryOf(picked) : { kind: 'dir' };
    const dir = !picked || entry?.kind === 'dir';
    const ref = localRef(absOf(picked), dir ? { dir: true } : {});
    const parent = picked ? localRef(absOf(parentOf(picked)), { dir: true }) : null;
    const files = !dir && picked ? (model.rows().filter((r) => r.kind === 'file' && parentOf(r.path) === parentOf(picked)).map((r) => localRef(absOf(r.path)))) : [];
    viewer.show(ref, { folder: parent, set: files.length > 1 ? files : null });
  }

  function pick(rel) {
    picked = rel;
    model.select(rel);
    for (const a of ancestorsOf(rel)) model.open.add(a);
    writeAddress();
    showPicked();
  }

  // -- the tree --
  const treeBody = el('div', { class: 'docs-tree', role: 'tree', 'aria-label': `Folders of ${name}` });
  const refreshBtn = el('button', { class: 'btn btn-small', type: 'button', title: 'Read the open folders from the disk again', onclick: () => model.refresh() }, 'Refresh');

  function paintTree() {
    const rows = model.rows().map((row) => {
      const pad = { style: { '--docs-depth': String(row.depth) } }; // CSP: the CSSOM, never a style attribute
      if (row.kind === 'note') return el('div', { class: `docs-note small ${row.status === 'failed' ? 'docs-note-failed' : 'muted'}`, role: 'none', ...pad }, row.note);
      if (row.kind === 'dir') {
        return el('div', { class: 'docs-row docs-dir' + (row.selected ? ' docs-on' : ''), role: 'treeitem', 'aria-level': String(row.depth + 1), 'aria-expanded': String(Boolean(row.open)), 'aria-selected': String(row.selected), 'data-path': row.path, ...pad },
          el('button', { class: 'docs-chev', type: 'button', 'aria-label': `${row.open ? 'Close' : 'Open'} ${row.name}`, onclick: () => { model.toggle(row.path); writeAddress(); } }, row.open ? '▾' : '▸'),
          el('button', { class: 'docs-name', type: 'button', onclick: () => { if (!row.open) model.setOpen(row.path, true); pick(row.path); } }, `${row.name}/`));
      }
      return el('div', { class: 'docs-row docs-file' + (row.selected ? ' docs-on' : ''), role: 'treeitem', 'aria-level': String(row.depth + 1), 'aria-selected': String(row.selected), 'data-path': row.path, ...pad },
        el('span', { class: 'docs-chev', 'aria-hidden': 'true' }, ''),
        el('button', { class: 'docs-name', type: 'button', title: BYTES(row.bytes), onclick: () => pick(row.path) }, row.name));
    });
    replace(treeBody, rows);
  }

  replace(container, pageRoot(header,
    el('div', { class: 'docs-split' },
      el('section', { class: 'docs-list', 'aria-label': 'Folders' },
        el('div', { class: 'docs-list-head' }, el('span', { class: 'docs-root mono', title: root }, `${repo.repoKey}/`), refreshBtn),
        treeBody),
      viewer.node)));
  paintTree();

  // The folders the address keeps open, and the ones above the picked path, are read before the viewer shows the path (the
  // listing says whether it is a folder or a file); a listing that fails leaves the row's own line, never a blank page.
  try {
    await model.start();
    await model.reveal(picked);
  } catch (e) {
    replace(treeBody, notice('critical', friendlyMessage(e)));
  }
  if (!alive) return undefined;
  paintTree();
  showPicked();
  if (picked || start.open.length) writeAddress();
  return () => { alive = false; viewer.destroy(); };
}
