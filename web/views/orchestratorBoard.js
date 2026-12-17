// SPDX-License-Identifier: AGPL-3.0-or-later
// Session board v0: sessions grouped by the work
// item (plan/task) they launched from, plus a first-class "Ad-hoc" group
// for parentless sessions (ad-hoc is a supported state,
// not an error). Backed by the GET /api/agent-sessions list route
// (Mcp/ApiRoutes.cpp) this task also added.
//
// External, hook-captured sessions (memory.kind="session", the OLDER
// mechanism sessions.js already lists under Knowledge) are explicitly
// OUT of scope here (read-only from v0, and even that live-attach
// step is a later slice) — this board only ever shows sessions Kaarne's
// own AgentSessionRegistry/AgentSessionStore spawned and tracks.
//
// This page used to fetch /api/agent-sessions
// exactly ONCE on mount (no poll at all — orchestratorBar.js's own bottom-
// bar projection was the only thing that ever refreshed it). It now
// subscribes to sessionStore.js — the fetch/poll/diff this file used to
// have no part of at all — with `active: true` (this page IS "the board is
// visible," the other half of the shared store's adaptive-cadence rule).
// Every poll that changes something patches the already-rendered
// section/group/row DOM in place (dom.js's reconcileChildren, same
// mechanism orchestratorBar.js now uses) instead of the old
// replace(results, ...) full rebuild — draw()'s full-rebuild-on-every-
// keystroke shape stays for the FILTER only, and even that no longer
// touches the DOM tree shape: filtering now toggles a CSS class on
// already-rendered rows/cards/sections (applyFilter() below), debounced
// 250ms (browse.js/search.js precedent), not a rebuild. render() returns
// an unsubscribe teardown — app.js's route() now calls a view's returned
// teardown on the next navigation (the router-contract half of this same
// task), so leaving this page actually stops the subscription instead of
// leaking it forever.

import { api, friendlyMessage } from '../api.js';
import { scopeChipForRoute } from '../ui/scopeChip.js';
import { setScope as storeScope, workspaceScope, scopeWorkspace, withScopeInHash } from '../ui/scope.js';
import { currentScope, scopeRepoKey, scopeWords, inScopeWorkspace, rowInScope } from '../ui/scopeRows.js';
import { el, replace, notice, badge, breadcrumb, fmtAgo, fmtDuration, icon, reconcileChildren } from '../dom.js';
import * as sessionStore from '../sessionStore.js';
import { openLaunchSessionModal } from './launchSession.js';
import { isUnread, sessionBadgeGroups, sessionNowWords, clockWords } from './sessionBadges.js';
import { bindingBadgeText, bindingTitle } from './rolePolicyChoice.js'; // The role cell of the one-line tree row
import { wakeButton } from './wakeLog.js'; // The Wake button on a sleeping row
import { createSessionGraph } from './sessionGraph.js';
import { headedPanel } from '../ui/page.js'; // The session graph's header above its canvas
import { collapseLineages, sessionState } from './sessionTree.js';
import { sessionStateOf, stateWord } from '../ui/sessionStateWords.js'; // The one state -> word table
import { syncLineages, lineageRows, pendingLineages, onLineagesChanged, forgetLineage } from '../lineageCache.js';
import {
  isLineageCard, normalizeScope, deletePath, lineageListPath, lineageIterationCount, deleteConfirmMessage,
  needsStopFirst, idsRemovedBy, deleteErrorNotice,
} from '../lineageDelete.js';
import { card } from '../ui/card.js';
import { deliveryAttemptsChip } from '../ui/deliveryAttempts.js';
import { createPanelLayout } from '../ui/panelLayout.js';
import { panelHost } from '../ui/panels.js';
import { CARDS_V2_CLASSES } from '../ui/page.js'; // The card-system roots of Lanes and the Cockpit
import { countChildren, countsText, CHILD_REPORT_SEEN_KEY, CHILD_STATE_CLASS_PREFIX, childStateClass } from './sessionChildren.js';
import { seenMap, readKey, writeKey } from '../ui/prefs.js';
import { questionsStore } from '../questionsStore.js';
import { deriveAttention, attentionBadge, attentionSummary, attentionPanel, createAttentionFeed } from './boardAttention.js';
import { dataTable } from '../ui/list.js';
import { rowGroup } from '../ui/rowCard.js'; // The Worktrees card's groups
import { createGatePanel } from './boardGate.js';
import { jobLine } from './boardGate.js'; // a second line: the static pin in tests/api_routes_test.cpp names the first one verbatim
import { boardTree } from './boardTree.js';
import { createSelectMode, shownInDocument } from '../ui/selectMode.js'; // The Sessions page's Select mode, shared
import { groupByRelease, groupLeadLine } from './boardGroups.js';
import { groupByOrg, groupedIds } from './boardOrgGroups.js'; // The org grouping's model
import { loadOrgCharts, ORG_PAGE_HASH } from './orgChartPicker.js'; // The Organisation page's own list read
import { createOrgChartLoader, orgPlacements } from './orgChartLoader.js'; // The chart loader, shared with the Agent sessions table
import { loadGoverns } from './orgGoverns.js'; // What governs what, for the glance strip and the two-charts line
import { boardTiles, glanceStrip, overCapNodes, governingCharts, governsLineParts, governsLineNode } from './boardGlance.js';
import { partitionStale, staleSessionsView } from './sessionStale.js';
import { hideEnded, hideEndedWords, loadHideEnded, saveHideEnded } from './sessionHideEnded.js';
import { peekPanel } from './boardPeek.js';
import { sessionNeedsYou } from '../attentionKinds.js'; // The one "needs you" rule for a session
import { confirm, toast } from '../ui/dialog.js';
import { notify } from '../ui/notices.js'; // UX-NOTICES
import { currentRoute, runIn, navigateHash, replaceHash, routeHash } from '../ui/tabRoute.js'; // A pinned tab's own route, never the address
import { deriveLanes, joinLanes, laneSummary, laneBadge, leadLine as laneLeadLine, lanePanelDef, patchLane } from './boardLanes.js';

// Client-local "have I opened this session since it last changed" tracking
// (localStorage, same preference tier as THEME_KEY/SIDEBAR_KEY in app.js —
// there is no server-side read/unread concept for a session, so this is
// honest per-browser bookkeeping, not a fabricated server field).
const SEEN_KEY = 'kaarne.orchestrator.seen';

// The board's own display mode ("one tree, three renderings").
// Same preference tier as SEEN_KEY above / app.js's THEME_KEY/SIDEBAR_KEY (a
// per-browser localStorage preference, no server-side pref): graph is the default (an unset or
// invalid value falls back to it) and the chosen mode
// sticks. The modes are
// graph | cockpit. The Lanes display (boardLanes.js and buildLanes below) is HIDDEN, not
// deleted: it no longer fits the workflow, a replacement waits for the org work. A stored 'lanes'
// and the long-gone 'list' read as 'graph'; the stored value is rewritten only by the next save, and
// the lanes layout keys (LANES_KEY / LANES_SET_KEY) are left alone. To bring Lanes back: put 'lanes'
// into MODES / MODE_LABEL and nothing else changes. Distinct from orchbar.js's own VIEW_KEY
// (the retired orchbar view key, list-vs-tabs for the compact bottom bar) — that's
// a different toggle on a different surface, not reused here.
const MODE_KEY = 'kaarne.orchestrator.mode';
const MODES = ['graph', 'cockpit'];
// "Expand graph" — the graph has the page, the other cards fold to their header line and the
// Peek card stands over the canvas. Per browser ('1' / '0') and readable from the address: ?expand=1 (or 0) wins over the stored value
// and is stored, as a click would; while the graph is expanded the address carries expand=1. It is a state of Display = Graph only.
const EXPAND_KEY = 'kaarne.orchestrator.graphExpanded';
export function expandFromQuery(query) {
  const v = query?.get?.('expand');
  return v === '1' ? true : v === '0' ? false : null;
}
function loadExpanded() {
  try { return readKey(EXPAND_KEY) === '1'; } catch { return false; }
}
function saveExpanded(on) {
  try { writeKey(EXPAND_KEY, on ? '1' : '0'); } catch { /* storage full/disabled -- the graph is expanded for this page view only */ }
}
const MODE_LABEL = { graph: 'Graph', cockpit: 'Cockpit' };

// How the Cockpit's session tree is grouped: by workspace (today's tree, the
// default) or by release → stage. GRAPH × RELEASES: the Graph mode reads the SAME preference (one key,
// one control). Same preference tier as MODE_KEY (a per-browser localStorage value,
// unset or invalid = 'workspace').
// 'org' is the THIRD value of the same key and the same
// control — the sessions ordered by the workspace's org chart (boardOrgGroups.js). It is exclusive with 'release' (picking one
// replaces the other). While no chart governs the rows on screen its button is drawn disabled, and a stored 'org' READS as
// 'workspace' (shownGroup() in render) without the stored value being rewritten. The Cockpit tree draws it (boardTree.js),
// and so does the Graph (sessionGraph.js lays the chart's nodes out as regions, graphOptsFor hands the groups in).
const GROUP_KEY = 'kaarne.orchestratorBoard.groupBy';
const GROUPS = ['workspace', 'release', 'org'];
const GROUP_LABEL = { workspace: 'Workspace', release: 'Release → stage', org: 'Org chart' };
// The no-chart info line (ORG-M2-3) can be dismissed, per browser: this key holds 'dismissed' once it was.
const ORG_HINT_KEY = 'kaarne.orchestratorBoard.orgHint';
// A link may name the mode and the grouping: #/orchestrator?mode=lanes|cockpit|graph
// (&group=workspace|release|org). A valid value wins over the stored one and is stored, exactly as a click on the
// toggle would; an invalid or absent one changes nothing. The first toggle click (or a pick) writes the address
// back without it, so the link does not override a later choice on reload.
export function modeFromQuery(query) {
  const v = query?.get?.('mode');
  return MODES.includes(v) ? v : null;
}
export function groupFromQuery(query) {
  const v = query?.get?.('group');
  return GROUPS.includes(v) ? v : null;
}

// This hybrid board is the only page of the session graph and the
// Cockpit. '#/graph' and '#/cockpit' (a bookmark or a link written before the two were one page) open it in that Display:
// boardAddressFor('#/graph?pick=s1&group=org', 'graph') -> '#/orchestrator?pick=s1&group=org&mode=graph'. Every other part
// of the query (?pick= ?group= ?expand= ?scope=) is kept; a ?mode= already in the link is replaced by the route's own.
export function boardAddressFor(hash, mode) {
  const at = String(hash ?? '').indexOf('?');
  const query = new URLSearchParams(at === -1 ? '' : hash.slice(at + 1));
  query.set('mode', MODES.includes(mode) ? mode : 'graph');
  return `#/orchestrator?${query}`;
}
// Registered in app.js's route table like workOverview.redirectLedger: replace, not push, so Back does not land on the
// address that redirects again.
const redirectTo = (mode) => ({
  render(container) {
    replace(container, el('p', { class: 'muted' }, 'Opening the Orchestrator board…'));
    location.replace(boardAddressFor(location.hash, mode));
  },
});
export const redirectGraph = redirectTo('graph');
export const redirectCockpit = redirectTo('cockpit');
function loadGroupBy() {
  try { const v = readKey(GROUP_KEY); return GROUPS.includes(v) ? v : 'workspace'; } catch { return 'workspace'; }
}
function saveGroupBy(g) {
  try { writeKey(GROUP_KEY, g); } catch { /* storage full/disabled -- the grouping falls back to session-only state */ }
}

// The chart loader (createOrgChartLoader) and the unbound placements (orgPlacements) live in
// views/orgChartLoader.js (the Agent sessions table reads the charts the same way); re-exported here for the
// importers of this file (web/boardTreeOrg.test.mjs).
export { createOrgChartLoader, orgPlacements } from './orgChartLoader.js';

// style.css hides the right rail at max-width: 800px (searchTenant.js's cut-off).
const RAIL_MIN_VIEWPORT = 800;

// The Cockpit: two fixed-height hosts side by side, one layout each
// (a different panel set from the flow shell, so a different stored layout).
const COCKPIT_MAIN_KEY = 'kaarne.orchestratorBoard.layout.v1.cockpit.main';
const COCKPIT_SIDE_KEY = 'kaarne.orchestratorBoard.layout.v1.cockpit.side';
const COCKPIT_MAIN_PANELS = [
  { id: 'sessions', defaultState: 'expanded', defaultWeight: 2 },
  { id: 'peek', defaultState: 'expanded' },
];
const COCKPIT_SIDE_PANELS = [
  { id: 'attention', defaultState: 'expanded' },
  { id: 'gate', defaultState: 'expanded' },
  { id: 'worktrees', defaultState: 'expanded' }, // shown (the last card, so open costs nothing above it)
];
// Lanes: the shared panels (one flow host; the lanes block sits between
// attention and gate) and the lanes themselves (one flow + grid host, a dynamic set,
// so its own layout). Every lane lists its own items and the badges carry the counts,
// so attention starts collapsed here; the gate (the train) starts open.
const LANES_KEY = 'kaarne.orchestratorBoard.layout.v1.lanes';
const LANES_SET_KEY = 'kaarne.orchestratorBoard.layout.v1.lanes.set';
const LANES_PANELS = [
  { id: 'attention', defaultState: 'collapsed' },
  { id: 'gate', defaultState: 'expanded' },
  { id: 'worktrees', defaultState: 'collapsed' },
];
// The board answers to its OWN width, not the viewport's: the right rail takes
// room without changing the viewport (a 1280 px window with the rail open leaves ~700 px). A
// ResizeObserver on the board root (the view's container) sets data-board-width="wide|narrow"
// on it (style.css keys on that), and the geometries act on the same flag.
const NARROW_BELOW_PX = 820; // board width under which the board is "narrow", in every mode
const GATE_TRAIN_MIN_PX = 640; // the gate panel's own width under which it draws compact job lines
const WIDTH_ATTR = 'data-board-width';
const WIDE_COL = 'col-wide'; // a table column marked with this class is dropped (style.css) while the board is narrow
// The board root carries this class
// while the board is mounted; style.css's rules (the card-level ladder: L1 panels as headings,
// one L2 package per lane / tree / peek / attention panel, sessions as L3 insets, rows as L4) hangs off it,
// so nothing outside the board (the session page's own cards, the wiki tree's canvas, the rails) changes.
// The gate panel is excluded there by its panel id: it stays exactly as it was.
export const BOARD_V2_CLASS = 'orch-board-v2';
// The event a card of the board (the Needs you Peek button) dispatches on the board to pick a session (cancelable,
// detail.sessionId); the board cancels it when it picked the session, so the card does not navigate.
export const BOARD_PICK_EVENT = 'kaarne:board-pick';
// Lanes and the Cockpit
// opt into the card system (style.css) on ROOTS that never contain the
// gate panel, so no card-system rule can reach it through them: Lanes = the
// lanes block (strips, the Chief line, every lane) + these shared panels; the Cockpit = the main host
// (Sessions, Peek) + these side panels. A panel listed here is its own root. Graph mode gets no root;
// the board root keeps BOARD_V2_CLASS for it.
// The gate panel is a root too (it replaces the earlier rule that kept the gate slot as it was).
export const BOARD_CARD_PANELS = ['attention', 'worktrees', 'gate'];
function addCardRoot(node) {
  if (!node?.classList) return;
  for (const c of CARDS_V2_CLASSES.split(' ')) node.classList.add(c);
}
function addCardRootPanels(host) {
  for (const id of BOARD_CARD_PANELS) addCardRoot(host.element.querySelector(`[data-panel-id="${id}"]`));
}
// The first-run defaults that depend on the width; a stored layout always wins,
// and nothing here is ever written by a resize.
const lanesPanelsFor = (narrow) => LANES_PANELS.map((p) => (p.id === 'gate' && narrow ? { ...p, defaultState: 'collapsed' } : p));
const cockpitMainPanelsFor = (narrow) => COCKPIT_MAIN_PANELS.map((p) => (p.id === 'peek' && narrow ? { ...p, defaultState: 'collapsed' } : p));

// The narrow-board accordion for panels that the kit's own rule (panelLayout.setAccordion: the
// FIRST panel of a layout is exempt, and one layout cannot see another) does not cover: while
// the board is narrow, the user opening ONE panel of the group collapses the others of the group,
// across layouts (the Cockpit's peek | attention | gate; every lane). It acts on that transition
// only — a panel added by the kit (ensure), a restored layout (several opened at once) and a width
// change leave the stored layout alone. groups: [{ layout, ids: () => string[] }].
function narrowExclusive(groups, isNarrow) {
  const known = new Map(); // `${group}|${id}` -> the state last seen
  const keyOf = (gi, id) => `${gi}|${id}`;
  const stateOf = (g, id) => g.layout.get(id);
  groups.forEach((g, gi) => { for (const id of g.ids()) known.set(keyOf(gi, id), stateOf(g, id)); });
  const offs = groups.map((g, gi) => g.layout.subscribe((snap) => {
    const opened = [];
    for (const id of g.ids()) {
      const now = snap.panels[id]?.state;
      if (now === undefined) continue;
      const was = known.get(keyOf(gi, id));
      known.set(keyOf(gi, id), now);
      if (was !== undefined && was !== 'expanded' && now === 'expanded') opened.push(id);
    }
    if (opened.length !== 1 || !isNarrow()) return;
    groups.forEach((other, oi) => {
      for (const id of other.ids()) {
        if (oi === gi && id === opened[0]) continue;
        if (stateOf(other, id) === 'expanded') other.layout.set(id, 'collapsed');
      }
    });
  }));
  return {
    forget(id) { groups.forEach((_, gi) => known.delete(keyOf(gi, id))); },
    destroy() { for (const off of offs) off(); },
  };
}

function loadMode() {
  const stored = readKey(MODE_KEY);
  // A hidden mode ('lanes', or the removed 'list') opens the default; the stored value is left until the next save.
  return MODES.includes(stored) ? stored : 'graph';
}
function saveMode(m) {
  try { writeKey(MODE_KEY, m); } catch { /* storage full/disabled -- mode falls back to session-only in-memory state */ }
}

// The filter input's debounced hide/show class (browse.js/
// search.js's 250ms setTimeout/clearTimeout precedent, applied here as a
// CSS class toggle over already-rendered rows/cards/sections instead of a
// rebuild — see style.css's own .orch-filtered-out rule).
const FILTER_HIDDEN_CLASS = 'orch-filtered-out';

function loadSeenMap() {
  try {
    return JSON.parse(readKey(SEEN_KEY) ?? '{}');
  } catch {
    return {};
  }
}

export function markSeen(sessionId, updatedAt) {
  const seen = loadSeenMap();
  seen[sessionId] = updatedAt;
  try { writeKey(SEEN_KEY, JSON.stringify(seen)); } catch { /* storage full/disabled -- unread tracking degrades, nothing else does */ }
}

// The row's state badge, word and tone from the one mapping (ui/sessionStateWords.js): active / sleeping /
// idle / needs you / stopped / failed / done.
function statusBadge(row) {
  const st = sessionStateOf(row);
  return badge(st.tone, st.word);
}

