// SPDX-License-Identifier: AGPL-3.0-or-later
// web/views/sideMenu.js — the side menu.
//
// ONE CARD PER AREA. The Workspaces card (the scope) first, then the areas of web/views/menuAreas.js in the drawn order
// (areaOrder): Overview and Threads, then the pinned areas, then the others, each group in the one priority order Overview,
// Threads, Orchestrator, Work, Code, Knowledge, Configure. Every area is one line — chevron, icon, name,
// slot, badge, ↗ — and an open area shows its page rows and, where the model gives one, a
// footer. A click on an area's line opens or folds it in place and goes nowhere; an
// area with no pages (Overview, Threads) is a link, with the chevron column left empty so every name starts at the
// same edge. Which areas are open is menuAreas.js's rule and store ('kaarne.menu.areas.v2': pinned, open, the area of the
// last page); this file draws it and asks nothing else. Every area remembers open or folded, pinned or
// not; a pin button ends the header line of every area that has pages, open or folded (aria-pressed; shown on hover and
// focus, always while pressed) and decides the place only: it moves the card at once and opens and folds nothing; a click
// on a pinned area's line folds it and keeps the pin. The keys: Up / Down walk the headers and the
// rows of the open areas, Right opens (or steps into) an area, Left folds it (or steps out to its header), Enter / Space
// are the control's own click.
//
// The move rule: going to a page of ANOTHER area opens that area when it was folded
// and closes nothing (menuAreas.js moved()); nothing changes place on a move.
// The three widths: above 1100 px the open menu (menuCards), or the 44 px strip when the user collapses it; 801-1100 px the
// forced strip (menuStrip: one card per area, the glyphs of every open area's pages, a fly-out for a closed area);
// 800 px and below a drawer holding the open menu's cards. The Appearance options (Rail background, Cards, Spacing, Headers)
// draw on these nodes through style.css alone (APPEARANCE-MENU and SIDE-MENU blocks); nothing here reads them, and a change of
// option rebuilds no node (web/browser/menuAppearance.browser.mjs). The area line shows both the slot and the count
// badge (Work: '19 questions wait' + 19); a long chart name in the Organisation slot is cut with '…', the
// full text in its title.
//
// The cards are built here with the panel kit's CLASSES (.panel, .panel-header, .panel-header-toggle, .panel-summary,
// .panel-badge-slot, .panel-actions, .panel-body: style.css PANEL-KIT) and not by the kit's host: the kit's stored
// state is expanded / collapsed per panel and cannot say pinned, opened or in use. The rows of a
// closed area stay in the document, hidden by the kit's own rule, so a badge is patched in place and a poll tick
// rebuilds no row under the pointer.
//
// Pure half (no DOM): workspaceEntries(workspaces, rows) is 'All' + one entry per workspace with a needs-you count
// and a state read off the sessionStore rows; scopeTree(workspaces, reposByWorkspace, rows, expanded) is the same
// list with the repos of the opened workspaces — the model of the scope tree. The areas
// and their pages are menuAreas.js's areasModel(state).
//
// The Workspaces card is the scope (ui/scope.js): a role=tree of 'All workspaces', the workspaces and, opened, their
// repos (variant A, inline). The ✓ marks the scope, not the last page visited. A control on the card's header folds
// the tree into variant B: one scope button (tile, workspace, repo) and a row of badges; folded or not is kept per
// browser under kaarne.scope.tree.collapsed. A browser that stored nothing gets the button; a stored '0'
// or '1' is honoured. The button, the header's scope chip, the collapsed menu's tile and Ctrl+K open the picker
// (ui/scopePicker.js: the same tree in a popover, a bottom sheet at 800 px and below).
//
// DOM half: menuCards(ctx) (the open menu), menuStrip(ctx) (the collapsed 44 px menu: the letter tile, then one
// card per area: its glyph and, under every open area, the glyphs of its pages; a click on a closed
// area's glyph opens a fly-out with the labels),
// sideMenu(ctx) (both, in one nav element; CSS shows one of them) and paintMenuBadge(key, n) (patches the live menu
// in place — the hook app.js's paintQuestionBadge / paintInboxBadge call).
//
// ctx = {
//   state,                    app.js's state (workspace, project, openQuestions, inboxUnread, releaseRedGates) — read live
//   hash,                     the current location.hash (the active row, and the area in use)
//   navigate(hash),
//   openSwitcher(anchor),     today's openSwitcherPanel toggle (the picker's "Projects & more…"; the card's footer goes to #/configure)
//   loadWorkspaces(),         -> Promise<[{ slug, label }]>
//   loadRepos(slug),          -> Promise<[{ id, repoKey, label }]> (a workspace's repos, on demand)
//   subscribeRows(fn),        fn(rows); returns unsubscribe (the shared sessionStore)
//   getScope(),               the scope in force (ui/scope.js shape) or null
//   setScope(scope, hint),    make `scope` the scope; hint = { repoId } of a picked repo
//   openScopePicker(anchor),  open the picker under `anchor` (app.js; it calls openScopePicker below)
//   loadGoverns(workspace)?,  -> Promise<governs() result> for the Organisation row's slot (default: views/orgGoverns.js)
//   areasModel(state)?,       the areas to draw (default: views/menuAreas.js) — a test hands in a made-up model
// }
//
// Scope: a pick sets the scope and leaves the page where it is (app.js moves the
// address and, where the page is itself one workspace or repo, the page);
// 'All' changes nothing in any view — pages that already show every workspace
// keep doing so, every other page keeps the last picked workspace and wears the
// chip 'one ws'.
//
// CSP: no el(..., {style:'…'}) strings; all layout is style.css's SIDE-MENU block.

import { el, replace, icon } from '../dom.js';
import { ALL, workspaceScope, repoScope, formatScope, scopeWorkspace } from '../ui/scope.js';
import { createScopeTree, openWorkspaceScopePicker } from '../ui/scopePicker.js';
import { areasModel, areaOf, areaSlot, liveOf, isExpandable, isOpen, moved, toggled, pinToggled, orderAreas, loadAreas, saveAreas } from './menuAreas.js';
import { loadGoverns, orgSlot } from './orgGoverns.js';
import { stateWord, sessionStateKey, LIVE_KEYS } from '../ui/sessionStateWords.js'; // The one state -> word table
import { readKey, writeKey } from '../ui/prefs.js';

export const TREE_COLLAPSED_KEY = 'kaarne.scope.tree.collapsed'; // '1' folded to the scope button + badges, '0' the tree; nothing stored: folded
export const ONE_WS_CHIP = 'one ws';
export const ALL_TILE = '∗';
export const ALL_LABEL = 'All workspaces';
export const ORG_SLOT_PENDING = 'no chart'; // the Organisation row's slot until loadGoverns answers (and for a workspace with none)

// --- pure half ----------------------------------------------------------------

// A session "needs you" when the one state table says so (sessionStateWords.js): it is idle AND waits for the user,
// or it holds a pending permission. A running session with an open question is not counted on that alone (the row carries no
// question ruler; a question an agent rules asks the user nothing). `running` is the LIVE count (active + needs you + idle, a
// sleeper is not live); `state` is the workspace's word: needs-you, else working when a session is in a turn, else idle.
// Quick chats are not part of the menu's counts.
function summarize(rows) {
  let need = 0;
  let live = 0;
  let active = 0;
  for (const r of rows) {
    if (r.isQuick) continue;
    const key = sessionStateKey(r);
    if (key === 'needs-you') need++;
    if (LIVE_KEYS.includes(key)) live++;
    if (key === 'working') active++;
  }
  return { needsYou: need, running: live, state: need > 0 ? 'needs-you' : active > 0 ? 'working' : 'idle' };
}

