// SPDX-License-Identifier: AGPL-3.0-or-later
// The knowledge map, v1's centerpiece: it does not contain the plans but
// what the plans created, where they
// link to on code, symbols. The map's spine is the artifact — repo →
// directory → file → symbol — with work as provenance ANNOTATIONS on
// each node (backlinkCount badges, expandable into the actual "Linked
// here" list), not a work-centric mirror of plan detail.
//
// The page is a panelPage (web/ui/page.js) in two stacks — the file
// tree (Files) on the left; on the right the picked file's symbols as cards
// (name, kind, line) and the work that links to the file (the backlinks card).
// hashQuery / withQuery / buildTree come from web/ui/util.js (no local copies).
//
// The scope is structural,
// rendered on demand, zero prose, zero new schema. Reuses exactly what
// already exists rather than inventing a parallel data path: the same
// /api/repos/:id/tree browse.js's Tree mode reads (now carrying
// backlinkCounts), and the same /api/repos/:id/file?path= browse.js reads
// for content (now carrying backlinkCount per symbol).
//
// List | Tree. List (this page's panels) stays the default; `view=tree` (or the stored choice,
// ui/prefs.js) draws the same data as the lazy card tree of wikiTree.js, with the work overlays on it.

import { api, listAllRepos } from '../api.js';
import { el, replace, fmtCount } from '../dom.js';
import { panelPage, headedPanel } from '../ui/page.js';
import { card, cardGrid } from '../ui/card.js';
import { chip } from '../ui/chips.js';
import { emptyState, errorNotice } from '../ui/states.js';
import { hashQuery, withQuery, buildTree } from '../ui/util.js';
import { backlinksCard } from './backlinks.js';
import { openInViewerAction } from './openInViewer.js';
import { addFilterRow, mountPage } from './workPagePanels.js';
import { pageScope, reposInScope, repoInScope } from './codeScope.js';
import { createTrail } from './trail.js';
import { replaceHash } from '../ui/tabRoute.js';
import { createCodeTree, parseTreeState, treeStateUpdates, resolveView, rememberView } from './wikiTree.js';

const linkCountTitle = (n) => `${n} link${n === 1 ? '' : 's'} here`;

// One symbol of the picked file: its name is the header above the card, then kind, line and link count and the
// "Why does this exist" action in that header; the body is the symbol's "Linked here" list, drawn when the header is opened (a
// symbol that work links to shows the file route's own backlinkCount and starts closed, as the tile did before a click).
// The "Why does this exist" action opens the provenance trail (onTrail) -- the address carries it.
function symbolCard(sym, { onTrail = null, trailOpen = false } = {}) {
  const chips = [chip(sym.kind ?? 'symbol', { dot: false })];
  if (sym.startLine != null) chips.push(chip(`line ${sym.startLine}`, { dot: false }));
  if (sym.backlinkCount > 0) chips.push(chip(String(sym.backlinkCount), { dot: false, title: linkCountTitle(sym.backlinkCount) }));
  const trailButton = sym.symbolId != null && onTrail
    ? el('button', {
        class: 'btn btn-small tr-action', type: 'button', 'aria-pressed': trailOpen ? 'true' : 'false',
        title: 'Trace this symbol back through its commits, plans, questions and rulings',
        onclick: () => onTrail(sym),
      }, 'Why does this exist')
    : null;
  return headedPanel({
    title: el('span', { class: 'mono' }, sym.name),
    summary: el('span', { class: 'chip-row' }, chips),
    actions: trailButton ? [trailButton] : null,
    expanded: false, className: 'symbol-card',
    body: () => (sym.backlinkCount > 0 && sym.symbolId != null
      ? backlinksCard('symbol', sym.symbolId, { titled: false })
      : el('p', { class: 'muted' }, 'Nothing links to this symbol yet.')),
  }).element;
}

function renderTreeNode(node, prefix, counts, selectedPath, openPath) {
  const children = [];
  for (const [name, child] of [...node.dirs.entries()].sort((a, b) => (a[0] < b[0] ? -1 : 1))) {
    const dirPath = prefix ? `${prefix}/${name}` : name;
    const details = el('details', { class: 'tree-dir' }, el('summary', {}, name), renderTreeNode(child, dirPath, counts, selectedPath, openPath));
    if (selectedPath && selectedPath.startsWith(dirPath + '/')) details.open = true;
    children.push(details);
  }
  for (const f of node.files.sort((a, b) => (a.name < b.name ? -1 : 1))) {
    const count = counts[f.path] ?? 0;
    children.push(el('button', {
      class: 'path-item tree-file' + (f.path === selectedPath ? ' active' : ''),
      type: 'button', onclick: () => openPath(f.path),
    }, f.name, count > 0 ? el('span', { class: 'sidebar-qbadge', title: linkCountTitle(count) }, String(count)) : null));
  }
  return el('div', { class: 'tree-children' }, children);
}