// The per-worktree checkout/build sizes +
// cache-stats card. `bytes` here always comes straight off
// GET /api/agent-sessions/worktrees' own checkoutBytes/buildBytes/
// cacheSizeBytes/maxCacheSizeBytes fields (Mcp/ApiRoutes.cpp) — plain
// byte counts, so this is a small local formatter rather than a pull
// from dom.js's own fmtDuration/fmtAgo (which format time, not size, and
// have no byte-count sibling anywhere in this codebase yet).
function fmtBytes(bytes) {
  if (bytes == null) return '–';
  const gb = bytes / (1024 ** 3);
  if (gb >= 1) return `${gb.toFixed(2)} GB`;
  return `${(bytes / (1024 ** 2)).toFixed(1)} MB`;
}

// The header line the task's own acceptance text names verbatim:
// "cache: X% hits (h/m), size G of cap G". `cache.available === false`
// (Orchestrator::CacheStats' own "absent sccache -> nulls" contract,
// ApiRoutes.cpp) is the honest "nothing to show" case, not a 0%/0-of-0
// fabrication.
function cacheSummaryLine(cache) {
  if (!cache || !cache.available) return 'cache: sccache not available on this machine';
  const hits = cache.hits ?? 0;
  const misses = cache.misses ?? 0;
  const rate = cache.hitRatePercent != null ? `${cache.hitRatePercent.toFixed(1)}%` : '–';
  return `cache: ${rate} hits (${hits}/${misses}), size ${fmtBytes(cache.cacheSizeBytes)} of cap ${fmtBytes(cache.maxCacheSizeBytes)}`;
}

// The shared secondary-cargo
// target dir (build_root()/cargo-target-<repo-slug>, GET
// /api/agent-sessions/worktrees' own cargoTargetBytes/cargoTargetPath)
// was invisible on this board entirely. Informational only, same as the
// reaper's own new census row for it — no cap exists yet, so this
// never implies "click to delete," just "here's what's
// sitting there." Returns null (renders nothing) when no worktree/repo
// this route is tracking has ever run `--system cargo` yet.
function cargoTargetSummaryLine(cache) {
  if (!cache || cache.cargoTargetBytes == null) return null;
  return `cargo target (shared, never auto-reaped — cargo clean or delete by hand): ${fmtBytes(cache.cargoTargetBytes)} at ${cache.cargoTargetPath ?? '–'}`;
}

// The header line
// this task's own board brief names ("budget: used/limit"). `buildBudget`
// is GET /api/agent-sessions/worktrees' own top-level object
// (ApiRoutes.cpp); null/undefined (an older server without this field)
// renders nothing, same "an absent capability is silence, not an error"
// rule cargoTargetSummaryLine above already follows.
//
// `censusAt`/
// `censusStale` are two new SIBLING top-level fields on the same response
// this function already reads `buildBudget` from (not nested inside it),
// so they're passed in alongside it rather than added to the
// `buildBudget` param itself. The numbers above are now a background
// refresher's own last tick, not a live walk ("slightly stale
// numbers, disclosed with a timestamp") — this line is that disclosure:
// `censusAt == null` (no tick has completed yet) reads "not yet
// refreshed"; otherwise `fmtAgo` renders the same relative-time style
// every other timestamp on this page already uses, flagged "(stale)" when
// the server's own `censusStale` says so rather than this function
// re-deriving staleness from an interval it doesn't have.
function buildBudgetSummaryLine(buildBudget, censusAt, censusStale) {
  if (!buildBudget) return null;
  const overBudget = buildBudget.overBudgetBytes > 0 ? ` — ${fmtBytes(buildBudget.overBudgetBytes)} over budget` : '';
  const asOf = censusAt ? ` (as of ${fmtAgo(censusAt)}${censusStale ? ', stale' : ''})` : ' (not yet refreshed)';
  return `build budget (${buildBudget.reapMode}): ${fmtBytes(buildBudget.usedBytes)} used / ${fmtBytes(buildBudget.budgetBytes)} limit${overBudget}${asOf}`;
}

// What this card's own fetch cost the
// server: `scanned` rows ran git (at most 4 at once), `cached` rows came
// from the server's 60 s clean-check cache, `missing` rows' directories
// are gone (prunable registrations, never scanned). An older server
// without these fields renders nothing.
function scanCostLine(data) {
  if (data?.scanMs == null) return null;
  const missing = Array.isArray(data.missing) ? data.missing.length : 0;
  const missingText = missing ? `, ${missing} missing (prunable)` : '';
  return `clean-check scan: ${data.scanMs} ms — ${data.scanned ?? 0} scanned, ${data.cached ?? 0} cached${missingText}`;
}

// The `worktrees` panel's header summary, set after each fetch:
// "N worktrees · X GB · cache Y% hits" (X = every worktree's checkout + build
// bytes; the cache part is left out when sccache is absent, same honest-silence
// rule as cacheSummaryLine above). null when there is nothing to summarise.
export function worktreeSummaryText(data) {
  const worktrees = data?.worktrees;
  if (!Array.isArray(worktrees)) return null;
  const n = worktrees.length;
  const bytes = worktrees.reduce((sum, w) => sum + (w.checkoutBytes ?? 0) + (w.buildBytes ?? 0), 0);
  const parts = [`${n} worktree${n === 1 ? '' : 's'}`];
  if (n) parts.push(`${(bytes / (1024 ** 3)).toFixed(1)} GB`);
  const rate = data.cache?.available ? data.cache.hitRatePercent : null;
  if (rate != null) parts.push(`cache ${Math.round(rate)}% hits`);
  return parts.join(' · ');
}

// `lastWriteUnixSeconds` (ApiRoutes.cpp's own field name) is Unix epoch
// seconds, not an ISO string — fmtAgo (dom.js) takes anything `new
// Date()` accepts, so this just widens to milliseconds. 0 (the API's own
// "empty/nonexistent directory" sentinel, never a fabricated "now") prints
// as "–", same convention every other absent-timestamp column on this
// page already uses.
function fmtLastWrite(unixSeconds) {
  if (!unixSeconds) return '–';
  return fmtAgo(new Date(unixSeconds * 1000).toISOString());
}

// The per-candidate row's own "Reap" button: in "manual"
// mode this is the ONLY deletion path;
// in "auto" mode it's still offered (a human may want a specific dir gone
// right now rather than waiting for the next daily tick), since the
// server re-checks every guard fresh regardless of which mode surfaced
// the button. A guarded/exempt candidate gets no button at all — just its
// own `reason` text — never a disabled button with no explanation.
function buildBudgetReapButton(candidate, onReaped, { confirmReap = confirm, post = (path, body) => api.post(path, body) } = {}) {
  if (!candidate.eligible) {
    return el('span', { class: 'muted', title: candidate.reason }, '—');
  }
  const btn = el('button', {
    class: 'btn btn-small btn-danger', type: 'button', title: 'Delete this build directory now',
  }, 'Reap');
  let asking = false;
  // The click only asks, with the confirm Stop and Delete use (ui/dialog.js confirm). It names the
  // build folder and its size; nothing is sent until the red button. Keep it, Escape, the × and the backdrop end it with no request.
  btn.addEventListener('click', async (ev) => {
    ev.preventDefault();
    if (asking || btn.disabled) return;
    asking = true;
    let ok = false;
    try {
      ok = await confirmReap({
        title: 'Delete this build folder?',
        body: `${candidate.path} (${fmtBytes(candidate.sizeBytes)}) is deleted from disk. This cannot be undone.`,
        confirmLabel: 'Delete the folder', cancelLabel: 'Keep it', danger: true,
      });
    } finally { asking = false; }
    if (!ok) return;
    btn.disabled = true;
    btn.textContent = 'Reaping…';
    try {
      const result = await post('/api/agent-sessions/worktrees/build-budget/reap', { path: candidate.path, kind: candidate.kind });
      if (result?.deleted) {
        notify('Build directory deleted.', { variant: 'success' }); // UX-NOTICES
        onReaped();
      } else {
        btn.textContent = result?.reason || 'Not deleted';
        btn.disabled = false;
      }
    } catch (e) {
      btn.textContent = 'Failed';
      btn.title = friendlyMessage(e);
      btn.disabled = false;
    }
  });
  return btn;
}

// The candidate table: path, kind, size, last write, both
// guards, exempt, and the Reap button. `onReaped` is loadWorktreeCard's
// own full-card refetch below — a successful delete re-fetches rather
// than patching this one row out, since a deletion also moves the
// used/budget totals in the header line above this table.
function buildBudgetCandidatesTable(buildBudget, onReaped, reapOpts) {
  const candidates = buildBudget?.candidates ?? [];
  if (!candidates.length) return null;
  return dataTable({
    columns: [
      { label: 'Path', className: 'mono', render: (c) => c.path },
      { label: 'Kind', className: WIDE_COL, headerClassName: WIDE_COL, render: (c) => c.kind },
      { label: 'Size', render: (c) => fmtBytes(c.sizeBytes) },
      { label: 'Last write', className: WIDE_COL, headerClassName: WIDE_COL, render: (c) => fmtLastWrite(c.lastWriteUnixSeconds) },
      { label: 'Guard', render: (c) => (c.eligible ? el('span', { class: 'muted' }, 'eligible') : el('span', { title: c.reason }, c.reason)) },
      { label: '', render: (c) => buildBudgetReapButton(c, onReaped, reapOpts) },
    ],
    rows: candidates,
  });
}

// Built once per successful fetch (loadWorktreeCard below) rather than
// wired into sessionStore's own ~4s poll cadence — a worktree's disk
// footprint and the shared sccache server's stats don't change fast
// enough to justify the same cadence as live session status, and each
// call spawns a real recursive filesystem walk plus (on a cache miss) a
// real sccache subprocess server-side (ApiRoutes.cpp's own comment on
// this route). Returns null (renders nothing) when there are no
// worktrees to show, same "an empty section just isn't there" rule the
// rest of this page already follows for its own empty states.
//
// `onReaped` is threaded down into every candidate row's
// own Reap button — called after a successful server-side delete so the
// caller (loadWorktreeCard) can re-fetch and rebuild this whole card,
// picking up the new used/budget totals along with the shrunk candidate
// list.
// The per-
// worktree "last job: <verdict> <ago>" chip. `lastJob` comes straight off
// GET /api/agent-sessions/worktrees' own new field (ApiRoutes.cpp, ONE
// bounded query per card refresh — never a per-row
// fetch here); null means this worktree's session has never run a
// `build` job at all. `verdict` renders "—" when null — the code that
// actually assigns verdicts may not be merged yet, so it's treated as
// optional/nullable data throughout this file, never assumed present.
function lastJobChip(lastJob) {
  if (!lastJob) return el('span', { class: 'muted' }, '—');
  const at = lastJob.finishedAt || lastJob.startedAt || lastJob.queuedAt;
  return el('span', { title: `${lastJob.action} (${lastJob.status})` },
    lastJob.verdict ?? '—', at ? ` ${fmtAgo(at)}` : '');
}

// The table grouped by state, the groups fold (the kit's rowGroup: the folds the Gate card has).
// The route serves the reaper's own state word per row: live | young | skip | reapable, with `stateReason` (the reaper's
// sentence), `terminalAgeHours` (the Ended column) and `sessionIds` (the Sessions column); the groups are drawn from that word, as
// the drawing has them: Can be reaped, Live, Young, Skipped. A row WITHOUT a known word (an older daemon, or a state the route did not
// read: null) keeps the earlier derivation: the last job of its session (queued or running) and the build-budget candidate whose folder
// is this worktree's own (same last path segment, session-<id>): a held lock, a running session or a live job is Live, an eligible
// folder Can be reaped, the rest Skipped. A group with no row is not drawn. The route lists only the worktrees a session holds.
const WORKTREE_ROWS_SHOWN = 8; // rows per group before "show all"
const closedWorktreeGroups = new Set(); // group keys the person folded; kept over the card's refetch
const lastSegment = (p) => String(p ?? '').replace(/[\\/]+$/, '').split(/[\\/]/).pop();
const WORKTREE_STATE_GROUP = { reapable: 0, live: 1, young: 2, skip: 3 }; // the served word -> the index in worktreeGroups' array
const WORKTREE_STATE_LABEL = { reapable: 'can be reaped', live: 'live', young: 'young', skip: 'skipped' };
const servedWorktreeState = (w) => (typeof w?.state === 'string' && Object.hasOwn(WORKTREE_STATE_GROUP, w.state) ? w.state : null);

export function worktreeGroups(data) {
  const candidates = new Map();
  for (const c of data?.buildBudget?.candidates ?? []) candidates.set(lastSegment(c.path), c);
  const afterHours = Number.isFinite(data?.reaper?.afterHours) ? data.reaper.afterHours : null;
  const groups = [
    { key: 'reap', title: 'Can be reaped', why: afterHours != null ? `its sessions ended more than ${afterHours} h ago and no process holds it` : 'its build folder is free to delete, and no job or session holds it', dot: 'warn', rows: [] },
    { key: 'live', title: 'Live', why: 'a process still holds it', dot: 'work', rows: [] },
    { key: 'young', title: 'Young', why: afterHours != null ? `its session ended less than ${afterHours} h ago: kept until then` : 'its session ended a short while ago: kept until the reaper\'s age', dot: '', rows: [] },
    { key: 'skip', title: 'Skipped', why: 'not Kaarne\'s to reap, or left for a person', dot: '', rows: [] },
  ];
  for (const w of data?.worktrees ?? []) {
    const served = servedWorktreeState(w);
    if (served) { groups[WORKTREE_STATE_GROUP[served]].rows.push(w); continue; }
    const c = candidates.get(lastSegment(w.path));
    const jobLive = w.lastJob?.status === 'running' || w.lastJob?.status === 'queued';
    const held = Boolean(c && (c.lockHeld || c.runningSession));
    groups[jobLive || held ? 1 : c?.eligible ? 0 : 3].rows.push(w);
  }
  return groups.filter((g) => g.rows.length);
}

// "24 h" as the drawing has it; null / absent (a worktree with a live session, an older daemon) is "—".
function fmtEndedHours(h) {
  if (typeof h !== 'number' || !Number.isFinite(h) || h < 0) return '—';
  return h < 1 ? '<1 h' : `${Math.round(h)} h`;
}
function fmtSessionCount(w) {
  const n = Array.isArray(w.sessionIds) ? w.sessionIds.length : null;
  if (n == null) return '—';
  return n === 0 ? 'no session' : `${n} session${n === 1 ? '' : 's'}`;
}

// State / Ended / Sessions are drawn when the route serves them (a row carries a state word); an older daemon's table keeps its columns.
function worktreeRowsTable(rows, withState) {
  const branch = (r) => {
    const name = r.branch || '(detached)';
    return r.stateReason ? el('span', { title: r.stateReason }, name) : name;
  };
  return dataTable({
    columns: [
      { label: 'Branch', className: 'mono', render: branch },
      ...(withState ? [{ label: 'State', render: (r) => WORKTREE_STATE_LABEL[servedWorktreeState(r)] ?? '—' }] : []),
      { label: 'Checkout', render: (r) => fmtBytes(r.checkoutBytes) },
      { label: 'Build', render: (r) => fmtBytes(r.buildBytes) },
      ...(withState ? [
        { label: 'Ended', className: WIDE_COL, headerClassName: WIDE_COL, render: (r) => fmtEndedHours(r.terminalAgeHours) },
        { label: 'Sessions', className: WIDE_COL, headerClassName: WIDE_COL, render: fmtSessionCount },
      ] : []),
      { label: 'Age', className: WIDE_COL, headerClassName: WIDE_COL, render: (r) => (r.ageSeconds >= 0 ? fmtDuration(r.ageSeconds) : '–') },
      { label: 'Clean', className: WIDE_COL, headerClassName: WIDE_COL, render: (r) => (r.clean ? 'yes' : 'changed') },
      { label: 'Last job', render: (r) => lastJobChip(r.lastJob) },
    ],
    rows,
  });
}

function buildWorktreeGroups(groups, showAll, withState) {
  const host = el('div', { class: 'wtc-groups' });
  for (const g of groups) {
    const shown = showAll ? g.rows : g.rows.slice(0, WORKTREE_ROWS_SHOWN);
    const grp = rowGroup({
      key: g.key, title: g.title, why: g.why, dot: g.dot, open: !closedWorktreeGroups.has(g.key),
      count: shown.length < g.rows.length ? `${shown.length} of ${g.rows.length}` : g.rows.length,
      rows: [worktreeRowsTable(shown, withState)],
    });
    grp.addEventListener('toggle', () => { if (grp.open) closedWorktreeGroups.delete(g.key); else closedWorktreeGroups.add(g.key); });
    host.append(grp);
  }
  return host;
}

// The drawing's facts strip, from what the route counts (`states`, null when it could not read the session rows) and its `reaper` line
// (always served); each is left out when the route does not serve it. null when there is neither.
export function worktreeFacts(data) {
  const s = data?.states && typeof data.states === 'object' ? data.states : null;
  const n = (v) => (Number.isFinite(v) ? String(v).replace(/\B(?=(\d{3})+$)/g, ' ') : '—');
  const facts = s ? [['Worktrees', s.total], ['Live', s.live], ['Young', s.young], ['Skipped', s.skipped], ['Can be reaped', s.reapable]] : [];
  const strip = s ? [el('dl', { class: 'wtc-facts' }, facts.map(([k, v]) => el('div', {}, el('dt', {}, k), el('dd', {}, n(v)))))] : [];
  const r = data?.reaper;
  const note = r && typeof r.enabled === 'boolean'
    ? (r.enabled
      ? `Reaper on: a worktree is removed ${Number.isFinite(r.afterHours) ? `${r.afterHours} h` : 'a set time'} after its session ended.`
      : 'Reaper off: no worktree is removed by itself.')
    : null;
  const out = [...strip, ...(note ? [el('p', { class: 'muted wtc-reaper' }, note)] : [])];
  return out.length ? out : null;
}

// `reapOpts` ({ confirmReap, post }) lets a test hand its own confirm and request; the page passes nothing.
export function buildWorktreeCard(data, onReaped, reapOpts) {
  const worktrees = data?.worktrees ?? [];
  if (!worktrees.length) return null;
  const cargoTargetLine = cargoTargetSummaryLine(data.cache);
  const buildBudgetLine = buildBudgetSummaryLine(data.buildBudget, data.censusAt, data.censusStale);
  const candidatesTable = buildBudgetCandidatesTable(data.buildBudget, onReaped, reapOpts);
  const scanLine = scanCostLine(data);
  const groups = worktreeGroups(data);
  const withState = worktrees.some((w) => servedWorktreeState(w));
  const facts = worktreeFacts(data);
  const capped = groups.some((g) => g.rows.length > WORKTREE_ROWS_SHOWN);
  const groupsSlot = el('div', { class: 'wtc-slot' });
  const moreSlot = el('div', { class: 'wtc-more' });
  const paint = (showAll) => {
    replace(groupsSlot, buildWorktreeGroups(groups, showAll, withState));
    replace(moreSlot, capped && !showAll ? [
      el('span', { class: 'muted' }, `${groups.reduce((n, g) => n + Math.min(g.rows.length, WORKTREE_ROWS_SHOWN), 0)} of ${worktrees.length} worktrees shown`),
      el('button', { class: 'btn btn-small', type: 'button', onclick: (ev) => { ev.preventDefault(); paint(true); } }, 'show all'),
    ] : []);
  };
  paint(false);
  // No title here — the "Worktrees & cache" panel's header (with its summary) is the one header above this card.
  return card({
    body: [
      ...(facts ?? []),
      el('p', { class: 'muted' }, cacheSummaryLine(data.cache)),
      ...(cargoTargetLine ? [el('p', { class: 'muted' }, cargoTargetLine)] : []),
      ...(buildBudgetLine ? [el('p', { class: 'muted' }, buildBudgetLine)] : []),
      ...(scanLine ? [el('p', { class: 'muted' }, scanLine)] : []),
      groupsSlot,
      moreSlot,
      ...(candidatesTable ? [el('h3', {}, 'Build-budget candidates'), candidatesTable] : []),
    ],
  });
}