// 'All' first, then one entry per workspace, in the given order.
// -> [{ key, slug, label, needsYou, running, state }]; state is 'needs-you' |
// 'working' | 'idle'. 'All' counts every row, also those of a workspace that is
// not in the list.
export function workspaceEntries(workspaces, rows) {
  const list = Array.isArray(rows) ? rows : [];
  const entries = [{ key: 'all', slug: null, label: ALL_LABEL, ...summarize(list) }];
  for (const ws of Array.isArray(workspaces) ? workspaces : []) {
    if (!ws || typeof ws.slug !== 'string') continue;
    entries.push({
      key: ws.slug, slug: ws.slug, label: ws.label || ws.slug,
      ...summarize(list.filter((r) => r.workspaceSlug === ws.slug)),
    });
  }
  return entries;
}

// A vault repo, until a repo kind exists: by its key ('vault', 'x-vault').
export function isVaultRepo(repoKey) {
  return repoKey === 'vault' || String(repoKey).endsWith('-vault');
}

// The scope tree: 'All' first, then one entry per workspace (the workspaceEntries
// reading: needsYou, running, state), in the given order.
//   reposByWorkspace  { slug: [{ id, repoKey, label }] } — what was loaded so far
//   expanded          the slugs drawn open (an array or a Set); omitted, the workspaces
//                     whose repos are in reposByWorkspace
// An opened workspace carries its repos [{ key: 'ws/repoKey', repoKey, vault, id }] and
// loaded (false while they are on their way); a closed one has none.
export function scopeTree(workspaces, reposByWorkspace, rows, expanded = null) {
  const byWs = reposByWorkspace && typeof reposByWorkspace === 'object' ? reposByWorkspace : {};
  const open = expanded == null ? null : new Set(expanded);
  return workspaceEntries(workspaces, rows).map((e) => {
    if (e.key === 'all') return { key: 'all', label: e.label, needsYou: e.needsYou, running: e.running, state: e.state };
    const loaded = Array.isArray(byWs[e.key]);
    const isOpen = open ? open.has(e.key) : loaded;
    return {
      key: e.key, slug: e.slug, label: e.label, needsYou: e.needsYou, running: e.running, state: e.state,
      expanded: isOpen, loaded,
      repos: isOpen && loaded
        ? byWs[e.key].filter((r) => r && typeof r.repoKey === 'string')
          .map((r) => ({ key: `${e.key}/${r.repoKey}`, repoKey: r.repoKey, vault: isVaultRepo(r.repoKey), id: r.id ?? null }))
        : [],
    };
  });
}

// --- DOM half -------------------------------------------------------------------

function badgeNode(n, title) {
  return el('span', { class: 'side-menu-badge', title }, String(n));
}

function inboxBadgeTitle(n) { return `${n} unread message${n === 1 ? '' : 's'}`; }
function releaseBadgeTitle(n) { return `${n} red stage gate${n === 1 ? '' : 's'} on the open release`; }
// An item's own badge title (the Releases row names its red gates); every other badged row is the Inbox's.
const itemBadgeTitle = (item, n) => (item.key === 'releases' ? releaseBadgeTitle(n) : inboxBadgeTitle(n));
function questionBadgeTitle(n) { return `${n} open question${n === 1 ? '' : 's'} awaiting ruling`; }
function openQuestionsTitle(n) { return `${n} open question${n === 1 ? '' : 's'}`; }

// The counts app.js patches in place (paintMenuBadge): key 'work' is the Work area's open questions, key 'inbox' the Threads
// area's unread messages. In the strip the count sits on one glyph button of the area: `row`, or its first one.
const AREA_BADGES = {
  work: { key: 'work', row: 'questions', title: openQuestionsTitle, stripTitle: questionBadgeTitle },
  threads: { key: 'inbox', row: null, title: inboxBadgeTitle, stripTitle: inboxBadgeTitle },
};
const BADGE_AREA = { work: 'work', inbox: 'threads' };
const count = (n) => (Number.isFinite(n) && n > 0 ? Math.floor(n) : 0);

// The areas to draw: menuAreas.js's model for app.js's state and the scope in force (explorerHref reads the scope).
function areasOf(ctx) {
  return (ctx.areasModel ?? areasModel)({ ...(ctx.state ?? {}), scope: currentScopeOf(ctx) });
}

// The Organisation row's workspace (the scope's, else the page's) and which row that is.
function orgWorkspaceOf(ctx) {
  return scopeWorkspace(currentScopeOf(ctx)) ?? ctx.state?.workspace ?? null;
}
const isOrgRow = (area, item) => area.key === 'orchestrator' && item.key === 'organisation';

// An area has an overview page of its own (Work, Code, Knowledge) when its address is not the address of one of its rows
// (Orchestrator's is the Board, Configure's the Hub): only those get the ↗.
function hasOverview(area) {
  return isExpandable(area) && typeof area.href === 'string' && !area.items.some((it) => it.href === area.href);
}

function menuStorage() {
  try { return globalThis.localStorage ?? null; } catch { return null; }
}

// The pin: a push-pin glyph (an inline SVG built here, the icon set has none), drawn in currentColor.
const SVG_NS = 'http://www.w3.org/2000/svg';
const PIN_PATH = 'M16,9V4l1,0c0.55,0,1-0.45,1-1v0c0-0.55-0.45-1-1-1H7C6.45,2,6,2.45,6,3v0 c0,0.55,0.45,1,1,1l1,0v5c0,1.66-1.34,3-3,3h0v2h5.97v7l1,1l1-1v-7H19v-2h0C17.34,12,16,10.66,16,9z';
function pinGlyph() {
  const svg = document.createElementNS(SVG_NS, 'svg');
  svg.setAttribute('viewBox', '0 0 24 24');
  svg.setAttribute('width', '14');
  svg.setAttribute('height', '14');
  svg.setAttribute('fill', 'currentColor');
  svg.setAttribute('aria-hidden', 'true');
  svg.classList.add('icon');
  const path = document.createElementNS(SVG_NS, 'path');
  path.setAttribute('d', PIN_PATH);
  svg.append(path);
  return svg;
}
// A pin decides the place only; it keeps nothing open.
export const pinTitle = (label, pressed) => (pressed ? `Unpin ${label}: back to its place below` : `Pin ${label} to the top`);

const STATE_WORD = { 'needs-you': stateWord('needs-you'), working: stateWord('working'), idle: stateWord('idle') };

// --- the scope source: what the tree and the picker draw ------------------------------------

const REPO_TTL_MS = 60000;
const repoCache = new Map(); // slug -> { list, at } — outlives a shell repaint (the menu is rebuilt per route)
const cardExpanded = new Set(); // the slugs the card's tree has open, likewise
let cardAutoWs = null; // the workspace the tree last opened by itself (the scope's)
let treeFocus = null; // { key, at } — the row a keyboard pick was made on; the rebuilt menu focuses it again
const orgSlotSeen = new Map(); // workspace -> the Organisation row's slot as last answered; a rebuilt menu draws it at once

