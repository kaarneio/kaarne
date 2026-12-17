// SPDX-License-Identifier: AGPL-3.0-or-later
// Kaarne dashboard — entry point, shell, and hash router.
//
// Hash routing (#/status) rather than path routing: it works under any static
// file server with zero configuration, which is what mock mode runs under.
// The spike verified httplib can serve a path-routing SPA fallback, so
// switching later is a small change, not a constraint.
//
// The shell moved from a horizontal top-nav link row to a
// collapsible left sidebar (every screen gets the freed
// width by default now, not opt-in per-route).

import { MOCK, detectMode, requireSignIn, api, getToken, clearToken, ApiError, friendlyMessage, listAllRepos, explorerHref, clearRequestCache } from './api.js';
import { el, clear, replace, notice, icon } from './dom.js';
import { readKey, removeKey, writeKey } from './ui/prefs.js';
import { ALL, readScope, setScope as storeScope, storedScope, workspaceScope, repoScope, scopeWorkspace, sameScope, switchesWorkspace, scopeFromHash, stripScope, withScopeInHash } from './ui/scope.js';
import { bindWorkspaceScopeShortcut } from './ui/scopePicker.js';
import * as tabs from './tabs.js';
import { createPinnedMounter, pinHash } from './pinnedTab.js';
import { enter as enterTabRoute, routeOfNode } from './ui/tabRoute.js';
import { bindScopeSync, hadAddressScope } from './ui/scopeSync.js';
import { notifyAnchorTarget, openNotification, setNotifyOpener } from './ui/notifyTab.js';
import * as orchestratorBar from './orchestratorBar.js';
import { jobsChip } from './jobsChip.js'; // The top-bar chip "N jobs" (jobsStore.js)
import * as jobsView from './views/jobs.js';
import { healthBanner } from './healthBanner.js'; // The daemon-health strip, fed by healthStore.js
import { versionNotice } from './versionNotice.js'; // "the server was updated" bar, same feed
import { mergeBuild, versionName } from './buildInfo.js';
import * as connect from './views/connect.js';
import * as workspaces from './views/workspaces.js';
import * as workspace from './views/workspace.js';
import * as configure from './views/configure.js';
import * as members from './views/members.js';
import * as search from './views/search.js';
import * as status from './views/status.js';
import * as atlas from './views/atlas.js';
import * as browse from './views/browse.js';
import * as knowledgeOverview from './views/knowledgeOverview.js';
import * as codeOverview from './views/codeOverview.js';
import * as docs from './views/docs.js'; // The documents page, #/docs?repo=&path=
import * as freshness from './views/freshness.js';
import * as groupOverview from './views/groupOverview.js';
import * as overview from './views/overview.js';
import * as workPlans from './views/workPlans.js';
import * as workPlanDetail from './views/workPlanDetail.js';
import * as workTasks from './views/workTasks.js';
import * as workQuestions from './views/workQuestions.js';
import * as workOverview from './views/workOverview.js';
import * as sessions from './views/sessions.js';
import * as sessionDetail from './views/sessionDetail.js';
import * as orchestratorBoard from './views/orchestratorBoard.js';
import * as orchestratorSessions from './views/orchestratorSessions.js'; // Orchestrator › Sessions
// The Organisation page; its sidebar entry is always there.
import * as orgChart from './views/orgChart.js';
import * as orgChartEditor from './views/orgChartEditor.js';
import * as orgChartFile from './views/orgChartFile.js';
import * as orchestratorSession from './views/orchestratorSession.js';
import * as orchestratorStandalone from './views/orchestratorStandalone.js';
import * as quickChatTenant from './views/quickChatTenant.js';
import * as needsYouTenant from './views/needsYouTenant.js'; // The lead panel, before Ask AI
import * as pinnedTasksTenant from './views/pinnedTasksTenant.js'; // The lead panel after Needs you
import * as notificationsTenant from './views/notificationsTenant.js';
// The Inbox as a right-rail section (threads, reply, resolve).
import * as inboxTenant from './views/inboxTenant.js';
// search results as a rail section (top-bar search).
import * as searchTenant from './views/searchTenant.js';
import * as agentQueriesTenant from './views/agentQueriesTenant.js';
import * as goalDetail from './views/goalDetail.js';
// The Releases board and the Stages page.
import * as goalStages from './views/goalStages.js';
import * as releaseBuilder from './views/releaseBuilder.js';
import * as workReleases from './views/workReleases.js';
// The Changes board and the change page.
import * as changes from './views/changes.js';
import * as changeDetail from './views/changeDetail.js';
import * as wiki from './views/wiki.js';
import * as journals from './views/journals.js';
import * as journalDetail from './views/journalDetail.js';
// The Inbox:
// list view (render) and thread view (renderThread) both live in this one
// module (this task's own file scope: "web/views/inbox.js (new)"), wired
// as two routes below via a small adapter object for the second one, same
// "match.view.render(node, ctx)" contract every other route already uses.
import * as inbox from './views/inbox.js';
// Settings goes global — settings.js split into
// web/views/settings/{index,endpoints,endpointDetail,harnesses,workspace,me}.js.
// The old settings.js is gone; #/settings now resolves to settingsIndex.
import * as settingsIndex from './views/settings/index.js';
import * as settingsEndpointDetail from './views/settings/endpointDetail.js';
import * as settingsWorkspace from './views/settings/workspace.js';
import * as kit from './views/kit.js';
// The side menu as cards (default), the appearance options and the
// edge handle (the sidebar's resize handle shows near the pointer).
import * as sideMenu from './views/sideMenu.js';
import {
  APPEARANCE_BUTTON_ATTR, applyAppearance, closeAppearanceMenu, isAppearanceMenuOpen, openAppearanceMenu,
} from './ui/appearance.js';
import { bindEdgeHandle } from './ui/edgeHandle.js';
import { mountToastRegion, toast } from './ui/dialog.js';
import { captureScroll, restoreScroll } from './ui/scrollKeep.js';
import { installShortcuts } from './ui/shortcuts.js';
import { startsAsPopout, standaloneTwin } from './ui/popout.js';
import * as viewer from './ui/viewer.js'; // The #/view route and ctx.openViewer
import * as sessionStore from './sessionStore.js';
import { inboxStore } from './inboxStore.js';
import { questionsStore } from './questionsStore.js';