// The origin links navigate back into their own
// workspace. Merely VIEWING the board, or narrowing it by scope, never moves the
// scope; but actually clicking THROUGH an origin chip or a repo link is a real
// workspace switch: from this board the viewer may stand in All workspaces or in
// another workspace, so landing on the session's own plan/task/question (or its
// repo) must first point the rest of the app (sidebar, bar, later navigation) at
// the SAME workspace that session lives in. That is now
// "set the scope to that workspace" — kaarne.scope.v2 through ui/scope.js (this
// board's own address is left alone: the click leaves it at once), plus
// ctx.state.workspace/project, the in-memory shape the other views still read.
// A scope already inside that workspace (its repo scope included) stays as it is.
// Takes `workspaceSlug` straight off the row/section: no extra fetch, so this can
// never race or silently no-op the way relying solely on #/repos/:id/browse's own
// async repo lookup could if that fetch failed.
function jumpToOwnWorkspace(ctx, workspaceSlug) {
  if (!workspaceSlug) return;
  if (scopeWorkspace(currentScope(ctx)) === workspaceSlug) return;
  const next = workspaceScope(workspaceSlug);
  if (!next) return;
  storeScope(next, { address: false });
  ctx.state.workspace = workspaceSlug;
  ctx.state.project = null;
}

// A row's Delete button is rebuilt fresh on every patch (updateSessionRow
// below always replaces a <tr>'s full td set) — no staleness risk the way
// a persisted-forever listener would have, since it's recreated from the
// current `row`/`onDelete` every single call.
function deleteButton(row, onDelete) {
  return el('button', {
    class: 'btn btn-small btn-danger', type: 'button', title: 'Remove this session from the board',
    onclick: (ev) => { ev.preventDefault(); onDelete(row); },
  }, 'Delete');
}

// A lineage card carries TWO delete choices, the smaller
// first: this (newest) iteration only, or every iteration of the session.
// Stop on the card is stop-the-HEAD (the confirm's stop-first step targets
// `row`, the head); a lineage delete refuses while anything is running, so the
// board stops the head before it asks the server to purge the chain.
function lineageDeleteButtons(row, onDelete) {
  const n = row.lineage.iteration;
  const count = row.lineage.memberIds?.length ?? 1;
  return el('span', { class: 'orch-lineage-delete' },
    el('button', {
      class: 'btn btn-small btn-danger', type: 'button', 'data-delete-scope': 'iteration',
      title: `Delete only iteration ${n} (this card's newest). The earlier iterations stay and the chain is joined up.`,
      onclick: (ev) => { ev.preventDefault(); onDelete(row, 'iteration'); },
    }, 'Delete iteration'),
    el('button', {
      class: 'btn btn-small btn-danger', type: 'button', 'data-delete-scope': 'lineage',
      title: `Delete the whole lineage: all ${count} iteration${count === 1 ? '' : 's'} and their transcripts.`,
      onclick: (ev) => { ev.preventDefault(); onDelete(row, 'lineage'); },
    }, 'Delete lineage'));
}

// Builds (or, called again on an existing <tr>, patches) one session row's
// full cell content. Deliberately NOT a granular per-cell diff — a <tr>'s
// children are cheap (five small <td>s) to rebuild wholesale — the thing
// that matters for "never a full rebuild" is that the
// OUTER <tr> node itself is reused across a poll patch (reconcileChildren's
// own contract), not that every attribute write inside it is individually
// minimized.
// One card/row per LINEAGE — which
// lineage cards have their chain (the rotated predecessors) expanded. Shared
// by every board section; keyed by the lineage head's sessionId (an expanded
// chain stays open across polls, and is dropped to a fresh state when a new
// rotation changes the head — the chain just grew, collapsed is the honest
// default). `lineageRepaint` is the mounted board's own renderRows(): the
// chip is built inside row rendering, which has no handle on the page.
const expandedLineages = new Set();
const lineageRepaint = new Set();

function toggleLineage(headId) {
  if (expandedLineages.has(headId)) expandedLineages.delete(headId);
  else expandedLineages.add(headId);
  for (const fn of [...lineageRepaint]) fn();
}

// The "iteration N" chip on a lineage's head card. A button (not a link) so
// the title link keeps navigating to the HEAD; aria-expanded drives the chain.
function lineageChip(row) {
  const n = row.lineage?.iteration;
  if (!row.lineage || !(n > 1 || row.lineage.predecessors.length)) return null;
  const open = expandedLineages.has(row.sessionId);
  return el('button', {
    class: 'orch-lineage-chip' + (open ? ' open' : ''), type: 'button',
    'aria-expanded': open ? 'true' : 'false',
    title: open ? 'Hide the earlier iterations of this session' : 'Show the earlier iterations of this session (context rotations)',
    onclick: (ev) => { ev.preventDefault(); toggleLineage(row.sessionId); },
  }, `iteration ${n}`, open ? ' ▴' : ' ▾');
}

// The daemon gave up rotating this
// session out of its context threshold (`rotationFailed` on the session row,
// the reason in `rotationLastError`). Null otherwise -- and on an older daemon
// whose rows carry no such key.
export function rotationFailedChip(row) {
  if (row?.rotationFailed !== true) return null;
  const attempts = Number(row.rotationAttempts) > 0 ? ` after ${row.rotationAttempts} attempt${Number(row.rotationAttempts) === 1 ? '' : 's'}` : '';
  return el('span', {
    class: 'orch-rotation-failed',
    title: `Context rotation failed${attempts}: ${row.rotationLastError ?? 'no reason recorded'}. The session keeps running; it retries when it reports outcome=handoff.`,
  }, badge('critical', 'rotation failed'));
}

// Over its threshold, or force-rotated,
// and the daemon is holding the rotation back -- the reason in `rotationLastError`.
export function rotationDeferredChip(row) {
  if (row?.rotationState !== 'deferred' && row?.rotationState !== 'manual_deferred') return null;
  const manual = row.rotationState === 'manual_deferred' ? 'Forced rotation' : 'Context rotation';
  return el('span', {
    class: 'orch-rotation-deferred',
    title: `${manual} deferred: ${row.rotationLastError ?? 'no reason recorded'}.`,
  }, badge('warning', 'rotation deferred'));
}

// An earlier iteration can be deleted on its own (the chain is spliced);
// the lineage-wide delete and stop stay on the head card. Shared by the table's
// chain row and the Cockpit tree's chain line.
function predecessorDeleteButton(row, canDelete, onDelete) {
  if (!canDelete) return null;
  return el('button', {
    class: 'btn btn-small btn-danger', type: 'button', 'data-delete-scope': 'iteration',
    title: `Delete only iteration ${row.rotationIteration ?? '?'} — the other iterations stay and the chain is joined up.`,
    onclick: (ev) => { ev.preventDefault(); onDelete(row, 'iteration'); },
  }, 'Delete iteration');
}

// A rotated predecessor under its head's card (shown only while the chain is
// expanded). No resume/stop — resuming a non-head is refused and only the head
// can be running; the one action here is "Delete iteration".
function updatePredecessorRow(tr, row, canDelete, onDelete) {
  tr.className = 'orch-lineage-pred';
  tr.dataset.lineageHead = row._lineageHeadId;
  replace(tr,
    el('td', {},
      el('span', { class: 'muted' }, '↳ '),
      el('a', { href: `#/orchestrator/${encodeURIComponent(row.sessionId)}` }, row.title || row.sessionId),
      badge('neutral', `iteration ${row.rotationIteration ?? '?'}`)),
    el('td', {}, el('span', { class: 'muted' }, row.repo ? row.repo.repoKey : '—')),
    el('td', {}, statusBadge(row)),
    el('td', { title: row.updatedAt ?? '' }, fmtAgo(row.updatedAt)),
    el('td', {}, predecessorDeleteButton(row, canDelete, onDelete)));
}

// The repo cell's content: a real link into the repo's browse page (switching the
// workspace context to the session's own, see jumpToOwnWorkspace), or a dash.
function repoLink(ctx, row) {
  return (
      row.repo
      // A real link into the
      // repo's own browse page, same jumpToOwnWorkspace() context-switch
      // the origin chip below carries (this session's repo/worktree is
      // the other jump-away point). #/repos/:id/browse
      // ALSO re-derives workspace via app.js's own updateContext() once
      // the route lands — harmless double-write to the same value, and a
      // safety net if that lookup ever changes shape, but the explicit
      // jump here is what makes the switch immediate and independent of
      // that fetch succeeding.
      ? el('a', {
          class: 'mono', href: `#/repos/${row.repo.id}/browse`,
          title: "Open this session's repo — switches your workspace context to match it.",
          onclick: () => jumpToOwnWorkspace(ctx, row.workspaceSlug),
        }, row.repo.repoKey)
      : el('span', { class: 'muted' }, '—'));
}

function updateSessionRow(tr, ctx, row, seen, canDelete, onDelete) {
  if (row._lineageHeadId) { updatePredecessorRow(tr, row, canDelete, onDelete); return; }
  const unread = isUnread(row, seen);
  const badges = sessionBadgeGroups(row, seen, { stateWordShown: true }); // sessionBadges.js — the one badge rule; the status badge says "idle"
  tr.className = unread ? 'orch-row-unread' : '';
  replace(tr,
    el('td', {},
      ...badges.lead,
      el('a', { href: `#/orchestrator/${encodeURIComponent(row.sessionId)}` }, row.title || row.sessionId),
      ...badges.title,
      // Unresolved delivery attempts (null at 0 / field absent).
      deliveryAttemptsChip(row),
      lineageChip(row),
      rotationFailedChip(row),
      rotationDeferredChip(row)),
    el('td', {}, repoLink(ctx, row)),
    el('td', {},
      statusBadge(row),
      ...badges.status),
    el('td', { title: row.updatedAt ?? '' }, fmtAgo(row.updatedAt)),
    el('td', {}, wakeButton(row, api), canDelete ? (isLineageCard(row) ? lineageDeleteButtons(row, onDelete) : deleteButton(row, onDelete)) : null));
}

// Exported for web/orchestratorBoard.test.mjs only (the
// "interrupted" badge test renders a real board row through this); no
// other module imports it.
export function sessionRowNode(ctx, row, seen, canDelete, onDelete) {
  const tr = el('tr', {});
  updateSessionRow(tr, ctx, row, seen, canDelete, onDelete);
  return tr;
}

// The Cockpit tree's row. The board's own row, in the shape a tree
// row has (boardTree owns the div; this fills it): the same badge rule, the same
// lineage chip, repo link, status badges, and the same Delete / Delete iteration /
// Delete lineage buttons wired to the same onDelete — they live here and
// nowhere else once List is gone. "Resume" is the row's `resumable` badge (a link
// into the session page, where the resume affordance lives), as in List. A plain
// click on the title picks the row for Peek (a modified click, middle click, or
// Enter on the picked row still opens the session page); the row's other links
// and buttons do their own thing (boardTree ignores clicks that land on them).
function treeTitleLink(row, onPick) {
  return el('a', {
    class: 'board-tree-row-title', href: `#/orchestrator/${encodeURIComponent(row.sessionId)}`,
    onclick: (ev) => {
      if (!onPick || ev.button > 0 || ev.ctrlKey || ev.metaKey || ev.shiftKey || ev.altKey) return;
      ev.preventDefault();
      onPick(row.sessionId);
    },
  }, row.title || row.sessionId);
}

// The chain line: one earlier iteration of a rotated lead, under its head's row while the chain is open. One line in the
// row's look: ↳ the title, its iteration, its state word, when it changed; its one action is "Delete iteration".
function treePredecessorLine(row, canDelete, onDelete, sel = null) {
  const picking = Boolean(sel?.active);
  const kept = picking ? sel.kept(row.sessionId) : null;
  const line = el('div', { class: 'orch-tree-pred' + (picking && sel.isOn(row.sessionId) ? ' sm-row-selected' : '') + (kept ? ' sm-row-kept' : ''),
    'data-lineage-head': row._lineageHeadId, 'data-session-id': row.sessionId },
    picking ? sel.box(row) : null,
    el('span', { class: 'orch-tree-pred-arrow muted', 'aria-hidden': 'true' }, '↳'),
    el('a', { class: 'orch-tree-pred-title', href: `#/orchestrator/${encodeURIComponent(row.sessionId)}`, title: row.title || row.sessionId }, row.title || row.sessionId),
    el('span', { class: 'ppr-chip orch-tree-pred-it' }, `iteration ${row.rotationIteration ?? '?'}`),
    treeStateChip(row),
    el('span', { class: 'orch-tree-pred-now muted' }, sessionNowWords(row)),
    el('span', { class: 'orch-tree-pred-sp' }),
    el('span', { class: 'orch-tree-age muted', title: row.updatedAt ?? '' }, clockWords(row.updatedAt)),
    picking ? keptNote(kept) : predecessorDeleteButton(row, canDelete, onDelete));
  return line;
}

// The row's state word: the kit's chip in the state's tone with its dot inside (the one table). On a session row
// the dot IS the row's one state dot (.child-chip-dot, coloured by the row's child-chip-state-* class; unread is
// its --unread ring, never a second dot); a chain line's chip has the kit's plain dot.
const CHIP_TONE = { warning: 'warn', info: 'work', provider: 'prov', critical: 'crit', good: 'good', neutral: '' };
function treeStateChip(row, { rowDot = false, unread = false } = {}) {
  const st = sessionStateOf(row);
  const tone = CHIP_TONE[st.tone] ?? '';
  const dot = rowDot
    ? el('span', { class: unread ? 'child-chip-dot child-chip-dot--unread' : 'child-chip-dot', 'aria-hidden': 'true' })
    : el('span', { class: `ppr-dot${tone ? ` ${tone}` : ''}`, 'aria-hidden': 'true' });
  return el('span', { class: `ppr-chip orch-tree-state${tone ? ` ${tone}` : ''}`, 'data-state': st.key,
    title: unread ? `${st.word} -- updated since you last opened it` : st.word }, dot, st.word);
}

// The tree's share of Select mode. `sel` is the board's view of the shared controller
// (ui/selectMode.js createSelectMode): active, box(row), isOn(id), kept(id) -> the predicted skip or null.
function keptNote(kept) {
  return kept ? el('span', { class: 'sm-kept sm-tree-kept muted', title: 'A delete leaves this session alone' }, `kept: ${kept.text}`) : null;
}

// ONE line per session, a grid of six cells:
//   title (Select's box, the title link, its chips) | state word | role | now | last change | the row's action
// The row's action is Delete (a lineage card: Delete iteration / Delete lineage); it shows on the row under the pointer, the row
// with the focus and the picked row (the CSS). Select mode swaps it for the "kept" note (the box is in the title cell).
// The state colour is the row's 3 px left edge (data-state), never colour alone: the word is the state cell.
function fillTreeRow(node, ctx, row, seen, canDelete, onDelete, onPick, sel = null) {
  const badges = sessionBadgeGroups(row, seen, { oneLine: true });
  const unread = Boolean(isUnread(row, seen));
  const picking = Boolean(sel?.active);
  const kept = picking ? sel.kept(row.sessionId) : null;
  const st = sessionStateOf(row);
  node.classList.toggle('orch-row-unread', unread);
  // the transcript tree's state class pair stays on the node (its rules and the older tests read it); no dot is drawn from it
  node.className = node.className.split(' ').filter((c) => c && !c.startsWith(CHILD_STATE_CLASS_PREFIX)).concat(childStateClass(row)).join(' ');
  node.dataset.state = st.key;
  node.title = row.title || row.sessionId;
  const role = bindingBadgeText(row);
  const line = el('div', { class: 'orch-tree-line' },
    el('span', { class: 'orch-tree-t' },
      picking ? sel.box(row) : null,
      treeTitleLink(row, onPick),
      lineageChip(row),
      ...badges.title,
      ...badges.status,
      deliveryAttemptsChip(row), // Same badge as the table row
      rotationFailedChip(row),
      rotationDeferredChip(row)),
    el('span', { class: 'orch-tree-st' }, treeStateChip(row, { rowDot: true, unread })),
    el('span', { class: 'orch-tree-role' }, role
      ? el('span', { class: 'ppr-chip', title: bindingTitle(row) || role }, role)
      : el('span', { class: 'muted', title: 'The session has no role' }, '—')),
    el('span', { class: 'orch-tree-now', title: sessionNowWords(row) }, sessionNowWords(row)),
    el('span', { class: 'orch-tree-age', title: row.updatedAt ? `The row's last change: ${row.updatedAt}` : "The row's last change" }, clockWords(row.updatedAt)),
    // Select mode swaps the per-row Delete buttons for the checkbox (one confirm for the lot); nothing else on the row moves.
    el('span', { class: 'orch-tree-actions' }, picking ? keptNote(kept) : (canDelete ? (isLineageCard(row) ? lineageDeleteButtons(row, onDelete) : deleteButton(row, onDelete)) : null)));
  const chain = row.lineage && expandedLineages.has(row.sessionId)
    ? el('div', { class: 'orch-tree-chain' }, ...row.lineage.predecessors.map((pred) => treePredecessorLine({ ...pred, _lineageHeadId: row.sessionId }, canDelete, onDelete, sel)))
    : null;
  node.classList.toggle('sm-row-selected', picking && sel.isOn(row.sessionId));
  node.classList.toggle('sm-row-kept', Boolean(kept));
  replace(node, line, chain);
}

// The Cockpit header's lead line, as text: "<lead title> · iteration N ·
// waiting 4m · 1 need you · 11 working". The lead is the Chief if there is one, else
// the root session with the most sessions under it (one that has none is no lead);
// the counts are over everything under it. With no lead the line is just the counts.
// `rows` are the lineage-collapsed rows on screen; `now` is injectable for tests.
export function cockpitLeadLine(rows, now = Date.now()) {
  const list = Array.isArray(rows) ? rows : [];
  if (!list.length) return '';
  const ids = new Set(list.map((r) => r.sessionId));
  const kids = new Map();
  for (const r of list) {
    const parent = r.parentSessionId ?? r.spawnedBySessionId ?? null;
    if (parent && ids.has(parent)) {
      if (!kids.has(parent)) kids.set(parent, []);
      kids.get(parent).push(r);
    }
  }
  const under = (id) => {
    const out = [];
    const seenIds = new Set([id]);
    const walk = (pid) => {
      for (const c of kids.get(pid) ?? []) {
        if (seenIds.has(c.sessionId)) continue;
        seenIds.add(c.sessionId);
        out.push(c);
        walk(c.sessionId);
      }
    };
    walk(id);
    return out;
  };
  const roots = list.filter((r) => {
    const parent = r.parentSessionId ?? r.spawnedBySessionId ?? null;
    return !(parent && ids.has(parent)) && (kids.get(r.sessionId)?.length ?? 0) > 0;
  });
  const chiefs = roots.filter((r) => String(r.role ?? '').toLowerCase() === 'chief');
  const pool = chiefs.length ? chiefs : roots;
  let lead = null;
  let leadUnder = [];
  for (const r of pool) {
    const below = under(r.sessionId);
    if (!lead || below.length > leadUnder.length) { lead = r; leadUnder = below; }
  }
  if (!lead) return countsText(countChildren(list));
  const iteration = lead.lineage?.iteration ?? lead.rotationIteration ?? null;
  const parts = [lead.title || lead.sessionId];
  if (iteration > 1) parts.push(`iteration ${iteration}`);
  if (lead.status === 'running' && lead.waiting?.since) {
    const sec = Math.max(0, (now - Date.parse(lead.waiting.since)) / 1000);
    if (Number.isFinite(sec)) parts.push(`waiting ${fmtDuration(sec)}`);
  }
  const counts = countsText(countChildren(leadUnder));
  if (counts) parts.push(counts);
  return parts.join(' · ');
}