// Forgets what outlives a menu (the repos fetched, the workspaces the tree opened): a workspace switch's
// reload, a sign-out, a test.
export function resetScopeTree() {
  repoCache.clear();
  cardExpanded.clear();
  cardAutoWs = null;
  treeFocus = null;
  orgSlotSeen.clear();
}

// A browser that stored nothing gets the card folded to the scope button; a stored '0' (the tree) or '1' is honoured.
export function treeCollapsed() {
  try { return readKey(TREE_COLLAPSED_KEY) !== '0'; } catch { return true; }
}
function storeTreeCollapsed(on) {
  try { writeKey(TREE_COLLAPSED_KEY, on ? '1' : '0'); } catch { /* storage off: the choice lasts until the next repaint */ }
}

function currentScopeOf(ctx) {
  const s = ctx.getScope?.();
  if (s) return s;
  return ctx.state?.workspace ? workspaceScope(ctx.state.workspace) : null;
}

// What the compact button and the strip tile say about a scope.
function describeScope(scope, labelOf = (slug) => slug) {
  if (scope?.kind === 'all') return { tile: ALL_TILE, name: ALL_LABEL, sub: 'every workspace', repoKey: '', spoken: ALL_LABEL };
  const ws = scopeWorkspace(scope);
  if (!ws) return { tile: 'K', name: 'Select a workspace', sub: '', repoKey: '', spoken: 'no workspace' };
  const repoKey = scope.kind === 'repo' ? scope.repo : '';
  return {
    tile: ws.slice(0, 1).toUpperCase(), name: labelOf(ws), sub: repoKey ? `${ws}/${repoKey}` : ws, repoKey,
    spoken: repoKey ? `${ws} / ${repoKey}` : ws,
  };
}

// The picked row -> the scope it stands for (ui/scope.js), or null.
export function scopeOfDescriptor(desc) {
  if (desc?.kind === 'all') return ALL;
  if (desc?.kind === 'workspace') return workspaceScope(desc.slug);
  if (desc?.kind === 'repo') return repoScope(desc.ws, desc.repo);
  return null;
}
function applyPick(ctx, desc) {
  const scope = scopeOfDescriptor(desc);
  if (!scope) return false;
  ctx.setScope?.(scope, { repoId: desc.id ?? null });
  return true;
}

// One source per drawing of the tree (the card, an open picker): the workspace list, the session
// rows, the repos of the opened workspaces (fetched when one is opened, kept 60 s) and the set of
// opened workspaces. onChange() says "draw again".
function createScopeSource(ctx, expanded, onChange) {
  const ws0 = scopeWorkspace(currentScopeOf(ctx));
  let workspaces = ws0 ? [{ slug: ws0, label: ws0 }] : [];
  let rows = [];
  let destroyed = false;
  const loading = new Set();

  function ensureRepos(slug) {
    const hit = repoCache.get(slug);
    if (!ctx.loadRepos || loading.has(slug) || (hit && Date.now() - hit.at < REPO_TTL_MS)) return;
    loading.add(slug);
    Promise.resolve(ctx.loadRepos(slug)).then((list) => {
      repoCache.set(slug, { list: Array.isArray(list) ? list : (repoCache.get(slug)?.list ?? []), at: Date.now() });
    }).catch(() => {
      repoCache.set(slug, { list: repoCache.get(slug)?.list ?? [], at: Date.now() });
    }).finally(() => {
      loading.delete(slug);
      if (!destroyed) onChange();
    });
  }

  // `filtering`: every workspace is opened, so a repo anywhere can be found by name.
  function model(filtering = false) {
    const slugs = filtering ? workspaces.map((w) => w.slug) : [...expanded];
    const byWs = {};
    for (const slug of slugs) {
      ensureRepos(slug);
      const hit = repoCache.get(slug);
      if (hit) byWs[slug] = hit.list;
    }
    return scopeTree(workspaces, byWs, rows, slugs);
  }
  function setExpanded(slug, open) {
    if (open) expanded.add(slug); else expanded.delete(slug);
    onChange();
  }
  // The scope's workspace opens by itself once per change of workspace (`remember` holds the last
  // one); a fold the user made after that stays.
  function openScopeWorkspace(scope, remember) {
    const ws = scopeWorkspace(scope);
    if (!ws || remember.get() === ws) return;
    remember.set(ws);
    expanded.add(ws);
  }

  let unsubscribeRows = null;
  // Loads the workspace list and follows the rows; called once the drawing exists (a feed may answer
  // at once).
  function start() {
    Promise.resolve(ctx.loadWorkspaces?.()).then((list) => {
      if (destroyed || !Array.isArray(list)) return;
      workspaces = list;
      onChange();
    }).catch(() => { /* the tree keeps the current workspace and 'All' */ });
    unsubscribeRows = ctx.subscribeRows?.((next) => {
      if (destroyed) return;
      rows = Array.isArray(next) ? next : [];
      onChange();
    }) ?? null;
  }

  return {
    model, setExpanded, openScopeWorkspace, start,
    rows: () => rows,
    labelOf: (slug) => workspaces.find((w) => w.slug === slug)?.label || slug,
    destroy() { destroyed = true; unsubscribeRows?.(); },
  };
}

// The picker (ui/scopePicker.js) over a source of its own: the header's scope chip, the compact
// button, the strip's tile and Ctrl+K come here. `anchor` is the node that opened it (null: under
// the content bar); a second call with the same anchor closes it.
export function openScopePicker(ctx, anchor = null) {
  const expanded = new Set();
  let notify = () => {};
  const source = createScopeSource(ctx, expanded, () => notify());
  source.openScopeWorkspace(currentScopeOf(ctx), { get: () => null, set() {} });
  source.start();
  return openWorkspaceScopePicker({
    anchor,
    source: {
      model: source.model,
      currentKey: () => formatScope(currentScopeOf(ctx)),
      subscribe(fn) { notify = fn; return () => { notify = () => {}; }; },
      setExpanded: source.setExpanded,
      destroy: source.destroy,
    },
    onSelect: (desc) => { applyPick(ctx, desc); },
    onConfigure: (slug) => ctx.navigate?.(`#/workspaces/${slug}`),
    onMore: ctx.openSwitcher ? () => ctx.openSwitcher(anchor ?? document.body) : null,
  });
}

// --- DOM half ----------------------------------------------------------------------------------

