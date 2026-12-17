// SPDX-License-Identifier: AGPL-3.0-or-later
// The card dashboard, built as an alternate, toggleable
// view of file browsing rather than a replacement for the existing flat
// path list (projects.js's "Browse the N indexed paths" expander already
// covers that case inline on the projects screen).
//
// Cards mode is master-detail with a side panel, plus the
// version-history affordance. List
// mode is the same file list and the same detail panel, just stacked
// full-width instead of split into columns — the "alternate version" is a
// layout toggle, not a second set of features.
//
// Breadcrumb: lives in the shared content bar
// (ctx.crumbSlot), not page-local. The trail is Code → repo → (selected
// path, if any); Code's crumb targets the repo's workspace page rather than
// a group-overview page that doesn't exist yet (an interim stand-in, not a
// dead link).
// Older versions are not a URL-driven "replace the main card" navigation:
// the main card always shows current content, and picking a version from
// the list opens it as its own additional card below, stacking as many as
// you like. Picking a different version toggles that one card; the "hide
// versions" click or selecting a different file closes them all (the
// latter for free, since it re-renders this whole panel from a fresh path).
//
// Symbol click-through into content is
// explicitly deferred — it needs /api/graph's symbol level, which
// ApiRoutes.cpp doesn't implement yet (atlas.js notes the same gap).

import { api, friendlyMessage, listAllRepos } from '../api.js';
import { routeHash } from '../ui/tabRoute.js'; // A pinned tab's own route
import { pageHeader, headedPanel, CARDS_V2_CLASSES } from '../ui/page.js';
import { el, replace, notice, breadcrumb, fmtBytes, fmtAgo, fmtDateTime, fmtCount } from '../dom.js';
import { card } from '../ui/card.js';
import { backlinksCard } from './backlinks.js';
import { openInViewerAction } from './openInViewer.js'; // The file's local copy in the global viewer
import { readKey, writeKey } from '../ui/prefs.js';

const MODE_KEY = 'kaarne.browse.mode';

// The Explorer keeps its hand-built layout (not panelPage), so the page's own root carries the
// card-system classes (style.css V2-BASE): the file list and the file / version cards are leaf
// cards, the file's content is their one inset (pre.file-content.inset), the Cards | List | Tree toggle is a strip.
const pageRoot = (...children) => el('div', { class: `${CARDS_V2_CLASSES} browse-page` }, ...children);
const FILE_CONTENT = 'file-content mono inset';

// Selecting a file re-renders the whole view, which would reset the
// list's filter/page and collapse every tree folder. Module-scope state
// survives the re-render without URL/history churn — a filter keystroke is
// not a navigation. Deliberately NOT persisted (localStorage) — a fresh
// visit starting clean is correct; only the within-visit walk needs
// continuity.
//
// This is one slot, not a Map keyed by repoId, which would grow one entry
// per repo ever opened for the lifetime of the tab with nothing ever
// evicting it (a session that browses a dozen repos in a row just
// accumulates a dozen abandoned filter/page/open-folder snapshots forever).
// This view only ever shows ONE repo at a time, so there's nothing to lose
// by scoping to just the current one — visiting repo B and back to repo A
// starts A's list/tree fresh, same as a first-ever visit would, which is an
// honest trade given repoId is already a URL param another tab/history
// entry could re-derive on its own.
let listState = null; // { repoId, query, page } | null
let treeState = null; // { repoId, openDirs: Set<string> } | null

function hashQuery() {
  const hash = routeHash(); // The pinned tab's own hash while one is drawn
  const i = hash.indexOf('?');
  return new URLSearchParams(i === -1 ? '' : hash.slice(i + 1));
}

function withQuery(base, updates) {
  const q = new URLSearchParams(base);
  for (const [k, v] of Object.entries(updates)) {
    if (v == null) q.delete(k); else q.set(k, v);
  }
  const s = q.toString();
  return s ? `?${s}` : '';
}