export async function render(container, ctx) {
  const q = hashQuery();
  const selectedPath = q.get('path');
  const trailId = q.get('trail'); // The symbol whose trail is open; a reload restores it

  let repos;
  try {
    repos = await listAllRepos();
  } catch (e) {
    replace(container, errorNotice(e));
    return undefined;
  }

  // A workspace scope lists that workspace's repos; a repo scope also opens its repo when the
  // address names none (an explicit ?repo= still wins). All lists every repo, as before.
  const sc = pageScope(ctx);
  repos = reposInScope(repos, sc);
  const selectedRepoId = q.get('repo') ? Number(q.get('repo')) : (repoInScope(repos, sc)?.id ?? null);

  function go(updates) { ctx.navigate(`#/wiki${withQuery(q, updates)}`); }

  const repoSelect = el('select', { 'aria-label': 'repo' },
    el('option', { value: '' }, 'Select a repo…'),
    repos.map((r) => el('option', { value: String(r.id) }, r.repoKey)));
  if (selectedRepoId != null) repoSelect.value = String(selectedRepoId);
  repoSelect.addEventListener('change', () => go({ repo: repoSelect.value || null, path: null, trail: null, open: null, edges: null }));

  // List | Tree: the address carries it, the stored choice is only the default.
  const view = resolveView(q);
  const viewSwitch = el('div', { class: 'wiki-view-switch', role: 'group', 'aria-label': 'Wiki view' },
    [['list', 'List'], ['tree', 'Tree']].map(([v, label]) => el('button', {
      class: 'btn btn-small', type: 'button', 'aria-pressed': view === v ? 'true' : 'false',
      title: v === 'tree' ? 'Repo, directory, file and symbol as a tree of cards, with the work overlays' : 'The file list with the symbols of the picked file',
      onclick: () => { rememberView(v); go({ view: v }); },
    }, label)));
  const filterRow = () => card({ body: el('div', { class: 'wiki-filter-row' }, el('label', { class: 'field' }, el('span', {}, 'Repo'), repoSelect), viewSwitch) });

  if (view === 'tree') return renderTreeMode(container, ctx, { q, repos, selectedRepoId, filterRow });

  // The tree and the picked file are asked for together; each panel shows its own
  // failure, so a file that cannot be read leaves the tree usable.
  const [treeRes, fileRes] = selectedRepoId == null ? [null, null] : await Promise.allSettled([
    api.get(`/api/repos/${selectedRepoId}/tree`),
    selectedPath ? api.get(`/api/repos/${selectedRepoId}/file?path=${encodeURIComponent(selectedPath)}`) : Promise.resolve(null),
  ]);

  const filesPanel = {
    id: 'files', title: 'Files', icon: 'folder', keepMounted: true,
    mount(body) {
      if (selectedRepoId == null) {
        replace(body, emptyState({ text: repos.length ? 'Select a repo to browse its files.' : 'No repos indexed yet.' }));
      } else if (treeRes.status === 'rejected') {
        replace(body, errorNotice(treeRes.reason));
      } else {
        const tree = treeRes.value;
        replace(body, tree.paths.length
          ? el('div', { class: 'browse-path-list' },
              renderTreeNode(buildTree(tree.paths), '', tree.backlinkCounts ?? {}, selectedPath, (path) => go({ path, trail: null })))
          : emptyState({ text: 'No indexed paths.' }));
      }
      return undefined;
    },
  };

  const file = fileRes?.status === 'fulfilled' ? fileRes.value : null;
  // The picked file's "Open in viewer" -- only for a repository with a checkout on this machine.
  const viewerAction = file ? await openInViewerAction(selectedRepoId, file.path ?? selectedPath) : null;
  const symbols = file?.symbols ?? [];
  let trail = null;
  const symbolsPanel = {
    id: 'symbols', title: selectedPath ?? 'Symbols', icon: 'code', keepMounted: true,
    actions: viewerAction ? [viewerAction] : undefined,
    mount(body) {
      if (!selectedPath || !fileRes) replace(body, emptyState({ text: 'Select a file from the tree to see its symbols.' }));
      else if (fileRes.status === 'rejected') replace(body, errorNotice(fileRes.reason));
      else {
        const trailSym = trailId ? symbols.find((x) => String(x.symbolId) === trailId) : null;
        // Toggling the open symbol's action closes it; any other opens that symbol's trail.
        const onTrail = (sym) => go({ trail: String(sym.symbolId) === trailId ? null : String(sym.symbolId) });
        trail = trailId
          ? createTrail({
              root: { kind: 'symbol', id: trailId }, direction: 'why',
              title: trailSym ? `Why does ${trailSym.name} exist` : 'Why does this exist',
              onClose: () => go({ trail: null }),
            })
          : null;
        replace(body,
          trail?.element ?? null,
          symbols.length
            ? cardGrid(symbols.map((sym) => symbolCard(sym, { onTrail, trailOpen: String(sym.symbolId) === trailId })))
            : emptyState({ text: 'No symbols indexed for this file.' }));
      }
      return trail ? { unmount: () => trail.destroy() } : undefined;
    },
  };
  const linkedPanel = {
    id: 'linked', title: 'Work linked to this file', icon: 'clipboard', keepMounted: true,
    mount(body) {
      replace(body, selectedPath
        ? backlinksCard('file', selectedPath)
        : emptyState({ text: 'Select a file from the tree to see what links to it.' }));
      return undefined;
    },
  };

  const page = panelPage({
    ctx, key: 'wiki', panels: [filesPanel, symbolsPanel, linkedPanel],
    columns: { detail: ['symbols', 'linked'] },
    v2: true, // The content card system
    header: {
      crumbs: [{ label: 'Knowledge' }, { label: 'Wiki' }, ...(selectedPath ? [{ label: selectedPath }] : [])],
      title: 'Wiki',
      sub: selectedRepoId == null
        ? 'The knowledge map: browse the artifact tree — repo, directory, file, symbol — annotated with what work touched each one. Nothing here is authored; every page is a query over rows and edges that already exist.'
        : 'The knowledge map: browse the artifact tree, annotated with what work touched each node.',
    },
  });
  addFilterRow(page, filterRow());

  if (treeRes?.status === 'fulfilled') page.setSummary('files', `${fmtCount(treeRes.value.paths.length)} entries`);
  if (file) {
    const lines = typeof file.content === 'string' && file.content.length ? file.content.split('\n').length : null;
    page.setSummary('symbols', [
      file.language ?? 'unknown language',
      `${fmtCount(symbols.length)} symbol${symbols.length === 1 ? '' : 's'}`,
      lines != null ? `${fmtCount(lines)} lines` : null,
    ].filter(Boolean).join(' · '));
  }
  return mountPage(container, page);
}