// The open menu: the Workspaces card (the scope) first, then one card per area.
// opts.onAreas?: (state) -> called after a click changed the stored open / pin state (sideMenu() repaints the strip's pins).
export function menuCards(ctx, opts = {}) {
  const hash = ctx.hash ?? '';
  const areas = areasOf(ctx);
  const inUse = areaOf(hash); // the area the page shown belongs to (null: none, e.g. #/status)
  const scopeIsAll = () => currentScopeOf(ctx)?.kind === 'all';
  let destroyed = false;

  // --- Workspaces card: the scope tree, or (folded) the scope button and the badges ------------
  // The footer is the way into the Configure hub (#/configure: workspaces, members,
  // devices, vaults & links, settings).
  const wsMore = ctx.navigate
    ? el('button', { class: 'side-menu-more', type: 'button', onclick: (ev) => { ev.stopPropagation(); ctx.navigate('#/configure'); } }, '⚙ Configure…')
    : null;

  let collapsed = treeCollapsed();
  const source = createScopeSource(ctx, cardExpanded, () => { redrawWorkspaces(); drawSlots(); });
  const tree = createScopeTree({
    onSelect: (desc, via) => {
      if (via === 'key') treeFocus = { key: desc.key, at: Date.now() };
      if (desc.kind === 'workspace') cardExpanded.add(desc.slug);
      applyPick(ctx, desc);
      refresh(); // a pick that repaints nothing (the same scope) must still move the mark and the chips
    },
    onToggle: (slug, open) => source.setExpanded(slug, open),
    onConfigure: (slug) => ctx.navigate?.(`#/workspaces/${slug}`),
  });
  const wsBody = el('div', { class: 'panel-body ws-card-body', id: 'ws-card-body' });
  const chevron = el('span', { class: 'panel-chevron', 'aria-hidden': 'true' }, '▸');
  const wsToggle = el('button', {
    class: 'panel-header-toggle ws-card-toggle', type: 'button', 'aria-controls': 'ws-card-body',
    onclick: () => { collapsed = !collapsed; storeTreeCollapsed(collapsed); drawWorkspaces(); },
  }, chevron, el('span', { class: 'panel-title' }, 'Workspaces'));
  const wsCard = el('section', { class: 'panel panel-nohide ws-card', 'data-panel-id': 'workspaces', dataset: { state: 'expanded' } },
    el('div', { class: 'panel-header' }, wsToggle, el('span', { class: 'ws-card-note' }, 'scope')),
    wsBody);

  let drawnKey = '';
  function wsKey(model) {
    return JSON.stringify(model) + `|${formatScope(currentScopeOf(ctx))}|${collapsed ? 'c' : 't'}`;
  }

  function scopeButton() {
    const d = describeScope(currentScopeOf(ctx), source.labelOf);
    const btn = el('button', {
      class: 'ws-scopebtn', type: 'button', 'aria-haspopup': 'dialog', 'aria-expanded': 'false',
      'aria-label': `Scope: ${d.spoken} — change`, title: 'Change the scope',
      onclick: (ev) => { ev.stopPropagation(); ctx.openScopePicker?.(btn); },
    },
    el('span', { class: 'ws-scopebtn-tile', 'aria-hidden': 'true' }, d.tile),
    el('span', { class: 'ws-scopebtn-names' }, el('b', {}, d.name), d.sub ? el('small', {}, d.sub) : null),
    el('span', { class: 'ws-scopebtn-chev', 'aria-hidden': 'true' }, '▾'));
    return btn;
  }
  // One chip per workspace and one for All: the needs-you count stays visible folded.
  function badges(model, currentKey) {
    return el('div', { class: 'ws-badges', role: 'group', 'aria-label': 'Needs you, by workspace' },
      model.map((e) => el('span', {
        class: 'ws-badge' + (e.key === currentKey || (e.key !== 'all' && currentKey?.startsWith(`${e.key}/`)) ? ' is-current' : ''),
        'data-ws': e.key, title: e.needsYou > 0 ? `${e.label}: ${e.needsYou} need you` : `${e.label}, ${STATE_WORD[e.state]}`,
      },
      e.key === 'all' ? el('span', { class: 'ws-badge-star', 'aria-hidden': 'true' }, ALL_TILE) : el('span', { class: 'ws-scope-dot', 'data-state': e.state, 'aria-hidden': 'true' }),
      e.key === 'all' ? null : el('span', { class: 'ws-badge-letter' }, e.label.slice(0, 1).toUpperCase()),
      e.needsYou > 0 ? el('b', { class: 'ws-badge-count' }, String(e.needsYou)) : null,
      el('span', { class: 'ws-badge-spoken visually-hidden' }, e.key === 'all' ? ALL_LABEL : e.label))));
  }

  function drawWorkspaces() {
    source.openScopeWorkspace(currentScopeOf(ctx), { get: () => cardAutoWs, set: (v) => { cardAutoWs = v; } });
    const model = source.model(false);
    const currentKey = formatScope(currentScopeOf(ctx));
    drawnKey = wsKey(model);
    wsCard.setAttribute('data-mode', collapsed ? 'compact' : 'tree');
    wsToggle.setAttribute('aria-expanded', collapsed ? 'false' : 'true');
    wsToggle.setAttribute('aria-label', collapsed ? 'Show the scope tree' : 'Fold the scope tree to a button');
    wsToggle.setAttribute('title', collapsed ? 'Show the scope tree' : 'Fold the tree to the scope button and badges');
    if (collapsed) {
      replace(wsBody, scopeButton(), badges(model, currentKey), wsMore);
    } else {
      tree.render(model, currentKey);
      if (wsBody.firstChild !== tree.element) replace(wsBody, tree.element, wsMore); // re-adding the tree would drop its focus
      applyTreeFocus();
    }
  }

  // A keyboard pick repaints the whole shell, more than once while the route loads (the menu is rebuilt
  // each time): for five seconds every new menu gives the row picked its focus back, once it is in the
  // page, has that row (the workspace list may still be on its way) and nothing else holds the focus.
  let focusKey = treeFocus && Date.now() - treeFocus.at < 5000 ? treeFocus.key : null;
  function applyTreeFocus() {
    if (!focusKey || collapsed || !wsCard.isConnected) return;
    const a = document.activeElement;
    if (a && a !== document.body && a !== document.documentElement && !wsCard.contains(a)) { focusKey = null; return; }
    if (tree.focusNode(focusKey)) focusKey = null;
  }

  // Nothing is redrawn when what is drawn would not differ, so a poll tick does not rebuild a row
  // under the pointer.
  function redrawWorkspaces() {
    if (wsKey(source.model(false)) !== drawnKey) drawWorkspaces();
  }

  // --- area cards ------------------------------------------------------------------
  // The open / fold state: read at every build (the menu is rebuilt per route), moved to the area of this page, and
  // written only when that changed something. A click on an area's line changes it in place.
  const storage = menuStorage();
  let areasState = loadAreas(storage);
  const arrived = moved(areasState, inUse, isExpandable(areas.find((a) => a.key === inUse)));
  if (arrived !== areasState) {
    areasState = arrived;
    saveAreas(storage, areasState);
  }

  const entries = []; // one per area: { area, expandable, card, head, slot, badgeSlot, list, names, badge, … what is drawn }
  const byKey = new Map();
  const live = () => liveOf(source.rows(), { openQuestions: byKey.get('work')?.badge ?? 0, inboxUnread: byKey.get('threads')?.badge ?? 0 });

  // The Organisation row's slot: what governs in the scope's workspace. Asked for once per build, never awaited:
  // the row is drawn with the last answer for that workspace, or 'no chart' until the first one arrives.
  const orgWorkspace = () => orgWorkspaceOf(ctx);
  let orgSlotNode = null;
  function paintOrgSlot(text) {
    if (!orgSlotNode || orgSlotNode.textContent === text) return;
    orgSlotNode.textContent = text;
    orgSlotNode.setAttribute('title', text);
  }
  function loadOrgSlot() {
    const ws = orgWorkspace();
    if (!ws) return;
    Promise.resolve().then(() => (ctx.loadGoverns ?? loadGoverns)(ws)).then((result) => {
      const text = orgSlot(result);
      orgSlotSeen.set(ws, text);
      if (!destroyed && orgWorkspace() === ws) paintOrgSlot(text);
    }).catch(() => { /* the slot keeps what it says */ });
  }

  function itemRow(area, item) {
    const active = item.test(hash);
    const slotText = isOrgRow(area, item) ? (orgSlotSeen.get(orgWorkspace()) ?? ORG_SLOT_PENDING) : null;
    const slot = slotText == null ? null : el('span', { class: 'side-menu-slot', title: slotText }, slotText);
    if (slot) orgSlotNode = slot;
    return el('li', {},
      el('a', {
        class: 'side-menu-link' + (active ? ' active' : '') + (slot ? ' with-slot' : ''), href: item.href,
        'data-tooltip': item.label, 'data-nav-key': item.key, 'data-menu-key': `row:${area.key}/${item.key}`, 'aria-current': active ? 'page' : null,
      },
      icon(item.icon),
      el('span', { class: 'side-menu-label' }, item.label),
      slot,
      item.badge > 0 ? badgeNode(item.badge, itemBadgeTitle(item, item.badge)) : null,
      scopeIsAll() && item.all === false ? el('span', { class: 'side-menu-chip', title: 'This page shows one workspace: the last one you picked' }, ONE_WS_CHIP) : null));
  }

  function goLink(area) {
    return el('a', {
      class: 'side-menu-go' + (hash === area.href ? ' active' : ''), href: area.href, 'data-menu-key': `go:${area.key}`,
      'data-tooltip': `${area.label} overview`, 'aria-label': `Open ${area.label} overview`, title: `Open ${area.label} overview`,
    }, '↗');
  }

  // One area: a card whose header line is chevron, icon, name, slot, badge (one control: a button that opens / folds the
  // card, or — an area with no pages — the link itself with the chevron column left empty) and, beside it, the ↗.
  function buildArea(area) {
    const key = area.key;
    const expandable = isExpandable(area);
    const bodyId = `side-area-${key}`;
    const slot = el('span', { class: 'panel-summary side-area-slot' });
    slot.hidden = true;
    const badgeSlot = el('span', { class: 'panel-badge-slot' });
    const line = [
      el('span', { class: 'panel-chevron', 'aria-hidden': 'true' }, expandable ? '▸' : null),
      icon(area.icon),
      el('span', { class: 'panel-title' }, area.label),
      slot, badgeSlot,
    ];
    const entry = { area, expandable, slot, badgeSlot, badge: count(area.badge), names: expandable ? area.items.map((it) => it.label).join(' · ') : '' };
    const active = !expandable && area.test(hash);
    entry.head = expandable
      ? el('button', {
        class: 'panel-header-toggle side-area-toggle', type: 'button', 'aria-expanded': 'false', 'aria-controls': bodyId,
        'data-menu-key': `area:${key}`, onclick: () => toggleArea(entry),
      }, line)
      : el('a', {
        class: 'side-menu-link side-area-link' + (active ? ' active' : ''), href: area.href,
        'data-tooltip': area.label, 'data-nav-key': key, 'data-menu-key': `area:${key}`, 'aria-current': active ? 'page' : null,
      }, line);
    entry.list = expandable ? el('ul', { class: 'side-menu-list' }) : null;
    const foot = expandable && area.footer
      ? el('a', { class: 'side-menu-more side-area-foot', href: area.footer.href, 'data-tooltip': `Configure ${area.label}`, 'data-menu-key': `foot:${key}` }, area.footer.label)
      : null;
    // The pin ends the line of an area that has pages, open or folded (it decides the place only).
    entry.pin = expandable
      ? el('button', {
        class: 'side-area-pin', type: 'button', 'aria-pressed': 'false', 'data-menu-key': `pin:${key}`,
        title: pinTitle(area.label, false), 'aria-label': pinTitle(area.label, false), onclick: () => pinArea(entry),
      }, pinGlyph())
      : null;
    entry.card = el('section', { class: 'panel panel-nohide side-area' + (key === inUse ? ' is-in-use' : ''), 'data-panel-id': key, dataset: { state: 'collapsed' } },
      el('div', { class: 'panel-header side-area-head' }, entry.head,
        expandable ? el('span', { class: 'panel-actions' }, hasOverview(area) ? goLink(area) : null, entry.pin) : null),
      expandable ? el('div', { class: 'panel-body side-area-body', id: bodyId }, entry.list, foot) : null);
    return entry;
  }

  for (const area of orderAreas(areas, areasState)) {
    const entry = buildArea(area);
    entries.push(entry);
    byKey.set(area.key, entry);
  }

  function drawRows(e) {
    e.drawnAll = scopeIsAll();
    replace(e.list, e.area.items.map((item) => itemRow(e.area, item)));
  }
  function drawOpen(e) {
    if (!e.expandable) return;
    e.open = isOpen(areasState, e.area.key, e.area.key === inUse);
    e.card.dataset.state = e.open ? 'expanded' : 'collapsed';
    e.head.setAttribute('aria-expanded', e.open ? 'true' : 'false');
    const pinned = areasState.pinned.includes(e.area.key);
    e.card.classList.toggle('is-pinned', pinned);
    e.pin.setAttribute('aria-pressed', pinned ? 'true' : 'false');
    e.pin.setAttribute('title', pinTitle(e.area.label, pinned));
    e.pin.setAttribute('aria-label', pinTitle(e.area.label, pinned));
  }
  // The slot: the one line of a closed area. An open area keeps it only when it says more than the names of the rows
  // drawn right below it. Written only when it differs from what is drawn (a poll tick calls this).
  function drawSlot(e, now) {
    const s = areaSlot(e.area, now);
    const hidden = s.text === '' || (e.open === true && s.text === e.names);
    const drawn = `${s.text}|${s.attention ? 'a' : ''}|${hidden ? 'h' : ''}`;
    if (drawn === e.slotDrawn) return;
    e.slotDrawn = drawn;
    e.slot.textContent = s.text;
    e.slot.setAttribute('title', s.text);
    e.slot.classList.toggle('is-attention', s.attention === true);
    e.slot.hidden = hidden;
  }
  function drawSlots() {
    const now = live();
    for (const e of entries) drawSlot(e, now);
  }
  function drawBadge(e) {
    const spec = AREA_BADGES[e.area.key];
    const n = spec ? e.badge : 0;
    if (n === e.badgeDrawn) return;
    e.badgeDrawn = n;
    replace(e.badgeSlot, n > 0
      ? el('span', { class: 'panel-badge panel-badge-warning', title: spec.title(n) }, el('span', { class: 'panel-badge-dot', 'aria-hidden': 'true' }), String(n))
      : null);
  }

  function commit(e, next) {
    if (next === areasState) return;
    areasState = next;
    saveAreas(storage, areasState);
    drawOpen(e);
    drawSlot(e, live());
    opts.onAreas?.(areasState);
  }
  // A click on an area's line: open -> folded, folded -> open, in place, pinned or not. The address does not change and a pin
  // is kept.
  function toggleArea(e) {
    commit(e, toggled(areasState, e.area.key));
  }
  // The pin button of an area, open or folded: it moves the area to its new place at once and keeps it open or folded.
  function pinArea(e) {
    commit(e, pinToggled(areasState, e.area.key));
    reorder();
  }
  // The cards in the drawn order of the state (areaOrder). Only a pin or an unpin changes it. A moved node loses the focus in the
  // browser, so the control that held it gets it back.
  function reorder() {
    const want = orderAreas(entries.map((e) => e.area), areasState).map((a) => byKey.get(a.key));
    if (want.every((e, i) => e === entries[i])) return;
    const held = globalThis.document?.activeElement;
    entries.splice(0, entries.length, ...want);
    element.append(wsCard, ...entries.map((e) => e.card));
    const d = globalThis.document;
    if (held && held !== d.body && d.activeElement !== held && held.isConnected) held.focus({ preventScroll: true });
  }

  // --- the keys (the scope tree's way): Up / Down walk the headers and the rows of the open areas ---------------------
  // The stops: every area's line, then the rows and the footer of an open one. The ↗ and the pin are reached by Tab.
  function stops() {
    const out = [];
    for (const e of entries) {
      out.push(e.head);
      if (e.expandable && e.card.dataset.state === 'expanded') out.push(...e.card.querySelectorAll('.side-area-body a'));
    }
    return out;
  }
  const entryOfHead = (node) => entries.find((e) => e.head === node) ?? null;
  const entryOfRow = (node) => entries.find((e) => e.expandable && e.head !== node && e.card.contains(node)) ?? null;
  function focusStop(list, i) {
    list[Math.max(0, Math.min(list.length - 1, i))]?.focus?.();
  }
  function onKeydown(ev) {
    if (ev.ctrlKey || ev.metaKey || ev.altKey || ev.shiftKey) return;
    const target = ev.target;
    if (!target || target.getAttribute?.('data-menu-key') == null) return; // the Workspaces card has its own keys
    const list = stops();
    const i = list.indexOf(target);
    if (i === -1) return; // a ↗ or a pin: the browser's own keys
    const head = entryOfHead(target);
    switch (ev.key) {
      case 'ArrowDown': ev.preventDefault(); focusStop(list, i + 1); return;
      case 'ArrowUp': ev.preventDefault(); focusStop(list, i - 1); return;
      case 'Home': ev.preventDefault(); focusStop(list, 0); return;
      case 'End': ev.preventDefault(); focusStop(list, list.length - 1); return;
      case 'ArrowRight':
        if (!head?.expandable) return;
        ev.preventDefault();
        if (!head.open) toggleArea(head);
        else if (list[i + 1] && entryOfRow(list[i + 1]) === head) focusStop(list, i + 1);
        return;
      case 'ArrowLeft': {
        if (head) {
          if (!head.expandable) return;
          ev.preventDefault();
          if (head.open) toggleArea(head);
          return;
        }
        const owner = entryOfRow(target);
        if (owner) { ev.preventDefault(); owner.head.focus?.(); }
        return;
      }
      default: // Enter and Space are the button's own click, the link's own go
    }
  }

  const element = el('div', { class: 'panel-host panel-host-flow side-menu-cards' }, wsCard, entries.map((e) => e.card));
  element.addEventListener('keydown', onKeydown);

  // The rows are rebuilt only when the chips change (the scope went to or from All); everything else is patched.
  function refresh() {
    drawWorkspaces();
    const all = scopeIsAll();
    const now = live();
    for (const e of entries) {
      if (e.list && e.drawnAll !== all) drawRows(e);
      drawOpen(e);
      drawSlot(e, now);
      drawBadge(e);
    }
  }
  refresh();

  source.start();
  loadOrgSlot();
  queueMicrotask(applyTreeFocus);

  return {
    element, refresh,
    live, // the counts areaSlot reads (the strip's fly-out asks for them)
    areas: () => areasState, // the stored state of this page (the strip draws the open areas' pages from it)
    // key 'work' (the open-question count on the Work card), 'inbox' (the unread count on the Threads card) or
    // 'releases' (the red stage gates on the Releases row); n = 0 removes the badge.
    setBadge(key, n) {
      const areaKey = BADGE_AREA[key];
      if (areaKey) {
        const e = byKey.get(areaKey);
        if (!e) return;
        e.badge = count(n);
        drawBadge(e);
        drawSlots();
        return;
      }
      if (key !== 'releases') return;
      const item = byKey.get('work')?.area.items.find((it) => it.key === 'releases');
      if (item) item.badge = n > 0 ? n : null; // a later rebuild of the rows draws the patched count
      const link = element.querySelector('[data-nav-key="releases"]');
      if (!link) return;
      link.querySelector('.side-menu-badge')?.remove();
      if (n > 0) {
        const badge = badgeNode(n, releaseBadgeTitle(n));
        const chip = link.querySelector('.side-menu-chip');
        if (chip) link.insertBefore(badge, chip); else link.append(badge);
      }
    },
    destroy() {
      destroyed = true;
      source.destroy();
    },
  };
}

