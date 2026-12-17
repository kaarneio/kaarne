// SPDX-License-Identifier: AGPL-3.0-or-later
// Screen 4 — Search and memories, read-only.
//
// Rule, restated from the doc so it survives into the C++ implementation:
// /api/search calls the same Storage::search the MCP tool calls, with the same
// workspace-scoping parameter. It does not write its own SQL — if it did, the
// admin UI would become a fifth scoping path and the worst place for a
// cross-tenant leak.
//
// Extended from two tabs (Symbols, Memories) to all five MCP
// search scopes (all|symbols|memories|files|work),
// each gaining numbered-page pagination off the {page, pageSize, hasMore,
// hits} envelope. The URL
// is the single source of truth for "where am I", and now covers `page` too
// (LIMIT/OFFSET numbered pages, not a cursor
// or infinite scroll), alongside the pre-existing `tab`/`q`. `hasMore`, not
// an exact `total`, is what search hands back (scope="all" merges several
// independently-ranked arms with no single cheap COUNT — Pagination.hpp's
// own doc comment) — the pager (web/ui/list.js) is built around that: a
// Prev/Next pair and the current page number, never a fabricated "page N of M".
//
// The page is a panelPage (web/ui/page.js) with one panel per
// scope — Symbols, Memories, Work, Files — each with its hit count as its
// summary. `?tab=` maps to "only this panel" (the other three start hidden, and
// the page keeps a layout of its own per tab), so every existing link —
// the side menu's Symbols and Memories, `#/search?tab=memories` — lands where it
// did; with no tab (or tab=all) all four panels are on the page and Memories
// starts folded. One query and workspace row feeds Symbols, Work and Files; the
// Memories panel keeps the filters it always had (it never took a query). `page`
// is in the URL on a one-panel page; beside other panels a panel that has more
// hits ends in a link to its own page instead of a pager.

import { api, friendlyMessage } from '../api.js';
import { el, replace, badge, fmtCount, fmtAgo, fmtDateTime, priorityChip } from '../dom.js';
import { renderMarkdown } from '../render/markdown.js';
import { askAIBadge } from '../ui/chips.js';
import { notify } from '../ui/notices.js'; // UX-NOTICES
import { memoryPrompt } from './askAiTemplates.js';
import { card } from '../ui/card.js';
import { panelPage, headedPanel } from '../ui/page.js';
import { pager } from '../ui/list.js';
import { emptyState, errorNotice } from '../ui/states.js';
import { debounce, hashQuery } from '../ui/util.js';
import { replaceHash } from '../ui/tabRoute.js'; // A pinned tab's own route
import { backlinksCard } from './backlinks.js';
import { causedToggle } from './trail.js'; // "What did this cause" on a decision memory
// The hit renderers live in searchHits.js now, shared with the rail's Search section.
import { VISIBILITY_STATUS, symbolsTable, workList, fileLinesList } from './searchHits.js';
import { askAI } from './quickChat.js';
import { addFilterRow, mountPage } from './workPagePanels.js';
import { ALL, workspaceScope } from '../ui/scope.js';
import { pageScope } from './codeScope.js';
import { isGlobalRow, loadReposByWorkspace, rescopeSummary, scopeBody, scopeLabel, scopeOptions, scopeValueOf } from '../memoryScope.js';

// The memory page's two pieces the
// accordion lacked: the supersession chain rendered as dated history
// ("why did we change our mind"), and provenance via the same backlinks
// route every other detail view uses. Fetched fresh (not from the
// already-loaded, possibly filtered `rows` list) so a chain member
// excluded by the active workspace/visibility filter still shows up.
// A results slot is the panel's leaf card while it holds something (a table, a list, an empty line,
// an error) — never an empty framed box before the first answer, never bare rows on the page.
function fillResults(node, ...kids) {
  replace(node, ...kids);
  node.classList.toggle('surf', node.childElementCount > 0);
}