// A group's rows are one per LINEAGE (the head); an expanded head is followed
// by its predecessors, oldest first, flagged so updateSessionRow renders them
// as read-only chain rows rather than as sessions of their own.
function withExpandedChains(rows) {
  const out = [];
  for (const row of rows) {
    out.push(row);
    if (row.lineage && expandedLineages.has(row.sessionId)) {
      for (const pred of row.lineage.predecessors) out.push({ ...pred, _lineageHeadId: row.sessionId });
    }
  }
  return out;
}

// Exported for web/orchestratorBoard.test.mjs only (chain-expansion rendering).
export function updateGroupRows(tbody, ctx, rowsIn, seen, canDelete, onDelete) {
  const rows = withExpandedChains(rowsIn);
  reconcileChildren(tbody, rows, (r) => r.sessionId, {
    create: (r) => sessionRowNode(ctx, r, seen, canDelete, onDelete),
    update: (tr, r) => updateSessionRow(tr, ctx, r, seen, canDelete, onDelete),
  });
}

// Replaces the old delegation graph (unstyled L/W SVG circles at fixed pixel constants)
// with sessionGraph.js's layered DOM-card + SVG-edge renderer: every
// session in the section now gets a graph node (not just ones with a
// worker — a standalone session is its own root card), expandable to
// turns -> tool-call groups/files/questions via the outline route.
//
// ONE createSessionGraph() instance per section, stashed on the holder
// node itself (`.__sessionGraph`, no precedent for this anywhere else in
// web/ — plain custom DOM-node property rather than a WeakMap/Map keyed
// elsewhere, since the holder's own lifetime already IS the graph's
// lifetime) so a later patch calls its `update(rows)` on the SAME
// instance instead of rebuilding one from scratch — sessionGraph.js's own
// expansion state (which sessions/turns are open) lives in that
// instance's closure, so this is what makes expansion survive a
// sessionStore.js patch tick rather than resetting on every poll.
//
// GRAPH × RELEASES: `opts` is the release → stage input ({ groups, catalog, changes, train })
// and is null for the Workspace grouping — then the graph gets `update(rows)` and nothing else, exactly
// as before the grouping existed.
//
// `hooks` ({ onPick, picked }, the board's pick) is given to every graph the board makes, so a click on a card PICKS it
// (shared with the Peek card and ?pick=) and "Expand turns" unfolds it; the bar of the graph carries the Fit button.
function updateGraphHolder(holder, ctx, rows, opts = null, hooks = null) {
  if (!holder.__sessionGraph) {
    const graph = createSessionGraph(ctx, hooks);
    holder.__sessionGraph = graph;
    const fitButton = el('button', {
      class: 'btn btn-small sg-fit', type: 'button', title: 'Brings the whole graph into the window', onclick: () => graph.fit(),
    }, 'Fit');
    // The graph's bar carries Expand graph (and, while expanded, the way back) before Fit
    holder.__expandButton = hooks?.onExpand ? el('button', {
      class: 'btn btn-small sg-expand-graph', type: 'button', onclick: () => hooks.onExpand(),
    }, 'Expand graph') : null;
    // The graph's title ("Sessions" + its count) is the header above the framed canvas, not a line inside it; the
    // canvas card is the body as it was (box: false). graph.hint is the count node the graph keeps up to date.
    holder.append(headedPanel({ title: 'Session graph', summary: graph.hint, actions: holder.__expandButton ? el('span', { class: 'sg-bar-actions' }, holder.__expandButton, fitButton) : fitButton, body: graph.element, box: false, className: 'orch-graph-panel' }).element);
  }
  if (holder.__expandButton) paintExpandButton(holder.__expandButton, hooks.expanded?.() === true);
  if (opts) holder.__sessionGraph.update(rows, opts);
  else holder.__sessionGraph.update(rows);
}

// The one button's words and state (the board repaints every graph's button when the state changes)
function paintExpandButton(btn, expanded) {
  btn.textContent = expanded ? 'Back to the board' : 'Expand graph';
  btn.setAttribute('aria-label', btn.textContent);
  btn.setAttribute('aria-pressed', expanded ? 'true' : 'false');
  btn.title = expanded
    ? 'Gives the page back: the other cards open as they were and the Peek card goes back under the graph (Esc does the same)'
    : 'Gives the graph the page: the other cards fold to their header line and the Peek card stands over the canvas (Esc leads back)';
}

function sectionHeaderNode(section) {
  const h = el('div', { class: 'orch-section-header' });
  updateSectionHeaderNode(h, section);
  return h;
}

function updateSectionHeaderNode(h, section) {
  replace(h, el('h2', {}, section.workspaceSlug || '(unknown workspace)',
    section.needsInput ? el('span', { class: 'orch-needs-input-badge' }, badge('info', 'needs input')) : null,
    el('span', { class: 'hint' }, `${section.rows.length} session${section.rows.length === 1 ? '' : 's'}`)));
}

// One workspace's worth of the Graph mode: sessionGraph.js's own sessionTree.js-backed
// graph over one section's rows. A delegation tree never crosses workspaces (a spawned
// worker is born into the same workspace as its lead) so per-section is the
// *correct* scope for the graph, not just a reuse convenience. (the List
// display this used to sit beside is gone; Lanes and the Cockpit have their own geometry.)
function buildSectionNode(ctx, section, showHeader, graphOpts = null, hooks = null) {
  const header = showHeader ? sectionHeaderNode(section) : null;
  const graphHolder = el('div', { class: 'orch-graph-holder' });
  updateGraphHolder(graphHolder, ctx, section.rows, graphOpts, hooks);
  const wrap = el('div', { class: 'orch-section' }, header, el('div', { class: 'orch-mode-slot' }, graphHolder));
  wrap.dataset.mode = 'graph';
  return wrap;
}

function updateSectionNode(wrap, ctx, section, showHeader, graphOpts = null, hooks = null) {
  if (showHeader) {
    const header = wrap.querySelector('.orch-section-header');
    if (header) updateSectionHeaderNode(header, section);
  }
  updateGraphHolder(wrap.querySelector('.orch-graph-holder'), ctx, section.rows, graphOpts, hooks);
}

// One section per workspace with live sessions, reordered by STATE rather than
// pinned alphabetically/statically: a workspace whose sessions currently
// need agent input rises toward the top. This is the actual anti-burying
// mechanism (sectioning alone could hide a needs-input session under an
// unrelated workspace further up the page) — the reordering IS the point,
// not a nice-to-have.
//
// Exported so orchestratorBar.js's bottom bar can reuse the exact same
// grouping/reordering rather than hand-rolling a second version that could
// silently drift from the page's: same sectioning, same
// state-driven raising — one mental model on both surfaces.
//
// Rows arrive from GET /api/agent-sessions?workspace=all already sorted
// `updated_at DESC` (Storage::list_agent_sessions_for_workspaces' own
// ORDER BY, AgentSessionStore.cpp) — grouping preserves that incoming
// order per workspace, so "activity-ordered within each section" falls
// out for free, no client-side re-sort of rows needed.
export function sectionsByWorkspace(rows) {
  const order = [];
  const byKey = new Map();
  for (const row of rows) {
    const key = row.workspaceId ?? row.workspaceSlug ?? 'unknown';
    let section = byKey.get(key);
    if (!section) {
      section = { workspaceId: row.workspaceId ?? null, workspaceSlug: row.workspaceSlug ?? null, rows: [] };
      byKey.set(key, section);
      order.push(section);
    }
    section.rows.push(row);
  }
  for (const section of order) section.needsInput = section.rows.some(sessionNeedsYou); // idle AND waiting for the user
  // Stable sort (ES2019+ guarantee, same one orchestratorBar.js's own
  // attentionRank sort already leans on): needs-input sections float to
  // the top; equal-need ties keep the order they arrived in above, which
  // is already activity order end to end. Reorder ANIMATION is explicitly
  // a later polish — this is plain re-sort-on-poll, no
  // transition, by design for this task.
  order.sort((a, b) => (b.needsInput ? 1 : 0) - (a.needsInput ? 1 : 0));
  return order;
}

function sectionKey(section) {
  return section.workspaceId ?? section.workspaceSlug ?? 'unknown';
}