// The strip's tile: the scope's letter and, under a repo scope, the repoKey; a click opens the
// picker (the same one the header's chip opens). It keeps the switcher's classes, so the strip's
// existing sizing rules apply.
function scopeTile(ctx) {
  const d = describeScope(currentScopeOf(ctx));
  const btn = el('button', {
    class: 'switcher-btn side-strip-scope', type: 'button', 'aria-haspopup': 'dialog', 'aria-expanded': 'false',
    'aria-label': `Scope: ${d.spoken} — change`, title: `Scope: ${d.spoken} — change`, 'data-tooltip': `Scope: ${d.spoken}`,
  }, el('span', { class: 'switcher-icon', 'aria-hidden': 'true' }, d.tile),
  d.repoKey ? el('span', { class: 'side-strip-repo', 'aria-hidden': 'true' }, d.repoKey) : null);
  btn.addEventListener('click', (ev) => { ev.stopPropagation(); ctx.openScopePicker?.(btn); });
  return el('div', { class: 'switcher' }, btn);
}

// --- the collapsed menu (direction C) ---------------------------------------------------------------------------
// The 44 px menu (the user's collapse, and the forced strip of 801–1100 px): the scope tile, then one card per area. A card is
// the area's glyph and, under every open area, the glyphs of its pages (the one shown marked). A
// closed area is a card of one glyph; a click on it opens a FLY-OUT beside the strip — the area's name and slot, its pages with
// icon and label, its footer — that lies over the page: it is placed by script from the glyph's rectangle and the strip's right
// edge (custom properties, no inline style), has a shadow of its own in every Appearance value (style.css .side-flyout reads no
// option), and opens nothing in the stored state. An area with no pages is a link. role=menu with the arrow keys; Escape, a
// click outside and a second click on the glyph close it; one at a time.