function supersessionChain(allOfKind, id) {
  const byId = new Map(allOfKind.map((r) => [r.id, r]));
  const predecessorOf = new Map();
  for (const r of allOfKind) {
    if (r.supersededBy) predecessorOf.set(r.supersededBy, r);
  }
  let start = byId.get(id);
  if (!start) return [];
  const seenBack = new Set([start.id]);
  while (predecessorOf.has(start.id) && !seenBack.has(predecessorOf.get(start.id).id)) {
    start = predecessorOf.get(start.id);
    seenBack.add(start.id);
  }
  const chain = [start];
  const seenFwd = new Set([start.id]);
  let node = start;
  while (node.supersededBy && byId.has(node.supersededBy) && !seenFwd.has(node.supersededBy)) {
    node = byId.get(node.supersededBy);
    seenFwd.add(node.id);
    chain.push(node);
  }
  return chain;
}

const TAB_KEYS = ['symbols', 'memories', 'files', 'work', 'all'];
const TAB_LABELS = { symbols: 'Symbols', memories: 'Memories', files: 'Files', work: 'Work', all: 'All' };

// One panel per scope, in the order of the page. `render` draws a page of hits.
const SCOPES = [
  { key: 'symbols', label: 'Symbols', icon: 'code', render: symbolsTable },
  { key: 'memories', label: 'Memories', icon: 'history', render: null }, // the memory browser below, not a hit list
  { key: 'work', label: 'Work', icon: 'clipboard', render: workList },
  { key: 'files', label: 'Files', icon: 'folder', render: fileLinesList },
];

// "25 hits", or "25+ hits" while there is another page (search hands back hasMore,
// never a total).
export function hitCountText(count, hasMore, page = 1) {
  return `${fmtCount(count)}${hasMore ? '+' : ''} hit${count === 1 && !hasMore ? '' : 's'}${page > 1 ? ` · page ${page}` : ''}`;
}

// The filters below
// aren't URL-persisted — only `page` joins
// `tab`/`q` in the URL contract (the Memories
// tab's filters stay exactly as they are, just gain pagination).
const MEMORY_SORTS = [
  { key: 'newest', label: 'Newest', cmp: (a, b) => (a.createdAt < b.createdAt ? 1 : -1) },
  { key: 'oldest', label: 'Oldest', cmp: (a, b) => (a.createdAt > b.createdAt ? 1 : -1) },
  { key: 'importance', label: 'Importance', cmp: (a, b) => (b.importance ?? 1) - (a.importance ?? 1) || (a.createdAt < b.createdAt ? 1 : -1) },
  { key: 'title', label: 'Title (A-Z)', cmp: (a, b) => a.title.localeCompare(b.title) },
];
const MEMORIES_PAGE_SIZE = 25;