const routes = [
  { re: /^#\/connect$/, view: connect, public: true, bare: true },
  // The workspace Overview replaces #/status as the default
  // post-login landing (see route()'s and shell()'s hash fallbacks below,
  // and the wordmark link in shell()) — #/status stays a real page, just
  // no longer the one you land on.
  { re: /^#\/overview$/, view: overview },
  { re: /^#\/workspaces$/, view: workspaces },
  // The trailing `(?:\?.*)?` tolerates the Roles History deep link (`?history=<policyKey>:<rev>`, a
  // session's frozen binding links here) -- the workspace view reads it from ctx.hash.
  { re: /^#\/workspaces\/([a-z0-9-]+)(?:\?.*)?$/, view: workspace },
  // The trailing `(?:\?.*)?` tolerates the path/blob/mode state browse.js
  // serializes into the hash's query string. (The `wide` route
  // flag — this was the one screen that needed it before the sidebar
  // existed — is gone: every screen gets sidebar-freed
  // width by default now, so it had nothing left to opt into.)
  { re: /^#\/repos\/(\d+)\/browse(?:\?.*)?$/, view: browse },
  // The Configure hub, and its Vaults & links table.
  { re: /^#\/configure(?:\?.*)?$/, view: configure }, // ?section=orchestrator opens that panel of the hub
  { re: /^#\/configure\/links$/, view: { render: configure.renderLinks } },
  { re: /^#\/members$/, view: members },
  { re: /^#\/search(?:\?.*)?$/, view: search },
  { re: /^#\/atlas$/, view: atlas },
  { re: /^#\/freshness$/, view: freshness },
  { re: /^#\/status$/, view: status },
  // The Jobs page of the Code area -- the list, and one job (#/jobs/<id>).
  { re: /^#\/jobs(?:\/([A-Za-z0-9_.-]+))?$/, view: jobsView },
  // The Work surface. The board and the flat list carry their
  // filter in the hash's query string (same rule as search.js's ?tab=).
  { re: /^#\/work\/plans(?:\?.*)?$/, view: workPlans },
  { re: /^#\/work\/plans\/([a-z0-9-]+)$/, view: workPlanDetail },
  // The Releases board, and a release's Stages page (listed before the goal's own page).
  { re: /^#\/work\/releases(?:\?.*)?$/, view: workReleases },
  { re: /^#\/work\/goals\/([a-z0-9-]+)\/stages$/, view: goalStages },
  // The Release builder — where a release is set up (the Stages page operates it).
  { re: /^#\/work\/goals\/([a-z0-9-]+)\/build$/, view: releaseBuilder },
  // The Changes board (the release page links it as ?goal=<id>) and one change (ids look like ch_2b9e).
  { re: /^#\/work\/changes(?:\?.*)?$/, view: changes },
  { re: /^#\/work\/changes\/([A-Za-z0-9_-]+)$/, view: changeDetail },
  { re: /^#\/work\/goals\/([a-z0-9-]+)$/, view: goalDetail },
  { re: /^#\/work\/tasks(?:\?.*)?$/, view: workTasks },
  // The Questions board carries its filter bar in the hash too (?status=&release=&stage=&plan=&q=&sort=).
  { re: /^#\/work\/questions(?:\?.*)?$/, view: workQuestions },
  // #/work is the Work overview (views/workOverview.js);
  // the ledger is a panel of it, so the old page's address redirects there with that
  // panel open. Listed before the group-overview route below, which no longer has a
  // 'work' section.
  { re: /^#\/work(?:\?.*)?$/, view: workOverview },
  { re: /^#\/work\/ledger$/, view: workOverview.redirectLedger },
  { re: /^#\/sessions$/, view: sessions },
  { re: /^#\/sessions\/([a-z0-9-]+)$/, view: sessionDetail },
  // The Orchestrator's own session board/detail. A distinct
  // route tree from #/sessions above on purpose: that page lists
  // hook-captured EXTERNAL sessions (memory.kind="session");
  // this one lists sessions Kaarne's own AgentSessionRegistry/
  // AgentSessionStore actually spawned and supervises — two different
  // mechanisms (see Storage/AgentSessionStore.hpp's own header comment),
  // deliberately not merged into one list.
  // The board gained its own URL-persisted filter
  // (?includeQuick=1) -- (?:\?.*)? tolerates it the same way
  // workPlans.js's route already does for ?filter=/?sort=/?goal=.
  { re: /^#\/orchestrator(?:\?.*)?$/, view: orchestratorBoard },
  // The Graph and the Cockpit are one page (this board); the two older addresses open it in their Display.
  { re: /^#\/graph(?:\?.*)?$/, view: orchestratorBoard.redirectGraph },
  { re: /^#\/cockpit(?:\?.*)?$/, view: orchestratorBoard.redirectCockpit },
  // Listed before the session route, whose id pattern would otherwise take 'organisation' for a session.
  { re: /^#\/orchestrator\/organisation(?:\?.*)?$/, view: orgChart },
  // The chart editor (screen 2) and the chart as a file (screen 5), both ?chart=<name>.
  { re: /^#\/orchestrator\/organisation\/edit(?:\?.*)?$/, view: orgChartEditor },
  { re: /^#\/orchestrator\/organisation\/file(?:\?.*)?$/, view: orgChartFile },
  // The Agent sessions table as a page; before the session route too ('sessions' is not a session id).
  { re: /^#\/orchestrator\/sessions(?:\?.*)?$/, view: orchestratorSessions },
  { re: /^#\/orchestrator\/([a-z0-9-]+)$/, view: orchestratorSession },
  // The chromeless pop-out route window.open() targets
  // (orchestratorSession.js's "Open in Kaarne window" button). `bare: true`
  // (the same flag #/connect uses) skips shell()/tabs.js entirely — no
  // sidebar, no content bar, no breadcrumb — but this route is NOT
  // `public`, so route()'s own auth/bootstrap block above still runs: a
  // popup still needs a valid token, it just skips the full shell once it
  // has one.
  { re: /^#\/orchestrator\/([a-z0-9-]+)\/standalone$/, view: orchestratorStandalone, bare: true },
  { re: /^#\/wiki(?:\?.*)?$/, view: wiki },
  // Journal's
  // list page (journals.js, under Knowledge's sidebar) and its one detail
  // view (journalDetail.js), read-only throughout.
  { re: /^#\/journals$/, view: journals },
  { re: /^#\/journals\/([a-z0-9-]+)(?:\?.*)?$/, view: journalDetail },
  // The Inbox. Thread ids are
  // MessageThreadStore.cpp's own generate_id(db, "th_") format ("th_" +
  // lower(hex(randomblob(16)))) — matched with the same permissive
  // [a-zA-Z0-9_-]+ shape this file already uses for other opaque ids
  // (e.g. #/settings/endpoints/:id) rather than hand-coding the "th_"
  // prefix into the route regex itself.
  { re: /^#\/inbox$/, view: inbox },
  { re: /^#\/inbox\/([a-zA-Z0-9_-]+)$/, view: { render: inbox.renderThread } },
  // Settings tiers: Instance (Endpoints/Harnesses) · Workspace (role
  // defaults/agent profiles/session default) · Me (session default/theme),
  // switcher-selected inside settingsIndex itself rather than three
  // separate routes. #/settings/endpoints/:id absorbs — a
  // real detail page with tabs, replacing the old Presets/Pool/Limits
  // modals.
  { re: /^#\/settings$/, view: settingsIndex },
  { re: /^#\/settings\/endpoints\/([a-zA-Z0-9_-]+)$/, view: settingsEndpointDetail },
  // The routing list treats members/workspaces as peer
  // "#/settings/:section" entries — literal reuse of members.js/
  // workspaces.js's own render(container, ctx) (both already
  // router-compatible, no content fork needed), just reachable at a second
  // URL. #/members itself is left working too (not removed) — only the
  // sidebar NAV entry moves (the 'team' group of the former link-list menu).
  { re: /^#\/settings\/members$/, view: members },
  { re: /^#\/settings\/workspaces$/, view: workspaces },
  // A 'Workspace settings' deep link in the workspace nav section,
  // reachable from where the workspace is being used —
  // projects.js links here; a real, bookmarkable URL, not just tab state.
  { re: /^#\/settings\/workspace\/([a-z0-9-]+)$/, view: settingsWorkspace },
  // The component kit web/ui/ + #/kit gallery route — the
  // component-kit review surface: every web/ui/ export, every state, both
  // themes. Direct-URL only (no sidebar entry) — this is the first view to
  // actually populate ctx.actionsSlot (via ui/page.js's pageHeader()), so
  // it's also what finally exercises that slot end to end; every route
  // above it already threads the same slot through unused.
  { re: /^#\/kit$/, view: kit },
  // The content viewer as a page — #/view?src=<kind:target> (ui/viewer.js; the same component as the modal).
  { re: /^#\/view(?:\?.*)?$/, view: viewer },
  // The same viewer with nothing around it, for the window "Open in window" opens. Bare (no shell);
  // not public (the token is still checked). ui/popout.js keeps a window that starts here on this route.
  { re: /^#\/view\/standalone(?:\?.*)?$/, view: { render: viewer.renderStandalone }, bare: true },
  // #/knowledge is its own page (first match wins: above the group route).
  { re: /^#\/knowledge$/, view: knowledgeOverview },
  // #/code likewise.
  { re: /^#\/code$/, view: codeOverview },
  // The documents page of a repository: #/docs?repo=<id>&path=<relative path>&open=<folder>…
  { re: /^#\/docs(?:\?.*)?$/, view: docs },
  // Clicking a sidebar group header itself.
  { re: /^#\/(team)$/, view: groupOverview },
];

// `status` caches the whole /api/status response (fetched
// once, same lazy pattern as `me`) rather than just the version string —
// the bottom bar's row-count stats and the wordmark's version badge share
// this one fetch instead of each hitting the endpoint separately.
// planTrail/planTrailArmed: the plan-detail breadcrumb click-
// stack — SPA state only, deliberately not URL-encoded (workPlanDetail.js
// owns both entirely; see its own file comment).
const state = { me: null, status: null, workspace: null, project: null, openQuestions: null, releaseRedGates: null, inboxUnread: null, planTrail: [], planTrailArmed: false };
const root = document.getElementById('app');
// This app is signed-in-only -- a window without a token sends no request but the sign-in ones (api.js).
requireSignIn();

// The theme is one of the appearance options now (web/ui/appearance.js:
// 'kaarne.theme' is still its key, applyAppearance() below puts it on <html>, the
// Theme button in the top bar opens the menu).

// --- sidebar collapse (same "preference, not a secret" treatment) ----------

const SIDEBAR_KEY = 'kaarne.sidebar';
function applySidebarState() {
  if (readKey(SIDEBAR_KEY) === 'collapsed') document.documentElement.dataset.sidebar = 'collapsed';
  else delete document.documentElement.dataset.sidebar;
}
function toggleSidebar() {
  if (document.documentElement.dataset.sidebar === 'collapsed') {
    delete document.documentElement.dataset.sidebar;
    removeKey(SIDEBAR_KEY);
  } else {
    document.documentElement.dataset.sidebar = 'collapsed';
    writeKey(SIDEBAR_KEY, 'collapsed');
  }
}

// --- sidebar drawer (the responsive pass) -------------
//
// Below 800px (style.css's own @media (max-width: 800px)) the sidebar goes
// fully off-canvas — a separate, TRANSIENT overlay state from the desktop
// collapse preference above (SIDEBAR_KEY): never persisted, and always
// closed on a fresh shell repaint (paintShellFromTabs below), the same
// "tap a link, the drawer gets out of the way" behavior any mobile nav
// drawer is expected to have. Lives on <html> (document.documentElement),
// same tier as data-sidebar/data-theme, so it survives the #app subtree
// being cleared and rebuilt on every navigation.
function openSidebarDrawer() { document.documentElement.dataset.sidebarDrawer = 'open'; }
function closeSidebarDrawer() { delete document.documentElement.dataset.sidebarDrawer; }
function toggleSidebarDrawer() {
  if (document.documentElement.dataset.sidebarDrawer === 'open') closeSidebarDrawer();
  else openSidebarDrawer();
}

// --- sidebar width (draggable) ----------------------------------------------
//
// A CSS custom property on <html>, same reasoning as the collapse toggle:
// one write, every consumer (.sidebar's own width, the bottom bar's left
// offset so it keeps tracking the sidebar without JS coordinating the two)
// reads the same value via var(), no re-render needed mid-drag.

const SIDEBAR_WIDTH_KEY = 'kaarne.sidebar.width';
const SIDEBAR_WIDTH_MIN = 160;
const SIDEBAR_WIDTH_MAX = 420;
const SIDEBAR_WIDTH_DEFAULT = 220;

function applySidebarWidth() {
  const saved = Number(readKey(SIDEBAR_WIDTH_KEY));
  const width = saved >= SIDEBAR_WIDTH_MIN && saved <= SIDEBAR_WIDTH_MAX ? saved : SIDEBAR_WIDTH_DEFAULT;
  document.documentElement.style.setProperty('--sidebar-width', width + 'px');
}

// The width as stored (applySidebarWidth's own reading): the keyboard steps
// start from it. Every change of the width writes it, so it is also the
// current one.
function storedSidebarWidth() {
  const saved = Number(readKey(SIDEBAR_WIDTH_KEY));
  return saved >= SIDEBAR_WIDTH_MIN && saved <= SIDEBAR_WIDTH_MAX ? saved : SIDEBAR_WIDTH_DEFAULT;
}
const SIDEBAR_WIDTH_STEP = 24; // ArrowLeft / ArrowRight on the handle

function bindSidebarResize(handle) {
  let dragging = false;
  let startX = 0;
  let startWidth = SIDEBAR_WIDTH_DEFAULT;

  handle.addEventListener('pointerdown', (e) => {
    if (document.documentElement.dataset.sidebar === 'collapsed') return; // nothing to drag when collapsed
    dragging = true;
    handle.classList.add('is-dragging');
    startX = e.clientX;
    startWidth = parseInt(getComputedStyle(document.documentElement).getPropertyValue('--sidebar-width'), 10) || SIDEBAR_WIDTH_DEFAULT;
    handle.setPointerCapture(e.pointerId);
  });
  handle.addEventListener('pointermove', (e) => {
    if (!dragging) return;
    const next = Math.min(SIDEBAR_WIDTH_MAX, Math.max(SIDEBAR_WIDTH_MIN, startWidth + (e.clientX - startX)));
    document.documentElement.style.setProperty('--sidebar-width', next + 'px');
    handle.setAttribute('aria-valuenow', String(next));
  });
  handle.addEventListener('pointerup', () => {
    if (!dragging) return;
    dragging = false;
    handle.classList.remove('is-dragging');
    const width = parseInt(getComputedStyle(document.documentElement).getPropertyValue('--sidebar-width'), 10);
    writeKey(SIDEBAR_WIDTH_KEY, String(width));
  });
  // The handle is a tab stop — Left/Right resize in 24 px
  // steps within the same limits, stored under the same key.
  handle.addEventListener('keydown', (e) => {
    if (e.key !== 'ArrowLeft' && e.key !== 'ArrowRight') return;
    if (document.documentElement.dataset.sidebar === 'collapsed') return;
    e.preventDefault?.();
    const delta = e.key === 'ArrowRight' ? SIDEBAR_WIDTH_STEP : -SIDEBAR_WIDTH_STEP;
    const next = Math.min(SIDEBAR_WIDTH_MAX, Math.max(SIDEBAR_WIDTH_MIN, storedSidebarWidth() + delta));
    document.documentElement.style.setProperty('--sidebar-width', next + 'px');
    writeKey(SIDEBAR_WIDTH_KEY, String(next));
    handle.setAttribute('aria-valuenow', String(next));
  });
}

// --- workspace/project context ----------------------------
//
// The switcher's "which workspace/project am I in" — derived from the route
// when the route implies one (#/workspaces/:slug, #/repos/:id/browse) and
// persisted otherwise, so it survives navigating to context-free pages
// (#/status, #/search) and page reload. It is a standing preference, same tier
// as theme and sidebar collapse.
//
// What is persisted is ONE scope (ui/scope.js:
// 'all' | 'ws' | 'ws/repoKey' in localStorage kaarne.scope.v2). state.workspace
// and state.project stay the in-memory shape every view reads for now;
// the functions below are thin wrappers between the two. The three
// retired pre-v2 scope keys are no longer read (web/README.md, stored keys).
// The address carries the scope too (?scope=, it wins over storage): route()
// strips it before matching (most routes below do not tolerate a query string
// and would bounce to #/overview), adopts an address scope into the context,
// and after updateContext() completes the address from the final scope with
// history.replaceState (no hashchange, so no re-render). SCOPE_ENV is for the
// writes that must leave the address alone (restore at import, persistContext;
// the address is completed once per route instead).

const SCOPE_ENV = { address: false };

// An address that carries ?scope= wins: it becomes the stored scope and the
// in-memory context (so a pasted link, a Back step or a hand edit moves the
// workspace like any other switch). 'all' changes only the scope, as before.
function adoptAddressScope(rawHash) {
  const fromAddress = scopeFromHash(rawHash);
  if (!fromAddress || sameScope(fromAddress, storedScope())) return;
  readScope(rawHash, SCOPE_ENV);
  commitScopeToContext(fromAddress);
}

// The in-memory context (state.workspace / state.project) follows `scope`; 'all' changes only the scope.
function commitScopeToContext(scope) {
  if (scope.kind === 'all') return;
  const keep = state.project && state.project.wsSlug === scope.ws && state.project.repoKey === scope.repo;
  commitContext(scope.ws, scope.kind !== 'repo' ? null
    : keep ? state.project : { id: null, repoKey: scope.repo, label: scope.repo, wsSlug: scope.ws });
}

// Another window of this origin changed the shared scope slot
// (ui/scopeSync.js). This window follows — the context, the address, a repaint — unless it keeps its own
// ?scope= (scopeOverride: opened on an address that named one, no pick made here since).
let scopeOverride = false;
function followStoredScope(scope) {
  if (currentRouteBare || !getToken()) return; // a pop-out / the login page does not repaint on a pick elsewhere
  if (guardDirty()) return; // A page holding unsaved work is not repainted under it by another window's pick
  if (scope.kind !== 'all' && sameScope(scope, scopeOfState())) return; // already there
  commitScopeToContext(scope);
  try { history.replaceState(null, '', withScopeInHash(location.hash || '#/overview', scope)); } catch { /* address stays */ }
  route();
}

// Complete the address from the stored scope (replaceState only).
function completeAddress() {
  const s = storedScope();
  if (s) storeScope(s);
}

// The scope the in-memory state stands for (null: no workspace picked).
function scopeOfState() {
  if (!state.workspace) return null;
  return (state.project && repoScope(state.workspace, state.project.repoKey)) || workspaceScope(state.workspace);
}

// The hardening layer: the scope in storage / the
// address is never checked against the workspaces that exist, so a workspace deleted (or no longer
// visible) since the scope was stored stayed the scope — empty, with every switch to or from it
// crossing the session bar's empty<->non-empty boundary. Once, on the first authenticated route:
// a scope whose workspace is not in GET /api/workspaces falls back to 'all' (the stale value leaves
// storage, the address is rewritten, one toast says so). A list that cannot be read changes nothing.
// Returns the (possibly rewritten) raw hash.
let bootScopeChecked = false;
async function validateBootScope(rawHash) {
  if (bootScopeChecked) return rawHash;
  bootScopeChecked = true;
  const ws = scopeWorkspace(scopeFromHash(rawHash) ?? storedScope());
  if (!ws) return rawHash;
  let list;
  try { list = await api.get('/api/workspaces'); } catch { return rawHash; }
  if (!Array.isArray(list) || list.some((w) => w?.slug === ws)) return rawHash;
  storeScope(ALL, SCOPE_ENV); // replaces the stale kaarne.scope.v2 value
  state.workspace = null;
  state.project = null;
  const next = withScopeInHash(rawHash, ALL);
  try { history.replaceState(null, '', next); } catch { /* address stays as it is */ }
  try { toast(`Workspace ${ws} no longer exists — showing all`, { variant: 'warning', id: 'stale-scope' }); } catch { /* a notice is a courtesy */ }
  return next;
}

function restoreContext() {
  const s = readScope(typeof location !== 'undefined' ? location.hash : '', SCOPE_ENV);
  state.workspace = scopeWorkspace(s);
  // The scope names the repo by key only; the id and label are filled in by
  // updateContext() on the first route (it may fetch, which boot must not yet).
  state.project = s?.kind === 'repo' ? { id: null, repoKey: s.repo, label: s.repo, wsSlug: s.ws } : null;
}
function persistContext() {
  // 'all' is a standing choice of the menu: picking a workspace page while in it
  // changes the remembered workspace in memory, not the scope (as before).
  if (storedScope()?.kind === 'all') return;
  storeScope(scopeOfState(), SCOPE_ENV);
}

// The one place "which workspace" actually changes, so the
// one place that needs to tell api.js's new TTL cache (every workspace-
// scoped read just went stale at once) and quickChatTenant.js (its own
// currentWorkspace module state, otherwise left silently anchored to
// whichever workspace's chat was open last — see that module's own comment)
// that a real switch happened, not just a re-render of the same workspace.
function onWorkspaceSwitched() {
  clearRequestCache();
  quickChatTenant.resetForWorkspaceSwitch();
}

// Every change of the context goes through here: fires onWorkspaceSwitched once
// when the workspace of the scope really changes, then stores the new scope.
function commitContext(ws, project) {
  const next = (project && repoScope(ws, project.repoKey)) || workspaceScope(ws);
  if (switchesWorkspace(scopeOfState(), next)) onWorkspaceSwitched();
  state.workspace = ws;
  state.project = project;
  persistContext();
}

async function updateContext(hash) {
  // A view (orchestratorBoard's jumpToOwnWorkspace) may have moved
  // state.workspace without going through commitContext: store it now.
  // (A window that keeps its own ?scope= does not push it over another window's pick: scopeOverride.)
  if (!scopeOverride && storedScope()?.kind !== 'all' && !sameScope(scopeOfState(), storedScope())) persistContext();
  if (state.project && state.project.id == null) {
    const repos = await listAllRepos().catch(() => []);
    const repo = repos.find((r) => r.repoKey === state.project.repoKey && r.wsSlug === state.project.wsSlug);
    if (repo && state.project?.id == null) state.project = { id: repo.id, repoKey: repo.repoKey, label: repo.label, wsSlug: repo.wsSlug };
  }
  let m;
  if ((m = hash.match(/^#\/workspaces\/([a-z0-9-]+)/))) {
    if (state.workspace !== m[1] || state.project) commitContext(m[1], null);
    return;
  }
  if ((m = hash.match(/^#\/repos\/(\d+)\/browse/))) {
    const id = Number(m[1]);
    if (state.project?.id !== id) {
      const repos = await listAllRepos().catch(() => []);
      const repo = repos.find((r) => r.id === id);
      if (repo) commitContext(repo.wsSlug, { id: repo.id, repoKey: repo.repoKey, label: repo.label, wsSlug: repo.wsSlug });
    }
    return;
  }
  // Every other route (#/status, #/search, #/atlas, #/members, #/workspaces
  // itself) doesn't imply a workspace/project — leave context as it was.
}

// --- top-bar search scope ----------------------------
//
// The scope-picker button next to the content-bar search input, ruled
// explicitly as a button-opens-menu (a picker is easier to extend later for
// searches, and scales to a 6th scope more gracefully than a
// hardcoded <select>) — NOT a <select>, don't regress to one. Same
// open/close/click-outside/Escape interaction shape as the former switcher
// panel (module-level close ref, fixed position computed from the anchor's
// rect, one doc-level click+keydown listener pair torn down on close) —
// deliberately not reinvented. Persisted the same "preference, not a
// secret" way as THEME_KEY/SIDEBAR_KEY: localStorage, so picking "Work"
// once doesn't reset to "All" on the next top-bar search either.
const SEARCH_SCOPES = [
  { key: 'all', label: 'All' },
  { key: 'symbols', label: 'Symbols' },
  { key: 'memories', label: 'Memories' },
  { key: 'files', label: 'Files' },
  { key: 'work', label: 'Work' },
];
const SEARCH_SCOPE_KEY = 'kaarne.search.scope';

function getSearchScope() {
  const saved = readKey(SEARCH_SCOPE_KEY);
  return SEARCH_SCOPES.some((s) => s.key === saved) ? saved : 'all';
}
function setSearchScope(key) {
  writeKey(SEARCH_SCOPE_KEY, key);
}

let closeScopePicker = null;

function openScopePicker(anchor, currentKey, onPick) {
  closeScopePicker?.(); // safety net; the button already won't call this while one's open

  const panel = el('div', { class: 'scope-picker-panel' },
    el('ul', {}, SEARCH_SCOPES.map((s) => el('li', {},
      el('button', {
        class: 'scope-picker-row' + (s.key === currentKey ? ' active' : ''),
        type: 'button',
        onclick: () => { closePanel(); onPick(s.key); },
      }, s.label, s.key === currentKey ? el('span', { class: 'switcher-check', 'aria-hidden': 'true' }, '✓') : null)))));

  function closePanel() {
    panel.remove();
    document.removeEventListener('click', onDocClick, true);
    document.removeEventListener('keydown', onKeydown);
    closeScopePicker = null;
  }
  closeScopePicker = closePanel;
  function onDocClick(ev) { if (!panel.contains(ev.target) && !anchor.contains(ev.target)) closePanel(); }
  function onKeydown(ev) { if (ev.key === 'Escape') closePanel(); }

  const rect = anchor.getBoundingClientRect();
  const PANEL_WIDTH = 160;
  panel.style.top = `${rect.bottom + 6}px`;
  panel.style.left = `${Math.min(rect.left, window.innerWidth - PANEL_WIDTH - 16)}px`;
  document.body.append(panel);
  document.addEventListener('click', onDocClick, true);
  document.addEventListener('keydown', onKeydown);
}

// --- content bar ----------------------
//
// Fixed, content-column-scoped — distinct from the sidebar, and now the
// sole home for everything that isn't
// pure navigation (search, theme, the mock
// pill and sign-in state had briefly landed in a sidebar footer — the
// sidebar is nav-only, "the other things" belong here, with search).
// Breadcrumb and page-actions are per-view data, so shell() doesn't know
// their content: route() creates the two slot nodes before calling the
// view's render(), a view that cares populates them via
// replace(ctx.crumbSlot, ...) the same way it already mutates any other
// node, and a view that doesn't (most, for now — browse.js is this phase's
// one proof of use) just leaves them empty, which the CSS collapses rather
// than showing a dead gap.

function contentBar(crumbSlot, actionsSlot) {
  let scope = getSearchScope();
  const scopeLabel = el('span', {}, SEARCH_SCOPES.find((s) => s.key === scope).label);
  const scopeBtn = el('button', {
    class: 'btn btn-small content-bar-scope-btn', type: 'button',
    title: 'Search scope', 'aria-label': `Search scope: ${SEARCH_SCOPES.find((s) => s.key === scope).label}`,
  }, scopeLabel, el('span', { 'aria-hidden': 'true' }, '▾'));
  scopeBtn.addEventListener('click', (ev) => {
    ev.stopPropagation();
    if (closeScopePicker) { closeScopePicker(); return; }
    openScopePicker(scopeBtn, scope, (key) => {
      scope = key;
      setSearchScope(key);
      const label = SEARCH_SCOPES.find((s) => s.key === key).label;
      scopeLabel.textContent = label;
      scopeBtn.setAttribute('aria-label', `Search scope: ${label}`);
    });
  });
  // data-shortcut-search: the '/' shortcut's fallback target (ui/shortcuts.js).
  const searchInput = el('input', { type: 'search', placeholder: 'Search…', 'aria-label': 'Search query', 'data-shortcut-search': '' });
  const form = el('form', { class: 'content-bar-search' }, scopeBtn, searchInput);
  // With a rail on screen a submit opens the rail's
  // Search section (the page you are on keeps running); Shift+Enter, a narrow
  // viewport (no rail) and bare routes navigate to #/search as before.
  let shiftSubmit = false;
  searchInput.addEventListener('keydown', (ev) => { if (ev.key === 'Enter') shiftSubmit = ev.shiftKey; });
  form.addEventListener('submit', (ev) => {
    ev.preventDefault();
    const q = searchInput.value.trim();
    const shift = shiftSubmit;
    shiftSubmit = false;
    const where = searchTenant.searchDestination({
      query: q, shift, bare: currentRouteBare, viewportWidth: window.innerWidth, railReady: searchTenant.isReady(),
    });
    if (where === 'rail') { searchTenant.openSearch(q, scope); return; }
    navigate(searchTenant.fullResultsHash(q, scope));
  });
  // The Theme button opens the Appearance menu (web/ui/appearance.js);
  // the data attribute finds this button again after a repaint of the shell.
  const themeBtn = el('button', {
    class: 'btn btn-small', type: 'button', title: 'Appearance',
    'aria-haspopup': 'dialog', 'aria-expanded': isAppearanceMenuOpen() ? 'true' : 'false',
    [APPEARANCE_BUTTON_ATTR]: '',
  }, 'Theme', el('span', { 'aria-hidden': 'true' }, '▾'));
  themeBtn.addEventListener('click', (ev) => {
    ev.stopPropagation();
    if (isAppearanceMenuOpen()) { closeAppearanceMenu(); return; }
    openAppearanceMenu(themeBtn);
  });
  const account = el('div', { class: 'content-bar-account' },
    MOCK ? el('span', { class: 'mock-pill', title: 'Serving ./mock/*.json — no server is connected. Mutations are simulated in memory and lost on refresh.' }, 'Mock data') : null,
    themeBtn,
    state.me ? el('span', { class: 'user-chip' }, 'signed in as ', el('span', { class: 'mono' }, state.me.slug)) : null,
    state.me ? el('button', {
      class: 'btn btn-small', type: 'button',
      onclick: () => { clearToken(); state.me = null; navigate('#/connect'); },
    }, 'Sign out') : null);
  // The whole cluster (breadcrumb, search, actions,
  // account) now hugs the right edge as one group (.content-bar's own
  // justify-content: flex-end — no spacer element needed), with a divider
  // separating "about this page" (breadcrumb/search/actions) from "about
  // this session" (the account cluster). The breadcrumb slot keeps its
  // reserved width even when a view leaves it empty (CSS drops the old
  // :empty collapse for this one slot specifically) so search/actions don't
  // visibly jump left the moment a view without a breadcrumb loads.
  const divider = el('span', { class: 'content-bar-divider', 'aria-hidden': 'true' });
  // The "N jobs" chip sits beside the page's own actions, not in the account cluster: it gives way (to nothing) before the trail does.
  return el('div', { class: 'content-bar' }, crumbSlot, form, actionsSlot, state.me ? jobsChip.node() : null, divider, account);
}

// --- shell -----------------------------------------------------------------

function navigate(hash) { location.hash = hash; }
// Another commit with the same web fingerprint only refreshes the footer's build label.
versionNotice.onCommit((answer) => { if (state.status?.version) { state.status.version = mergeBuild(state.status.version, answer); orchestratorBar.node(state, navigate); } });

// The ONE leave guard. A live view holding unsaved work registers
// ctx.guardLeave({ isDirty, ask }) and calls the function it returns when it is left (its teardown). While isDirty() is
// true every way out asks ask() first — the view's own confirm, a Promise<boolean>, true = leave: a hash change (a link,
// the breadcrumb, a side-menu row, Back / Forward), a scope pick that repaints without one (whenMayLeave), and a reload or
// tab close (beforeunload: the browser's own prompt, it shows no page text). A hash change has already happened when it is
// heard, so the address is put back first, by traversal — never by a new entry: delta = the entry's index now minus the
// guarded entry's (the Navigation API), history.go(-delta); a link's entry stays as the forward one, Back's entry is not
// lost. The hash change that brings the address back is not routed: the view and its draft stay as they are. "Leave"
// repeats the same move (history.go(delta)) and lets it through. A browser without the Navigation API gets the address
// rewritten in place instead (replaceState). No guard, or a clean one: route() runs exactly as before.
let leaveGuard = null;  // { owner (the route's seq), raw (location.hash), index, isDirty, ask }
let leaveAsking = false; // a question is open: another way out meanwhile is only put back
let leavePass = null;   // the address a "Leave" is on its way to: routed once
let leaveBack = null;   // { raw, done } — the address a put-back is on its way to: not routed

function navIndex() {
  try { const i = globalThis.navigation?.currentEntry?.index; return Number.isInteger(i) && i >= 0 ? i : null; } catch { return null; }
}
function guardDirty() { try { return Boolean(leaveGuard?.isDirty()); } catch { return false; } }
function onBeforeUnload(ev) {
  if (!guardDirty()) return;
  ev.preventDefault();
  ev.returnValue = ''; // engines that ignore preventDefault() prompt on a set returnValue
}
function registerLeaveGuard(owner, { isDirty, ask }) {
  if (typeof isDirty !== 'function' || typeof ask !== 'function') throw new TypeError('guardLeave needs isDirty and ask');
  if (owner !== renderSeq) return () => {}; // a render another route has overtaken guards nothing
  if (!leaveGuard) window.addEventListener('beforeunload', onBeforeUnload);
  const g = { owner, raw: location.hash, index: navIndex(), isDirty, ask };
  leaveGuard = g;
  return () => { if (leaveGuard === g) dropLeaveGuard(); };
}
function dropLeaveGuard() {
  leaveGuard = null;
  leavePass = null;
  leaveBack?.done();
  leaveBack = null;
  window.removeEventListener('beforeunload', onBeforeUnload);
}
// Ask the guard, once at a time; true = go on. Clean (or no guard) answers true at once, without a question.
async function askLeave() {
  const g = leaveGuard;
  if (!g || !guardDirty()) return true;
  if (leaveAsking) return false;
  leaveAsking = true;
  try { return (await g.ask()) === true && leaveGuard === g; } catch { return false; } finally { leaveAsking = false; }
}
// fn runs at once when nothing is held (the path every view without a guard takes), else after "Leave".
function whenMayLeave(fn) {
  if (!guardDirty()) { fn(); return; }
  askLeave().then((yes) => { if (yes) fn(); });
}

function onHashChange() {
  const g = leaveGuard;
  const raw = location.hash;
  if (g && leaveBack && raw === leaveBack.raw) { leaveBack.done(); leaveBack = null; return; } // put back: still painted
  if (g && raw === g.raw && guardDirty()) return; // back on the guarded entry: the page there is the one painted, draft and all
  if (!g || raw === leavePass || !guardDirty()) { leavePass = null; route(); return; }
  const now = navIndex();
  const delta = now != null && g.index != null ? now - g.index : 0;
  let back = Promise.resolve();
  if (delta !== 0) {
    back = new Promise((done) => { leaveBack = { raw: g.raw, done }; setTimeout(done, 1000); });
    history.go(-delta);
  } else {
    try { history.replaceState(history.state, '', g.raw); } catch { /* no history: the address stays */ }
  }
  if (leaveAsking) return; // the open question covers this way out too
  askLeave().then(async (yes) => {
    if (!yes) return;
    await back;
    if (delta !== 0) { leavePass = raw; history.go(delta); return; }
    try { history.replaceState(history.state, '', raw); } catch { /* the route below still goes */ }
    route();
  });
}

// The scope the menu's tree and picker show and set (ui/scope.js shapes):
// the stored scope (where 'all' lives), else the one the in-memory context stands for.
function getScope() { return storedScope() ?? scopeOfState(); }

// A pick in the tree or the picker. 'all' is stored and the page repainted, so the chip follows;
// any other scope goes into the address (route() adopts it: storage, state.workspace/project and
// the workspace-switch bookkeeping) and the page stays where it is — except a page that is itself
// one workspace or repo (#/workspaces/:slug, #/repos/:id/browse), which updateContext() would pull
// back to its own: the pick moves the page. hint.repoId is the picked repo's id, when it has one.
function setScope(next, hint = {}) {
  scopeOverride = false; // a pick made in THIS window: from now on it follows the others again
  const raw = stripScope(location.hash || '#/overview');
  if (next.kind === 'all') { whenMayLeave(() => { storeScope(ALL); route(); }); return; } // A repaint without a hash change
  if (/^#\/(workspaces\/[a-z0-9-]+|repos\/\d+\/browse)/.test(raw)) {
    navigate(next.kind === 'repo' && hint.repoId != null ? `#/repos/${hint.repoId}/browse` : `#/workspaces/${next.ws}`);
    return;
  }
  navigate(withScopeInHash(raw, next));
}

let unbindSidebarEdge = null;

function sideMenuCtx(hash) {
  return {
    state, hash, navigate,
    loadWorkspaces: () => api.get('/api/workspaces').catch(() => null),
    loadRepos: (slug) => api.get(`/api/workspaces/${slug}/repos`).catch(() => null),
    subscribeRows: (fn) => sessionStore.subscribe(fn),
    getScope, setScope,
    openScopePicker: openScopePickerAt,
  };
}

// No full-width top bar. The wordmark (+ version
// badge) lives at the top of the sidebar; everything else (mock pill,
// theme, user chip, sign out, search) lives in the content bar (a sidebar
// footer was the wrong home, the sidebar is
// navigation only). Nothing reserves a header band above either the
// sidebar or the content bar — both dock to the true viewport top.
function shell(viewNode, crumbSlot, actionsSlot) {
  const hash = stripScope(location.hash || '#/overview');
  // A tab stop (role separator, arrow keys), shown near the
  // pointer by ui/edgeHandle.js; the drag and key code stay in bindSidebarResize.
  const resizeHandle = el('div', {
    class: 'sidebar-resize-handle edge-handle', title: 'Drag to resize', tabindex: '0',
    role: 'separator', 'aria-orientation': 'vertical', 'aria-label': 'Resize menu',
    'aria-valuemin': String(SIDEBAR_WIDTH_MIN), 'aria-valuemax': String(SIDEBAR_WIDTH_MAX), 'aria-valuenow': String(storedSidebarWidth()),
  });
  bindSidebarResize(resizeHandle);
  unbindSidebarEdge?.();
  unbindSidebarEdge = bindEdgeHandle(resizeHandle, { axis: 'x' });

  // The ≤800px drawer's own opener/scrim. Both are no-ops
  // (display: none) above that width (style.css); rebuilt fresh on every
  // shell() repaint same as everything else here, since the drawer itself
  // is always closed by the time a repaint happens (see
  // paintShellFromTabs's own closeSidebarDrawer() call).
  const drawerToggle = el('button', {
    class: 'sidebar-drawer-toggle', type: 'button',
    'aria-label': 'Open navigation menu', title: 'Menu',
    onclick: (ev) => { ev.stopPropagation(); toggleSidebarDrawer(); },
    // Plain glyph, not icon() — dom.js's ICON_PATHS has no hamburger entry
    // and adding one is out of this task's file scope (app.js/index.html/
    // style.css only, per the task's own relates_to links).
  }, '☰');
  const drawerBackdrop = el('div', {
    class: 'sidebar-drawer-backdrop', 'aria-hidden': 'true',
    onclick: closeSidebarDrawer,
  });

  // Skip link (WCAG 2.4.1): the very first element in the shell, so the first Tab
  // lands on it; visible only while focused (.skip-link in style.css). It focuses
  // <main> directly instead of following its href — the hash belongs to the
  // router, and "#main-content" would be a navigation to an unknown route.
  const mainEl = el('main', { class: 'shell-main', id: 'main-content', tabindex: '-1' },
    contentBar(crumbSlot, actionsSlot),
    // hidden while the daemon is healthy; the
    // same persistent element on every repaint, fed by the ONE health feed.
    healthBanner.node(),
    versionNotice.node(), // hidden until /api/version answers another web fingerprint
    viewNode,
    // The Orchestrator's compact bottom bar.
    // It is also where the old status strip's content lives
    // now (the instance figures and the Terminal stub are in its line);
    // node() hands back the same persistent element on every repaint.
    // Fixed-positioned in its own CSS, so its DOM position here only has
    // to be "a child of shell-main", like contentBar.
    orchestratorBar.node(state, navigate));
  const skipLink = el('a', {
    class: 'skip-link', href: '#main-content',
    onclick: (ev) => { ev.preventDefault(); mainEl.focus(); },
  }, 'Skip to main content');

  return [
    skipLink,
    drawerBackdrop,
    el('div', { class: 'shell-body' },
      el('aside', {
        class: 'sidebar',
        // A drawer nav's own expected behavior: tapping any link inside it
        // closes it immediately rather than leaving the overlay visible
        // while the new route's own (possibly async) render catches up.
        onclick: (ev) => { if (ev.target.closest('a')) closeSidebarDrawer(); },
      },
        el('div', { class: 'sidebar-top' },
          el('a', { class: 'wordmark', href: '#/overview' },
            el('span', { class: 'wordmark-text' }, 'kaarne'),
            versionName(state.status?.version) ? el('span', { class: 'version-badge' }, versionName(state.status.version)) : null),
          el('button', { class: 'sidebar-collapse-toggle', type: 'button', title: 'Collapse sidebar', 'aria-label': 'Collapse sidebar', onclick: toggleSidebar }, '«')),
        // The card menu is the only menu; the flat link list (Menu: Classic) is retired.
        sideMenu.sideMenu(sideMenuCtx(hash)).element,
        resizeHandle),
      mainEl,
      // The quick-chat right rail.
      // A THIRD .shell-body flex child now, mirroring the
      // sidebar's own left-side pattern exactly, so it SQUASHES shell-main
      // (flex:1 1 auto, already shrinks for anything else in the row)
      // instead of floating over it — position:fixed (this file's own
      // former note) was wrong for that reason as much as the CSP one
      // quickChatTenant.js's header now documents; both are fixed
      // together. quickChatTenant.node() always returns the SAME node
      // reference (module-scope singleton, never recreated) — appending
      // an already-connected node here just MOVES it into this repaint's
      // fresh .shell-body, the same reparent-not-recreate semantics any
      // el().append() already relies on elsewhere, so the rail's own live
      // composer state survives every shell() repaint untouched. Excluded
      // from bare routes the same way orchestratorBar.node() already is,
      // by shell() itself never running for those (route()'s
      // currentRouteBare branch).
      quickChatTenant.node()),
    drawerToggle,
  ];
}

// --- open-question badge -------------------------------------------
//
// The count is a LIVE feed (questionsStore.js): the store reads the open
// questions every 30 s while the page is visible, plus once per navigation (route() calls
// refreshOpenQuestions(), which refreshes the store without awaiting it), and hands each
// answer to onQuestionsFeed, which patches the live sidebar node in place. The next
// shell() render also reads it from state, so there's no flash-of-zero between
// navigations. The Releases badge (red stage gates, below) rides the same tick: one goals
// read per answer, no timer of its own.

let unsubscribeQuestions = null;

function paintQuestionBadge() {
  const n = state.openQuestions ?? 0;
  sideMenu.paintMenuBadge('work', n);
  const header = document.querySelector('.sidebar-group-header[href="#/work"]');
  if (!header) return;
  let badgeNode = header.querySelector('.sidebar-qbadge');
  if (n > 0) {
    if (!badgeNode) {
      badgeNode = el('span', { class: 'sidebar-qbadge' });
      header.append(badgeNode);
    }
    badgeNode.textContent = String(n);
    badgeNode.title = `${n} open question${n === 1 ? '' : 's'} awaiting ruling`;
  } else if (badgeNode) {
    badgeNode.remove();
  }
}

function onQuestionsFeed(snap) {
  if (!snap.loaded) return;
  state.openQuestions = snap.count;
  paintQuestionBadge();
  refreshReleaseGates();
}

// The first call subscribes (which reads at once); every later call is the per-navigation refresh.
function refreshOpenQuestions() {
  if (!unsubscribeQuestions) unsubscribeQuestions = questionsStore.subscribe(onQuestionsFeed);
  else questionsStore.refresh();
}

// --- release stage-gate badge ----------------------
//
// The Releases entry wears the number of red stage gates on the open release(s): a stage that
// is open and whose gate (computed rows, manual ticks, review) is not all green. Refreshed per
// navigation and on every open-question answer (the 30 s feed above), never on a timer of its own.

let releaseGatesFetchSeq = 0;

async function refreshReleaseGates() {
  const seq = ++releaseGatesFetchSeq;
  const rows = await api.get('/api/work/goals').catch(() => null);
  if (rows == null || seq !== releaseGatesFetchSeq) return;
  state.releaseRedGates = rows.filter((g) => g.lifecycle === 'open').reduce((n, g) => n + workReleases.redStageGates(g), 0);
  sideMenu.paintMenuBadge('releases', state.releaseRedGates);
}

// --- inbox unread badge -------------------
//
// The unread total is a CONSUMER of the one inbox feed
// (inboxStore.js): GET /api/inbox?user=<slug> is read by that module's single
// loop (every 11 s while the page is visible), the rail's Inbox tenant
// subscribes to it, sums each thread's own unreadCount (inbox.js totalUnread)
// and reports the total through init()'s unreadChanged hook (boot, below),
// which paints this badge. A navigation no longer asks for the threads again
// (route() used to call inboxTenant.poll(), a second copy of the same read);
// the one extra read is the first one, the moment /api/me has told route()
// whose inbox it is. After that the badge is at most one interval old, and a
// reply / read / resolve in a thread view refreshes the feed at once. (The open-question badge above
// still refreshes per navigation — a different feed.)

function paintInboxBadge() {
  const n = state.inboxUnread ?? 0;
  sideMenu.paintMenuBadge('inbox', n);
  const header = document.querySelector('.sidebar-group-header[href="#/inbox"]');
  if (!header) return;
  let badgeNode = header.querySelector('.sidebar-qbadge');
  if (n > 0) {
    if (!badgeNode) {
      badgeNode = el('span', { class: 'sidebar-qbadge' });
      header.append(badgeNode);
    }
    badgeNode.textContent = String(n);
    badgeNode.title = `${n} unread message${n === 1 ? '' : 's'}`;
  } else if (badgeNode) {
    badgeNode.remove();
  }
}

// --- tab strip -------------------------------------
//
// tabs.js owns the tab records/mount-and-show/hide mechanism generically;
// this app wires it in by supplying (a) how to repaint the shell from
// tabs.js's current state, (b) how to derive a tab's title from what a
// view already put in its crumbSlot, and (c) how to resolve+mount a hash
// into a brand new pinned tab. See tabs.js's own top comment for the full
// model (live tab vs. pinned tabs, why a pinned tab's own links still drive
// the live tab, teardown).

// null when the view didn't render a breadcrumb (several don't) — callers
// that already have a better caller-supplied title (openTab's own `title`
// argument, usually the link text the user actually clicked) must NOT
// clobber it with the generic hash-derived guess in that case.
function breadcrumbTitle(crumbSlot) {
  return crumbSlot.querySelector('.crumb-current')?.textContent?.trim() || null;
}

function hashTitleFallback(hash) {
  const seg = hash.replace(/^#\//, '').split(/[/?]/)[0];
  return seg ? seg.charAt(0).toUpperCase() + seg.slice(1) : 'Overview';
}

function tabTitleFor(hash, crumbSlot) {
  return breadcrumbTitle(crumbSlot) ?? hashTitleFallback(hash);
}

// Bug (the pop-out window going blank): a bare
// route (standalone popup, connect) renders its view node directly into
// root with NO shell — but the orchbar's poll calls paintShellFromTabs()
// in EVERY window, popup included, and that unconditionally rebuilt the
// full sidebar/chrome shell around tabs.render()'s live-tab node, which a
// bare route never populates (route()'s bare branch skips paintLive).
// Result: full Kaarne chrome wrapped around an empty main pane, clobbering
// the popup's actual session view. Bare routes must never be repainted by
// the shell path at all.
let currentRouteBare = false;

let painting = false;
let repaintQueued = false;

function paintShellFromTabs() {
  if (currentRouteBare) return;
  // Every call here is a real navigation/tab-strip change
  // (this function's own comment below), which is exactly when a mobile
  // drawer nav is expected to get out of the way; see openSidebarDrawer's
  // own comment for why this can't just live on the #app subtree itself.
  closeSidebarDrawer();
  // Focus loss and the transcript pane's scroll reset both traced back to
  // the SAME root cause: orchestratorBar.js's old 15s poll called this function
  // unconditionally on every change, which clear(root)s and rebuilds the
  // ENTIRE shell — detaching the focused element and putting every
  // .transcript-card through a real disconnect+reconnect (resetting
  // scrollTop) even though nothing the user was looking at had actually
  // changed shape. The hand-rescued focus/selection/scrollTop restore code
  // that used to live here (since removed) was a
  // symptom fix for that self-inflicted repaint storm.
  //
  // It was fixed upstream instead: orchestratorBar.js and
  // views/orchestratorBoard.js now both subscribe to the shared
  // sessionStore.js and patch their own already-mounted row/section DOM in
  // place (dom.js's reconcileChildren) on a data-only poll tick — neither
  // calls this function anymore for that case (grep the repo: every
  // remaining repaint()/paintShellFromTabs call is a real user action —
  // tab open/close/switch, the bar's own collapse/view-mode toggle — never
  // a timer). A full shell rebuild here is back to meaning "an actual
  // navigation or tab-strip change just happened," the case it's always
  // been fine to just... repaint for.
  //
  // shell() calls into the session
  // bar (orchestratorBar.node()), which used to ask for a repaint of its own on a
  // scope change that crossed empty <-> non-empty sessions — this function nested
  // inside itself, after the outer call had already cleared #app, and both
  // appended a shell (two shell-bodies, a hollow duplicate). Two layers: the bar
  // no longer requests a repaint from inside node(); and this function is
  // non-re-entrant — a nested request is queued and run once after the paint —
  // and builds the new shell BEFORE it clears #app, so a stray nested call could
  // never leave two sets.
  if (painting) { repaintQueued = true; return; }
  painting = true;
  try {
    const main = tabs.render();
    const nodes = shell(main.node, main.crumbSlot, main.actionsSlot);
    clear(root);
    root.append(...nodes);
    // Only set on an actual tab switch (tabs.render()'s own comment) — a
    // same-tab repaint leaves the browser's own scroll position alone.
    if (main.scrollTo != null) window.scrollTo(0, main.scrollTo);
  } finally {
    painting = false;
  }
  if (repaintQueued) { repaintQueued = false; paintShellFromTabs(); return; }
  observeBottomChrome();
  observeRailChrome();
  observeContentBarChrome();
}

// --- bottom-chrome clearance --------------------------------
//
// The stats strip (.bottom-bar) is gone — its content lives in the
// bar's line — so --statsbar-clearance measures 0 px, and the bar's own
// height (its padding included: the gap above it with the background hidden)
// is the whole clearance. The bar is observed by its BORDER box: a change of
// the appearance menu's Spacing or Rail background changes only the bar's
// padding, which a content-box observer never reports; a button press (the
// cards shown or hidden) changes its content and is reported either way.
//
// .bottom-bar (the pre-existing stats/version strip) and .orchbar (the new
// session bar, docked just above it) are both `position: fixed`, so nothing
// in normal flow reserves room for them — shell-main's own bottom padding
// has to. Rather than hand-compute that from collapsed-state + a height
// constant (every future preset/drag value would need its own case here
// too), it's measured directly off whatever actually rendered, the same
// "one CSS var, every consumer reads it" shape as --sidebar-width. A
// ResizeObserver (not just a call after paintShellFromTabs) is what catches
// the orchbar's OWN resize-drag, which intentionally mutates its height via
// a CSS var without ever going through a repaint (see orchestratorBar.js's
// bindResize) — paintShellFromTabs alone would miss every mid-drag frame.
const bottomChromeObserver = new ResizeObserver(applyBottomChromeClearance);

function applyBottomChromeClearance() {
  const stats = document.querySelector('.bottom-bar');
  const bar = document.querySelector('.orchbar');
  const statsHeight = stats?.offsetHeight ?? 0;
  const total = statsHeight + (bar?.offsetHeight ?? 0);
  document.documentElement.style.setProperty('--statsbar-clearance', statsHeight + 'px');
  document.documentElement.style.setProperty('--bottomchrome-clearance', total + 'px');
}

// .content-bar/.bottom-bar/.orchbar are all
// `position: fixed; right: 0` — written before the right rail existed, so
// none of them knew to leave room for it; the rail rendered UNDER the
// content-bar's own fixed strip the instant it was expanded. Same
// ResizeObserver-measures-the-real-thing shape as --bottomchrome-clearance
// above, not a hand-computed collapsed/expanded case (the rail's own
// collapse toggle AND its drag-resize both already mutate its rendered
// width without going through a repaint, exactly the class of change a
// polled/computed value would miss mid-drag).
const railChromeObserver = new ResizeObserver(applyRailWidthClearance);

function applyRailWidthClearance() {
  const rail = document.querySelector('.quick-chat-rail-container');
  document.documentElement.style.setProperty('--rail-width', (rail?.offsetWidth ?? 0) + 'px');
}

function observeRailChrome() {
  railChromeObserver.disconnect();
  const rail = document.querySelector('.quick-chat-rail-container');
  if (rail) railChromeObserver.observe(rail);
  applyRailWidthClearance();
}

function observeBottomChrome() {
  bottomChromeObserver.disconnect();
  const stats = document.querySelector('.bottom-bar');
  const bar = document.querySelector('.orchbar');
  if (stats) bottomChromeObserver.observe(stats);
  if (bar) bottomChromeObserver.observe(bar, { box: 'border-box' });
  applyBottomChromeClearance();
}

// Below 800px, style.css lets .content-bar wrap onto a
// second (or third) line rather than clip/overflow (it packs breadcrumb +
// search + actions + account into one row, more than a 390px-wide strip can
// hold on one line). Wrapping grows its real rendered height past the
// desktop one-line constant .shell-main's top padding otherwise assumes —
// same "measure the real thing" shape as --bottomchrome-clearance/
// --rail-width above, consumed only by that width's own media query
// (style.css), but always kept current here regardless of width, same as
// those two.
const contentBarObserver = new ResizeObserver(applyContentBarClearance);

function applyContentBarClearance() {
  const bar = document.querySelector('.content-bar');
  document.documentElement.style.setProperty('--contentbar-clearance', (bar?.offsetHeight ?? 0) + 'px');
  // Where the bar's lower edge really is (its top is 0, the chrome gap or 8px by mode), so the
  // notice stack (style.css .ui-toast-region) starts just below it at every width.
  document.documentElement.style.setProperty('--contentbar-bottom', (bar ? Math.round(bar.getBoundingClientRect().bottom) : 0) + 'px');
}

function observeContentBarChrome() {
  contentBarObserver.disconnect();
  const bar = document.querySelector('.content-bar');
  if (bar) contentBarObserver.observe(bar);
  applyContentBarClearance();
}

function paintLive(hash, node, crumbSlot, actionsSlot) {
  tabs.setLive(hash, tabTitleFor(hash, crumbSlot), node, crumbSlot, actionsSlot);
  paintShellFromTabs();
}

// The open-in-tab affordance: exposed on every ctx as ctx.openTab(hash,
// title), and hooked into the router generically via the ctrl/cmd-click and
// middle-click listeners near the bottom of this file — no per-view change
// needed for THAT path. A view can also call it directly for an explicit
// "Open in tab" button (workPlans.js and journals.js do, as this task's
// proof case); any other view wants the identical one-line
// `ctx.openTab(href, label)` call, nothing more.
function openInTab(hash, title, scope = getScope()) {
  // The tab is opened under its OWN address — the link's ?scope=, else the
  // scope of the page it was opened from (the live scope, or the pinned tab the click happened in).
  const full = pinHash(hash, scope);
  const match = routes.find((r) => r.re.test(stripScope(full)));
  if (!match || match.bare) { navigate(hash); return; } // nothing to tab (e.g. #/connect) — just navigate
  tabs.openTab(full, title, (node, slots, retitle) => mountPinned(full, node, slots, retitle));
}

// A notification's target opens as its own dashboard tab (the previous view stays as
// its own tab). Already open in a tab: openInTab()/tabs.openTab() focus that tab; the target being what the
// live tab shows right now focuses the live tab. `scope` is the scope of the page the click happened in.
function openNotificationTab(hash, title, scope = getScope()) {
  const full = pinHash(hash, scope);
  const live = tabs.liveHash();
  openNotification(full, title, {
    liveAddress: live ? pinHash(live, getScope()) : null,
    showLive: tabs.showLive,
    openTab: (h, t) => openInTab(h, t, scope),
  });
}
setNotifyOpener((hash, title, ev) => openNotificationTab(hash, title, ev?.target ? tabClickScope(ev) : getScope()));
// The viewer's "Open in tab" is openInTab; ctx.openViewer(ref, { set, index }) is on every ctx like ctx.openTab.
viewer.setViewerTabOpener(openInTab);

// The page header's scope chip calls ctx.openScopePicker(chip), and so do
// the Workspaces card's compact button and the collapsed menu's tile (through sideMenuCtx); Ctrl+K
// opens it from anywhere, under the first visible header chip (the one that carries data-scope-kind).
// One picker (ui/scopePicker.js), one at a time.
function openScopePickerAt(anchor) {
  return sideMenu.openScopePicker(sideMenuCtx(stripScope(location.hash || '#/overview')), anchor);
}
function openScopePickerFromChip(anchor, _ev) { openScopePickerAt(anchor); }
function openScopePickerFromShortcut() {
  const visible = (sel) => [...document.querySelectorAll(sel)].find((n) => n.offsetParent !== null) ?? null;
  openScopePickerAt(visible('button[data-scope-kind]') ?? visible('.side-menu .ws-scopebtn') ?? visible('.side-strip-scope'));
}
bindWorkspaceScopeShortcut(() => { if (!currentRouteBare && getToken()) openScopePickerFromShortcut(); });

// A pinned tab's own render — deliberately NOT the full route() pipeline: by the time a tab can be opened
// the app is already authenticated (the affordance only exists on screens behind the login gate), so the
// me/status/context bootstrapping route() does for the live tab is skipped here. Everything that makes the
// tab its own — hash, scope, navigation, the kit's view of "the address" — is pinnedTab.js; this only
// supplies what needs app.js (the route table, the shell's pieces).
//
// ctx.navigate / links / ctx.setScope inside a pinned tab re-route THAT tab (location.hash
// and the live tab are not touched); ctx.refresh re-runs just this tab's own mount, in place.
const mountPinned = createPinnedMounter({
  routes,
  state,
  ctxExtras: { openViewer: viewer.openViewer },
  openTab: openInTab,
  leave: (hash) => navigate(hash),
  openScopePickerFor: (route, anchor) => sideMenu.openScopePicker({
    ...sideMenuCtx(stripScope(route.hash)),
    state: { ...state, workspace: scopeWorkspace(route.scope) ?? state.workspace },
    getScope: () => route.scope,
    setScope: (next) => route.setScope(next),
    navigate: (h) => route.navigate(h),
  }, anchor),
  renderError: (e) => notice('critical', e instanceof ApiError ? `${e.status}: ${e.message}` : friendlyMessage(e)),
  titleFor: (hash, crumbSlot) => tabTitleFor(hash, crumbSlot),
  crumbTitle: breadcrumbTitle,
});

// --- router ----------------------------------------------------------------

let renderSeq = 0;

// The router-contract fix: mountTab (tabs.js's
// per-pinned-tab mount, above) has always captured a view's returned
// teardown and called it when that tab closes; route() — which renders the
// LIVE tab (tabs[0], the one tabs.js's own closeTab() explicitly skips: "i
// <= 0 return") — never did the equivalent, so a live view with something
// to clean up (a store subscription, an SSE connection) had no way to ever
// stop it: navigating away just abandoned it running forever. This is
// exactly that missing half, following mountTab's own contract precisely
// (render() returns a teardown function or undefined; the caller decides
// when to invoke it) rather than inventing a second shape.
let liveTeardown = null;

// The hash the live tab currently shows. route() for that SAME hash is a refresh (ctx.refresh after
// an action, a scope repaint): it keeps the page the user is looking at until the new one is ready, and puts the
// page scroll back afterwards — the 'Loading…' swap used to collapse the page and send it to the top.
let paintedLiveHash = null;

// Runs whenever the live view's node is actually about to be swapped for a
// new one — both the loading-placeholder swap below (150ms in, if a fetch
// is slow) and the final real-content swap call this, since either one is
// a genuine "the previous live view's node is leaving the visible tree"
// moment. Tears down whatever the PREVIOUS live view left behind, then
// performs the swap; the NEW view's own teardown (once render() resolves)
// is assigned by the caller afterward — still unknown at the loading-
// placeholder point, since render() hasn't finished yet.
function swapLiveView(hash, node, crumbSlot, actionsSlot, bare) {
  if (liveTeardown) {
    const t = liveTeardown;
    liveTeardown = null;
    t();
  }
  if (bare) { clear(root); root.append(node); }
  else paintLive(hash, node, crumbSlot, actionsSlot);
}

// Decided on this document's first route — a window opened on the standalone
// route (or named kaarne-orchestrator-<id> by window.open) is a pop-out for as long as it lives (ui/popout.js).
let popoutWindow = null;

// /api/me failed for a reason that is not "your token is invalid": say so, keep the token, offer a retry.
function paintMeFailure(e) {
  clear(root);
  root.append(el('div', { class: 'card' },
    notice('critical', e instanceof ApiError ? `${e.status}: ${e.message}` : friendlyMessage(e)),
    el('p', { class: 'muted' }, 'You are still signed in; the server could not be reached or had an error.'),
    el('button', { class: 'btn btn-primary', type: 'button', onclick: () => route() }, 'Retry')));
}

async function route() {
  const seq = ++renderSeq;
  let rawHash = location.hash || '#/overview';
  if (popoutWindow == null) popoutWindow = startsAsPopout(stripScope(rawHash), window.name);
  // A pop-out stays a pop-out: a session link inside it (a child agent, an iteration chip, a resume successor) opens that
  // session's standalone view in this window, never the whole dashboard. Replaced in place: no extra history entry.
  const twin = popoutWindow ? standaloneTwin(stripScope(rawHash)) : null;
  if (twin) {
    rawHash = twin;
    try { history.replaceState(history.state, '', twin); } catch { /* no history: this render still uses the twin */ }
  }
  const hash = stripScope(rawHash); // routes, the active item and the tabs see the route without ?scope=
  const match = routes.find((r) => r.re.test(hash));
  if (!match) { navigate('#/overview'); return; }
  currentRouteBare = Boolean(match.bare);
  const isRefresh = !match.bare && paintedLiveHash === hash;
  const scrollSnap = isRefresh ? captureScroll() : null;

  if (!match.public) {
    if (!getToken()) { navigate('#/connect'); return; }
    if (!state.me) {
      try {
        state.me = await api.get('/api/me');
      } catch (e) {
        if (seq !== renderSeq) return;
        // Only the daemon saying "this token is not valid" (401) ends the
        // session. A network drop, a timeout or a 5xx (a daemon restart answers like that for a moment) keeps the
        // token, so the user is not logged out by a blip: the window shows the error and a Retry instead.
        if (e instanceof ApiError && e.status === 401) {
          clearToken();
          navigate('#/connect');
          return;
        }
        paintMeFailure(e);
        return;
      }
      if (seq !== renderSeq) return; // user navigated away while /api/me was in flight
      // The inbox feed (inboxStore.js) asks for nothing until it knows whose
      // inbox it is; the user is known now, so its first answer need not wait
      // for the next 11 s tick (the badge and the rail's Inbox fill at once).
      inboxStore.refresh();
    }
    if (state.status === null) {
      state.status = (await api.get('/api/status').catch(() => null)) ?? undefined;
      if (seq !== renderSeq) return;
    }
    rawHash = await validateBootScope(rawHash);
    if (seq !== renderSeq) return;
    adoptAddressScope(rawHash);
    await updateContext(hash);
    if (seq !== renderSeq) return;
    completeAddress();
    // The rail's Notifications and Inbox sections follow the scope;
    // each does nothing when the scope is the one it last drew.
    notificationsTenant.scopeChanged();
    inboxTenant.scopeChanged();
    agentQueriesTenant.scopeChanged();
    needsYouTenant.scopeChanged(); // The one derivation re-cuts to the scope (attentionStore)
    pinnedTasksTenant.scopeChanged(); // The pins re-cut to the scope
  }

  const viewNode = el('div', {});
  const params = hash.match(match.re).slice(1);
  // Empty by default, a view populates them via
  // replace(ctx.crumbSlot, breadcrumb([...])) / replace(ctx.actionsSlot, ...)
  // — same nodes get reused across the loading-placeholder and final shell()
  // calls below, so whichever one is live in the DOM when a view's render()
  // resolves already reflects what it set. No content-bar-breadcrumb/
  // content-bar-actions class here anymore — that layout
  // now lives on tabs.js's host wrapper, since with tabs open this slot is
  // one of several sharing that spot, only one shown at a time.
  const crumbSlot = el('div', {});
  const actionsSlot = el('div', {});
  const ctx = { state, navigate, params, hash, refresh: route, crumbSlot, actionsSlot, openTab: openInTab, openViewer: viewer.openViewer, openScopePicker: openScopePickerFromChip, getScope, setScope,
    guardLeave: (opts) => registerLeaveGuard(seq, opts) }; // The one leave guard (above navigate)

  // A plain navigation always means "show the live tab" —
  // even if a pinned tab was on screen a moment ago. Just flips in-memory
  // state; nothing repaints until the loading timer or the final block
  // below actually calls paintLive().
  if (!match.bare) tabs.focusLive();

  // Loading placeholder: only when the view's own
  // fetches take noticeable time — a fast local answer swaps in directly
  // with no flicker, a slow one shows the shell plus a fixed-height
  // placeholder instead of a dead frozen screen. min-height on the card
  // (style.css) is what keeps the swap from jumping. Placed inside viewNode
  // itself now (rather than a one-off node bypassing it) so it flows
  // through the same tabs.js paint path as everything else — any pinned
  // tabs stay mounted and visible-if-active through the wait, not blown
  // away by a bespoke placeholder-only shell.
  const loadingTimer = setTimeout(() => {
    if (seq !== renderSeq) return;
    // A view that already painted
    // into its node and is only awaiting something further (the pop-out did)
    // keeps what it painted — the timer must not wipe it for the card. It is
    // attached as it stands; the card is for a node with nothing in it yet.
    if (!viewNode.firstChild) {
      replace(viewNode, el('div', { class: 'card loading-card' }, el('p', { class: 'muted' }, 'Loading…')));
    }
    swapLiveView(hash, viewNode, crumbSlot, actionsSlot, match.bare);
  }, 150);
  // A refresh keeps the old page painted (no placeholder swap, no scroll loss).
  if (isRefresh) clearTimeout(loadingTimer);

  let newTeardown;
  // The live tab's render is the live route for the kit (ui/tabRoute.js), so a pinned tab's
  // render still in flight cannot be taken for it.
  const releaseRoute = enterTabRoute(null);
  try {
    const result = await match.view.render(viewNode, ctx);
    newTeardown = typeof result === 'function' ? result : undefined;
  } catch (e) {
    replace(viewNode,
      notice('critical', e instanceof ApiError ? `${e.status}: ${e.message}` : friendlyMessage(e)));
    if (e instanceof ApiError && e.status === 401) {
      clearToken();
      state.me = null;
    }
  } finally {
    releaseRoute();
  }

  clearTimeout(loadingTimer);
  if (seq !== renderSeq) return;
  swapLiveView(hash, viewNode, crumbSlot, actionsSlot, match.bare);
  liveTeardown = newTeardown;
  if (leaveGuard && leaveGuard.owner !== seq) dropLeaveGuard(); // A guard is the painted view's, never a superseded render's
  paintedLiveHash = match.bare ? null : hash;
  if (scrollSnap) restoreScroll(scrollSnap);

  // refresh the sidebar's open-question count now that a view
  // loaded — fire-and-forget, never blocks the render above. (The Inbox unread
  // badge no longer rides this call site: it follows the inbox feed.)
  if (!match.public) { refreshOpenQuestions(); refreshReleaseGates(); }
}

// The per-browser appearance options (the theme among them) go
// on <html>. data-menu-style="cards" is written unconditionally, whatever
// an older browser stored under its retired menu-style key (neither read nor
// removed): style.css keys the Rail background = Hidden rules of the left rail
// on it.
applyAppearance();
document.documentElement.setAttribute('data-menu-style', 'cards');
applySidebarState();
applySidebarWidth();
restoreContext();
tabs.onRepaint(paintShellFromTabs);
// Everything that READS data — the bar's session poll, the rail tenants, the
// first route — is started by boot() below, never at import time.
// These used to start here, synchronously,
// while MOCK still held its default (true), so on a live daemon their first
// reads were answered by api.js's mock layer: four /mock/ 404s in the Console
// (repos__/notifications__ for the fixture-less demo workspaces) and mock
// sessions/notifications painted into the live bar and rail until the first
// real poll. Only data-free setup stays at import time.
// The generic "open in tab" hook — ctrl/cmd-click or
// middle-click ANY in-app link opens its target as a pinned tab instead of
// navigating, with zero per-view change needed (a plain click still
// navigates exactly as before). The link's own visible text becomes the
// tab's initial title (refined once the view's own breadcrumb renders).
function tabClickTarget(ev) {
  const a = ev.target.closest?.('a[href^="#/"]');
  return a ? { hash: a.getAttribute('href'), title: a.textContent.trim() } : null;
}
// A tab opened from inside a pinned tab takes THAT tab's scope, not the live one.
function tabClickScope(ev) {
  const from = routeOfNode(ev.target);
  return from ? from.scope : getScope();
}
// A PLAIN click on a notification anchor (data-notify) opens a tab when "Open notifications in a new tab"
// (Settings -> Me, default on) is set. Capture phase + preventDefault: the pinned tab's own in-tab link handler
// and the plain hash navigation both stand down, while the row's own onclick (e.g. mark-as-seen) still runs.
// A modified click is not ours — the Ctrl/Cmd/middle-click listeners below handle it as for any link.
document.addEventListener('click', (ev) => {
  const target = notifyAnchorTarget(ev);
  if (!target) return;
  ev.preventDefault();
  openNotificationTab(target.hash, target.title, tabClickScope(ev));
}, true);
document.addEventListener('click', (ev) => {
  if (!(ev.ctrlKey || ev.metaKey)) return;
  const target = tabClickTarget(ev);
  if (!target) return;
  ev.preventDefault();
  openInTab(target.hash, target.title, tabClickScope(ev));
});
document.addEventListener('auxclick', (ev) => {
  if (ev.button !== 1) return;
  const target = tabClickTarget(ev);
  if (!target) return;
  ev.preventDefault();
  openInTab(target.hash, target.title, tabClickScope(ev));
});
// The sidebar drawer's own Escape-to-close (same
// interaction shape as openScopePicker's own doc-level
// keydown listeners above, just installed once here rather than per-open
// since the drawer has no other per-instance teardown to hang it off).
document.addEventListener('keydown', (ev) => {
  if (ev.key === 'Escape' && document.documentElement.dataset.sidebarDrawer === 'open') closeSidebarDrawer();
});

// --- responsive tables --------------------------------------
//
// style.css's @media (max-width: 800px) turns every <table> into a stack of
// labeled key/value cards via `td::before { content: attr(data-label) }` —
// but the ~14 view files that build a <table> (plus ui/list.js's shared
// dataTable()) all just emit plain <thead>/<tbody>/<th>/<td> with no
// per-cell label of their own. Rather than touching every one of them (out
// of this task's file scope, and needless churn), a single MutationObserver
// here copies each table's own <thead> header text onto its body cells'
// data-label whenever the DOM under #app changes — covers every existing
// table today AND any reconcileChildren-patched row added later (e.g.
// orchestratorBoard.js's poll-driven session rows) with zero per-view
// changes. Idempotent (safe to re-run on an unrelated mutation elsewhere in
// the tree) and rAF-debounced so a burst of patches from one
// reconcileChildren pass triggers one labeling sweep, not one per row.
function labelTable(table) {
  const headers = [...table.querySelectorAll(':scope > thead > tr > th')].map((th) => th.textContent.trim());
  if (!headers.length) return;
  for (const tr of table.querySelectorAll(':scope > tbody > tr')) {
    const cells = tr.children;
    for (let i = 0; i < cells.length; i++) {
      const label = i < headers.length ? headers[i] : '';
      if (label) cells[i].setAttribute('data-label', label);
      else cells[i].removeAttribute('data-label');
    }
  }
}
let tableLabelScheduled = false;
function scheduleTableLabeling() {
  if (tableLabelScheduled) return;
  tableLabelScheduled = true;
  requestAnimationFrame(() => {
    tableLabelScheduled = false;
    root.querySelectorAll('table').forEach(labelTable);
  });
}
new MutationObserver(scheduleTableLabeling).observe(root, { childList: true, subtree: true });
// mock vs. served is detected at startup, not edited into
// api.js — nothing that reads data starts until the probe has settled, so
// every view, poll and the shell's mock pill read the settled answer
// (previously only the first route waited).
//
// boot() order, all in ONE synchronous run after detection, same relative order
// the inits always had: bar (sessionStore subscription) -> quick chat (builds
// the shared rail; MUST precede the next two, which register tenants into it)
// -> notifications -> inbox -> search -> hashchange -> first route(). route()
// stays last so the first shell() paints with the settled MOCK; the inits'
// first reads are async and cannot repaint ahead of it.
// A rejected probe (detectMode() catches its own fetch failures, so this is
// belt-and-braces) falls back to the mock exactly like that catch does —
// never a blank page. A SLOW probe just keeps the page blank, as the first
// route() already did before; no timeout, because falling back to the mock on
// a slow live daemon would paint mock data into a live window.
async function boot() {
  // The toast live region must be in the DOM before the first
  // toast fires (screen readers only announce changes to a region they already
  // know), and the global shortcuts ('/', Esc in a filter, '?') are one document
  // listener, installed once — neither waits on the mode probe.
  mountToastRegion();
  installShortcuts();
  try {
    await detectMode();
  } catch {
    // MOCK keeps its default (true), the same outcome as detectMode()'s own catch.
  }
  // The tab/window says WHICH server this is — two
  // dashboards against two servers must be tellable apart at a glance.
  document.title = MOCK ? 'kaarne — mock data' : `kaarne — ${location.host}`;
  // starts the bottom bar's own poll loop once, independent of
  // how many times shell()/paintShellFromTabs rebuild the DOM around it (see
  // orchestratorBar.js's own top comment). The bar is
  // instance-level now, its poll no longer needs a workspace-context getter —
  // `state` still gets passed into orchestratorBar.node() itself, per-repaint,
  // from shell() above.
  orchestratorBar.init(paintShellFromTabs);
  quickChatTenant.init(() => state, { lead: [needsYouTenant.tenantDef(), pinnedTasksTenant.tenantDef()] });
  needsYouTenant.init({ updateBadge: quickChatTenant.updateBadge, autoExpand: quickChatTenant.autoExpand });
  pinnedTasksTenant.init({ updateBadge: quickChatTenant.updateBadge, isAdmin: () => !!state.me?.isAdmin }); // Never opens by itself, so no autoExpand
  // Must run AFTER quickChatTenant.init() — it registers a second tenant
  // into the rail that call constructs; registerTenant()/updateBadge() are
  // no-ops before that.
  notificationsTenant.init(() => state);
  inboxTenant.init(() => state, {
    unreadChanged: (n) => { state.inboxUnread = n; paintInboxBadge(); },
  });
  // Registered after the others; its pinned-tab "Open" is openInTab, handed in rather than imported.
  searchTenant.init({ openTab: openInTab });
  // The agent-queries rail (one read at boot for the badge; it polls only while its panel is open).
  agentQueriesTenant.init();
  window.addEventListener('hashchange', onHashChange); // route(), unless the live view's leave guard holds the way out
  scopeOverride = hadAddressScope(location.hash);
  bindScopeSync({ win: window, isOverride: () => scopeOverride, onScope: followStoredScope });
  return route();
}
boot();