export async function render(container, ctx) {
  // The crumb names the page inside the Orchestrator area, as Orchestrator › Sessions does.
  replace(ctx.crumbSlot, breadcrumb([{ label: 'Orchestrator', onClick: () => ctx.navigate?.('#/orchestrator') }, { label: 'Board' }]));

  // Quick-chat-tenant sessions are excluded
  // from the default board view by default -- this toggle is the reveal,
  // state lives in the URL same as every other filter this app's list
  // pages carry (workPlans.js's retiredGoalsToggle precedent).
  // sessionStore.js always fetches the includeQuick superset now
  // (one shared fetch for every consumer), so this toggle is a client-side
  // filter over that superset rather than a second network round trip --
  // same observable behavior (toggle -> re-navigate -> the correct set
  // shows), cheaper underneath.
  const hashQuery = new URLSearchParams(routeHash().split('?')[1] ?? '');
  // The route this board draws for (a pinned tab's, or null = the live address), taken inside the render
  // window; timers and promise callbacks below re-enter it before they write a route.
  const myRoute = currentRoute();
  const includeQuick = hashQuery.get('includeQuick') === '1';

  // The listing is the global, visibility-filtered one (the backend
  // resolves a non-admin's `all` to their own membership set, ApiRoutes.cpp — same
  // page for everyone, no separate admin-only route). The
  // old `?focus=` bar IS the scope now. All -> the sections exactly as
  // `?workspace=all` always gave them; a workspace -> that workspace's section; a
  // repo -> that section's rows narrowed on row.repo.repoKey. All three are
  // client-side filters over the one `workspace=all` fetch, so changing the scope
  // needs no second request. A scope change re-renders the page (the router does,
  // for a pick in the tree / picker / chip), and this render reads it again.
  const scope = currentScope(ctx);
  const focusWorkspace = scopeWorkspace(scope);
  const focusRepo = scopeRepoKey(scope);
  const inFocusRow = (row) => rowInScope(scope, row);

  const filterInput = el('input', { type: 'search', placeholder: 'Filter by title, session id, or repo…', 'aria-label': 'Filter sessions', 'data-shortcut-focus': '' });
  const focusBar = el('div', {});
  const modeToggleSlot = el('div', {});
  const results = el('div', { class: 'spacer-top orch-groups' });
  const emptyNotice = el('p', { class: 'muted', hidden: true });
  // finished-a-while-ago rows (the daemon's `stale`
  // flag) are not drawn like live ones: they sit collapsed, per lead, under the
  // live board, with no live controls. One slot, mounted after the empty notice
  // in every geometry; renderRows() feeds it from the same store rows.
  const staleView = staleSessionsView({ isAdmin: Boolean(ctx.state?.me?.isAdmin) });
  // A slot, not part of `results`
  // (sessionStore-driven reconcileChildren territory): this card's own
  // data comes from a DIFFERENT endpoint on a one-shot fetch, not the
  // session-list poll, so it's populated independently below.
  const worktreeCardSlot = el('div', {});

  // The page is a flow-mode panel host. The nodes below (filter
  // card, focus bar, results, empty notice, the two card slots) are built here,
  // once, and the panels only MOUNT them: the store subscription, lineage sync,
  // onDelete and applyFilter work on these nodes whether or not the panel that
  // holds them is open (a keepMounted panel keeps its body, collapsed or hidden).
  // Header decoration (badge, summary line) is remembered per panel id and fanned out
  // to whichever host(s) the current geometry has, so a mode switch (which builds new
  // hosts) can replay it. The kit ignores an id its host does not have.
  const decor = (() => {
    const badges = new Map();
    const summaries = new Map();
    let hosts = [];
    return {
      setBadge(id, b) { badges.set(id, b ?? null); for (const h of hosts) h.setBadge(id, b); },
      setSummary(id, content) { summaries.set(id, content ?? null); for (const h of hosts) h.setSummary(id, content); },
      attach(list) {
        hosts = list;
        for (const [id, b] of badges) for (const h of hosts) h.setBadge(id, b);
        for (const [id, c] of summaries) for (const h of hosts) h.setSummary(id, c);
      },
    };
  })();
  let geometry = null; // { nodes, destroy } — the Graph shell, Lanes or the Cockpit, whichever the mode shows
  let tree = null;     // the Cockpit's boardTree (null in the other geometries)
  let peek = null;     // the Cockpit's Peek panel (null while the panel is collapsed/hidden or outside the Cockpit)
  let lanesView = null; // Lanes: { host, laneHost, ... } (null in the other geometries)
  let storeLoaded = false;
  // The pick (Cockpit): kept in the address as ?pick=<sessionId>; nothing picks by itself.
  let picked = hashQuery.get('pick') || null;

  // The display toggle (Graph | Cockpit; Lanes is hidden). `mode` is
  // local render() state (not re-read from localStorage on every poll —
  // only on navigating to this page fresh), same lifetime as
  // `focusWorkspace` above; a click persists it (saveMode) and re-renders
  // this bar plus the section content, no full page reload/re-navigate
  // needed the way includeQuickToggle's checkbox uses ctx.navigate for.
  // ?mode= / ?group= in the address (a link) are stored first, then dropped from the query this page
  // writes back (writePickToAddress), so they act once.
  const linkMode = modeFromQuery(hashQuery);
  const linkGroup = groupFromQuery(hashQuery);
  if (linkMode) saveMode(linkMode);
  if (linkGroup) saveGroupBy(linkGroup);
  let linkInAddress = hashQuery.has('mode') || hashQuery.has('group');
  hashQuery.delete('mode');
  hashQuery.delete('group');
  // ?expand=1|0 in the address is stored first (a link to the expanded graph opens the Graph); then the stored value stands.
  // While expanded the address keeps expand=1 (writePickToAddress), so a reload or a shared link restores the state.
  const linkExpand = expandFromQuery(hashQuery);
  if (linkExpand === true) saveMode('graph');
  if (linkExpand !== null) saveExpanded(linkExpand);
  if (linkExpand === false) hashQuery.delete('expand');
  let mode = loadMode();
  let expandedFlag = loadExpanded(); // the stored/linked wish; the graph is expanded only while Display = Graph (graphExpanded())
  if (expandedFlag && mode === 'graph') hashQuery.set('expand', '1'); else hashQuery.delete('expand');
  const graphExpanded = () => expandedFlag && mode === 'graph';

  // The board's own width. Known at once when the container has been laid out
  // (clientWidth), otherwise "wide" until the observer below reports. `gateOwnWidth` is the gate
  // panel's own width (null until it has been measured and while its panel is not on screen).
  let narrow = typeof container.clientWidth === 'number' && container.clientWidth > 0 && container.clientWidth < NARROW_BELOW_PX;
  let gateOwnWidth = null;
  container.setAttribute(WIDTH_ATTR, narrow ? 'narrow' : 'wide');
  container.classList?.add(BOARD_V2_CLASS);

  // "Group by": the second control of the Graph and the Cockpit (drawn while either is shown).
  let groupBy = loadGroupBy();
  // The "Hide ended" toggle of the Graph and the Cockpit (per browser, one key for both). hiddenEnded is
  // what renderRows last left out, for the toggle's number and the org nodes' "N hidden" chip.
  let hideEndedOn = loadHideEnded();
  let hiddenEnded = [];
  // Does a chart govern the rows on screen (orgLoader.status, set by renderRows)? Until the lists are read, and
  // while none does, the "Org chart" button is disabled and a stored 'org' is drawn as 'workspace'.
  let orgControl = { state: 'unknown', slugs: [] };
  const orgAvailable = () => orgControl.state === 'ok';
  const shownGroup = () => (groupBy === 'org' && !orgAvailable() ? 'workspace' : groupBy);
  const orgWorkspaceWords = () => (orgControl.slugs.length === 1 ? orgControl.slugs[0] : 'the workspaces on this board');
  function orgButtonTitle() {
    if (orgControl.state === 'none') return `No org chart governs ${orgWorkspaceWords()}. Pick or import one under Organisation.`; // ORG-M2-3
    if (orgControl.state === 'failed') return `The org charts of ${orgWorkspaceWords()} could not be read.`;
    if (orgControl.state === 'unknown') return 'Looking for an org chart…';
    return mode === 'graph'
      ? 'Order the sessions by the org chart: chart nodes as regions, each session a card in the region of its node.'
      : 'Order the sessions by the org chart: one block per chart, its nodes as headers, the sessions under their node.';
  }
  function renderModeToggle() {
    const shown = shownGroup();
    // The controls stand in the Sessions card (both Displays), each switch named ("Display", "Group by") in the card's look
    replace(modeToggleSlot, el('div', { class: 'orch-mode-toggle', role: 'group', 'aria-label': 'Display' },
      el('span', { class: 'orch-mode-toggle-label muted' }, 'Display'),
      ...MODES.map((m) => el('button', {
        class: 'btn btn-small' + (mode === m ? ' active' : ''), type: 'button', 'data-mode': m,
        'aria-pressed': mode === m ? 'true' : 'false',
        onclick: () => selectMode(m),
      }, MODE_LABEL[m]))),
      mode === 'cockpit' || mode === 'graph'
        ? el('div', {
          class: 'orch-group-toggle', role: 'group', 'aria-label': 'Group by',
          title: 'Group the session tree of the Graph and Cockpit by workspace, by release → stage or by org chart.',
        }, el('span', { class: 'orch-group-toggle-label muted' }, 'Group by'),
        ...GROUPS.map((g) => el('button', {
          class: 'btn btn-small' + (shown === g ? ' active' : ''), type: 'button', 'data-group': g,
          'aria-pressed': shown === g ? 'true' : 'false',
          disabled: g === 'org' && !orgAvailable(),
          title: g === 'org' ? orgButtonTitle() : null,
          onclick: () => selectGroupBy(g),
        }, GROUP_LABEL[g])))
        : null,
      mode === 'cockpit' || mode === 'graph' ? hideEndedButton() : null);
  }
  // The one toggle; its label carries the number of ended sessions left out (loaded rows only).
  function hideEndedButton() {
    const btn = el('button', { class: 'btn btn-small orch-hide-ended', type: 'button', 'data-hide-ended': 'toggle', onclick: () => selectHideEnded(!hideEndedOn) });
    paintHideEnded(btn);
    return btn;
  }
  function paintHideEnded(btn = modeToggleSlot.querySelector?.('.orch-hide-ended')) {
    if (!btn) return;
    const hiddenCount = focusWorkspace ? hiddenEnded.filter(inFocusRow).length : hiddenEnded.length;
    const words = hideEndedWords(hideEndedOn, hiddenCount);
    btn.classList.toggle('active', hideEndedOn);
    btn.setAttribute('aria-pressed', hideEndedOn ? 'true' : 'false');
    btn.title = words.title;
    replace(btn, words.label);
  }
  function selectHideEnded(on) {
    hideEndedOn = on;
    saveHideEnded(on);
    renderRows();
    paintHideEnded();
  }
  renderModeToggle();

  // The one info line of the no-chart state (ORG-M2-3): only while every chart list was read and none governs,
  // until it is dismissed (per browser). It is a node of its own, put before the geometry's anchor (the toolbar row / the
  // Cockpit's work area) while it shows and taken out otherwise, so a board with a chart carries nothing for it.
  let orgHint = null;
  let orgHintSig = null;
  const orgHintDismissed = () => { try { return readKey(ORG_HINT_KEY) === 'dismissed'; } catch { return false; } };
  function paintOrgHint() {
    const anchor = geometry?.hintAnchor ?? null;
    if (orgControl.state !== 'none' || orgHintDismissed() || !anchor?.parentNode) { orgHint?.remove(); return; }
    const words = orgWorkspaceWords();
    if (!orgHint || orgHintSig !== words) {
      orgHintSig = words;
      const fresh = el('div', { class: 'orch-org-hint', role: 'note' },
        el('span', { class: 'orch-org-hint-glyph', 'aria-hidden': 'true' }, 'ⓘ'),
        el('span', { class: 'orch-org-hint-text' }, 'No org chart governs ', orgControl.slugs.length === 1 ? el('b', {}, words) : words,
          ' — sessions are ordered by delegation, as ever. To order by a chart, pick or import one under ',
          el('a', { href: ORG_PAGE_HASH }, 'Organisation'), '.'),
        el('button', {
          class: 'orch-org-hint-close', type: 'button', 'aria-label': 'Dismiss', title: 'Dismiss — this browser will not show the line again',
          onclick: () => {
            try { writeKey(ORG_HINT_KEY, 'dismissed'); } catch { /* storage full/disabled -- dismissed for this page view only */ }
            orgHint?.remove();
          },
        }, '×'));
      orgHint?.remove();
      orgHint = fresh;
    }
    if (orgHint.parentNode !== anchor.parentNode || orgHint.nextSibling !== anchor) anchor.parentNode.insertBefore(orgHint, anchor);
  }
  // The glance strip: five tiles under the header, in every geometry (boardHead below). Its inputs are what
  // the board already holds: renderRows sets `glanceInput` from the store's rows and the chart loader's entries, the attention
  // derivation gives "Needs you", and loadGoverns answers "Governed by". Nothing here polls: the governs read happens
  // when the set of workspaces on screen changes (loadGoverns caches it 60 s), never per render and never on a timer.
  const glanceInput = { read: 0, live: [], quick: { count: 0, shown: includeQuick }, overCap: null };
  let governsAnswers = null; // null until read: [{ workspaceSlug, result }]
  let governsSig = null;
  let governsStopped = false;
  const glance = glanceStrip({ onAction: (action) => glanceAction(action) });
  function paintGlance() {
    glance.update(boardTiles({ ...glanceInput, needs: attentionResult.needs, governs: governsAnswers }));
  }
  function syncGoverns(slugs) {
    const sig = slugs.join('|');
    if (sig === governsSig) return;
    governsSig = sig;
    Promise.all(slugs.map((slug) => loadGoverns(slug).then((result) => ({ workspaceSlug: slug, result }))))
      .then((answers) => {
        if (governsStopped || sig !== governsSig) return;
        governsAnswers = answers;
        paintGlance();
        paintGovernsLine();
      }, () => { /* loadGoverns never throws; nothing to paint */ });
  }
  // The card of a panel (the toolbar's buttons carry data-panel-id too, and stand earlier in the page: a scroll to "the first node
  // with that id" would land on the button, not the card).
  const panelCard = (id) => [...(container.querySelectorAll?.('.panel') ?? [])].find((p) => p.getAttribute?.('data-panel-id') === id) ?? null;
  function glanceAction(action) {
    if (action?.href) { ctx.navigate?.(action.href); return; }
    if (action?.quick) { setIncludeQuick(!includeQuick); return; }
    if (action?.group === 'org') {
      if (orgAvailable() && groupBy !== 'org') selectGroupBy('org');
      panelCard('sessions')?.scrollIntoView?.({ block: 'start', behavior: 'smooth' });
      return;
    }
    if (action?.panel) {
      geometry?.reveal?.(action.panel);
      panelCard(action.panel)?.scrollIntoView?.({ block: 'start', behavior: 'smooth' });
    }
  }

  // With Group by = Org chart and two charts or more governing: one info line above the Sessions panel, where the
  // no-chart line (paintOrgHint) sits; the two never show together (that one needs no chart, this one two).
  let governsLine = null;
  let governsLineSig = null;
  function paintGovernsLine() {
    const anchor = geometry?.hintAnchor ?? null;
    const governing = Array.isArray(governsAnswers) ? governingCharts(governsAnswers) : [];
    const parts = shownGroup() === 'org' ? governsLineParts(governing, { workspaces: new Set(governing.map((g) => g.workspaceSlug)).size }) : null;
    if (!parts || !anchor?.parentNode) { governsLine?.remove(); return; }
    const sig = JSON.stringify(parts);
    if (!governsLine || sig !== governsLineSig) {
      governsLineSig = sig;
      governsLine?.remove();
      governsLine = governsLineNode(parts, { href: ORG_PAGE_HASH });
    }
    if (governsLine.parentNode !== anchor.parentNode || governsLine.nextSibling !== anchor) anchor.parentNode.insertBefore(governsLine, anchor);
  }

  // Called by renderRows with the loader's answer: the control and the info line are repainted only when it moved.
  function setOrgControl(next) {
    const moved = next.state !== orgControl.state || next.slugs.join('|') !== orgControl.slugs.join('|');
    orgControl = next;
    if (moved) renderModeToggle();
    paintOrgHint();
  }

  function selectGroupBy(next) {
    if (next === groupBy) return;
    if (next === 'org' && !orgAvailable()) return; // the disabled button: nothing to pick
    groupBy = next;
    saveGroupBy(groupBy);
    dropLinkFromAddress();
    renderModeToggle();
    renderRows();
  }

  // Each mode is its own geometry (a different panel set, so a different stored
  // layout). Moving between modes tears down the hosts of the current one and builds
  // the other's. The store subscription, the filter, the workspace focus, New session,
  // onDelete and the gate / attention / worktrees controllers all live outside them.
  function selectMode(next) {
    if (next === mode) return;
    if (select.selecting && next !== 'cockpit') select.leave();
    if (next !== 'graph' && expandedFlag) { expandedFlag = false; saveExpanded(false); hashQuery.delete('expand'); linkInAddress = true; } // the expanded graph is a state of Display = Graph
    mode = next;
    saveMode(mode);
    dropLinkFromAddress();
    renderModeToggle();
    buildGeometry();
    renderRows();
  }

  // The launch route itself requires admin (Mcp/ApiRoutes.cpp's own
  // require_admin) — never offer a button a non-admin principal's click
  // would just 403 on. Unaffected by this task: the composer still reads
  // ctx.state.workspace only as a pre-fill, the picker itself still
  // requires an explicit workspace+repo before it'll launch (launchSession.js,
  // the same rule) — this page never passes it a silent default.
  const newSessionBtn = ctx.state.me?.isAdmin
    ? el('button', { class: 'btn btn-primary', type: 'button', onclick: () => openLaunchSessionModal(ctx) }, 'New session')
    : null;

  // Same admin gate as launch — the DELETE route itself requires admin
  // (Mcp/ApiRoutes.cpp), so a non-admin never even sees the button.
  const canDelete = Boolean(ctx.state.me?.isAdmin);

  let latestRows = [];

  // --- Select mode in the Cockpit tree -------------------------------------
  // The Sessions page's Select mode (ui/selectMode.js createSelectMode), mounted on the tree. The tree stays generic:
  // this board hands it renderRow (fillTreeRow, which draws the checkbox) and owns the chip bar + the sticky strip in
  // two slots around it. The rows the chips tick are the tree's own: every card on screen (focus and filter applied)
  // plus the earlier iterations folded into a lineage card; a ticked iteration opens its chain so it can be seen.
  let selectRows = [];       // set by paintCockpit: the cards drawn + their folded iterations, in the order drawn
  let selectOrder = [];      // the ids in the order drawn (shift-click ranges): a card, then its open chain
  let selectSkips = new Map();
  let selectSignature = null;
  const selectBar = el('div', { class: 'sm-tree-bar' });
  const selectStrip = el('div', { class: 'sm-tree-strip-slot' });
  const knownSessionRows = () => {
    const out = new Map();
    for (const r of lineageRows()) out.set(r.sessionId, r);
    for (const r of latestRows) out.set(r.sessionId, r);
    return [...out.values()];
  };
  const select = createSelectMode({
    rows: () => selectRows,
    known: knownSessionRows,
    orderedIds: () => selectOrder,
    redraw: () => renderRows(),
    isLive: () => shownInDocument(selectBar), // a hidden pinned tab's board leaves Escape to the live tab
    onTicks: (ticked) => {
      for (const r of selectRows) {
        if (r.lineage && r.lineage.predecessors.some((p) => ticked.has(p.sessionId))) expandedLineages.add(r.sessionId);
      }
    },
    afterBatch: async ({ deleted }) => {
      // Optimistic, as the per-row Delete is: the store's next poll confirms it. A lineage that lost an iteration is re-read.
      const lineages = new Set(knownSessionRows().filter((r) => deleted.has(r.sessionId) && r.lineageId).map((r) => r.lineageId));
      latestRows = latestRows.filter((r) => !deleted.has(r.sessionId));
      for (const id of lineages) forgetLineage(id);
      if (lineages.size) syncLineages(latestRows);
      await select.loadSkipInputs();
      renderRows();
    },
  });
  // The tree row's view of it (fillTreeRow reads this; `kept` = the skip the delete predicts for the row).
  const treeSelect = {
    get active() { return select.selecting; },
    box: (row) => select.box(row, { extraClass: 'sm-tree-box' }),
    isOn: (id) => select.isSelected(id),
    kept: (id) => selectSkips.get(id) ?? null,
  };

  // The attention panel. The slot is built once and repainted when
  // its inputs change (rows from the store below; threads, questions, plan
  // titles and jobs from the feed); the panel's badge and header line are
  // decoration through the host, whether or not the panel is open.
  const attentionSlot = el('div', {});
  let attentionSignature = null;
  let attentionResult = { needs: [], look: [] }; // the last derivation (Lanes joins it per lane)
  function openThreadInRail(threadId) {
    import('./inboxTenant.js').then((m) => m.openThread(threadId)).catch(() => { runIn(myRoute, () => navigateHash('#/inbox')); });
  }
  function railAvailable() {
    return typeof window !== 'undefined' && window.innerWidth > RAIL_MIN_VIEWPORT;
  }
  function repaintAttention() {
    const feedState = attentionFeed.state;
    // Focus on one workspace narrows every input the way it narrows the
    // sections: rows, questions, threads, and the jobs of those rows.
    // (A repo scope narrows the rows, and through them the jobs; questions and threads
    // carry no repo, so they stay at the workspace.)
    const inFocus = (slug) => inScopeWorkspace(scope, slug);
    const rows = visibleRows().filter((r) => !r.stale && inFocusRow(r));
    const rowIds = new Set(rows.map((r) => r.sessionId));
    const result = deriveAttention({
      rows,
      jobs: focusWorkspace ? feedState.jobs.filter((j) => rowIds.has(j.sessionId)) : feedState.jobs,
      threads: feedState.threads.filter((t) => inFocus(t.workspaceSlug)),
      questions: feedState.questions.filter((q) => inFocus(q.workspace_id)),
      reportSeen: seenMap(CHILD_REPORT_SEEN_KEY).load(),
      jobsSeenAt: gate.seenAt() ?? null, // stamped by the gate panel when it is expanded (key kaarne.orchestratorBoard.gateSeen)
      planTitles: feedState.planTitles,
    });
    const signature = JSON.stringify(result);
    if (signature === attentionSignature) return;
    attentionSignature = signature;
    attentionResult = result;
    // The Needs you panel's one leaf card (.surf); in Graph it sits under no card-system root and nothing reads it.
    replace(attentionSlot, attentionPanel({ result, openThread: openThreadInRail, railAvailable, card: true }));
    decor.setBadge('attention', attentionBadge(result));
    decor.setSummary('attention', attentionSummary(result));
    paintGlance(); // The Needs you tile reads the same derivation
    repaintLanes(); // a lane's items and badge come from this derivation
  }
  const attentionFeed = createAttentionFeed({
    api, getMe: () => ctx.state.me,
    questionsStore, // The open questions are the shared feed's one read (the rail's panel reads the same), never a second poll
    onChange: () => {
      repaintAttention();
      // The org grouping counts the feed's open questions ("N waiting for you", "N to rule"): a read that moved
      // them repaints it, on the feed's own cadence (no question read of the board's own)
      const sig = orgQuestionSig();
      if (sig === orgQuestionsDrawn) return;
      orgQuestionsDrawn = sig;
      if (shownGroup() === 'org' && (mode === 'cockpit' || mode === 'graph')) renderRows();
    },
  });
  // What orgGroupsOf last counted: the open questions by (id, workspace, ruler, tier).
  let orgQuestionsDrawn = '';
  const orgQuestionSig = () => JSON.stringify(attentionFeed.state.questions.map((q) => [q.question_id, q.workspace_id, q.status, q.ruled_by ?? null, q.tier ?? null]));

  // The gate panel's controller is built up front and polls from the
  // page's mount (the panel is keepMounted because the list drives its badge and
  // the attention panel's failed-job rows); the panel only MOUNTS its node.
  // The list it polls is also the attention feed's jobs (feed.setJobs).
  let trainText = '';
  const gate = createGatePanel({
    api,
    getRows: () => latestRows,
    onChange: ({ jobs, badge: gateBadge, summary }) => {
      // The release grouping's train line is this same summary text (one poll, many readers).
      if (summary !== trainText) {
        trainText = summary;
        if (groupBy === 'release' && mode === 'cockpit') tree?.update({ train: trainText });
        else if (groupBy === 'release' && mode === 'graph') renderRows(); // the graph's release headers carry the same train line
      }
      decor.setBadge('gate', gateBadge);
      decor.setSummary('gate', summary);
      attentionFeed.setJobs(jobs);
      peek?.refresh(); // its build-job lines read this list
      repaintLanes(); // a lane's build jobs
    },
  });

  function visibleRows() {
    return includeQuick ? latestRows : latestRows.filter((r) => !r.isQuick);
  }

  // The org charts behind "Group by → Org chart" (createOrgChartLoader above): the list through the Organisation
  // page's own helper (strict, so a failed read is told apart from "no chart"), one chart through the same route that page
  // reads. A load that lands repaints the board once.
  let sessionsSummary = ''; // the `sessions` panel's header line, as renderRows last set it
  const orgLoader = createOrgChartLoader({
    listCharts: (slug) => loadOrgCharts(slug, { strict: true }),
    getChart: (slug, name) => api.get(`/api/workspaces/${encodeURIComponent(slug)}/org-charts/${encodeURIComponent(name)}`, { fresh: true }),
    onChange: () => renderRows(), // never after teardown: the loader is stopped there
  });

  // Delete now REFUSES server-side while any descendant is still live
  // (ApiRoutes.cpp's own DELETE route, 409 "conflict"); it never silently
  // cascade-deletes. A running lead with live workers used to just get
  // stopped-then-purged by this same button with no warning about what
  // else was about to die with it — this is that same "stop-confirmation"
  // surface, extended (not a parallel dialog) to name the live count up
  // front and, on confirm, run the cascade STOP (POST .../stop, which
  // itself cascades the whole subtree deepest-first) before the
  // delete that follows, so the backend's own refusal is never actually
  // hit in the ordinary click-through path.
  //
  // `scope` is 'iteration' (the default: this one row, the
  // server splices the chain) or 'lineage' (every iteration of a rotated
  // session: DELETE ...?lineage=1, the confirm names the iteration/transcript
  // count, and a running card is STOPPED — the head, which is the only row that
  // can be running — before the server is asked, because the lineage delete is
  // refused while anything in it is live). Wording and request shapes live in
  // lineageDelete.js (unit-tested there).
  async function onDelete(row, scopeIn) {
    const scope = normalizeScope(row, scopeIn);
    const label = row.title || row.sessionId;
    const running = row.status === 'running';
    let liveDescendantCount = 0;
    if (running) {
      // Best-effort probe — under= is the subtree filter, scoped to
      // status=running so a long-dead descendant row never inflates the
      // count. A failure here (e.g. offline) just falls back to the
      // plain single-session confirm below; the backend's own delete
      // refusal is still the real safety net either way, not this count.
      // A lineage card's children may hang off ANY
      // iteration (spawned_by is the iteration that delegated), so a lineage
      // delete probes every member id; a single-iteration delete only its own.
      // The stop/delete below still targets the HEAD (`row`).
      try {
        const seenIds = new Set();
        const probeIds = scope === 'lineage' ? (row.lineage?.memberIds ?? [row.sessionId]) : [row.sessionId];
        for (const memberId of probeIds) {
          const descendants = await api.get(
            `/api/agent-sessions?workspace=all&status=running&under=${encodeURIComponent(memberId)}`);
          for (const d of Array.isArray(descendants) ? descendants : []) seenIds.add(d.sessionId);
        }
        liveDescendantCount = seenIds.size;
      } catch { /* best-effort, see comment above */ }
    }
    let iterationCount = 1;
    if (scope === 'lineage') {
      // The server's own member list is the exact transcript count (a spliced
      // chain has fewer rows than its head's iteration number).
      let members = null;
      if (row.lineageId) {
        try { members = await api.get(lineageListPath(row.lineageId), { fresh: true }); } catch { /* fall back to the card's ids */ }
      }
      iterationCount = lineageIterationCount(row, members);
    }
    const iteration = row.lineage ? row.lineage.iteration : (row._lineageHeadId ? (row.rotationIteration ?? null) : null);
    const ok = await confirm({
      title: scope === 'lineage' ? 'Delete this lineage?' : (running ? 'Stop and delete this session?' : 'Delete this session?'),
      body: deleteConfirmMessage({ scope, label, running, liveDescendantCount, iterationCount, iteration }),
      confirmLabel: running ? 'Stop and delete' : 'Delete',
      danger: true,
    });
    if (!ok) return;
    if (needsStopFirst({ scope, running, liveDescendantCount })) {
      try {
        await api.post(`/api/agent-sessions/${encodeURIComponent(row.sessionId)}/stop`, {});
      } catch (e) {
        toast(friendlyMessage(e), { kind: 'critical' });
        return;
      }
    }
    try {
      await api.del(deletePath(row.sessionId, scope));
      // Optimistic: drop it from the local snapshot and re-reconcile right
      // away rather than waiting out the store's next poll (up to ~4s,
      // this page's own `active: true` cadence) — the store's own next
      // poll will confirm the same removal from the server/mock and is a
      // harmless no-op against DOM that's already gone.
      const removed = idsRemovedBy(row, scope);
      latestRows = latestRows.filter((r) => !removed.has(r.sessionId));
      // The chain changed without its head changing (or went away entirely):
      // drop the cached lineage so the next sync refetches the survivors.
      if (row.lineageId) { forgetLineage(row.lineageId); syncLineages(latestRows); }
      renderRows();
      toast(`Deleted "${label}".`, { kind: 'good' });
    } catch (e) {
      // 409 = the server's own refusal (running / held worktree / live descendant): the row stays.
      toast(deleteErrorNotice(e, label, friendlyMessage(e)), { kind: 'critical' });
    }
  }

  // "Show all workspaces": the scope goes to All. The app's setScope stores it and repaints
  // the page (route()); without one (a view mounted outside the router) the scope module is
  // asked directly and the page refreshes through ctx.refresh.
  function showAllWorkspaces() {
    if (typeof ctx.setScope === 'function') { ctx.setScope({ kind: 'all' }); return; }
    storeScope({ kind: 'all' });
    ctx.refresh?.();
  }

  // The workspace focus bar (both geometries) and the sections it leaves in view.
  function paintFocus(sections) {
    if (!focusWorkspace) {
      replace(focusBar, []);
      return sections;
    }
    const otherCount = sections.filter((s) => s.workspaceSlug !== focusWorkspace).length;
    replace(focusBar, el('div', { class: 'card orch-focus-bar' },
      el('span', {}, 'Focused on ', el('strong', {}, scopeWords(scope))),
      el('button', {
        class: 'btn btn-small', type: 'button', onclick: showAllWorkspaces,
      }, otherCount > 0 ? `Show all workspaces (${otherCount} more)` : 'Show all workspaces')));
    const match = sections.find((s) => s.workspaceSlug === focusWorkspace);
    if (!match) return [];
    if (!focusRepo) return [match];
    // A repo scope: the workspace's section, narrowed on the sessions' repo.
    const rows = match.rows.filter(inFocusRow);
    return rows.length ? [{ ...match, rows, needsInput: rows.some(sessionNeedsYou) }] : [];
  }

  // The store-driven repaint. Rebuilds/patches the section
  // tree via reconcileChildren (keyed on workspaceId — insert/patch/remove,
  // never a full teardown of unaffected sections), then reapplies whatever
  // filter is currently active (applyFilter() below is independent of this
  // — it just needs the DOM it patches over to already reflect the latest
  // rows).
  function renderRows() {
    const seen = loadSeenMap();
    // One card per lineage: fold rotated predecessors into their head and
    // re-parent every iteration's delegation children onto the head BEFORE
    // sectioning/grouping/graphing (sessionTree.js's collapseLineages).
    const collapsed = collapseLineages(visibleRows(), lineageRows(), { pendingLineages: pendingLineages() });
    // Stale rows leave the board proper (graph / lanes / tree) for the stale block.
    const { live: notStale, stale: staleRows } = partitionStale(collapsed);
    // With the toggle on, the ended rows (killed / exited) leave the Graph and the Cockpit too.
    const ended = hideEndedOn && (mode === 'graph' || mode === 'cockpit') ? hideEnded(notStale) : { shown: notStale, hidden: [] };
    const shown = ended.shown;
    hiddenEnded = ended.hidden;
    paintHideEnded();
    // While the Cockpit is in Select mode the stale rows stay in the tree (starred), so the Stale ★ rule and the
    // boxes reach them; otherwise they sit in the stale block, as always.
    // In the Graph the stale rows are drawn nowhere (the block is not mounted there) and are not counted in the card's line.
    const selectingTree = mode === 'cockpit' && select.selecting;
    const drawsStale = mode !== 'graph';
    staleView.update(selectingTree || !drawsStale ? [] : staleRows, { allRows: collapsed, focusWorkspace, focusRepo, needle: filterInput.value, matches: rowMatchesFilter });
    // The `sessions` panel's header line ("1 need you · 12 working · 3 done")
    // over the lineage-collapsed visible rows — decoration only, the panel's
    // state is never touched from here.
    // (Over the scope's rows: a workspace or repo scope does not count the other workspaces' sessions.)
    const countedRows = focusWorkspace ? shown.filter(inFocusRow) : shown;
    const countedStale = focusWorkspace ? staleRows.filter(inFocusRow) : staleRows;
    const countedHidden = focusWorkspace ? hiddenEnded.filter(inFocusRow) : hiddenEnded;
    sessionsSummary = [countedRows.length ? countsText(countChildren(countedRows)) : '', countedStale.length && drawsStale ? `${countedStale.length} stale` : '', countedHidden.length ? `${countedHidden.length} hidden` : ''].filter(Boolean).join(' · ');
    decor.setSummary('sessions', sessionsSummary);
    // The chart lists of the workspaces in scope (the "Org chart" button), and — only while the Cockpit or the Graph
    // draws the org grouping — the chart documents with their live counts. Never per render: orgLoader.sync
    // fetches on a change only.
    // The rows asked about are the ones the tree may draw: the scope's, with the stale ones while Select mode keeps them in.
    const orgRows = selectingTree ? (focusWorkspace ? collapsed.filter(inFocusRow) : collapsed) : countedRows;
    const orgSlugs = focusWorkspace ? [focusWorkspace] : [];
    orgLoader.sync(orgRows, { details: groupBy === 'org' && (mode === 'cockpit' || mode === 'graph'), slugs: orgSlugs });
    setOrgControl(orgLoader.status(orgRows, { slugs: orgSlugs }));
    repaintAttention();
    // The glance strip over the scope's rows — what the store read, what runs on the board, the quick chats it hides;
    // the over-cap nodes only from chart documents the loader already holds (null: none held, the tile says so).
    const readRows = focusWorkspace ? latestRows.filter(inFocusRow) : latestRows;
    glanceInput.read = readRows.length;
    glanceInput.live = countedRows.filter((r) => r.status === 'running');
    glanceInput.quick = { count: readRows.filter((r) => r.isQuick).length, shown: includeQuick };
    const heldCharts = orgLoader.entries(orgRows);
    glanceInput.overCap = heldCharts.length ? overCapNodes(heldCharts) : null;
    syncGoverns([...new Set([...orgRows.map((r) => r.workspaceSlug), ...orgSlugs].filter(Boolean))].sort());
    paintGlance();
    paintGovernsLine();
    if (mode === 'cockpit') { paintCockpit(selectingTree ? collapsed : shown); return; }
    if (mode === 'lanes') { paintLanes(shown); return; }

    // The Graph is drawn in the Cockpit's frame (the graphs stand in the Sessions card): its pick, its lead line and the
    // short view of a board with no session are the Cockpit's.
    if (picked && storeLoaded && !visibleRows().some((r) => r.sessionId === picked)) setPicked(null);
    if (cockpitBlock) { if (shown.length || !storeLoaded) delete cockpitBlock.dataset.rows; else cockpitBlock.dataset.rows = 'none'; }
    leadLine.textContent = cockpitLeadLine(focusWorkspace ? shown.filter(inFocusRow) : shown);

    if (!shown.length) {
      replace(focusBar, []);
      replace(results, []);
      emptyNotice.hidden = false;
      emptyNotice.textContent = latestRows.length ? 'No sessions running anywhere you can see.' : 'No sessions running anywhere you can see.';
      return;
    }
    emptyNotice.hidden = true;

    let sections = paintFocus(sectionsByWorkspace(shown));
    if (focusWorkspace && !sections.length) {
      replace(results, []);
      emptyNotice.hidden = false;
      emptyNotice.textContent = `No live sessions in "${scopeWords(scope)}" right now.`;
      applyFilter(filterInput.value);
      return;
    }

    reconcileChildren(results, sections, sectionKey, {
      create: (s) => buildSectionNode(ctx, s, !focusWorkspace, graphOptsFor(s), graphHooks),
      update: (n, s) => updateSectionNode(n, ctx, s, !focusWorkspace, graphOptsFor(s), graphHooks),
    });
    if (groupBy === 'release') loadReleaseCatalog(shown, sections.flatMap((sec) => sec.rows));
    applyFilter(filterInput.value);
    if (graphExpanded()) placePeek(); // A graph that came (a workspace, a pick) takes the card; one that went gives it up
  }

  // The filter, debounced 250ms (browse.js/search.js's own
  // setTimeout/clearTimeout precedent), applied as a CSS class toggle over
  // whatever renderRows() already patched into place — never a rebuild.
  // Rows that don't match hide via .orch-filtered-out (style.css); a card
  // or section left with no visible rows hides the same way, so the filter
  // never has to touch the DOM's actual shape.
  function rowMatchesFilter(row, needle) {
    return (row.title ?? '').toLowerCase().includes(needle) ||
      row.sessionId.toLowerCase().includes(needle) ||
      (row.repo?.repoKey ?? '').toLowerCase().includes(needle);
  }

  function applyFilter(raw) {
    const needle = raw.trim().toLowerCase();
    let anyVisible = false;
    for (const tr of results.querySelectorAll('tbody > tr')) {
      const sessionId = tr.dataset.lineageHead || tr.dataset.rkey; // a chain row follows its head's match
      const row = latestRows.find((r) => r.sessionId === sessionId);
      const match = !needle || !row || rowMatchesFilter(row, needle);
      tr.classList.toggle(FILTER_HIDDEN_CLASS, !match);
      if (match) anyVisible = true;
    }
    // This filter predates
    // the graph mode and only ever understood the list mode's
    // <tbody><tr> shape. sessionGraph.js's own root cards carry a plain
    // `.card` class too (for shared card styling) but contain no <tbody> at
    // all -- so `.querySelectorAll('tbody > tr')` on one was always empty,
    // `anyRowShown` was always false, and every graph card (then every
    // .orch-section containing one) got marked FILTER_HIDDEN_CLASS
    // unconditionally, even with an empty filter string. Result: the graph
    // view rendered fully in the DOM (sg-node count > 0) but was entirely
    // display:none -- blank on every load, since graph is the default mode.
    // `.card:has(tbody)` scopes this filter to actual list-mode group
    // cards; a section's own data-mode (set by buildSectionNode) skips the
    // section-level check entirely for graph mode until real text-filtering
    // over graph nodes is designed as its own feature, not bolted on here.
    for (const card of results.querySelectorAll('.card:has(tbody)')) {
      const anyRowShown = [...card.querySelectorAll('tbody > tr')].some((tr) => !tr.classList.contains(FILTER_HIDDEN_CLASS));
      card.classList.toggle(FILTER_HIDDEN_CLASS, !anyRowShown);
    }
    for (const section of results.querySelectorAll('.orch-section')) {
      if (section.dataset.mode === 'graph') continue;
      const anyCardShown = [...section.querySelectorAll('.card')].some((c) => !c.classList.contains(FILTER_HIDDEN_CLASS));
      section.classList.toggle(FILTER_HIDDEN_CLASS, !anyCardShown);
    }
    if (needle && !anyVisible && results.querySelector('tbody > tr')) {
      emptyNotice.hidden = false;
      emptyNotice.textContent = 'No sessions match this filter.';
    } else if (needle) {
      emptyNotice.hidden = true;
    }
  }

  let filterTimer = null;
  filterInput.addEventListener('input', () => {
    clearTimeout(filterTimer);
    // The Cockpit and Lanes have no rows to hide: their trees / lanes are rebuilt from the matching rows.
    filterTimer = setTimeout(() => {
      if (mode !== 'graph') { renderRows(); return; }
      applyFilter(filterInput.value);
      staleView.refilter({ needle: filterInput.value }); // the stale block follows the same filter
    }, 250);
  });

  // Same checkbox-in-URL pattern as workPlans.js's retiredGoalsToggle.
  const includeQuickToggle = el('label', { class: 'check' },
    el('input', { type: 'checkbox', checked: includeQuick }), 'Show quick-chat sessions');
  // The Quick chats tile flips the same toggle.
  function setIncludeQuick(on) {
    const params = new URLSearchParams(hashQuery);
    if (on) params.set('includeQuick', '1'); else params.delete('includeQuick');
    const s = params.toString();
    ctx.navigate(`#/orchestrator${s ? `?${s}` : ''}`);
  }
  includeQuickToggle.querySelector('input').addEventListener('change', (e) => setIncludeQuick(e.target.checked));

  const filterCard = el('div', { class: 'card orch-filter-card' },
    el('label', { class: 'field' }, el('span', {}, 'Filter'), filterInput),
    includeQuickToggle);

  // The worktrees card's one-shot fetch is declared below and
  // requested when its panel mounts, so a card the user never opens costs no
  // request. The gate panel is the exception: its controller polls from mount.
  // The panel definitions are shared by the two geometries (the same controllers,
  // the same nodes: one poll each, whichever mode is shown); a panel's body is
  // MOUNTED, never built, by its definition.
  const attentionDef = (keepMounted) => ({
    id: 'attention', title: 'Needs you', icon: 'warning', keepMounted,
    mount(body) {
      body.append(attentionSlot);
    },
  });
  const gateDef = () => ({
    id: 'gate', title: 'Gate & build jobs', icon: 'check', keepMounted: true,
    mount(body) {
      body.append(gate.node);
      gate.setExpanded(true);
      return {
        onShown: () => gate.setExpanded(true),
        onHidden: () => gate.setExpanded(false),
        unmount: () => gate.setExpanded(false),
      };
    },
  });
  const worktreesDef = () => ({
    id: 'worktrees', title: 'Worktrees & cache', icon: 'folder',
    mount(body) {
      body.append(worktreeCardSlot);
      loadWorktreeCard(); // requested when the panel is expanded, not before
    },
  });

  // The board's head, ONE helper for the three geometries: the title, the scope chip and the controls (the mode
  // switches whole geometries, so it lives up here, not inside a panel), and under them the glance strip. The
  // Graph and Lanes draw the title row and the sentence; the Cockpit its one-line head with the lead line, the strip inside
  // it (its block is a fixed height: the strip takes its room from the work area, the page does not scroll).
  function boardHead(kind) {
    const title = el('h1', { class: 'page-title' }, 'Orchestrator', icon('terminal'));
    // The Cockpit's head is TWO lines — the title, the scope chip and New session; under them the lead line — then the
    // strip of five tiles. Display / Group by / Hide ended (modeToggleSlot) stand inside the Sessions card there.
    if (kind === 'cockpit') {
      return [el('div', { class: 'orch-cockpit-head' },
        el('div', { class: 'orch-cockpit-head-line' }, title, scopeChipForRoute(ctx), el('div', { class: 'orch-title-actions' }, backButton, newSessionBtn)),
        leadLine, glance.element)];
    }
    const actions = el('div', { class: 'orch-title-actions' }, modeToggleSlot, newSessionBtn);
    return [el('div', { class: 'page-title-row' }, title, scopeChipForRoute(ctx), actions), pageSub(), glance.element];
  }

  const pageSub = () => el('p', { class: 'page-sub' }, focusWorkspace
    ? `Every session kaarne has spawned or is tracking in ${scopeWords(scope)} (the scope; "Show all workspaces" widens it) — graph or cockpit (toggle above).`
    : 'Every session kaarne has spawned or is tracking, across every workspace you can see — sectioned by workspace; graph or cockpit (toggle above).');

  // --- the Cockpit ------------------------------------------------------------------------
  const leadLine = el('span', { class: 'orch-cockpit-lead muted' });
  const getRow = (id) => latestRows.find((r) => r.sessionId === id);

  // Writes the pick into the address without navigating (no hashchange, no history
  // entry): the router's own parameters (focus, includeQuick) are kept, and the
  // shared `hashQuery` carries the pick into the links built from it later.
  // A mode / group chosen on the page replaces the one a link put in the address.
  function dropLinkFromAddress() {
    if (linkInAddress) writePickToAddress();
  }

  function writePickToAddress() {
    linkInAddress = false; // hashQuery no longer carries ?mode= / ?group= (dropped at render)
    if (picked) hashQuery.set('pick', picked); else hashQuery.delete('pick');
    hashQuery.delete('scope'); // the address's scope is the scope in force, put back below (not a stale copy)
    const qs = hashQuery.toString();
    const hash = withScopeInHash(`#/orchestrator${qs ? `?${qs}` : ''}`, scope);
    // This pinned tab's own route, else the live address (history.replaceState; navigateHash where there is no
    // history API, as before). Both through ui/tabRoute.js; an address that cannot be written is a pick that
    // does not survive a reload, nothing else.
    try {
      runIn(myRoute, () => {
        if (myRoute || (typeof history !== 'undefined' && typeof history.replaceState === 'function')) replaceHash(hash);
        else navigateHash(hash);
      });
    } catch { /* see above */ }
  }

  function paintPeekSummary() {
    const row = picked ? getRow(picked) : null;
    decor.setSummary('peek', row ? `${row.title || row.sessionId} — ${stateWord(sessionState(row))}` : '');
  }

  function setPicked(id) {
    const next = id || null;
    if (next === picked) return;
    picked = next;
    writePickToAddress();
    tree?.update({ picked });
    markGraphs();
    peek?.setPicked(picked);
    paintPeekSummary();
  }

  // The Graph shares the Cockpit's pick. A click on a card picks it (the Peek card under the Sessions card shows it), and
  // the graphs mark the picked card without moving the canvas. `graphHooks` is what every graph of the board is made with.
  const graphHooks = { onPick: (id) => setPicked(id), picked: () => picked, onExpand: () => setExpanded(!graphExpanded()), expanded: graphExpanded };
  const graphHolders = () => [...(results.querySelectorAll?.('.orch-graph-holder') ?? [])];
  function markGraphs() { for (const h of graphHolders()) h.__sessionGraph?.mark(); }
  // the sessions the graphs draw, in the order they are drawn (the counter of the Peek card steps through them)
  const graphIds = () => graphHolders().flatMap((h) => h.__sessionGraph?.ids() ?? []);

  // --- The Peek card's two places ------------------------------------------------------------------------------------
  // ONE card (`peek`), in one of two hosts: the Peek panel's body under the graph / the tree (the Cockpit's place), or, while the
  // graph is expanded, the slot over the first graph's canvas (sessionGraph.js peekSlot). Moving the element keeps the pick, the
  // tab and the fetched data; the panel under the graph leaves (CSS) while the card is on the canvas. A Peek panel that is folded
  // or hidden has no card (as in the Cockpit: its outline poll stops), so leaving the expanded graph then destroys the canvas card.
  let peekBody = null; // the Peek panel's body while that panel is mounted
  let peekTab = 'turns'; // the open tab, carried to a card made later
  function makePeekCard() {
    const panel = peekPanel({
      getRow,
      renderJob: (job) => jobLine(job),
      jobsFor: (id) => gate.state.jobs.filter((j) => j.sessionId === id),
      canControl: canDelete,
      getSeen: loadSeenMap,
      getThreads: () => attentionFeed.state.threads, // Message: an open Inbox thread from this agent
      // The counter of the Peek card steps the tree's pick through the rows in the order drawn (ignored by a Peek card without it)
      getOrder: () => (mode === 'graph' ? graphIds() : tree?.ids() ?? []),
      onPick: setPicked,
      tab: peekTab,
      onTab: (t) => { peekTab = t; },
    });
    panel.setPicked(picked);
    return panel;
  }
  const canvasSlot = () => graphHolders().map((h) => h.__sessionGraph?.peekSlot).find(Boolean) ?? null;
  // Puts the card where the state says: called when the state changes and after every graph render (a graph may have come or gone).
  function placePeek() {
    if (!geometry) return;
    const slot = graphExpanded() ? canvasSlot() : null;
    for (const h of graphHolders()) { const own = h.__sessionGraph?.peekSlot; if (own) own.hidden = own !== slot; }
    if (slot) {
      if (!peek) peek = makePeekCard();
      if (peek.element.parentNode !== slot) slot.append(peek.element);
      peek.setCanvas(true);
      peek.refresh();
    } else if (!graphExpanded() && peek) {
      if (peekBody) {
        if (peek.element.parentNode !== peekBody) peekBody.append(peek.element);
        peek.setCanvas(false);
        peek.refresh();
      } else { peek.destroy(); peek.element.remove(); peek = null; }
    }
  }
  const backButton = el('button', {
    class: 'btn btn-small orch-graph-back', type: 'button', hidden: true, title: 'Gives the page back (Esc does the same)', onclick: () => setExpanded(false),
  }, 'Back to the board');
  backButton.hidden = true;
  // Expand graph / Back to the board / Esc / the link: ONE place changes the state and says so everywhere.
  function setExpanded(on) {
    const next = Boolean(on) && mode === 'graph';
    if (next === expandedFlag) return;
    expandedFlag = next;
    saveExpanded(next);
    if (next) hashQuery.set('expand', '1'); else hashQuery.delete('expand');
    writePickToAddress();
    paintExpanded();
    cockpitBlock?.querySelector?.('.panel[data-panel-id="sessions"]')?.scrollIntoView?.({ block: 'start' });
  }
  function paintExpanded() {
    const on = graphExpanded();
    if (cockpitBlock) { cockpitBlock.classList.toggle('orch-cockpit-expanded', on); if (on) cockpitBlock.dataset.graph = 'expanded'; else delete cockpitBlock.dataset.graph; }
    backButton.hidden = !on;
    listenExpandKey(on);
    for (const h of graphHolders()) if (h.__expandButton) paintExpandButton(h.__expandButton, on);
    placePeek();
  }
  // Esc leads back. Not while a field, a menu or a dialog has its own Escape, nor for a board a pinned tab hides.
  function onExpandKey(ev) {
    if ((ev.key !== 'Escape' && ev.key !== 'Esc') || ev.defaultPrevented || !graphExpanded()) return;
    if (!shownInDocument(cockpitBlock)) return;
    const target = ev.target ?? null;
    const tag = String(target?.tagName ?? '').toUpperCase();
    if (tag === 'TEXTAREA' || tag === 'SELECT' || tag === 'INPUT' || target?.isContentEditable) return;
    if (typeof document !== 'undefined' && document.querySelector?.('.modal-overlay, .ui-confirm-body')) return;
    ev.preventDefault?.();
    setExpanded(false);
  }
  // The listener lives only while the graph is expanded (so a page that is not expanded has nothing listening for Escape)
  let expandKeyOn = false;
  function listenExpandKey(on) {
    if (on === expandKeyOn || typeof document === 'undefined' || typeof document.addEventListener !== 'function') return;
    expandKeyOn = on;
    if (on) document.addEventListener('keydown', onExpandKey); else document.removeEventListener?.('keydown', onExpandKey);
  }

  // The release catalog (GET /api/work/goals: ordinals, gates, plan counts, stages with no session).
  // Not a feed and never polled: one fetch when the release grouping is first painted, again only when the
  // set of (release, stage, stage status) the rows name changes — a session moved on, a stage passed — so
  // the headers follow. A failed fetch leaves the groups to the rows alone.
  //
  // GRAPH × RELEASES: the Graph's change cards read GET /api/changes?workspace=<slug>, once per
  // workspace the rows name, in the SAME refresh as the catalog (one place loads, many consumers read; no
  // second timer, never per render). `changes` maps slug -> the change rows, or null when that fetch failed
  // (the graph then draws no cards). Only the Graph reads them, so a refresh fetches them only while the
  // Graph is shown; entering the Graph later (a workspace whose changes were never read) fetches them once.
  const releaseCatalog = { goals: [], signature: null, loading: false, changes: new Map() };
  const changesOf = (slug) => releaseCatalog.changes.get(slug) ?? null;
  // `rows` name the releases (every row on the board, as the Cockpit always passed); `onScreen` are the rows of
  // the sections drawn (the scope applied) — the workspaces whose changes the Graph needs.
  function loadReleaseCatalog(rows, onScreen = rows) {
    const withChanges = mode === 'graph';
    const slugs = withChanges ? [...new Set(onScreen.map((r) => r.workspaceSlug).filter(Boolean))].sort() : [];
    const signature = [...new Set(rows.filter((r) => r.release).map((r) => `${r.release.goalId}:${r.release.stageId ?? ''}:${r.release.stageStatus ?? ''}`))].sort().join('|');
    // A refresh is due when the release set moved, or when the Graph is shown for a workspace whose changes were
    // never read (entering the Graph after the Cockpit). Flipping modes back and forth fetches nothing more.
    const changesMissing = slugs.some((slug) => !releaseCatalog.changes.has(slug));
    if (releaseCatalog.loading || (signature === releaseCatalog.signature && !changesMissing)) return;
    releaseCatalog.loading = true;
    releaseCatalog.signature = signature;
    const goalsLoad = api.get('/api/work/goals').then((goals) => { releaseCatalog.goals = Array.isArray(goals) ? goals : []; }, () => { releaseCatalog.goals = []; });
    const changesLoad = Promise.all(slugs.map((slug) => api.get(`/api/changes?workspace=${encodeURIComponent(slug)}`)
      .then((body) => releaseCatalog.changes.set(slug, Array.isArray(body?.changes) ? body.changes : null), () => releaseCatalog.changes.set(slug, null))));
    Promise.all([goalsLoad, changesLoad]).then(() => {
      releaseCatalog.loading = false;
      if (groupBy !== 'release') return;
      if (tree && mode === 'cockpit') renderRows();
      else if (geometry && mode === 'graph') renderRows();
    });
  }

  // The Graph's input for one section: under Release → stage the release groups; under Org chart the section's
  // rows by chart node; null (Workspace) = update(rows) alone.
  // Org chart: a section is one workspace, so its chart blocks hold all of its rows or none. A workspace no chart draws
  // (no chart governs it, the charts are not read yet, a read failed) keeps today's graph — and so would a
  // section some row of which the model left out: a grouping never hides a session.
  function graphOptsFor(section) {
    if (shownGroup() === 'org') {
      const orgGroups = orgGroupsOf([section]);
      if (!orgGroups) return null;
      const drawn = new Set(groupedIds(orgGroups));
      return section.rows.every((r) => drawn.has(r.sessionId)) ? { orgGroups } : null;
    }
    if (groupBy !== 'release') return null;
    return {
      groups: groupByRelease(section.rows, releaseCatalog.goals),
      catalog: releaseCatalog.goals,
      changes: changesOf(section.workspaceSlug),
      train: trainText,
    };
  }

  // The rows of the sections on screen (focus and filter applied) by chart node, or null when no chart can draw
  // them (nothing read yet, a read failed, no chart governs). An unbound session's node comes from the chart's live block
  // when the daemon sends it (orgPlacements).
  function orgGroupsOf(sections) {
    // The open questions the attention feed already holds are counted on the user band and the ruling node
    orgQuestionsDrawn = orgQuestionSig();
    const rows = sections.flatMap((sec) => sec.rows);
    const charts = orgLoader.entries(rows);
    if (!charts.length) return null;
    const groups = groupByOrg(rows, charts, { placements: orgPlacements(charts), questions: attentionFeed.state.questions, hidden: hiddenEnded });
    return groups.length ? groups : null;
  }

  function paintCockpit(shown) {
    if (!tree) return;
    // A pick whose row is gone (deleted, or off the board) clears itself — once the
    // store has answered; before that an empty list says nothing about it.
    if (picked && storeLoaded && !visibleRows().some((r) => r.sessionId === picked)) setPicked(null);
    const needle = filterInput.value.trim().toLowerCase();
    let sections = paintFocus(sectionsByWorkspace(shown));
    if (needle) {
      sections = sections
        .map((sec) => ({ ...sec, rows: sec.rows.filter((r) => rowMatchesFilter(r, needle)) }))
        .filter((sec) => sec.rows.length);
    }
    // With no session at all the Sessions card's view takes the short height (300 px, style.css)
    // (only once the store has answered: before that an empty list says nothing, and the view must not jump when the rows come)
    if (cockpitBlock) { if (shown.length || !storeLoaded) delete cockpitBlock.dataset.rows; else cockpitBlock.dataset.rows = 'none'; }
    emptyNotice.hidden = true;
    if (!sections.length && shown.length) {
      emptyNotice.hidden = false;
      emptyNotice.textContent = needle ? 'No sessions match this filter.' : `No live sessions in "${scopeWords(scope)}" right now.`;
    }
    const focused = focusWorkspace ? shown.filter(inFocusRow) : shown;
    // The same rows by chart node — null while no chart governs, before the charts are read, or when a read
    // failed: then today's sections stand.
    const orgGroups = shownGroup() === 'org' ? orgGroupsOf(sections) : null;
    if (groupBy === 'release') {
      // The same rows (focus and filter applied above, through the sections), grouped by release → stage.
      const groups = groupByRelease(sections.flatMap((sec) => sec.rows), releaseCatalog.goals);
      leadLine.textContent = groupLeadLine(groups) || cockpitLeadLine(focused);
      tree.update({ sections: [], groups, orgGroups: null, train: trainText, seen: loadSeenMap(), picked });
      loadReleaseCatalog(shown);
    } else if (orgGroups) {
      // A workspace a chart governs is drawn by its chart blocks; the sections keep the workspace order and the rows no
      // chart draws (a workspace with no chart keeps today's section).
      const drawn = new Set(groupedIds(orgGroups));
      const rest = sections.map((sec) => ({ ...sec, rows: sec.rows.filter((r) => !drawn.has(r.sessionId)) }));
      leadLine.textContent = cockpitLeadLine(focused);
      tree.update({ sections: rest, groups: null, orgGroups, seen: loadSeenMap(), picked });
      decor.setSummary('sessions', [sessionsSummary, `ordered by ${[...new Set(orgGroups.map((g) => g.chart.name))].join(', ')}`].filter(Boolean).join(' · '));
    } else {
      leadLine.textContent = cockpitLeadLine(focused);
      tree.update({ sections, groups: null, orgGroups: null, seen: loadSeenMap(), picked });
    }
    paintSelect(sections);
    peek?.refresh();
    paintPeekSummary();
  }

  // The Select slots around the tree. The rows the chips act on are what the tree draws (tree.ids()); the bars are
  // repainted only when something they show changed, so a poll never closes an open rule menu.
  function paintSelect(sections) {
    const onScreen = new Set(tree.ids());
    const cards = sections.flatMap((sec) => sec.rows).filter((r) => onScreen.has(r.sessionId));
    const byCard = new Map(cards.map((r) => [r.sessionId, r]));
    selectRows = cards.flatMap((r) => [r, ...(r.lineage?.predecessors ?? [])]);
    selectOrder = tree.ids().flatMap((id) => {
      const r = byCard.get(id);
      return [id, ...(r?.lineage && expandedLineages.has(id) ? r.lineage.predecessors.map((p) => p.sessionId) : [])];
    });
    if (!select.selecting) {
      selectSkips = new Map();
      const can = canDelete && selectRows.length > 0;
      const idle = `idle:${can}`;
      if (selectSignature !== idle) {
        selectSignature = idle;
        replace(selectBar, []);
        replace(selectStrip, []);
      }
      placeSelectEnter(can);
      return;
    }
    selectEnter.remove?.();
    select.prune(selectRows.map((r) => r.sessionId));
    selectSkips = select.skips();
    const signature = JSON.stringify([select.busy, [...select.selected], select.rules, selectRows.map((r) => [r.sessionId, r.status, r.stale === true]),
      [...selectSkips.keys()], select.skipInputs?.note ?? null, select.skipInputs == null]);
    if (signature === selectSignature) return;
    selectSignature = signature;
    replace(selectBar, select.chipBar(selectRows), select.skipNote());
    replace(selectStrip, select.actionStrip(selectRows, selectSkips));
  }

  // "Select…" stands in the focus line ("Focused on …  Select…  Show all workspaces"), as drawn; with no focus line (scope
  // All) it stands alone above the list. One node, moved — never rebuilt by a poll.
  const selectEnter = el('button', { class: 'btn btn-small sm-enter', type: 'button', title: 'Tick sessions, by rule or one by one, and delete them with one confirm', onclick: () => { select.enter(); } }, 'Select…');
  function placeSelectEnter(can) {
    if (!can) { selectEnter.remove?.(); return; }
    const line = focusBar.querySelector?.('.orch-focus-bar') ?? null;
    if (line) {
      const showAll = line.lastChild;
      if (selectEnter.parentNode !== line) line.insertBefore(selectEnter, showAll);
    } else if (selectEnter.parentNode !== selectBar) selectBar.append(selectEnter);
  }

  let cockpitBlock = null; // The Cockpit's root, carries data-rows="none" while the board has no session at all
  let cockpitList = null; // The Sessions card's scrolling list (the tree, the empty line, the stale block)
  function buildCockpit() {
    lanesView = null;
    replace(results, []); // the flow shell's section nodes (graphs included) are not kept while it is away
    // The Graph is the same frame: the Sessions card's view holds the graphs (`results`, one per workspace) where the
    // Cockpit has the tree, at the same height (style.css), so Display moves no card under the Sessions card.
    const graphView = mode === 'graph';
    cockpitList = el('div', { class: graphView ? 'orch-list orch-list-graph' : 'orch-list' });
    tree = graphView ? null : boardTree({
      sections: [], seen: loadSeenMap(), picked, onPick: setPicked,
      scroller: () => cockpitList, // A pick scrolls this list only, never the page
      renderRow: (node, row, { seen: seenNow }) => fillTreeRow(node, ctx, row, seenNow, canDelete, onDelete, setPicked, treeSelect),
      // The chart line's Organisation link leaves for that chart's workspace; a fold changes what Select mode sees.
      onOrgChart: (g) => jumpToOwnWorkspace(ctx, g.workspaceSlug),
      onFold: () => renderRows(),
    });
    // The Graph draws no stale sessions at all: its list holds the graphs and the empty line only, so the
    // graph takes the height the stale block took. Only the Cockpit's tree has the stale block as its tail.
    if (tree) cockpitList.append(tree.element, emptyNotice, staleView.element);
    else cockpitList.append(results, emptyNotice);
    selectSignature = null;
    const mainLayout = createPanelLayout({ storageKey: COCKPIT_MAIN_KEY, panels: cockpitMainPanelsFor(narrow) });
    const sideLayout = createPanelLayout({ storageKey: COCKPIT_SIDE_KEY, panels: COCKPIT_SIDE_PANELS });
    // Both hosts are flow hosts — a card is as tall as its content and the cards run on with the page; only the Sessions
    // card's view has a height of its own (the CSS).
    // The hosts get the layout with the toolbar's press rewired (the kit calls layout.toggleShown on a click, layout.solo on an
    // alt-click): a section chip is a TOGGLE of its section, not a link: a click shows the content ('expanded') or hides it
    // ('hidden'), with no scroll, no address change and no history entry. The one source of "section shown" is the card's own layout
    // state (layout.get(id), what the header's fold, the × and the stored layout also write): the chip reads on only while it is
    // 'expanded' (aria-pressed, drawn in style.css). The glance tiles still jump (glanceAction).
    const toggleSection = (layout) => (id) => layout.set(id, layout.get(id) === 'expanded' ? 'hidden' : 'expanded');
    const forSections = (layout) => ({ ...layout, toggleShown: toggleSection(layout), solo: toggleSection(layout) });
    const sectionHost = { flow: true, pressedWhen: (state) => state === 'expanded' };
    const mainHost = panelHost(forSections(mainLayout), [
      {
        id: 'sessions', title: 'Sessions', icon: 'terminal', keepMounted: true,
        mount(body) {
          // The view = the Select bar, the tree, the Select strip. It has ONE height (style.css: the window's height
          // less what stands around it, 300 px up) and the tree scrolls inside it, so the Peek card under it stays in the window.
          // The ONE scroller of the view is the list (.orch-list): the tree, the empty line and the stale block as its tail.
          // Select mode's chip bar stands above it and its strip under it, outside the scroll, so both stay in view.
          const view = el('div', { class: graphView ? 'orch-view orch-view-graph' : 'orch-view' }, ...(graphView ? [cockpitList] : [selectBar, cockpitList, selectStrip]));
          body.append(modeToggleSlot, filterCard, focusBar, view);
          return { onShown: () => renderRows() };
        },
      },
      {
        // Not kept mounted: a collapsed or hidden Peek is destroyed, so its outline poll
        // stops; it fetches for the picked session only while it is on screen.
        id: 'peek', title: 'Peek', icon: 'search',
        mount(body) {
          peekBody = body;
          // While the graph is expanded the card stands over its canvas (placePeek, once the graph is drawn), not here.
          if (!graphExpanded()) {
            if (!peek) peek = makePeekCard();
            body.append(peek.element);
            peek.setCanvas(false);
          }
          return {
            unmount: () => {
              if (peekBody === body) peekBody = null;
              if (peek && body.contains?.(peek.element)) { peek.destroy(); peek.element.remove(); peek = null; }
            },
          };
        },
      },
    ], sectionHost);
    const sideHost = panelHost(forSections(sideLayout), [attentionDef(true), gateDef(), worktreesDef()], sectionHost);
    addCardRoot(mainHost.element); // Sessions + Peek
    addCardRootPanels(sideHost); // Needs you, Worktrees (+ the gate panel)
    // The section buttons — both hosts' toolbars stand in one row under the tiles (style.css puts the five buttons in the
    // cards' order). A button never hides a card: it brings the card back if it was hidden and jumps to it (the card's own ×
    // hides it). Alt-click ("only this panel") is not offered.
    const dock = el('div', { class: 'orch-cockpit-dock' },
      mainHost.toolbar({ orientation: 'horizontal' }), sideHost.toolbar({ orientation: 'horizontal' }));
    decor.attach([mainHost, sideHost]);
    // Narrow: Peek, Needs you and Gate take turns (Sessions stays); the flag is the kit's own rule.
    const exclusive = narrowExclusive([
      { layout: mainLayout, ids: () => ['peek'] },
      { layout: sideLayout, ids: () => ['attention', 'gate'] },
    ], () => narrow);
    const work = el('div', { class: 'orch-cockpit-work' },
      el('div', { class: 'orch-cockpit-col orch-cockpit-main' }, mainHost.element),
      el('div', { class: 'orch-cockpit-col orch-cockpit-side' }, sideHost.element));
    const block = el('div', { class: 'orch-cockpit' }, ...boardHead('cockpit'), dock, work);
    cockpitBlock = block;
    // --orch-above = the page y of the work area (the head, tiles, info line and section buttons above the cards, at rest): the Sessions
    // view's height counts the room from the page AT ITS TOP (style.css), so Peek is in view before anybody scrolls. The block's own size
    // moving (a line appears, the head wraps) and the window's width re-measure it; the value does not depend on the view, so it settles at once.
    const measureAbove = () => {
      const r = work.getBoundingClientRect?.();
      if (!r || block.isConnected === false) return;
      const y = Math.round(r.top + (globalThis.scrollY || 0));
      if (y > 0 && block.style?.getPropertyValue?.('--orch-above') !== y + 'px') block.style?.setProperty?.('--orch-above', y + 'px');
    };
    aboveObserver?.disconnect();
    if (typeof ResizeObserver !== 'undefined') { aboveObserver = new ResizeObserver(measureAbove); aboveObserver.observe(block); }
    if (aboveResize) globalThis.removeEventListener?.('resize', aboveResize);
    aboveResize = measureAbove;
    globalThis.addEventListener?.('resize', aboveResize);
    measureAbove();
    if (graphExpanded()) { block.classList.add('orch-cockpit-expanded'); block.dataset.graph = 'expanded'; listenExpandKey(true); } // placePeek runs with the first graph
    backButton.hidden = !graphExpanded();
    return {
      applyWidth: (isNarrow) => { mainLayout.setAccordion(isNarrow); sideLayout.setAccordion(isNarrow); },
      hintAnchor: dock, // The no-chart info line sits between the tiles and the section buttons
      reveal: (id) => { for (const l of [mainLayout, sideLayout]) if (l.get(id) && l.get(id) !== 'expanded') l.set(id, 'expanded'); },
      nodes: [block],
      destroy() {
        exclusive.destroy();
        mainHost.destroy();
        sideHost.destroy();
        tree?.destroy();
        tree = null;
        if (peek) { peek.destroy(); peek.element.remove(); } // the card on the canvas is not in a panel body: no unmount ends it
        peek = null;
        peekBody = null;
        cockpitBlock = null;
        cockpitList = null;
      },
    };
  }

  // --- Lanes -----------------------------------------------------------------------------------
  // Lanes follow the store: on every store / attention / gate update the lanes are
  // derived again (boardLanes.deriveLanes + joinLanes) and RECONCILED by lane id against the one
  // lane host — addPanel for a new lane, removePanel for a gone one, and for the rest only
  // setSummary / setBadge and patchLane (cards and job lines in place). Never a full rebuild.
  // The section order (sectionsByWorkspace), then the lane lead's createdAt (what
  // deriveLanes returns); a lane that needs you gets a badge and does not move. The kit appends a
  // panel at the end, so a lane that lands in the middle (or a section that moves) re-adds the
  // panels from the first one out of place — those only; the layout keeps their stored state.
  let lanesSections = []; // the sections on screen (after the focus and the filter), set by paintLanes

  const memberIdsOf = (row) => row.lineage?.memberIds ?? [row.sessionId];
  const planOfLane = (lane) => {
    const o = lane.lead?.origin;
    return o ? ((o.kind === 'plan' ? o.id : o.planId) ?? null) : null;
  };

  // Hands each job and each attention item to the section its session (or, for a question, its
  // plan) belongs to; whatever belongs to none goes to the first section (joinLanes then puts it
  // in that section's last lane, labelled "session not on this page").
  function partitionForSections(derived, jobs, attention) {
    const sessionAt = new Map();
    const planAt = new Map();
    derived.forEach((d, i) => {
      for (const lead of d.leads) for (const id of memberIdsOf(lead)) sessionAt.set(id, i);
      for (const lane of d.lanes) {
        for (const row of [lane.lead, ...lane.workers]) if (row) for (const id of memberIdsOf(row)) sessionAt.set(id, i);
        const plan = planOfLane(lane);
        if (plan && !planAt.has(plan)) planAt.set(plan, i);
      }
    });
    const sectionOfItem = (item) => (item.kind === 'question' ? planAt.get(item.planId) : sessionAt.get(item.sessionId)) ?? 0;
    return derived.map((_, i) => ({
      jobs: jobs.filter((j) => (sessionAt.get(j.sessionId) ?? 0) === i),
      attention: {
        needs: attention.needs.filter((item) => sectionOfItem(item) === i),
        look: attention.look.filter((item) => sectionOfItem(item) === i),
      },
    }));
  }

  // A lead line is rebuilt only when what it prints changed (its row, the counts, the minute
  // bucket its "waiting" text follows), never on a poll that changed nothing.
  function paintLeadSlot(slot, lead, x, seenNow) {
    const laneCount = x.d.lanes.filter((l) => l.lead).length;
    const sig = JSON.stringify([lead, laneCount, x.section.rows.length, seenNow[lead.sessionId] ?? null, Math.floor(Date.now() / 60000)]);
    if (slot._sig === sig) return;
    slot._sig = sig;
    replace(slot, laneLeadLine(lead, { lanes: x.d.lanes, sessions: x.section.rows, seen: seenNow, getThreads: () => attentionFeed.state.threads }));
  }

  function paintLeadBlock(node, x, multi, seenNow) {
    const heading = node.querySelector('.lane-workspace');
    heading.hidden = !multi;
    const slug = x.section.workspaceSlug || '(unknown workspace)';
    if (heading.textContent !== slug) heading.textContent = slug;
    reconcileChildren(node.querySelector('.lane-lead-list'), x.d.leads, (lead) => lead.sessionId, {
      create: (lead) => { const slot = el('div', { class: 'lane-lead-slot' }); paintLeadSlot(slot, lead, x, seenNow); return slot; },
      update: (slot, lead) => paintLeadSlot(slot, lead, x, seenNow),
    });
  }

  // One block per section that has a lead: the workspace slug as a heading when more than one
  // workspace is on screen, then one lead line per lead.
  function paintLeadLines(derived, multi, seenNow) {
    const blocks = derived.map((d, i) => ({ section: lanesSections[i], d })).filter((x) => x.d.leads.length);
    reconcileChildren(lanesView.leadsHost, blocks, (x) => sectionKey(x.section), {
      create: (x) => {
        const node = el('div', { class: 'lane-leads' }, el('h2', { class: 'lane-workspace' }), el('div', { class: 'lane-lead-list' }));
        paintLeadBlock(node, x, multi, seenNow);
        return node;
      },
      update: (node, x) => paintLeadBlock(node, x, multi, seenNow),
    });
  }

  function repaintLanes() {
    if (!lanesView || mode !== 'lanes') return;
    const v = lanesView;
    const seenNow = loadSeenMap();
    const reportSeen = seenMap(CHILD_REPORT_SEEN_KEY).load();
    const derived = lanesSections.map((sec) => deriveLanes(sec.rows, sec.workspaceSlug ?? String(sectionKey(sec)), { reportSeen }));
    const parts = partitionForSections(derived, gate.state.jobs, attentionResult);
    const multi = lanesSections.length > 1;
    const wanted = [];
    derived.forEach((d, i) => {
      const joined = joinLanes(d.lanes, { jobs: parts[i].jobs, attention: parts[i].attention, leads: d.leads });
      const slug = lanesSections[i].workspaceSlug || '(unknown workspace)';
      for (const lane of joined) {
        const empty = !lane.lead && !lane.workers.length && !lane.jobs.length && !lane.attention.needs.length && !lane.attention.look.length;
        if (empty) continue; // the last lane of a section that has nothing in it has no panel
        wanted.push({ ...lane, title: multi ? `${slug} · ${lane.title}` : lane.title });
      }
    });
    paintLeadLines(derived, multi, seenNow);

    const wantedIds = wanted.map((l) => l.id);
    const dropFromHost = (id, { forget }) => {
      v.laneHost.removePanel(id);
      if (forget) v.laneLayout.forget(id);
      v.entries.delete(id);
      v.order.splice(v.order.indexOf(id), 1);
      v.exclusive?.forget(id);
    };
    // 1. gone lanes lose their panel (and their toolbar button); their stored state is kept dormant.
    for (const id of [...v.order]) if (!wantedIds.includes(id)) dropFromHost(id, { forget: true });
    // 2. a lane whose title changed (a second workspace came or went) needs a new header.
    for (const lane of wanted) {
      const entry = v.entries.get(lane.id);
      if (entry && entry.title !== lane.title) dropFromHost(lane.id, { forget: false });
    }
    // 3. the kit appends: from the first retained panel that is out of place, take the rest off and re-add in order.
    const keep = v.order.filter((id) => wantedIds.includes(id));
    let at = 0;
    while (at < keep.length && keep[at] === wantedIds[at]) at += 1;
    for (const id of keep.slice(at)) dropFromHost(id, { forget: false });
    // 4. new lanes (and the re-added tail), in order.
    for (const lane of wanted) {
      if (v.entries.has(lane.id)) continue;
      const entry = { lane, title: lane.title, body: null, badgeSig: null, summarySig: null };
      const def = lanePanelDef(lane, { renderJob: (job, opts) => jobLine(job, opts), seen: seenNow, onOrigin: (slug) => jumpToOwnWorkspace(ctx, slug) });
      const baseMount = def.mount;
      def.mount = (body) => { // the body mounts when the panel is first expanded: paint it with the latest lane
        baseMount(body);
        entry.body = body;
        patchLane(body, entry.lane, { seen: loadSeenMap() });
      };
      // First run (nothing stored for this lane): every lane open, below ~820 px of board width the first only.
      v.laneLayout.ensure(lane.id, { defaultState: narrow && wantedIds.indexOf(lane.id) > 0 ? 'collapsed' : 'expanded' });
      v.entries.set(lane.id, entry);
      v.order.push(lane.id);
      v.laneHost.addPanel(def);
    }
    // 5. everything else, in place.
    for (const lane of wanted) {
      const entry = v.entries.get(lane.id);
      entry.lane = lane;
      if (entry.body) patchLane(entry.body, lane, { seen: seenNow });
      const laneBadgeNow = laneBadge(lane);
      const badgeSig = laneBadgeNow ? `${laneBadgeNow.tone}:${laneBadgeNow.count}` : '';
      if (entry.badgeSig !== badgeSig) { entry.badgeSig = badgeSig; v.laneHost.setBadge(lane.id, laneBadgeNow); }
      const summarySig = `${lane.workers.map((w) => sessionState(w)).join(',')}|${countsText(countChildren(lane.workers))}`;
      if (entry.summarySig !== summarySig) { entry.summarySig = summarySig; v.laneHost.setSummary(lane.id, laneSummary(lane)); }
    }
  }

  // The store-driven half: the focus, the filter and the empty notices (the rows the derivation
  // sees are the ones the filter and the workspace focus left), then the reconcile above.
  function paintLanes(shown) {
    if (!lanesView) return;
    const needle = filterInput.value.trim().toLowerCase();
    let sections = paintFocus(sectionsByWorkspace(shown));
    if (needle) {
      sections = sections
        .map((sec) => ({ ...sec, rows: sec.rows.filter((r) => rowMatchesFilter(r, needle)) }))
        .filter((sec) => sec.rows.length);
    }
    lanesSections = sections;
    emptyNotice.hidden = sections.length > 0;
    if (!sections.length) {
      emptyNotice.textContent = !shown.length ? 'No sessions running anywhere you can see.'
        : needle ? 'No sessions match this filter.' : `No live sessions in "${scopeWords(scope)}" right now.`;
    }
    repaintLanes();
  }

  function buildLanes() {
    tree = null;
    peek = null;
    lanesSections = [];
    replace(results, []); // the Graph's section nodes (graphs included) are not kept while it is away
    const layout = createPanelLayout({ storageKey: LANES_KEY, panels: lanesPanelsFor(narrow) });
    const host = panelHost(layout, [attentionDef(false), gateDef(), worktreesDef()], { flow: true });
    // The lanes: one flow host laid out as columns, its own layout (a dynamic set: lanes come and go).
    const laneLayout = createPanelLayout({ storageKey: LANES_SET_KEY, panels: [] });
    const laneHost = panelHost(laneLayout, [], { flow: true });
    laneHost.element.classList.add('panel-host-grid');
    const leadsHost = el('div', { class: 'lane-leads-host' });
    // Both toolbars sit in ONE sticky row under the title row: the shared panels, then the lanes.
    const bar = el('div', { class: 'orch-board-toolbar orch-board-toolbar-lanes' },
      host.toolbar({ orientation: 'horizontal' }),
      laneHost.toolbar({ orientation: 'horizontal' }));
    // The shared decoration (badges, summaries) reaches the shared host only: a lane id is not a shared panel's.
    decor.attach([host]);
    const block = el('div', { class: 'orch-lanes' }, filterCard, focusBar, emptyNotice, leadsHost, laneHost.element, staleView.element);
    addCardRoot(block); // The strips, the Chief line, every lane
    addCardRootPanels(host); // Needs you, Worktrees (+ the gate panel)
    // Attention, then the lanes, then the gate and the worktrees: the lanes block sits inside the
    // shared flow host, before the gate's panel.
    host.element.insertBefore(block, host.element.querySelector('[data-panel-id="gate"]'));
    lanesView = { host, laneHost, laneLayout, leadsHost, entries: new Map(), order: [] };
    // Narrow: the lanes are one column and take turns (one open at a time); the shared panels do not.
    const exclusive = narrowExclusive([{ layout: laneLayout, ids: () => lanesView?.order ?? [] }], () => narrow);
    lanesView.exclusive = exclusive;
    return {
      applyWidth: (isNarrow) => laneLayout.setAccordion(isNarrow),
      reveal: (id) => { if (layout.get(id) && layout.get(id) !== 'expanded') layout.set(id, 'expanded'); },
      nodes: [
        ...boardHead('lanes'),
        bar,
        host.element,
      ],
      destroy() {
        exclusive.destroy();
        laneHost.destroy();
        host.destroy();
        lanesView = null;
      },
    };
  }

  // The gate draws the slot -> queue train when it is at least ~640 px wide and compact job lines
  // otherwise, and always the lines while the board is narrow. Until its own width is known the
  // drawing is the mode's (lines in the Cockpit, the train elsewhere).
  function syncGateCompact() {
    gate.setCompact(narrow || (gateOwnWidth != null ? gateOwnWidth < GATE_TRAIN_MIN_PX : mode !== 'lanes'));
  }

  let widthObserver = null;
  let gateObserver = null;
  let aboveObserver = null; // Keeps --orch-above, the work area's page y, up to date
  let aboveResize = null;

  function buildGeometry() {
    geometry?.destroy();
    geometry = buildCockpit(); // both Displays are the Cockpit's frame (the Graph's canvas takes the list's place); Lanes (buildLanes) is hidden, see MODES
    replace(container, ...geometry.nodes);
    paintOrgHint(); // The info line follows the geometry it is drawn in
    paintGovernsLine(); // So does the two-charts line
    geometry.applyWidth?.(narrow);
    // The gate's node now sits in another host: measure it again (observe() reports at once).
    gateOwnWidth = null;
    if (gateObserver) { gateObserver.unobserve(gate.node); gateObserver.observe(gate.node); }
    syncGateCompact();
  }

  // The board root is the container: one observer for its width, one for the gate's own. A width
  // that is 0 (not laid out, or display:none) says nothing and is ignored.
  function setBoardWidth(width) {
    const next = width < NARROW_BELOW_PX;
    if (!geometry) { // the first report of a board that was not attached when it was rendered: build it now, at its width
      narrow = next;
      container.setAttribute(WIDTH_ATTR, narrow ? 'narrow' : 'wide');
      buildGeometry();
      renderRows();
      return;
    }
    if (next === narrow) return;
    narrow = next;
    container.setAttribute(WIDTH_ATTR, narrow ? 'narrow' : 'wide');
    geometry.applyWidth?.(narrow);
    syncGateCompact();
  }
  const widthOf = (entries) => entries?.[entries.length - 1]?.contentRect?.width;
  if (typeof ResizeObserver !== 'undefined') {
    widthObserver = new ResizeObserver((entries) => {
      const w = widthOf(entries);
      if (typeof w === 'number' && w > 0) setBoardWidth(w);
    });
    gateObserver = new ResizeObserver((entries) => {
      const w = widthOf(entries);
      if (typeof w !== 'number' || w <= 0) return;
      gateOwnWidth = w;
      syncGateCompact();
    });
  }
  // The router renders into a node that is not attached yet (clientWidth 0), and the first-run
  // defaults depend on the width: with an observer to wait for, the geometry is built at its first
  // report (setBoardWidth) rather than at a guess. Everything else (the store, the feeds, the
  // gate) starts now and paints into the nodes the panels will mount.
  const attached = container.isConnected !== false;
  const measured = typeof container.clientWidth === 'number' && container.clientWidth > 0;
  if (attached || measured || !widthObserver) buildGeometry();
  widthObserver?.observe(container);

  // one-shot fetch (not part of
  // sessionStore's poll loop, see worktreeCardSlot's own comment above);
  // best-effort — a failure here (offline, an older server without this
  // route) just leaves the slot empty rather than surfacing an error
  // banner on top of an otherwise-working board.
  //
  // Factored into its own function so a successful
  // build-budget Reap click (buildBudgetReapButton's own onReaped
  // callback) can re-run the exact same fetch-and-render, picking up
  // the new used/budget totals and the shrunk candidate list.
  function loadWorktreeCard() {
    api.get('/api/agent-sessions/worktrees')
      .then((data) => {
        replace(worktreeCardSlot, buildWorktreeCard(data, loadWorktreeCard) ?? []);
        decor.setSummary('worktrees', worktreeSummaryText(data));
      })
      .catch(() => replace(worktreeCardSlot, []));
  }

  // `active: true` is this page's own contribution to the
  // shared store's adaptive cadence ("~4s while the board is visible");
  // the returned unsubscribe is handed back as this view's teardown so
  // app.js's route() (now extended to call it on the next navigation) can
  // actually stop the subscription instead of leaking it.
  // The gate panel owns the jobs list from here on: seeding the feed with an
  // empty list switches off its own one-shot /api/build-jobs read (a second
  // request for the same list), and the gate's first answer replaces the seed.
  // The Peek button of a Needs you row dispatches a cancelable `kaarne:board-pick` (detail.sessionId)
  // and navigates to #/orchestrator?pick=<id> only when nobody answers. The board answers for a session it has on screen: it
  // picks the session (the list goes to its row, the Peek card shows it), brings the Peek card back if it was folded or hidden and
  // jumps to it. A session the board does not have is left to the fallback.
  function onBoardPick(ev) {
    const id = ev?.detail?.sessionId;
    if (!id || !getRow(id)) return;
    ev.preventDefault?.();
    setPicked(id);
    geometry?.reveal?.('peek');
    panelCard('peek')?.scrollIntoView?.({ block: 'start', behavior: 'smooth' });
  }
  container.addEventListener?.(BOARD_PICK_EVENT, onBoardPick);

  attentionFeed.setJobs([]);
  attentionFeed.start();
  gate.start();
  lineageRepaint.add(renderRows);
  const offLineages = onLineagesChanged(renderRows);
  const unsubscribe = sessionStore.subscribe((rows) => {
    latestRows = rows;
    storeLoaded = true;
    gate.repaint(); // the "who" of a job reads the store's rows
    syncLineages(rows); // fetch any not-yet-cached rotated lineage (lineageCache.js)
    renderRows();
  }, { active: true });

  return function teardown() {
    orgLoader.stop(); // A chart read that lands after the board is gone repaints nothing
    governsStopped = true; // Nor does a governs read
    select.detach(); // Select mode's document Escape listener ends with the board
    container.removeEventListener?.(BOARD_PICK_EVENT, onBoardPick); // The Needs you Peek hook ends with the board
    listenExpandKey(false);
    unsubscribe();
    staleView.destroy();
    attentionFeed.stop();
    gate.stop();
    offLineages();
    lineageRepaint.delete(renderRows);
    widthObserver?.disconnect();
    aboveObserver?.disconnect();
    if (aboveResize) globalThis.removeEventListener?.('resize', aboveResize);
    gateObserver?.disconnect();
    container.removeAttribute(WIDTH_ATTR);
    container.classList?.remove(BOARD_V2_CLASS);
    geometry?.destroy();
    geometry = null;
  };
}