export async function render(container, ctx) {
  let workspaces;
  try {
    workspaces = await api.get('/api/workspaces');
  } catch (e) {
    replace(container, errorNotice(e));
    return undefined;
  }

  // The URL is the single source of truth for which tab is
  // active — not a local variable a click handler mutates. That's what lets
  // the sidebar's Knowledge rows and the top-bar scope picker (app.js) and
  // this page all agree on "where am I" without a second channel that can
  // drift out of sync ("one rule, not two"). The same rule
  // covers `page`.
  const hq = hashQuery();
  // The one scope drives the workspace selects below (All -> '', a workspace ->
  // that workspace, a repo -> its workspace and the request carries the repo too). The address's own
  // ?workspace= only counts when no scope is known (an old link before a first pick): the scope wins,
  // and a select that changes writes the scope back (writeScopeBack).
  const sc = pageScope(ctx);
  const urlWorkspace = sc.shape === 'none' ? hq.get('workspace') : null;
  const startWorkspace = sc.shape === 'none' ? (urlWorkspace ?? '') : (sc.workspace ?? ''); // a bare page never defaulted to the context's workspace
  const tab = TAB_KEYS.includes(hq.get('tab')) ? hq.get('tab') : null;
  // 'only this panel': one of the four scopes named in ?tab=; none (or 'all') shows all four.
  const only = SCOPES.some((s) => s.key === tab) ? tab : null;
  const initialQuery = hq.get('q') ?? '';
  // `page` is part of the URL on a one-panel page only.
  const initialPage = only ? Math.max(1, parseInt(hq.get('page') ?? '1', 10) || 1) : 1;

  // Builds the hash for a navigation this view initiates itself (a tab
  // switch, or a pager click / filter change that must resync `page`).
  // Defaults are omitted so the common case (`page=1`, no filters) stays a
  // clean `#/search` or `#/search?tab=x` — matching workPlans.js's own
  // targetHash precedent (the same rule, applied there to
  // ?filter=/?sort=/?goal=).
  function searchHash(params) {
    const usp = new URLSearchParams();
    if (params.tab && params.tab !== 'all') usp.set('tab', params.tab);
    if (params.q) usp.set('q', params.q);
    // A known scope carries the workspace itself (its ?scope= is completed by the router); only a page
    // with no scope at all keeps it in the query.
    if (params.workspace && sc.shape === 'none') usp.set('workspace', params.workspace);
    if (params.visibility) usp.set('visibility', params.visibility);
    if (params.author) usp.set('author', params.author);
    if (params.home) usp.set('home', params.home); // 'global' = only memories with no workspace and no repo
    if (params.sort && params.sort !== 'newest') usp.set('sort', params.sort);
    if (params.page && params.page !== 1) usp.set('page', String(params.page));
    const s = usp.toString();
    return `#/search${s ? `?${s}` : ''}`;
  }

  let page = null; // the panelPage, once it exists
  let dead = false;
  const runners = new Map(); // panel id -> run(), for the query panels that are mounted
  const timers = [];

  // ---- the query row: one query + workspace for Symbols, Work and Files ----

  const q = el('input', { type: 'search', placeholder: 'search…', 'aria-label': 'search query', value: initialQuery, 'data-shortcut-focus': '' });
  const wsSel = el('select', {},
    el('option', { value: '' }, 'all workspaces'),
    workspaces.map((w) => el('option', { value: w.slug }, w.label)));
  wsSel.value = startWorkspace;

  // A workspace select that changes is a scope change: the page's address first keeps the query (and the
  // memory filters) the user typed, then the shell makes the pick the scope (app.js setScope: it either
  // navigates with ?scope= or stores 'all', and route() draws this page again from the new scope).
  // Without the shell's setScope (no scope to write) the caller refreshes in place, as before.
  // Picking the workspace the scope already stands in changes nothing (a repo scope keeps its repo).
  function writeScopeBack(slug, hashAfter) {
    if (typeof ctx.setScope !== 'function') return false;
    if (sc.shape !== 'none' && (sc.workspace ?? '') === slug) return false;
    const next = slug ? workspaceScope(slug) : ALL;
    if (!next) return false;
    replaceHash(hashAfter); // the live address, or this pinned tab's own route (the query is just not kept if neither can be written)
    ctx.setScope(next);
    return true;
  }

  // Changing the query/workspace while already paged forward would
  // otherwise leave the URL's `page` pointing at a slice of DIFFERENT
  // results than what's now being asked for — dishonest against this
  // task's own "page in the URL" rule. On page 1 there's nothing to
  // resync, so it refreshes in place (keeps focus, no history entry,
  // same feel as before pagination existed); off page 1 it navigates
  // back to page 1 with the new query/workspace, which naturally
  // re-fetches on remount.
  function refreshOrResetPage() {
    if (initialPage !== 1) {
      ctx.navigate(searchHash({ tab: only, q: q.value.trim(), workspace: wsSel.value, page: 1 }));
      return;
    }
    for (const run of runners.values()) run();
  }
  function onWorkspaceChange() {
    if (writeScopeBack(wsSel.value, searchHash({ tab: only, q: q.value.trim(), page: 1 }))) return;
    refreshOrResetPage();
  }
  const onQueryInput = debounce(refreshOrResetPage, 250);
  timers.push(onQueryInput);
  q.addEventListener('input', onQueryInput);
  wsSel.addEventListener('change', onWorkspaceChange);

  // ---- a scoped search panel (symbols / work / files) — one /api/search?scope=… call ----

  function searchPanel(scope) {
    return {
      id: scope.key, title: scope.label, icon: scope.icon, keepMounted: true,
      mount(body) {
        const results = el('div', {});
        const pagerSlot = el('div', {});
        replace(body, results, pagerSlot);
        let token = 0;

        function goToPage(n) {
          ctx.navigate(searchHash({ tab: scope.key, q: q.value.trim(), workspace: wsSel.value, page: n }));
        }

        async function run() {
          const query = q.value.trim();
          const mine = ++token;
          if (!query) {
            fillResults(results, emptyState({ text: 'Results appear as you type.' }));
            replace(pagerSlot);
            page?.setSummary(scope.key, '');
            return;
          }
          const params = new URLSearchParams({ q: query, scope: scope.key, page: String(initialPage) });
          // A repo scope: this repo only (the select still names its workspace, so it is the scope's). The
          // server cuts to the repo itself (GET /api/search?repo=<ws>/<key> implies its workspace), so the
          // limits and pages count that repo's hits and the page shows exactly what came back.
          const repoPath = sc.repoPath && wsSel.value === sc.workspace ? sc.repoPath : null;
          if (repoPath) params.set('repo', repoPath);
          else if (wsSel.value) params.set('workspace', wsSel.value);
          let data;
          try {
            data = await api.get(`/api/search?${params.toString()}`);
          } catch (e) {
            if (dead || mine !== token) return;
            fillResults(results, errorNotice(e));
            replace(pagerSlot);
            page?.setSummary(scope.key, '');
            return;
          }
          if (dead || mine !== token) return;
          const hits = data.hits;
          fillResults(results, scope.render(hits));
          replace(pagerSlot, only
            ? pager(data.page, data.hasMore, goToPage)
            : (data.hasMore
              ? el('p', { class: 'muted small' }, el('a', { href: searchHash({ tab: scope.key, q: query, workspace: wsSel.value }) }, `More ${scope.label.toLowerCase()} results`))
              : null));
          page?.setSummary(scope.key, hitCountText(hits.length, data.hasMore, data.page));
        }

        runners.set(scope.key, run);
        run();
        return { unmount: () => { runners.delete(scope.key); token += 1; } };
      },
    };
  }

  // ---- memories panel — the memory browser; its filters are its own ----

  function memoriesPanel() {
    return {
      id: 'memories', title: 'Memories', icon: 'history', keepMounted: true,
      mount(body) {
        const memWsSel = el('select', {},
          el('option', { value: '' }, 'all workspaces'),
          workspaces.map((w) => el('option', { value: w.slug }, w.label)));
        const visSel = el('select', {},
          el('option', { value: '' }, 'any visibility'),
          ['team', 'personal', 'private'].map((v) => el('option', { value: v }, v)));
        const authorInput = el('input', { type: 'search', placeholder: 'author slug', class: 'mono' });
        // The legacy-row triage filter — only memories with no workspace and no repo.
        const homeSel = el('select', { 'aria-label': 'memory scope filter' },
          el('option', { value: '' }, 'any scope'),
          el('option', { value: 'global' }, 'scope = global'));
        const sortSel = el('select', { class: 'sort-select', 'aria-label': 'sort memories' },
          MEMORY_SORTS.map((s) => el('option', { value: s.key }, s.label)));
        const results = el('div', { class: 'spacer-top' });
        const pagerSlot = el('div', {});
        let token = 0;

        // An admin re-homes memories between global / a
        // workspace / a repo — per row from the expanded body, or many at once from the checkbox column and
        // the bulk bar. Nothing is deleted or re-ranked; the server writes the trail. The options (every
        // workspace, then its repos) are read once, the first time a control needs them.
        const isAdmin = ctx.state.me?.isAdmin === true;
        const selected = new Set();
        let pageIds = [];
        let bulkChoice = '';
        let bulkMessage = '';
        const bulkSlot = el('div', { class: 'memory-bulk-slot' });
        let scopeTargets = null;
        function targets() {
          scopeTargets ??= loadReposByWorkspace(api, workspaces).then((byWs) => scopeOptions(workspaces, byWs));
          return scopeTargets;
        }
        function targetSelect(label, current) {
          const sel = el('select', { 'aria-label': label }, el('option', { value: '' }, 'choose scope…'));
          targets().then((options) => {
            for (const o of options) sel.append(el('option', { value: o.value }, o.label));
            sel.value = current || '';
          });
          return sel;
        }
        function paintBulk() {
          if (!isAdmin) return;
          const choose = targetSelect('move selected memories to scope', bulkChoice);
          choose.addEventListener('change', () => { bulkChoice = choose.value; paintBulk(); });
          const move = el('button', {
            class: 'btn btn-small', type: 'button', disabled: selected.size === 0 || !scopeBody(bulkChoice),
            onclick: async () => {
              const body = scopeBody(bulkChoice);
              if (!body || selected.size === 0) return;
              try {
                const result = await api.post('/api/memories/rescope', { memoryIds: [...selected], ...body });
                bulkMessage = rescopeSummary(result);
                notify(bulkMessage, { variant: 'success', id: 'memory-rescope' }); // UX-NOTICES
                selected.clear();
                run();
              } catch (e) { alert(friendlyMessage(e)); }
            },
          }, 'Move selected');
          replace(bulkSlot,
            el('div', { class: 'form-row memory-bulk' },
              el('span', { class: 'muted memory-bulk-count' }, `${selected.size} selected`),
              el('button', { class: 'btn btn-small', type: 'button', onclick: () => { for (const id of pageIds) selected.add(id); paintBulk(); markChecks(); } }, 'Select all on page'),
              el('button', { class: 'btn btn-small', type: 'button', disabled: selected.size === 0, onclick: () => { selected.clear(); paintBulk(); markChecks(); } }, 'Clear'),
              choose,
              move,
              bulkMessage ? el('span', { class: 'muted memory-bulk-message' }, bulkMessage) : null));
        }
        function markChecks() {
          for (const box of results.querySelectorAll('input')) {
            if (box.getAttribute('data-memory-id')) box.checked = selected.has(box.getAttribute('data-memory-id'));
          }
        }

        // GET /api/memories has no server-side pagination of its own (unlike
        // /api/search — only landed pagination there); this tab
        // always held the FULL filtered/sorted list in memory before slicing
        // for display, so paging it here client-side is honest (the client-
        // side-filtering-becomes-dishonest problem
        // is specifically about filtering an ALREADY paginated subset —
        // not the case here, since `rows` below is the complete filtered
        // result set every time). `page` still lives in the URL, same rule as
        // every other tab.
        const memoryHash = (pageNo) => searchHash({
          tab: 'memories', workspace: memWsSel.value, visibility: visSel.value,
          author: authorInput.value.trim(), home: homeSel.value, sort: sortSel.value, page: pageNo,
        });
        function goToPage(n) { ctx.navigate(memoryHash(n)); }

        async function run() {
          const mine = ++token;
          const params = new URLSearchParams();
          if (memWsSel.value) params.set('workspace', memWsSel.value);
          if (visSel.value) params.set('visibility', visSel.value);
          if (authorInput.value.trim()) params.set('author', authorInput.value.trim());
          if (homeSel.value === 'global') params.set('scope', 'global');
          let rows;
          try {
            const qs = params.toString();
            rows = await api.get('/api/memories' + (qs ? `?${qs}` : ''));
          } catch (e) {
            if (dead || mine !== token) return;
            fillResults(results, errorNotice(e));
            replace(pagerSlot);
            return;
          }
          if (dead || mine !== token) return;
          const sort = MEMORY_SORTS.find((s) => s.key === sortSel.value) ?? MEMORY_SORTS[0];
          rows.sort(sort.cmp);

          const offset = (initialPage - 1) * MEMORIES_PAGE_SIZE;
          const pageRows = rows.slice(offset, offset + MEMORIES_PAGE_SIZE);
          const hasMore = rows.length > offset + MEMORIES_PAGE_SIZE;
          pageIds = pageRows.map((r) => r.id);
          for (const id of [...selected]) if (!pageIds.includes(id)) selected.delete(id);

          // The accordion: each memory is two <tr>s — the row itself
          // and a hidden body row beneath it; clicking the row toggles the
          // body open, pushing the list down, and collapses it again. Memory
          // bodies and titles are agent-authored, untrusted input: the title
          // still renders through textContent (see dom.js); the body goes
          // through renderMarkdown(), which sanitizes via DOMPurify
          // before anything reaches the live DOM (same untrusted-input
          // boundary, just with markdown/syntax-highlighting on top now).
          const memoryRows = pageRows.flatMap((r) => {
            const chevron = el('span', { class: 'accordion-chevron', 'aria-hidden': 'true' }, '▸');
            // The first dashboard memory mutation — admins
            // re-rank importance from the expanded row, over the same
            // update_memory primitive the MCP tool uses. Non-admins see the
            // body only.
            const importanceControl = ctx.state.me?.isAdmin
              ? el('div', { class: 'importance-control' },
                  el('span', { class: 'muted' }, 'importance:'),
                  ['low', 'normal', 'high', 'critical'].map((word, n) => el('button', {
                    class: 'btn btn-small' + (n === (r.importance ?? 1) ? ' active' : ''),
                    type: 'button',
                    onclick: async () => {
                      try { await api.patch(`/api/memories/${encodeURIComponent(r.id)}`, { importance: word }); notify(`Memory importance set to ${word}.`, { variant: 'success', id: 'memory-importance' }); run(); } // UX-NOTICES
                      catch (e) { alert(friendlyMessage(e)); }
                    },
                  }, word)))
              : null;
            const scopeControl = isAdmin
              ? (() => {
                  const choose = targetSelect('move memory to scope', scopeValueOf(r));
                  return el('div', { class: 'scope-control' },
                    el('span', { class: 'muted' }, 'scope:'),
                    el('span', { class: 'mono memory-scope-current' }, scopeLabel(r)),
                    choose,
                    el('button', {
                      class: 'btn btn-small', type: 'button',
                      onclick: async () => {
                        const body = scopeBody(choose.value);
                        if (!body) return;
                        try { await api.patch(`/api/memories/${encodeURIComponent(r.id)}`, body); notify('Memory moved.', { variant: 'success', id: 'memory-rescope' }); run(); } // UX-NOTICES
                        catch (e) { alert(friendlyMessage(e)); }
                      },
                    }, 'Move'));
                })()
              : null;
            // Both lazy-loaded on first expand, mirroring
            // workPlanDetail.js's reasoningDocCard pattern — a row you never
            // open never pays for either fetch.
            const historySlot = el('div', {});
            const provenanceSlot = el('div', {});
            let detailRequested = false;
            // Ask AI on a memory (memory isn't a
            // valid agent_session origin owner_kind — only plan/task/question
            // are, the schema's own CHECK — so this passes no originKind/
            // originId, just the mention; the workspace to spawn into is the
            // memory's OWN (r.workspace, null for a global/unbound memory)
            // falling back to whatever workspace filter is currently active).
            const askAIWorkspace = r.workspace || memWsSel.value;
            const askAIChip = askAIBadge(
              (errorSlot) => askAI({ workspace: askAIWorkspace, kind: 'memory', id: r.id, title: r.title }, errorSlot,
                { prompt: memoryPrompt({ id: r.id, title: r.title, kind: r.scope, workspace: askAIWorkspace, body: r.body }) }),
              {
                title: 'Open a chat pre-filled with this memory',
                disabledReason: askAIWorkspace ? null : 'Pick a workspace filter above to open a chat from this memory.',
              });
            // This row sits inside the accordion's own onclick (toggles the
            // body open/closed) — without this, clicking Ask AI would ALSO
            // collapse the row it just opened a chat from.
            askAIChip.querySelector('button')?.addEventListener('click', (e) => e.stopPropagation());
            // A decision's forward trail -- what it led to (r.scope is the memory's kind).
            const causedTrail = r.scope === 'decision' ? causedToggle({ root: { kind: 'memory', id: r.id }, subject: r.title }) : null;
            const bodyRow = el('tr', { class: 'accordion-body-row' },
              el('td', { colspan: String(isAdmin ? 9 : 8) },
                r.body
                  ? el('div', { class: 'memory-body inset' }, renderMarkdown(r.body))
                  : el('div', { class: 'memory-body inset muted' }, '(no body)'),
                importanceControl,
                scopeControl,
                askAIChip,
                causedTrail?.button ?? null,
                causedTrail?.slot ?? null,
                historySlot,
                provenanceSlot));
            bodyRow.hidden = true;
            const row = el('tr', {
              class: 'accordion-row',
              onclick: async (e) => {
                if (e.target.closest('a') || e.target.closest('input') || e.target.closest('select')) return;
                bodyRow.hidden = !bodyRow.hidden;
                chevron.textContent = bodyRow.hidden ? '▸' : '▾';
                if (bodyRow.hidden || detailRequested) return;
                detailRequested = true;
                replace(provenanceSlot, backlinksCard('memory', r.id)); // its box is an L3 inset in the expanded row (the rule is a card inside a card)
                try {
                  const sameKind = await api.get(`/api/memories?kind=${encodeURIComponent(r.scope)}`);
                  const chain = supersessionChain(sameKind, r.id);
                  replace(historySlot, chain.length > 1
                    ? headedPanel({ // The title is the header above the box, as the plan page's panels
                        title: 'Supersession chain', summary: `${chain.length} memories`, className: 'supersession-card',
                        body: el('ul', { class: 'supersession-chain' }, chain.map((m) => el('li', {
                          class: m.id === r.id ? 'supersession-current' : '',
                        },
                          el('span', { title: m.createdAt ?? '' }, fmtDateTime(m.createdAt)), ' — ', m.title,
                          m.id === r.id ? el('span', { class: 'muted' }, ' (this one)') : null))),
                      }).element
                    : null);
                } catch {
                  // A failed chain fetch stays silent — the provenance card
                  // already surfaced above, and a missing "why we changed
                  // our mind" history is a smaller loss than an error toast
                  // over what's still a read of one field this row already has.
                }
              },
            },
              isAdmin
                ? el('td', {}, el('input', {
                    type: 'checkbox', 'aria-label': `select ${r.title}`, 'data-memory-id': r.id, checked: selected.has(r.id),
                    onchange: (e) => { if (e.target.checked) selected.add(r.id); else selected.delete(r.id); paintBulk(); },
                  }))
                : null,
              el('td', {}, chevron, ' ', r.title),
              el('td', {}, el('span', { class: 'mono' }, r.scope)),
              // Where the memory lives now — global, a workspace, or a workspace/repo.
              el('td', {}, el('span', { class: isGlobalRow(r) ? 'mono memory-scope memory-scope-global' : 'mono memory-scope' }, scopeLabel(r))),
              // The shared 4-point chip, importance's own words —
              // the stored state, finally visible where the rows live.
              el('td', {}, priorityChip(r.importance)),
              el('td', {}, el('span', { class: 'mono' }, r.author)),
              el('td', {}, badge(VISIBILITY_STATUS[r.visibility] ?? 'neutral', r.visibility)),
              el('td', { title: r.createdAt ?? '' }, fmtAgo(r.createdAt)),
              el('td', {}, r.supersededBy ? el('span', { class: 'mono' }, r.supersededBy) : el('span', { class: 'muted' }, '—')));
            return [row, bodyRow];
          });
          fillResults(results,
            el('p', { class: 'muted' }, `${fmtCount(rows.length)} memories — click a row for its body${isAdmin ? ', the importance control and the scope control' : ''}.`),
            pageRows.length
              ? el('table', {},
                  el('thead', {}, el('tr', {},
                    isAdmin ? el('th', {}, '') : null,
                    el('th', {}, 'Title'), el('th', {}, 'Kind'), el('th', {}, 'Scope'), el('th', {}, 'Importance'), el('th', {}, 'Author'),
                    el('th', {}, 'Visibility'), el('th', {}, 'Created'), el('th', {}, 'Superseded by'))),
                  el('tbody', {}, memoryRows))
              : null);
          replace(pagerSlot, only
            ? pager(initialPage, hasMore, goToPage)
            : (hasMore ? el('p', { class: 'muted small' }, el('a', { href: memoryHash(1) }, 'More memories')) : null));
          page?.setSummary('memories', `${fmtCount(rows.length)} memor${rows.length === 1 ? 'y' : 'ies'}`);
          paintBulk();
        }

        memWsSel.value = startWorkspace;
        visSel.value = hq.get('visibility') ?? '';
        homeSel.value = hq.get('home') === 'global' ? 'global' : '';
        authorInput.value = hq.get('author') ?? '';
        sortSel.value = hq.get('sort') ?? 'newest';

        // A filter/sort change invalidates whatever page you were on the same
        // way a query change does on the other tabs — resync to page 1 if
        // paged forward, refresh in place otherwise.
        function refreshOrResetMemories() {
          if (initialPage !== 1) { goToPage(1); return; }
          run();
        }
        for (const c of [visSel, homeSel, sortSel]) c.addEventListener('change', refreshOrResetMemories);
        // The workspace select is a scope change (writeScopeBack); the other filters ride the address across the repaint.
        memWsSel.addEventListener('change', () => {
          if (!writeScopeBack(memWsSel.value, searchHash({
            tab: 'memories', visibility: visSel.value, author: authorInput.value.trim(), home: homeSel.value, sort: sortSel.value, page: 1,
          }))) refreshOrResetMemories();
        });
        const onAuthorInput = debounce(refreshOrResetMemories, 250);
        timers.push(onAuthorInput);
        authorInput.addEventListener('input', onAuthorInput);

        replace(body,
          el('div', { class: 'form-row' },
            el('label', { class: 'field' }, el('span', {}, 'Workspace'), memWsSel),
            el('label', { class: 'field' }, el('span', {}, 'Visibility'), visSel),
            el('label', { class: 'field' }, el('span', {}, 'Author'), authorInput),
            el('label', { class: 'field' }, el('span', {}, 'Scope'), homeSel),
            el('label', { class: 'field' }, el('span', {}, 'Sort'), sortSel)),
          bulkSlot,
          results,
          pagerSlot);
        run();
        return { unmount: () => { token += 1; } };
      },
    };
  }

  // ---- the page ----

  const defs = SCOPES.map((s) => (s.key === 'memories' ? memoriesPanel() : searchPanel(s)));
  const defaults = {};
  for (const s of SCOPES) {
    if (only) defaults[s.key] = s.key === only ? 'expanded' : 'hidden';
    else if (s.key === 'memories') defaults[s.key] = 'collapsed';
  }

  page = panelPage({
    ctx,
    // One layout per view: a panel hidden by hand on the all-panels page must not
    // make a ?tab= link open empty.
    key: only ? `search-${only}` : 'search',
    panels: defs,
    defaults,
    header: {
      crumbs: [{ label: 'Knowledge', onClick: () => ctx.navigate('#/knowledge') }, { label: only ? TAB_LABELS[only] : 'Search' }],
      title: 'Search',
      sub: 'Read-only views over the index, the memory store, and the work graph, scoped exactly as the MCP search tool is.',
    },
    v2: true, // The content card system
  });
  if (only !== 'memories') {
    addFilterRow(page, card({
      body: el('div', { class: 'form-row' },
        el('label', { class: 'field' }, el('span', {}, 'Query'), q),
        el('label', { class: 'field' }, el('span', {}, 'Workspace'), wsSel)),
      foot: sc.repoPath
        ? el('p', { class: 'muted small search-repo-scope' }, `Repo scope: symbols and files are limited to ${sc.repoPath}. Pick another workspace to leave it.`)
        : null,
    }));
  }

  return mountPage(container, page, () => { dead = true; for (const t of timers) t.cancel(); });
}