// Tree mode. The page is one panel; the tree reads its own data lazily (wikiTree.js), so nothing is
// fetched here beyond the repo list the page already has. Expansion, overlays, edges and the open trail ride the
// address with replaceHash (no re-render, no history entry), so a reload or a shared link restores the view.
function renderTreeMode(container, ctx, { q, repos, selectedRepoId, filterRow }) {
  const repo = repos.find((r) => r.id === selectedRepoId) ?? null;
  let tree = null;
  const treePanel = {
    id: 'tree', title: 'Code tree', icon: 'folder', keepMounted: true,
    mount(body) {
      if (!repo) {
        replace(body, emptyState({ text: repos.length ? 'Select a repo to see its code tree.' : 'No repos indexed yet.' }));
        return undefined;
      }
      tree = createCodeTree({
        repo: { id: repo.id, repoKey: repo.repoKey },
        state: parseTreeState(q),
        onState: (state) => replaceHash(`#/wiki${withQuery(hashQuery(), treeStateUpdates(state))}`),
      });
      replace(body, tree.element);
      return { unmount: () => tree.destroy() };
    },
  };
  const page = panelPage({
    ctx, key: 'wiki-tree', panels: [treePanel], v2: true,
    header: {
      crumbs: [{ label: 'Knowledge' }, { label: 'Wiki' }, { label: 'Tree' }],
      title: 'Wiki',
      sub: 'The code tree: repo, directory, file, symbol — open a card to read its children, switch the overlays to see what work touched each one.',
    },
  });
  addFilterRow(page, filterRow());
  return mountPage(container, page);
}