const FLYOUT_MARGIN = 8;
let flyout = null; // { owner, key, hash, glyph, node, off } — the one fly-out of the page

// Closes the fly-out (if one is open); `refocus` gives the focus back to the glyph that opened it.
export function closeStripFlyout(refocus = false) {
  const f = flyout;
  if (!f) return;
  flyout = null;
  f.off();
  f.node.remove();
  f.glyph.setAttribute('aria-expanded', 'false');
  f.glyph.classList.remove('is-open');
  if (refocus) f.glyph.focus?.();
}

// Left: the strip's right edge (the rail's, when the strip lies in one); top: the glyph's, pulled up so the card stays in the window.
function placeFlyout(node, glyph, strip) {
  const win = globalThis.window ?? {};
  const vh = Number.isFinite(win.innerHeight) ? win.innerHeight : 800;
  const rail = strip.closest?.('.sidebar') ?? strip;
  const right = rail.getBoundingClientRect?.().right;
  const left = Number.isFinite(right) ? right : 44;
  const g = glyph.getBoundingClientRect?.() ?? {};
  const h = node.getBoundingClientRect?.().height ?? 0;
  const top = Math.max(FLYOUT_MARGIN, Math.min(Number.isFinite(g.top) ? g.top : FLYOUT_MARGIN, vh - h - FLYOUT_MARGIN));
  node.style?.setProperty?.('--side-flyout-left', `${Math.round(left)}px`);
  node.style?.setProperty?.('--side-flyout-top', `${Math.round(top)}px`);
}