export async function render(container, ctx) {
  const repoId = Number(ctx.params[0]);
  const q = hashQuery();
  const selectedPath = q.get('path');
  const modeParam = q.get('mode');
  const storedMode = readKey(MODE_KEY);
  const mode = ['list', 'cards', 'tree'].includes(modeParam) ? modeParam
    : (['list', 'tree'].includes(storedMode) ? storedMode : 'cards');

  let repos;
  try {
    repos = await listAllRepos();
  } catch (e) {
    replace(container, pageRoot(notice('critical', friendlyMessage(e))));
    return;
  }
  const repo = repos.find((r) => r.id === repoId);
  if (!repo) {
    replace(container, pageRoot(notice('critical', `No project #${repoId}.`)));
    return;
  }

  function go(updates) {
    ctx.navigate(`#/repos/${repoId}/browse${withQuery(q, updates)}`);
  }
  function setMode(next) { writeKey(MODE_KEY, next); go({ mode: next }); }
  function openPath(path) { go({ path }); }
  function backToWorkspace() { ctx.navigate(repo.wsSlug ? `#/workspaces/${repo.wsSlug}` : '#/workspaces'); }

  // ---- file list panel ----------------------------------------------------

  function fileListPanel() {
    const remembered = listState && listState.repoId === repoId ? listState : { query: '', page: 1 };
    const searchBox = el('input', { type: 'search', placeholder: 'filter paths', 'aria-label': 'filter paths', 'data-shortcut-focus': '' });
    searchBox.value = remembered.query;
    const listBody = el('div', {});
    const pagerBar = el('div', { class: 'pager' });
    let timer;

    async function loadPage(query, page) {
      listState = { repoId, query, page };
      const data = await api.get(`/api/repos/${repoId}/files?q=${encodeURIComponent(query)}&page=${page}`).catch(() => null);
      if (!data) { replace(listBody, el('p', { class: 'muted' }, 'Path listing is not available.')); return; }
      replace(listBody, data.paths.length
        ? el('ul', { class: 'path-list browse-path-list' },
            data.paths.map((path) => el('li', {},
              el('button', {
                class: 'path-item' + (path === selectedPath ? ' active' : ''),
                type: 'button', onclick: () => openPath(path),
              }, path))))
        : el('p', { class: 'muted' }, 'No paths match.'));
      const shown = (data.page - 1) * data.pageSize + data.paths.length;
      replace(pagerBar,
        el('button', { class: 'btn btn-small', type: 'button', disabled: data.page <= 1, onclick: () => loadPage(query, data.page - 1) }, 'Previous'),
        el('button', { class: 'btn btn-small', type: 'button', disabled: shown >= data.total, onclick: () => loadPage(query, data.page + 1) }, 'Next'),
        el('span', { class: 'muted' }, `${fmtCount(data.total)} indexed paths`));
    }

    searchBox.addEventListener('input', () => {
      clearTimeout(timer);
      timer = setTimeout(() => loadPage(searchBox.value.trim(), 1), 250);
    });
    loadPage(remembered.query, remembered.page);

    return el('div', { class: 'browse-list-panel' },
      el('h2', {}, 'Files'), searchBox, listBody, pagerBar);
  }

  // ---- file tree panel ----------------------------------------------
  //
  // The complete path list from /tree folded into on-disk structure —
  // native <details>/<summary> (CSP-safe, keyboard-accessible, zero JS
  // open/close state to manage). Ancestors of the selected file start
  // open so the selection is visible; everything else starts closed.

  function treePanel() {
    const treeBody = el('div', { class: 'browse-path-list' });

    function buildTree(paths) {
      const root = { dirs: new Map(), files: [] };
      for (const path of paths) {
        const parts = path.split('/');
        let node = root;
        for (let i = 0; i < parts.length - 1; i++) {
          if (!node.dirs.has(parts[i])) node.dirs.set(parts[i], { dirs: new Map(), files: [] });
          node = node.dirs.get(parts[i]);
        }
        node.files.push({ name: parts[parts.length - 1], path });
      }
      return root;
    }

    const openDirs = treeState && treeState.repoId === repoId ? treeState.openDirs : new Set();
    treeState = { repoId, openDirs };

    function renderNode(node, prefix) {
      const children = [];
      for (const [name, child] of [...node.dirs.entries()].sort((a, b) => (a[0] < b[0] ? -1 : 1))) {
        const dirPath = prefix ? `${prefix}/${name}` : name;
        const details = el('details', { class: 'tree-dir' },
          el('summary', {}, name),
          renderNode(child, dirPath));
        // Open = manually opened earlier this visit ∪ selection ancestors;
        // the toggle listener keeps the remembered set honest both ways,
        // so a folder the user closed stays closed across file clicks.
        if (openDirs.has(dirPath) || (selectedPath && selectedPath.startsWith(dirPath + '/'))) details.open = true;
        details.addEventListener('toggle', () => {
          if (details.open) openDirs.add(dirPath); else openDirs.delete(dirPath);
        });
        children.push(details);
      }
      for (const f of node.files) {
        children.push(el('button', {
          class: 'path-item tree-file' + (f.path === selectedPath ? ' active' : ''),
          type: 'button', onclick: () => openPath(f.path),
        }, f.name));
      }
      return el('div', { class: 'tree-children' }, children);
    }

    api.get(`/api/repos/${repoId}/tree`)
      .then((data) => replace(treeBody,
        data.paths.length ? renderNode(buildTree(data.paths), '') : el('p', { class: 'muted' }, 'No indexed paths.')))
      .catch(() => replace(treeBody, el('p', { class: 'muted' }, 'Tree listing is not available.')));

    return el('div', { class: 'browse-list-panel' },
      el('h2', {}, 'Files'), treeBody);
  }

  // ---- content rendering ----------------------------------------------------
  //
  // "Our index is the highlighter": wrap each symbol's NAME occurrence in a
  // styled, clickable span using the real tree-sitter byte ranges the index
  // already stores — no regex tokenizer, no library.
  // Spans cover whole definitions (a class wraps its methods), so the
  // highlight targets the first occurrence of the symbol's name near its
  // span start, not the whole range. Byte offsets are UTF-8; segments are
  // decoded straight from the byte array so multi-byte text can't skew.

  function contentPre(file) {
    const symbols = (file.symbols ?? []).slice(0, 500);
    // The coarse token layer (?tokens=1) paints as the
    // base coat; sym-def spans stay on top as the interactive layer.
    // Capped so a giant file bounds its DOM node count.
    const tokens = (file.tokens ?? []).slice(0, 20000);
    if (!symbols.length && !tokens.length) return el('pre', { class: FILE_CONTENT }, file.content);

    const bytes = new TextEncoder().encode(file.content);
    const decoder = new TextDecoder();
    const findName = (sym) => {
      const nameBytes = new TextEncoder().encode(sym.name);
      if (!nameBytes.length) return null;
      const from = Math.max(0, sym.startByte);
      const until = Math.min(bytes.length, sym.startByte + Math.min(240, Math.max(0, sym.endByte - sym.startByte)));
      outer: for (let i = from; i + nameBytes.length <= until; i++) {
        for (let j = 0; j < nameBytes.length; j++) {
          if (bytes[i + j] !== nameBytes[j]) continue outer;
        }
        return { start: i, end: i + nameBytes.length };
      }
      return null;
    };

    const marks = [];
    for (const sym of symbols) {
      const hit = findName(sym);
      if (hit && (!marks.length || hit.start >= marks[marks.length - 1].end)) {
        marks.push({ ...hit, sym, kindClass: null });
      }
    }

    // Merge: sym marks win their byte ranges outright — a token
    // overlapping one is dropped (tokens are keywords/strings/comments/
    // numbers/punctuation, sym marks are identifier names, so real
    // collisions are rare). Both inputs arrive in source order.
    const TOKEN_CLASSES = { kw: 'tok-kw', str: 'tok-str', com: 'tok-com', num: 'tok-num', punct: 'tok-punct' };
    const spans = [];
    let mi = 0;
    for (const tok of tokens) {
      const cls = TOKEN_CLASSES[tok.class];
      if (!cls || tok.end <= tok.start || tok.end > bytes.length) continue;
      while (mi < marks.length && marks[mi].end <= tok.start) spans.push(marks[mi++]);
      if (mi < marks.length && tok.start < marks[mi].end && tok.end > marks[mi].start) continue;
      spans.push({ start: tok.start, end: tok.end, sym: null, kindClass: cls });
    }
    while (mi < marks.length) spans.push(marks[mi++]);
    if (!spans.length) return el('pre', { class: FILE_CONTENT }, file.content);

    const parts = [];
    let cursor = 0;
    for (const span of spans) {
      if (span.start < cursor) continue; // defensive: never re-emit painted bytes
      if (span.start > cursor) parts.push(decoder.decode(bytes.subarray(cursor, span.start)));
      const text = decoder.decode(bytes.subarray(span.start, span.end));
      parts.push(span.sym
        ? el('button', {
            class: 'sym-def',
            type: 'button',
            title: span.sym.kind,
            onclick: () => ctx.navigate(`#/search?q=${encodeURIComponent(span.sym.name)}`),
          }, text)
        : el('span', { class: span.kindClass }, text));
      cursor = span.end;
    }
    if (cursor < bytes.length) parts.push(decoder.decode(bytes.subarray(cursor)));
    return el('pre', { class: FILE_CONTENT }, parts);
  }

  // ---- detail panel ---------------------------------------------------------

  // A version card's own header pieces (title/chips/actions) — shared
  // between the "loading…" placeholder and the loaded card so the close
  // button never disappears mid-fetch. Built on the kit's card().
  function versionCardHeader(v, byteLen, onClose) {
    return {
      title: el('span', { class: 'mono' }, `@${v.blobId.slice(0, 8)}`),
      chips: [
        byteLen != null ? el('span', {}, fmtBytes(byteLen)) : null,
        el('span', {}, fmtDateTime(v.observedAt)),
        v.source === 'derived' ? el('span', { class: 'muted' }, 'derived') : null,
      ].filter(Boolean),
      actions: [el('button', { class: 'btn btn-small', type: 'button', onclick: onClose }, 'Close')],
    };
  }

  // The detail card has a `min-height: 40vh` so the detail panel doesn't
  // visibly jump between "nothing selected" and a loaded file — card()
  // itself doesn't take a min-height option, so this is a small inline
  // style on the card.
  function mainDetailCard(opts) {
    const c = card(opts);
    c.style.minHeight = '40vh';
    return c;
  }

  async function detailBody() {
    if (!selectedPath) {
      return mainDetailCard({ body: el('p', { class: 'muted' }, 'Select a file from the list to preview it here.') });
    }

    let file;
    try {
      file = await api.get(`/api/repos/${repoId}/file?path=${encodeURIComponent(selectedPath)}&tokens=1`);
    } catch (e) {
      return mainDetailCard({ body: notice('critical', friendlyMessage(e)) });
    }

    // Open version cards are local, in-memory state — not URL-driven. They
    // reset for free whenever this function re-runs (a different file
    // selected), and "hide versions" clears them explicitly.
    const versionListSlot = el('div', {});
    const openCardsSlot = el('div', { class: 'version-cards' });
    const openBlobIds = new Set();
    // Prefetch the version list so the
    // affordance only renders when there IS something older — a button
    // that answers "no older versions recorded" invited a dead click.
    // The list includes the current version, so "older exists" means > 1.
    let historyCache = await api.get(`/api/repos/${repoId}/file/history?path=${encodeURIComponent(selectedPath)}`)
      .catch(() => ({ versions: [] }));
    const olderCount = Math.max(0, (historyCache.versions ?? []).length - 1);
    let listOpen = false;

    function drawVersionList() {
      if (!historyCache.versions.length) {
        replace(versionListSlot, el('p', { class: 'muted' }, 'No older versions recorded.'));
        return;
      }
      replace(versionListSlot, el('ul', { class: 'version-list' },
        historyCache.versions.map((v) => {
          const isCurrent = v.blobId === historyCache.current;
          return el('li', {},
            el('button', {
              class: 'version-item' + (openBlobIds.has(v.blobId) ? ' active' : ''),
              type: 'button', disabled: isCurrent,
              onclick: () => toggleVersionCard(v),
            },
              el('span', { class: 'mono' }, v.blobId.slice(0, 8)),
              ' — ', fmtAgo(v.observedAt),
              isCurrent ? el('span', { class: 'muted' }, ' (current)') : null,
              v.source === 'derived' ? el('span', { class: 'muted' }, ' (derived)') : null));
        })));
    }

    async function toggleVersionCard(v) {
      const existing = openCardsSlot.querySelector(`[data-blob="${v.blobId}"]`);
      if (existing) { openBlobIds.delete(v.blobId); existing.remove(); drawVersionList(); return; }
      openBlobIds.add(v.blobId);
      drawVersionList();
      // A stable outer wrapper carries the data-blob lookup key; the card()
      // node inside it gets rebuilt (loading -> loaded/error).
      const wrap = el('div', { class: 'version-cards-item', dataset: { blob: v.blobId } });
      // The version's id is the header above its card; chips and the Close button sit in that header, the
      // content is the box. One panel per open version: loading, loaded and failed fill the same body, so a folded version stays folded.
      const bodySlot = el('div', {});
      const head = versionCardHeader(v, v.byteLen, () => toggleVersionCard(v));
      const panel = headedPanel({ title: head.title, actions: head.actions, body: bodySlot, className: 'version-card' });
      function draw(bodyNode, byteLen) {
        panel.setSummary(el('span', { class: 'chip-row' }, versionCardHeader(v, byteLen, () => toggleVersionCard(v)).chips));
        replace(bodySlot, bodyNode);
      }
      wrap.append(panel.element);
      draw(el('p', { class: 'muted' }, 'Loading…'), v.byteLen);
      openCardsSlot.append(wrap);
      try {
        const data = await api.get(`/api/repos/${repoId}/file?path=${encodeURIComponent(selectedPath)}&blob=${encodeURIComponent(v.blobId)}&tokens=1`);
        draw(el('pre', { class: FILE_CONTENT }, data.content), data.byteLen);
      } catch (e) {
        draw(notice('critical', friendlyMessage(e)), v.byteLen);
      }
    }

    const olderLabel = `${olderCount} older version${olderCount === 1 ? '' : 's'}`;
    const versionsToggle = olderCount > 0
      ? el('button', { class: 'btn btn-small', type: 'button' }, olderLabel)
      : null;
    versionsToggle?.addEventListener('click', () => {
      listOpen = !listOpen;
      if (!listOpen) {
        replace(versionListSlot);
        replace(openCardsSlot);
        openBlobIds.clear();
        versionsToggle.textContent = olderLabel;
        return;
      }
      versionsToggle.textContent = 'hide versions';
      drawVersionList();
    });

    // "Open in viewer" -- only for a repository with a checkout on this machine (none: no action).
    const viewerAction = await openInViewerAction(repoId, file.path ?? selectedPath);

    return el('div', {},
      mainDetailCard({
        title: el('span', { class: 'mono' }, file.path),
        chips: [
          file.language ? el('span', { class: 'badge badge-neutral' }, file.language) : null,
          el('span', {}, fmtBytes(file.byteLen)),
          el('span', { title: file.indexedAt ?? '' }, 'indexed ', fmtAgo(file.indexedAt)),
        ].filter(Boolean),
        actions: [viewerAction, versionsToggle].filter(Boolean),
        body: [versionListSlot, contentPre(file)],
      }),
      openCardsSlot,
      // Which plans/tasks/questions touch this
      // path — the file panel's own "Linked here" card.
      backlinksCard('file', file.path));
  }

  // ---- assemble -------------------------------------------------------------

  async function draw() {
    const [listPanel, detail] = await Promise.all([
      mode === 'tree' ? treePanel() : fileListPanel(),
      detailBody(),
    ]);

    const modeToggle = el('div', { class: 'tabs browse-mode-toggle' },
      el('button', { class: 'tab' + (mode === 'cards' ? ' active' : ''), type: 'button', onclick: () => setMode('cards') }, 'Cards'),
      el('button', { class: 'tab' + (mode === 'list' ? ' active' : ''), type: 'button', onclick: () => setMode('list') }, 'List'),
      el('button', { class: 'tab' + (mode === 'tree' ? ' active' : ''), type: 'button', onclick: () => setMode('tree') }, 'Tree'));

    replace(ctx.crumbSlot, breadcrumb([
      { label: 'Code', onClick: backToWorkspace },
      { label: repo.repoKey, onClick: selectedPath ? () => openPath(null) : undefined },
      ...(selectedPath ? [{ label: selectedPath }] : []),
    ]));

    replace(container, pageRoot(
      pageHeader(ctx, { title: repo.repoKey, sub: `${fmtCount(repo.files)} indexed files · browse current and historical content.` }),
      modeToggle,
      el('div', { class: 'browse-grid', dataset: { mode } },
        listPanel,
        el('div', { class: 'browse-detail-panel' }, detail))));
  }

  if (!repo.files) {
    replace(container, pageRoot(
      pageHeader(ctx, { title: repo.repoKey }),
      notice('info', 'This project has no indexed content yet — nothing to browse.')));
    return;
  }

  await draw();
}