function flyoutRow(ctx, area, item, hash) {
  const active = item.test(hash);
  const slotText = isOrgRow(area, item) ? (orgSlotSeen.get(orgWorkspaceOf(ctx)) ?? ORG_SLOT_PENDING) : null;
  return el('a', {
    class: 'side-flyout-row' + (active ? ' active' : ''), href: item.href, role: 'menuitem', tabindex: '-1',
    'data-nav-key': item.key, 'aria-current': active ? 'page' : null, onclick: () => closeStripFlyout(), // the link goes on
  },
  icon(item.icon),
  el('span', { class: 'side-flyout-label' }, item.label),
  slotText == null ? null : el('span', { class: 'side-flyout-note', title: slotText }, slotText),
  item.badge > 0 ? badgeNode(item.badge, itemBadgeTitle(item, item.badge)) : null);
}

function flyoutNode(ctx, area, now, hash) {
  const slot = areaSlot(area, now);
  const rows = [
    ...area.items.map((item) => flyoutRow(ctx, area, item, hash)),
    area.footer ? el('a', { class: 'side-flyout-foot', href: area.footer.href, role: 'menuitem', tabindex: '-1', 'data-menu-key': `foot:${area.key}`, onclick: () => closeStripFlyout() }, area.footer.label) : null,
  ];
  return el('div', { class: 'side-flyout', role: 'menu', 'aria-label': area.label, 'aria-orientation': 'vertical', 'data-area': area.key },
    el('div', { class: 'side-flyout-head', role: 'presentation' },
      el('span', { class: 'side-flyout-name' }, area.label),
      slot.text ? el('span', { class: 'side-flyout-slot' + (slot.attention ? ' is-attention' : ''), title: slot.text }, slot.text) : null,
      hasOverview(area)
        ? el('a', { class: 'side-flyout-go', href: area.href, role: 'menuitem', tabindex: '-1', 'aria-label': `Open ${area.label} overview`, title: `Open ${area.label} overview`, onclick: () => closeStripFlyout() }, '↗')
        : null),
    rows);
}

function openFlyout(owner, area, glyph, now, hash) {
  closeStripFlyout();
  const node = flyoutNode(owner.ctx, area, now(), hash);
  const menuItems = () => [...node.querySelectorAll('[role="menuitem"]')]; // a NodeList has no filter / indexOf
  const doc = globalThis.document;
  const win = globalThis.window;
  const onDocClick = (ev) => {
    const t = ev.target;
    if (t && (node.contains(t) || self.glyph.contains(t))) return; // a row: its own click closes; the glyph: its own click toggles
    closeStripFlyout();
  };
  const onDocKey = (ev) => { if (ev.key === 'Escape') { ev.preventDefault?.(); closeStripFlyout(true); } };
  const onResize = () => closeStripFlyout();
  const onScroll = (ev) => { if (!ev.target || !node.contains(ev.target)) closeStripFlyout(); };
  doc.addEventListener('click', onDocClick, true);
  doc.addEventListener('keydown', onDocKey);
  doc.addEventListener('scroll', onScroll, true);
  win?.addEventListener?.('resize', onResize);
  node.addEventListener('keydown', (ev) => {
    if (ev.ctrlKey || ev.metaKey || ev.altKey) return;
    const list = menuItems();
    const i = list.indexOf(doc.activeElement);
    const go = (n) => { ev.preventDefault(); list[(n + list.length) % list.length]?.focus?.(); };
    switch (ev.key) {
      case 'ArrowDown': go(i + 1); return;
      case 'ArrowUp': go(i < 0 ? list.length - 1 : i - 1); return;
      case 'Home': go(0); return;
      case 'End': go(list.length - 1); return;
      case 'ArrowLeft': ev.preventDefault(); closeStripFlyout(true); return;
      case 'Tab': closeStripFlyout(true); return; // the focus goes on from the glyph
      default:
    }
  });
  const self = {
    owner, key: area.key, hash, glyph, node,
    off() {
      doc.removeEventListener('click', onDocClick, true);
      doc.removeEventListener('keydown', onDocKey);
      doc.removeEventListener('scroll', onScroll, true);
      win?.removeEventListener?.('resize', onResize);
    },
  };
  flyout = self;
  doc.body.append(node);
  placeFlyout(node, glyph, owner.element);
  glyph.setAttribute('aria-expanded', 'true');
  glyph.classList.add('is-open');
  const pageRows = menuItems().filter((a) => a.classList.contains('side-flyout-row')); // the ↗ in the head comes first; the focus starts on a page
  (pageRows.find((a) => a.getAttribute('aria-current') === 'page') ?? pageRows[0] ?? menuItems()[0])?.focus?.();
}

// opts.live?: () -> the counts areaSlot reads (sideMenu() hands in the open menu's, which holds the session rows); alone, the
// strip knows the two counts it is given.
export function menuStrip(ctx, opts = {}) {
  const hash = ctx.hash ?? '';
  const inUse = areaOf(hash);
  // The state of this page: sideMenu() hands in the open menu's (it has moved into the area of the page and saved); alone, the
  // strip reads the store and moves it the same way, without writing.
  let areasState = opts.state ?? moved(loadAreas(menuStorage()), inUse, isExpandable(areasOf(ctx).find((a) => a.key === inUse)));
  const areas = orderAreas(areasOf(ctx), areasState);
  const counts = { work: 0, inbox: 0 };
  for (const area of areas) {
    const spec = AREA_BADGES[area.key];
    if (spec) counts[spec.key] = count(area.badge);
  }
  const now = () => opts.live?.() ?? liveOf([], { openQuestions: counts.work, inboxUnread: counts.inbox });

  // Every glyph is named three ways: data-tooltip (the strip's own tooltip), aria-label and title.
  const named = (label) => ({ 'data-tooltip': label, 'aria-label': label, title: label });
  const badgeOf = (n, key, title) => (n > 0 ? el('span', { class: 'side-menu-badge', 'data-badge-key': key, title }, String(n)) : null);

  function areaGlyph(area) {
    const spec = AREA_BADGES[area.key];
    const cls = 'side-strip-btn side-strip-area' + (area.key === inUse ? ' is-in-use' : '');
    const n = spec ? count(area.badge) : 0;
    const badge = spec ? badgeOf(n, spec.key, spec.stripTitle(n)) : null;
    const carrier = spec ? { 'data-badge-carrier': spec.key } : {};
    if (!isExpandable(area)) {
      const active = area.test(hash);
      return el('a', {
        class: cls + (active ? ' active' : ''), href: area.href, ...named(area.label), 'data-area-key': area.key, 'data-nav-key': area.key,
        'aria-current': active ? 'page' : null, ...carrier,
      }, icon(area.icon), badge);
    }
    const btn = el('button', {
      class: cls, type: 'button', ...named(area.label), 'data-area-key': area.key, 'aria-haspopup': 'menu', 'aria-expanded': 'false', ...carrier,
    }, icon(area.icon), badge);
    btn.addEventListener('click', () => {
      if (flyout && flyout.glyph === btn) closeStripFlyout();
      else openFlyout(owner, area, btn, now, hash);
    });
    btn.addEventListener('keydown', (ev) => {
      if (ev.key !== 'ArrowRight' || ev.ctrlKey || ev.metaKey || ev.altKey || ev.shiftKey) return;
      ev.preventDefault();
      if (!(flyout && flyout.glyph === btn)) openFlyout(owner, area, btn, now, hash);
    });
    return btn;
  }
  function pageGlyph(item) {
    const active = item.test(hash);
    return el('a', {
      class: 'side-strip-btn side-strip-page' + (active ? ' active' : ''), href: item.href, ...named(item.label), 'data-nav-key': item.key,
      'aria-current': active ? 'page' : null,
    }, icon(item.icon), badgeOf(count(item.badge), item.key, itemBadgeTitle(item, count(item.badge))));
  }

  // A card shows its pages under every OPEN area (one state with the open menu); drawPages re-draws them when it changes.
  const isShown = (area) => isExpandable(area) && areasState.open.includes(area.key);
  function drawPages(c) {
    const shown = isShown(c.area);
    if (c.shown === shown) return;
    c.shown = shown;
    c.node.setAttribute('data-state', shown ? 'open' : 'closed');
    for (const n of [...c.node.querySelectorAll('.side-strip-page')]) n.remove();
    if (shown) c.node.append(...c.area.items.map(pageGlyph));
  }
  const cards = areas.map((area) => {
    const c = { area, shown: null, node: el('div', { class: 'side-strip-card', 'data-section': area.key }, areaGlyph(area)) };
    drawPages(c);
    return c;
  });
  const element = el('div', { class: 'side-menu-strip' }, scopeTile(ctx), cards.map((c) => c.node));
  const owner = { ctx, element };

  const releasesNodes = () => [element.querySelector('[data-nav-key="releases"]'), flyout?.owner === owner ? flyout.node.querySelector('[data-nav-key="releases"]') : null].filter(Boolean);
  return {
    element, owner,
    // key 'work' / 'inbox': the count on the area's glyph; 'releases': the red gates on the Releases glyph (and its fly-out row).
    setBadge(key, n) {
      if (key !== 'work' && key !== 'inbox' && key !== 'releases') return;
      if (key === 'releases') {
        const item = areas.find((a) => a.key === 'work')?.items.find((it) => it.key === 'releases');
        if (item) item.badge = n > 0 ? n : null; // a fly-out opened later draws the patched count
        for (const button of releasesNodes()) {
          button.querySelector('.side-menu-badge')?.remove();
          if (n > 0) button.append(el('span', { class: 'side-menu-badge', 'data-badge-key': key, title: releaseBadgeTitle(n) }, String(n)));
        }
        return;
      }
      counts[key] = count(n);
      const button = element.querySelector(`[data-badge-carrier="${key}"]`);
      if (!button) return;
      button.querySelector('.side-menu-badge')?.remove();
      if (n > 0) button.append(el('span', { class: 'side-menu-badge', 'data-badge-key': key, title: key === 'work' ? questionBadgeTitle(n) : inboxBadgeTitle(n) }, String(n)));
    },
    // A shell repaint rebuilt the menu on the same page while fly-out `f` was open (sideMenu() hands it over): this strip
    // takes it — the node in the body stays, with its focus — binds it to its own glyph of that area and places it again
    // once it is in the page. No such glyph, or a strip that never reaches the page: it closes.
    adoptFlyout(f) {
      const btn = element.querySelector(`.side-strip-area[data-area-key="${f.key}"]`);
      flyout = f;
      if (!btn || btn.tagName !== 'BUTTON') { closeStripFlyout(); return; }
      f.owner = owner;
      f.glyph = btn;
      btn.setAttribute('aria-expanded', 'true');
      btn.classList.add('is-open');
      const place = (last) => {
        if (flyout !== f || f.owner !== owner) return; // closed, or a later repaint's strip took it over
        if (btn.isConnected) placeFlyout(f.node, btn, element);
        else if (last) closeStripFlyout();
      };
      queueMicrotask(() => place(false));
      if (typeof requestAnimationFrame === 'function') requestAnimationFrame(() => place(true));
    },
    // A click in the open menu (a fold, a pin): the strip shows (or drops) that area's pages and takes its place at once, not
    // at the next route.
    setAreas(next) {
      areasState = next;
      const want = orderAreas(cards.map((c) => c.area), areasState).map((a) => cards.find((c) => c.area === a));
      if (!want.every((c, i) => c === cards[i])) {
        cards.splice(0, cards.length, ...want);
        element.append(...cards.map((c) => c.node));
      }
      for (const c of cards) drawPages(c);
    },
    destroy() {
      if (flyout?.owner === owner) closeStripFlyout();
    },
  };
}

let current = null;

// The control of the live menu that holds the focus (an area's line, a row, a ↗, a footer: its data-menu-key). The
// menu is rebuilt on every route and on every shell repaint; without this a rebuilt card drops the focus to the page.
function heldFocus() {
  const a = globalThis.document?.activeElement;
  if (!current || !a || typeof a.getAttribute !== 'function' || !current.cards.element.contains(a)) return null;
  const key = a.getAttribute('data-menu-key');
  return key ? { key, node: a } : null;
}

// Gives the same control of the new menu the focus, once it is in the page — unless the focus went somewhere else.
function giveFocusBack(menu, held) {
  let done = false;
  const attempt = () => {
    if (done || current !== menu) return;
    const a = document.activeElement;
    if (a && a !== document.body && a !== document.documentElement && a !== held.node) { done = true; return; }
    const node = menu.cards.element.querySelector(`[data-menu-key="${held.key}"]`);
    if (!node) { done = true; return; }
    if (!node.isConnected) return; // not mounted yet: the next attempt
    done = true;
    node.focus({ preventScroll: true });
  };
  queueMicrotask(attempt);
  if (typeof requestAnimationFrame === 'function') requestAnimationFrame(attempt);
}

// Both menus in one nav element (CSS shows the cards, or the strip when the
// sidebar is collapsed / narrow). Building a new one tears the previous one
// down, so the repainted shell never leaves a subscription behind.
export function sideMenu(ctx) {
  const held = heldFocus();
  // An open fly-out of this menu's strip outlives a repaint of the same page (the shell repaints on a tab's new title, a
  // bar's change …): taken off the old strip before it is torn down, handed to the new one. A new page closes it.
  const carried = flyout && current && flyout.owner === current.strip.owner && flyout.hash === (ctx.hash ?? '') ? flyout : null;
  if (carried) flyout = null;
  current?.destroy();
  let strip = null;
  const cards = menuCards(ctx, { onAreas: (state) => strip?.setAreas(state) });
  strip = menuStrip(ctx, { live: cards.live, state: cards.areas() });
  if (carried) strip.adoptFlyout(carried);
  const element = el('nav', { class: 'side-menu', 'aria-label': 'Main menu' }, cards.element, strip.element);
  const menu = {
    element, cards, strip,
    setBadge(key, n) { cards.setBadge(key, n); strip.setBadge(key, n); },
    destroy() {
      cards.destroy();
      strip.destroy();
      element.remove();
      if (current === menu) current = null;
    },
  };
  current = menu;
  if (held) giveFocusBack(menu, held);
  return menu;
}

// Patches the live menu in place: key 'work' (open questions), 'inbox'
// (unread) or 'releases' (red stage gates). A no-op when no menu is mounted.
export function paintMenuBadge(key, n) {
  current?.setBadge(key, n);
}

// The shell is gone (or a test is done): drop the menu's subscriptions.
export function destroySideMenu() {
  closeStripFlyout();
  current?.destroy();
}
