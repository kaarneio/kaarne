// SPDX-License-Identifier: AGPL-3.0-or-later
// The bottom bar — a compact, always-on PROJECTION of the Orchestrator's
// session board (views/orchestratorBoard.js), mounted by app.js's shell() on
// every repaint (never per-route). It is a bottom bar (IDE muscle memory; the
// right rail is kept for other tenants); its polling lives in
// sessionStore.js, so a poll patches the mounted DOM in place and never asks
// for a shell repaint; it is sectioned by workspace, a workspace that
// needs input first; it shows one card per lineage.
//
// The Sessions bar:
//
//   .orchbar                       the bar (app.js measures it by this class)
//     .orchbar-sessions            the Sessions panel: one line of session
//                                  cards (no header of its own — the line is
//                                  its header); shown or hidden, no third state
//       .orchbar-resize-handle     the height drag (top edge, a tab stop)
//       .orchbar-strip             slot ‹ | the scrolling line of cards | slot ›
//     .orchbar-line                THE LINE: always drawn, always the last child,
//                                  it does not move by a pixel whatever is shown
//                                  above it — the buttons (S, then those of
//                                  the further panels, then the disabled T stub), 'Sessions',
//                                  the dots, the counts, the gate text, the
//                                  needs-you badge, the instance figures (what
//                                  app.js's old status strip showed) and ↗.
//
// Shown / hidden lives in a kit layout (ui/panelLayout.js, created WITHOUT a
// storageKey) with the one id 'sessions'; the bar writes kaarne.orchbar.collapsed
// from it as before ('1' hidden, '0' shown, nothing stored = hidden). The
// 'gate' and 'log' panels are in that same layout, so Alt+click (layout.solo) reaches them
// with no change here. The buttons are the bar's own (not the kit's toolbar:
// that one belongs to a panelHost whose panels have headers), drawn from ONE
// ordered list, PANEL_BUTTONS, then the Terminal stub.
//
// The bar is ONE persistent element: node() returns the same .orchbar on every
// shell repaint (refreshing only what the repaint can change: the instance
// figures), so the cards, the line and their listeners are built once and a
// repaint cannot move the line of cards' scroll position. A detach/re-attach
// does reset an element's scroll offset in the browser, so the position is
// kept on 'scroll' and put back once the bar is attached again.
//
// G and L, and their two panels above the line:
//
//   .orchbar
//     .orchbar-above               the area above the line (hidden when nothing is
//                                  shown; it scrolls as one when the bar is at its
//                                  ceiling): the kit's flow host with the panels
//                                  'log' (Build log) then 'gate' (Gate & build
//                                  jobs) — each WITH a header, the chevron
//                                  collapses it, × hides it — and, directly above
//                                  the line, the Sessions panel
//     .orchbar-line                the line, unchanged
//
// The panels' CONTENT is two modules that know nothing of the bar
// (views/gateLines.js, views/buildLogTail.js: a host element and the stores);
// this file only mounts them. Layout ids: 'sessions', 'gate', 'log', in the one
// kit layout, so Alt+click (layout.solo) is only this one on every button. The
// state of the two new panels is stored per browser under PANELS_KEY as
// { gate, log } ('expanded' | 'collapsed' | 'hidden'; nothing stored or an
// unreadable value = hidden); Sessions stays under kaarne.orchbar.collapsed. The
// panels' nodes live across shell repaints (node() returns the same bar), so a
// navigation neither restarts the log stream, nor asks for the job list, nor
// loses a panel's scroll position. The ceiling on the bar's height is CSS (style.css,
// ORCHBAR-PANELS: --orchbar-page-min); the drag of the cards' line reads it back
// (cardsMaxPx) so it stops there too.
//
// The gate text reads the page's one build-jobs feed (buildJobsStore.js:
// one request per 5 s whichever consumers are mounted — the polling
// rule). The bar subscribes once, on its first node() call
// (the bar is then drawn), and never polls the job list itself.

import { el, replace, badge, fmtAgo, fmtDuration, reconcileChildren } from './dom.js';
import * as sessionStore from './sessionStore.js';
import { api as defaultApi } from './api.js';
import { createApprovalsHost } from './views/approvalActions.js';
import { markSeen, sectionsByWorkspace } from './views/orchestratorBoard.js';
import { buildSessionTree, collapseLineages, sessionState } from './views/sessionTree.js';
import { syncLineages, lineageRows, pendingLineages, onLineagesChanged } from './lineageCache.js';
import { sessionBadges } from './views/sessionBadges.js';
import { sessionNeedsYou } from './attentionKinds.js'; // The one "needs you" rule for a session
import { gateSummary } from './views/boardGate.js';
import { buildJobsStore } from './buildJobsStore.js';
import { buildLabel, buildTitle, versionName } from './buildInfo.js';
import { stateCard } from './ui/card.js';
import { STATE_WORDS, stateCountsText, emptyStateCounts } from './ui/sessionStateWords.js';
import { createPanelLayout } from './ui/panelLayout.js';
import { panelHost } from './ui/panels.js';
import { bindEdgeHandle } from './ui/edgeHandle.js';
import { stripOverflow, bindScrollStrip, pageStrip, updateStripCounts } from './ui/scrollStrip.js';
import { pref, readKey, writeKey, removeKey } from './ui/prefs.js';
import { GATE_SEEN_KEY } from './views/boardGate.js';
import { createGateLines } from './views/gateLines.js';
import { createBuildLogTail } from './views/buildLogTail.js';
import { streamBuildJobLog } from './views/buildJobLog.js';
import { storedScope } from './ui/scope.js';
import { rowInScope, scopeKey } from './ui/scopeRows.js';

// Same localStorage key orchestratorBoard.js's (private) loadSeenMap() reads —
// markSeen() itself is exported there, so a click here updates the very map a
// click on the board does, and the cards' unread dot agrees with the board's.
const SEEN_KEY = 'kaarne.orchestrator.seen';

// --- persisted preferences (a preference, not a secret) ------------------------

export const COLLAPSED_KEY = 'kaarne.orchbar.collapsed';
export const HEIGHT_KEY = 'kaarne.orchbar.height';
export const HEIGHT_MAX = 560;
export const HEIGHT_STEP = 24;
// Used only until the one-row height of the line of cards has been measured.
const ROW_FALLBACK_PX = 64;

// { gate, log } -> 'expanded' | 'collapsed' | 'hidden', per browser.
export const PANELS_KEY = 'kaarne.orchbar.panels.v1';
export const PANEL_STATE_VALUES = ['expanded', 'collapsed', 'hidden'];

// The buttons at the left end of the line, in order; the Terminal stub always
// ends it. Each button's aria-label is its panel's title.
export const PANEL_BUTTONS = [
  { id: 'sessions', glyph: 'S', label: 'Sessions' },
  { id: 'gate', glyph: 'G', label: 'Gate & build jobs' },
  { id: 'log', glyph: 'L', label: 'Build log' },
];
// The title of the Terminal stub.
export const TERMINAL_TITLE = 'Open a shell at this workspace\'s local checkout — shelved: needs a desktop capability grant and a way to know a local path at all, neither of which exist yet.';

// --- pure helpers ---------------------------------------------------------------

// What was stored under PANELS_KEY -> { gate, log }. Nothing stored, a value that
// is not JSON or not an object = both hidden; a field that is not one of the
// three states = hidden.
export function parsePanelsState(raw) {
  const out = { gate: 'hidden', log: 'hidden' };
  if (raw == null || raw === '') return out;
  let o;
  try { o = JSON.parse(raw); } catch { return out; }
  if (!o || typeof o !== 'object' || Array.isArray(o)) return out;
  for (const k of ['gate', 'log']) if (PANEL_STATE_VALUES.includes(o[k])) out[k] = o[k];
  return out;
}

// The tallest the line of cards may be dragged: the bar's ceiling (its max-height,
// the page keeps --orchbar-page-min above it) less what the bar needs besides the
// cards (the line, the bar's padding and gaps). null ceiling = no ceiling. Never
// below one row: the caller takes the larger of this and its one-row height.
export function cardsMaxPx(ceilingPx, overheadPx) {
  if (!(typeof ceilingPx === 'number' && Number.isFinite(ceilingPx))) return null;
  return Math.max(0, Math.round(ceilingPx - (Number.isFinite(overheadPx) ? overheadPx : 0)));
}

// stripOverflow (how many cards are cut off on each side of the line) lives in
// ui/scrollStrip.js with the rest of the strip's behaviour; re-exported here.
export { stripOverflow };

// The line gives way in a FIXED ORDER as its room runs
// out, and the counts text and the needs-you badge are never cut and never wrap:
//   1) the instance figures (files / symbols / memories + version) drop first, at
//      ANY width where they do not fit;
//   2) then the gate text shortens (gateShort), then vanishes (G's badge tells
//      the gate state);
//   3) then the run of dots is capped to what fits, its last position becoming
//      "+N", so the number of sessions never pushes the counts out;
//   4) (after the three above, only where even the "+N" does not fit) the title
//      "Sessions" goes and, last, the "+N" itself: the S button already says it.
export const DOT_PX = 9.6; // 0.6 rem at 16 px: .orchbar-dot-state
export const DOT_GAP_PX = 3.2; // 0.2 rem: .orchbar-dots
export const DOTS_MORE_PX = 38; // the "+N" label's slot (a few digits at 0.75 rem)

// How many dots fit in widthPx, and how many sessions the "+N" stands for. All
// dots when they fit (no "+N"); otherwise the "+N" label takes the end of the
// room and as many dots as fit stay before it. Pure; metrics are optional.
export function dotsFit(count, widthPx, { dot = DOT_PX, gap = DOT_GAP_PX, moreW = DOTS_MORE_PX } = {}) {
  const n = Math.max(0, Math.floor(Number(count) || 0));
  if (n === 0) return { shown: 0, more: 0 };
  const pitch = dot + gap;
  if (n * pitch - gap <= widthPx) return { shown: n, more: 0 };
  const shown = Math.min(n - 1, Math.max(0, Math.floor((widthPx - moreW) / pitch)));
  return { shown, more: n - shown };
}

// "gate: doctest 1412/2812 (~2m left)" -> "gate: doctest 1412/2812" (the shorter
// form of the head: a trailing parenthesis goes).
export function gateShort(head) {
  return String(head ?? '').replace(/\s*\([^()]*\)\s*$/, '');
}

// What stays on the line. m = the measured widths, in px:
//   free        the room left once the parts that never give way (the buttons, the
//               title, the counts, the needs badge, the board link, their gaps) are
//               taken off the line's inner width
//   gap, sgap   the gap between the line's items / inside the summary
//   figuresW, gateFullW, gateShortW, titleW   natural widths (0 = there is none)
//   dotCount    sessions    dotMetrics  { dot, gap, moreW } (optional)
// -> { figures: bool, gate: 'head' | 'short' | 'none', title: bool, dots: { shown, more, label? } }
//    (label: false = not even the "+N" fits).
// The first of the four whole options that fits wins; else the dots are capped
// with no gate and no figures.
export function planLine(m) {
  const dotMetrics = m.dotMetrics ?? {};
  const pitch = (dotMetrics.dot ?? DOT_PX) + (dotMetrics.gap ?? DOT_GAP_PX);
  const n = Math.max(0, Math.floor(Number(m.dotCount) || 0));
  const dotsW = n > 0 ? n * pitch - (dotMetrics.gap ?? DOT_GAP_PX) : 0;
  const part = (w, g) => (w > 0 ? w + g : 0);
  const need = (figures, gateW) => (figures ? part(m.figuresW, m.gap) : 0) + part(gateW, m.sgap) + part(dotsW, m.sgap);
  const options = [[true, 'head', m.gateFullW], [false, 'head', m.gateFullW], [false, 'short', m.gateShortW], [false, 'none', 0]];
  for (const [figures, gate, gateW] of options) {
    if (need(figures, gateW) <= m.free + 0.5) return { figures, gate, title: true, dots: { shown: n, more: 0 } };
  }
  const moreW = dotMetrics.moreW ?? DOTS_MORE_PX;
  if (m.free - m.sgap + 0.5 >= moreW) return { figures: false, gate: 'none', title: true, dots: dotsFit(n, m.free - m.sgap, dotMetrics) };
  const room2 = m.free + part(m.titleW ?? 0, m.gap) - m.sgap;
  if (room2 + 0.5 >= moreW) return { figures: false, gate: 'none', title: false, dots: dotsFit(n, room2, dotMetrics) };
  return { figures: false, gate: 'none', title: false, dots: { shown: 0, more: n, label: false } };
}

// "gate: doctest 1412/2812 (~2m left) · 1 queued · …" -> its head.
export function gateHead(summary) {
  const text = String(summary ?? '');
  const at = text.indexOf(' · ');
  return at === -1 ? text : text.slice(0, at);
}

// "1 need you · 9 active · 2 idle · 5 done · 2 stopped" (a zero is left out). The state of a row is sessionState
// (ui/sessionStateWords.js): an idle agent that waits for its lead is "idle" there, never "needs you".
export function countsText(rows) {
  const c = emptyStateCounts();
  for (const r of rows ?? []) c[sessionState(r)] += 1;
  return stateCountsText(c);
}

// Row ordering inside a section (unchanged from the list it replaces): needs
// input first, then resumable, then asked, then working, terminal states last.
function attentionRank(row) {
  if (sessionNeedsYou(row)) return 0;
  if (row.status === 'running' && row.resumable) return 1;
  if (row.status === 'running' && row.openQuestionCount > 0) return 2;
  if (row.status === 'running') return 3;
  return 4;
}

// A lead rises with the most urgent of its workers, at any depth.
function entryRank(entry) {
  let rank = attentionRank(entry.row);
  for (const child of entry.children) rank = Math.min(rank, entryRank(child));
  return rank;
}

// sections by workspace, a section that needs input first
// (sectionsByWorkspace, the board's own), rows in attention order, then the
// lead/worker tree. A lineage is ONE session (collapseLineages first).
export function computeSections(rowsIn, { lineages = [], pending } = {}) {
  const sections = sectionsByWorkspace(collapseLineages(rowsIn ?? [], lineages, { pendingLineages: pending }));
  for (const s of sections) {
    s.rows = [...s.rows].sort((a, b) => attentionRank(a) - attentionRank(b));
    s.entries = buildSessionTree(s.rows).sort((a, b) => entryRank(a) - entryRank(b));
  }
  return sections;
}

// Tree order: each lead followed by its workers (any depth).
function flatten(entries, out = []) {
  for (const e of entries) {
    out.push(e.row);
    flatten(e.children, out);
  }
  return out;
}

export function sectionKey(section) {
  return section.workspaceId ?? section.workspaceSlug ?? 'unknown';
}

// The items of the line of cards: per section a workspace label, then a card
// per session in tree order.
export function stripItems(sections) {
  const items = [];
  for (const s of sections) {
    const rows = flatten(s.entries);
    items.push({ kind: 'ws', key: `ws:${sectionKey(s)}`, section: s, count: rows.length });
    for (const row of rows) items.push({ kind: 'card', key: `s:${row.sessionId}`, row });
  }
  return items;
}

function rowLabel(row) {
  const title = row.title || row.sessionId;
  return row.lineage && row.lineage.iteration > 1 ? `${title} · iteration ${row.lineage.iteration}` : title;
}

// What a taller line of cards shows first: the running tool, or the wait.
function activityText(row) {
  if (row.status !== 'running') return null;
  const call = row.lastToolCall;
  if (call && !call.endedAt && call.name) {
    return row.inToolForSec != null ? `in ${call.name} for ${fmtDuration(row.inToolForSec)}` : `in ${call.name}`;
  }
  if (row.waiting?.since) return `waiting since ${fmtAgo(row.waiting.since)}`;
  return null;
}

function originText(row) {
  const o = row.origin;
  if (!o) return null;
  return o.title || o.id || null;
}

function loadSeenMap(storage) {
  try {
    return JSON.parse(readKey(SEEN_KEY, { storage }) ?? '{}') ?? {};
  } catch {
    return {};
  }
}

// --- the bar ------------------------------------------------------------------------

// deps (all optional; tests inject their own):
//   subscribeRows(fn) -> unsubscribe   the session rows (default: sessionStore, idle tier)
//   jobsStore                          the build-jobs feed (default: the shared one)
//   storage                            localStorage
//   root                               the element --orchbar-height is written on
//   lineages()                         { rows, pending } for collapseLineages
//   onLineages(fn)                     a lineage fetch landed
//   syncLineages(rows)
//   schedule(fn)                       after the current paint (default: requestAnimationFrame)
//   streamLog                          the log streamer of the Build log (default: streamBuildJobLog)
//   seen                               { get, set } — the board's gate seen stamp (default: GATE_SEEN_KEY)
//   scope()                            the scope in force (ui/scope.js shapes; default: the stored one) —
//                                      the line of cards shows that workspace's / repo's sessions, All shows every one
//   doc                                the document the two panels' visibility rules read
//   ceiling()                          { ceiling, overhead } px of the bar's height ceiling, or null
//   lineWidths()                       the line's measured widths for planLine (default: measured from the DOM; null = not laid out)
export function createOrchestratorBar(deps = {}) {
  const subscribeRows = deps.subscribeRows ?? ((fn) => sessionStore.subscribe(fn, { active: false }));
  const jobsStore = deps.jobsStore ?? buildJobsStore;
  const storage = () => deps.storage ?? globalThis.localStorage;
  const rootEl = () => deps.root ?? globalThis.document?.documentElement;
  const lineages = deps.lineages ?? (() => ({ rows: lineageRows(), pending: pendingLineages() }));
  const onLineages = deps.onLineages ?? onLineagesChanged;
  const sync = deps.syncLineages ?? syncLineages;
  const schedule = deps.schedule ?? ((fn) => (globalThis.requestAnimationFrame ?? ((f) => setTimeout(f, 0)))(fn));
  const streamLog = deps.streamLog ?? streamBuildJobLog;
  const seenPref = deps.seen ?? pref(GATE_SEEN_KEY);
  const docOpts = () => (deps.doc !== undefined ? { doc: deps.doc } : {});

  let repaint = () => {};
  let navigate = () => {};
  let cachedRows = [];
  // The line of cards follows the scope. The rows kept are the whole
  // feed (the gate panel reads them whole); the scope narrows what the cards and counts draw,
  // and node() — every shell repaint, which is what a scope change causes — repaints the cards
  // when the scope moved since they were drawn.
  const scopeNow = () => (deps.scope ? deps.scope() : storedScope());
  let paintedScope = scopeKey(scopeNow());
  const scopedRows = () => {
    const scope = scopeNow();
    paintedScope = scopeKey(scope);
    return cachedRows.filter((r) => rowInScope(scope, r));
  };
  // A Codex row awaiting approval is answered right here (what it asks + Accept /
  // Accept for session / Decline), above the line and whether or not the cards are shown. An admin
  // only (every answer is require_admin): node() records it from the app state at every repaint.
  let adminNow = deps.isAdmin ? Boolean(deps.isAdmin()) : false;
  const approvals = createApprovalsHost({
    api: deps.api ?? defaultApi,
    isAdmin: () => adminNow,
    label: (row) => rowLabel(row),
    href: (row) => `#/orchestrator/${encodeURIComponent(row.sessionId)}`,
  });
  let built = null; // the persistent DOM, built on the first node()
  let layout = null;
  let jobsUnsub = null;
  let gateMod = null; // the Gate & build jobs content (views/gateLines.js), alive with the feed subscription
  let logMod = null; // the Build log content (views/buildLogTail.js)
  let gateText = null; // { head, full } once the feed has answered
  let fit = { figures: true, gate: 'head', cap: null, title: true, label: true }; // what the line shows after planLine (cap = dots shown, null = all)
  let fitQueued = false;
  let flatRows = [];
  let scrollX = 0; // the line of cards' scroll position, kept across re-attach
  let rowPx = null; // the measured one-row height of the line of cards
  // Whether the last paint had at least one session. Crossing that boundary
  // (0 sessions -> 1, or back) still asks app.js for a shell repaint, as the
  // bar always has; every other store update patches in place.
  let hadRows = false;

  const getItem = (k) => { try { return readKey(k, { storage: storage() }) ?? null; } catch { return null; } };
  const setItem = (k, v) => { try { writeKey(k, v, { storage: storage() }); } catch { /* storage disabled */ } };
  const removeItem = (k) => { try { removeKey(k, { storage: storage() }); } catch { /* storage disabled */ } };

  // --- shown / hidden ------------------------------------------------------------
  function storedHidden() { return getItem(COLLAPSED_KEY) !== '0'; }

  function ensureLayout() {
    if (layout) return layout;
    const stored = parsePanelsState(getItem(PANELS_KEY));
    layout = createPanelLayout({
      panels: [
        { id: 'sessions', defaultState: storedHidden() ? 'hidden' : 'expanded' },
        { id: 'gate', defaultState: stored.gate },
        { id: 'log', defaultState: stored.log },
      ],
    });
    layout.subscribe(() => {
      setItem(COLLAPSED_KEY, cardsShown() ? '0' : '1');
      setItem(PANELS_KEY, JSON.stringify({ gate: layout.get('gate'), log: layout.get('log') }));
      applyShown();
    });
    return layout;
  }

  function cardsShown() { return ensureLayout().get('sessions') !== 'hidden'; }

  // --- height of the line of cards -------------------------------------------------
  function storedHeight() {
    const raw = getItem(HEIGHT_KEY);
    if (raw == null || raw === '') return null;
    const n = Number(raw);
    return Number.isFinite(n) && n > 0 && n <= HEIGHT_MAX ? n : null;
  }

  function rowMin() { return rowPx ?? ROW_FALLBACK_PX; }

  // The bar's ceiling (CSS max-height) and what the bar needs besides the line of
  // cards, in px — measured from the real bar; null where there is no ceiling.
  function measureCeiling() {
    if (deps.ceiling) return deps.ceiling();
    if (!built || typeof globalThis.getComputedStyle !== 'function') return null;
    const cs = globalThis.getComputedStyle(built.bar);
    const max = parseFloat(cs.maxHeight);
    if (!Number.isFinite(max)) return null;
    const px = (v) => (Number.isFinite(parseFloat(v)) ? parseFloat(v) : 0);
    return { ceiling: max, overhead: (built.line.offsetHeight || 0) + px(cs.paddingTop) + px(cs.paddingBottom) + px(cs.rowGap) };
  }

  // The tallest the line of cards may be now: HEIGHT_MAX, or less where the
  // ceiling is lower; never below one row.
  function heightCap() {
    const c = measureCeiling();
    const cap = c ? cardsMaxPx(c.ceiling, c.overhead) : null;
    return Math.max(rowMin(), cap == null ? HEIGHT_MAX : Math.min(HEIGHT_MAX, cap));
  }

  function measureRow() {
    if (!built || storedHeight() != null || built.panel.hidden) return;
    const h = built.track.getBoundingClientRect?.().height;
    if (h > 0) rowPx = Math.round(h);
  }

  function currentHeight() { return storedHeight() ?? rowMin(); }

  function writeHeight(h) {
    const r = rootEl();
    if (h == null) r?.style?.removeProperty?.('--orchbar-height');
    else r?.style?.setProperty?.('--orchbar-height', `${h}px`);
    if (built) {
      built.panel.setAttribute('data-height', h == null ? 'auto' : 'set');
      syncHandleValues();
    }
  }

  // Nothing stored = one row: no pixel height is written at all.
  function applyHeight() { writeHeight(storedHeight()); }

  // A height at or under one row is "one row" again: the key is removed.
  function setHeight(h) {
    const next = Math.min(heightCap(), Math.max(rowMin(), Math.round(h)));
    if (next <= rowMin()) removeItem(HEIGHT_KEY);
    else setItem(HEIGHT_KEY, String(next));
    applyHeight();
  }

  function syncHandleValues() {
    const hd = built?.handle;
    if (!hd) return;
    hd.setAttribute('aria-valuemin', String(rowMin()));
    hd.setAttribute('aria-valuemax', String(heightCap()));
    hd.setAttribute('aria-valuenow', String(currentHeight()));
  }

  function bindHeightHandle(handle) {
    let drag = null;
    handle.addEventListener('keydown', (e) => {
      if (e.key !== 'ArrowUp' && e.key !== 'ArrowDown') return;
      e.preventDefault();
      measureRow();
      setHeight(currentHeight() + (e.key === 'ArrowUp' ? HEIGHT_STEP : -HEIGHT_STEP));
    });
    handle.addEventListener('pointerdown', (e) => {
      if (e.button !== 0 || !cardsShown()) return;
      measureRow();
      drag = { y: e.clientY, start: currentHeight(), now: currentHeight() };
      handle.classList.add('is-dragging');
      handle.setPointerCapture?.(e.pointerId);
    });
    handle.addEventListener('pointermove', (e) => {
      if (!drag) return;
      // The handle is on the top edge: dragging UP grows the line of cards.
      drag.now = Math.min(heightCap(), Math.max(rowMin(), Math.round(drag.start + (drag.y - e.clientY))));
      writeHeight(drag.now);
    });
    const end = () => {
      if (!drag) return;
      const h = drag.now;
      drag = null;
      handle.classList.remove('is-dragging');
      setHeight(h);
    };
    handle.addEventListener('pointerup', end);
    handle.addEventListener('pointercancel', end);
  }

  // --- the line of cards: scrolling ---------------------------------------------------
  // The wheel, the keys, the drag and the focus: ui/scrollStrip.js (shared with the gate row).
  function bindTrack(track) {
    bindScrollStrip(track, { itemSelector: '.orchbar-card', onScroll: () => { scrollX = track.scrollLeft; updateOverflow(); } });
  }

  function page(dir) {
    const track = built.track;
    pageStrip(track, dir);
    scrollX = track.scrollLeft;
    updateOverflow();
  }

  // The count of a side is shown in that side's slot only while cards are cut
  // off on that side; the fade follows the same two flags.
  function updateOverflow() {
    if (!built) return;
    const { track, strip, countL, countR } = built;
    updateStripCounts({ track, strip, countL, countR, itemSelector: '.orchbar-card', noun: 'session', moreClass: 'orchbar-strip-more' });
  }

  // After a re-attach (a shell repaint, or the cards shown again) the browser
  // has reset the line's scroll offset: put it back, then re-count.
  function restoreScroll() {
    if (!built) return;
    const t = built.track;
    if (t.isConnected === false) return;
    if (t.scrollLeft !== scrollX) t.scrollLeft = scrollX;
    measureRow();
    syncHandleValues();
    updateOverflow();
  }

  // --- cards ----------------------------------------------------------------------------
  function go(row, e) {
    markSeen(row.sessionId, row.updatedAt);
    if (e && (e.ctrlKey || e.metaKey || e.shiftKey || e.altKey || (e.button ?? 0) !== 0)) return; // a tab / window: app.js's hook
    e?.preventDefault?.();
    navigate(`#/orchestrator/${encodeURIComponent(row.sessionId)}`);
  }

  const cardRow = new WeakMap(); // card -> its current row

  function cardParts(row, seen) {
    const state = sessionState(row);
    // The role, then the first two badges of the board's own rule (sessionBadges
    // carries the role too: it is asked without it, so the role is not shown
    // twice). A badge that is a link (resumable) is shown as its badge only: the
    // card is the one link, and there are no buttons on a card.
    const chips = [
      row.role ? badge('neutral', row.role) : null,
      ...sessionBadges({ ...row, role: null }, seen).slice(0, 2).map((b) => (b.tagName === 'A' ? b.firstElementChild ?? b.firstChild : b)),
    ].filter(Boolean);
    const fresh = stateCard({
      state, title: rowLabel(row), chips, line: activityText(row),
      href: `#/orchestrator/${encodeURIComponent(row.sessionId)}`,
    });
    const origin = originText(row);
    const extra = origin ? el('div', { class: 'orchbar-card-origin muted small', title: origin }, origin) : null;
    const sig = JSON.stringify([state, rowLabel(row), chips.map((c) => `${c.className}|${c.textContent}|${c.getAttribute?.('title') ?? ''}`), activityText(row), origin]);
    return { fresh, extra, sig, state };
  }

  function paintCard(node, row, seen) {
    cardRow.set(node, row);
    const { fresh, extra, sig, state } = cardParts(row, seen);
    if (node.dataset.sig === sig) return;
    node.dataset.sig = sig;
    node.className = `${fresh.className} orchbar-card`;
    node.setAttribute('data-state', state);
    node.setAttribute('href', fresh.getAttribute('href'));
    node.setAttribute('title', `${rowLabel(row)} — ${STATE_WORDS[state] ?? state}`);
    replace(node, ...[...fresh.childNodes], extra);
  }

  function createCard(row, seen) {
    const node = el('a', { class: 'orchbar-card', href: '#', draggable: 'false', 'data-session-id': row.sessionId });
    node.addEventListener('click', (e) => { const r = cardRow.get(node); if (r) go(r, e); });
    paintCard(node, row, seen);
    return node;
  }

  function wsLabel(item) {
    const name = el('span', { class: 'orchbar-ws-name' }, item.section.workspaceSlug || '(unknown workspace)');
    const count = el('span', { class: 'orchbar-ws-count muted small' });
    const node = el('div', { class: 'orchbar-ws', 'data-ws': sectionKey(item.section) }, name, count);
    paintWs(node, item);
    return node;
  }

  function paintWs(node, item) {
    node.querySelector('.orchbar-ws-name').textContent = item.section.workspaceSlug || '(unknown workspace)';
    node.querySelector('.orchbar-ws-count').textContent = `${item.count} session${item.count === 1 ? '' : 's'}`;
    node.classList.toggle('orchbar-ws-needs', Boolean(item.section.needsInput));
  }

  // --- the line's summary ------------------------------------------------------------------
  // The run of dots: every session, or the first `fit.cap` of them and a "+N".
  function paintDots() {
    const { dots, dotsMore } = built;
    const shown = fit.cap == null ? flatRows : flatRows.slice(0, fit.cap);
    reconcileChildren(dots, shown, (r) => r.sessionId, {
      create: (r) => paintDot(el('span', { class: 'orchbar-dot-state', role: 'img' }), r),
      update: (n, r) => paintDot(n, r),
    });
    const more = flatRows.length - shown.length;
    dotsMore.hidden = more <= 0 || fit.label === false;
    if (more > 0) {
      dotsMore.textContent = `+${more}`;
      dotsMore.title = `${more} more session${more === 1 ? '' : 's'} - the counts say how they stand`;
    } else {
      dotsMore.textContent = '';
    }
  }

  function paintSummary(rows) {
    const { counts, needs } = built;
    flatRows = rows;
    paintDots();
    counts.textContent = countsText(rows);
    const n = rows.filter((r) => sessionState(r) === 'needs-you').length;
    needs.hidden = n === 0;
    needs.title = `${n} session${n === 1 ? '' : 's'} need${n === 1 ? 's' : ''} you`;
    built.needsText.textContent = String(n);
    queueFit();
  }

  function paintDot(node, row) {
    const st = sessionState(row);
    if (node.getAttribute('data-state') !== st) {
      node.setAttribute('data-state', st);
      node.setAttribute('title', STATE_WORDS[st]);
      node.setAttribute('aria-label', STATE_WORDS[st]);
    }
    return node;
  }

  function paintGate() {
    if (!built || !gateText) return;
    const { gate, summary } = built;
    paintGateText();
    gate.title = gateText.full;
    if (gate.parentNode !== summary) summary.append(gate);
    queueFit();
  }

  // The gate text only, as the fit left it (paintGate asks for a fit; this must not).
  function paintGateText() {
    if (!built || !gateText) return;
    const { gate } = built;
    gate.textContent = fit.gate === 'short' ? gateShort(gateText.head) : fit.gate === 'none' ? '' : gateText.head;
    gate.hidden = fit.gate === 'none';
  }

  // --- the line's room: the fixed order of giving way (defect f) ---------------------------------
  function px(v) { const n = parseFloat(v); return Number.isFinite(n) ? n : 0; }

  // Natural widths, measured from the real line. null while it is not laid out.
  function measureLine() {
    if (deps.lineWidths) return deps.lineWidths();
    if (!built || typeof globalThis.getComputedStyle !== 'function') return null;
    const { line, toolbar, counts, needs, figures, gate, summary, dots } = built;
    if (!(line.clientWidth > 0)) return null;
    const cs = globalThis.getComputedStyle(line);
    const gap = px(cs.columnGap) || 8;
    const sgap = px(globalThis.getComputedStyle(summary).columnGap) || 8;
    const title = line.querySelector('.orchbar-line-title');
    const link = line.querySelector('.orchbar-board-link');
    figures.classList.remove('is-dropped');
    if (title) title.hidden = false;
    const figuresW = figures.hidden ? 0 : figures.offsetWidth;
    let gateFullW = 0;
    let gateShortW = 0;
    if (gateText) {
      const was = gate.hidden;
      gate.hidden = false;
      gate.textContent = gateText.head;
      gateFullW = gate.scrollWidth;
      gate.textContent = gateShort(gateText.head);
      gateShortW = gate.scrollWidth;
      gate.hidden = was;
    }
    const items = [toolbar, title, summary, link, needs.hidden ? null : needs].filter(Boolean);
    const itemsW = toolbar.offsetWidth + (title?.offsetWidth ?? 0) + (link?.offsetWidth ?? 0) + (needs.hidden ? 0 : needs.offsetWidth);
    const free = line.clientWidth - px(cs.paddingLeft) - px(cs.paddingRight) - itemsW - gap * (items.length - 1) - counts.offsetWidth;
    const first = dots.firstElementChild;
    return {
      free, gap, sgap, figuresW, gateFullW, gateShortW, titleW: title?.offsetWidth ?? 0, dotCount: flatRows.length,
      dotMetrics: {
        dot: first ? first.offsetWidth || DOT_PX : DOT_PX,
        gap: px(globalThis.getComputedStyle(dots).columnGap) || DOT_GAP_PX,
        moreW: Math.max(DOTS_MORE_PX, built.dotsMore.hidden ? 0 : built.dotsMore.offsetWidth),
      },
    };
  }

  function fitLine() {
    fitQueued = false;
    if (!built) return;
    const m = measureLine();
    if (!m) return;
    const plan = planLine(m);
    fit = { figures: plan.figures, gate: plan.gate, cap: plan.dots.more > 0 ? plan.dots.shown : null, title: plan.title, label: plan.dots.label !== false };
    built.figures.classList.toggle('is-dropped', !plan.figures);
    built.line.querySelector('.orchbar-line-title').hidden = !plan.title;
    paintGateText();
    paintDots();
  }

  // After the current paint, once however many changes asked for it.
  function queueFit() {
    if (fitQueued || !built) return;
    fitQueued = true;
    schedule(fitLine);
  }

  function onJobs({ jobs, loaded, error }) {
    // The bar was taken out of the page (a bare route): stop reading the feed;
    // the next node() subscribes again.
    if (built && built.bar.isConnected === false) {
      releaseFeed();
      return;
    }
    if (!loaded || error) return; // before the first answer: absent; after a failure: the last text stays
    const full = gateSummary(jobs);
    gateText = { head: gateHead(full), full };
    paintGate();
  }

  // --- the two panels' content -----------------------------------------------------------------
  // Mounted into hosts that live as long as the bar; they subscribe to the shared
  // feed themselves (no request of their own) and are let go with the bar's own
  // subscription (releaseFeed), so no consumer is left behind on a bare route.
  function mountPanels() {
    if (!built || gateMod) return;
    gateMod = createGateLines(built.gateHost, jobsStore, () => cachedRows, seenPref, { ...docOpts(), onChange: paintGatePanel });
    logMod = createBuildLogTail(built.logHost, jobsStore, streamLog, { ...docOpts(), onChange: paintLogPanel });
    syncActive();
    paintGatePanel();
    paintLogPanel();
  }

  function releaseFeed() {
    jobsUnsub?.();
    jobsUnsub = null;
    gateMod?.unmount();
    logMod?.unmount();
    gateMod = null;
    logMod = null;
  }

  // A panel's content is only "looked at" while it is expanded.
  function syncActive() {
    gateMod?.setActive(layout.get('gate') === 'expanded');
    logMod?.setActive(layout.get('log') === 'expanded');
  }

  // The tone/count/pulse the kit's badge takes -> the G button's own badge.
  function paintButtonBadge(id, b) {
    const slot = built?.badgeSlots.get(id);
    if (!slot) return;
    if (!b) { replace(slot); slot.hidden = true; return; }
    slot.hidden = false;
    slot.className = `orchbar-tb-badge panel-badge-${b.tone ?? 'neutral'}${b.pulse ? ' panel-badge-pulse' : ''}`;
    slot.title = b.count != null ? `${b.count} failed` : 'a job is running or queued';
    replace(slot, el('span', { class: 'panel-badge-dot', 'aria-hidden': 'true' }), b.count != null ? String(b.count) : '');
  }

  function paintGatePanel() {
    if (!built || !gateMod) return;
    const b = gateMod.badge();
    built.host.setSummary('gate', gateMod.summary());
    built.host.setBadge('gate', b);
    paintButtonBadge('gate', b);
  }

  function paintLogPanel() {
    if (!built || !logMod) return;
    built.host.setSummary('log', logMod.summary());
  }

  // --- data ----------------------------------------------------------------------------------
  // `inPaint`: the caller is node(), i.e. already inside a shell repaint. The cards are redrawn
  // for the new scope all the same, but the empty<->non-empty boundary must NOT ask for another
  // repaint: that would be paintShellFromTabs() re-entering itself from inside its own shell()
  // call and mounting the shell twice. The repaint that is running already shows the new state.
  function applyRows(rows, { inPaint = false } = {}) {
    cachedRows = rows ?? [];
    const lin = lineages();
    if (!built) {
      const has = computeSections(scopedRows(), { lineages: lin.rows, pending: lin.pending }).length > 0;
      if (has !== hadRows) { hadRows = has; repaint(); }
      return;
    }
    const sections = computeSections(scopedRows(), { lineages: lin.rows, pending: lin.pending });
    const seen = loadSeenMap(storage());
    const flat = sections.flatMap((s) => flatten(s.entries));
    paintSummary(flat);
    paintApprovals();
    gateMod?.repaint();
    const items = stripItems(sections);
    reconcileChildren(built.track, items, (it) => it.key, {
      create: (it) => (it.kind === 'ws' ? wsLabel(it) : createCard(it.row, seen)),
      update: (n, it) => (it.kind === 'ws' ? paintWs(n, it) : paintCard(n, it.row, seen)),
    });
    const empty = flat.length === 0;
    built.empty.hidden = !empty;
    built.strip.hidden = empty;
    updateOverflow();
    if (empty === hadRows) { hadRows = !empty; if (!inPaint) repaint(); }
  }

  function paintApprovals() {
    if (!built) return;
    // NOT scopedRows(): that records the scope as painted, which node()'s own scope check reads.
    const scope = scopeNow();
    built.approvals.hidden = approvals.paint(cachedRows.filter((r) => rowInScope(scope, r))) === 0;
    built.above.hidden = built.host.element.hidden && !cardsShown() && built.approvals.hidden;
  }

  // --- building -------------------------------------------------------------------------------
  function applyShown() {
    if (!built) return;
    const shown = cardsShown();
    built.panel.hidden = !shown;
    built.bar.setAttribute('data-cards', shown ? 'shown' : 'hidden');
    built.bar.setAttribute('data-collapsed', shown ? 'false' : 'true');
    const s = built.buttons.get('sessions');
    if (s) {
      s.setAttribute('aria-pressed', shown ? 'true' : 'false');
      s.title = `Sessions: ${shown ? 'shown' : 'hidden'} (Alt+click = only this)`;
    }
    if (shown) schedule(restoreScroll);
    for (const def of PANEL_BUTTONS) {
      if (def.id === 'sessions') continue;
      const state = layout.get(def.id);
      const btn = built.buttons.get(def.id);
      btn.setAttribute('aria-pressed', state === 'hidden' ? 'false' : 'true');
      btn.title = `${def.label}: ${state === 'hidden' ? 'hidden' : 'shown'} (Alt+click = only this)`;
    }
    built.host.element.hidden = layout.get('gate') === 'hidden' && layout.get('log') === 'hidden';
    built.above.hidden = built.host.element.hidden && !shown && built.approvals.hidden;
    syncActive();
  }

  function panelButton(def, badgeSlot) {
    const btn = el('button', {
      class: 'orchbar-tb-btn', type: 'button', 'data-panel-id': def.id, 'aria-label': def.label, 'aria-pressed': 'false',
    }, el('span', { class: 'orchbar-tb-glyph', 'aria-hidden': 'true' }, def.glyph), badgeSlot ?? null);
    btn.addEventListener('click', (e) => {
      const l = ensureLayout();
      if (e.altKey) l.solo(def.id);
      else l.toggleShown(def.id);
    });
    return btn;
  }

  function build() {
    const handle = el('div', {
      class: 'orchbar-resize-handle edge-handle', tabindex: '0', role: 'separator',
      'aria-orientation': 'horizontal', 'aria-label': 'Resize the session cards', title: 'Drag to resize',
    });
    bindHeightHandle(handle);
    bindEdgeHandle(handle, { axis: 'y' });

    const track = el('div', {
      class: 'orchbar-strip-track', tabindex: '0', role: 'group',
      'aria-label': 'Sessions — arrow keys scroll, Home and End jump',
    });
    bindTrack(track);
    const countL = el('button', { class: 'orchbar-strip-count', type: 'button', 'data-side': 'left' });
    const countR = el('button', { class: 'orchbar-strip-count', type: 'button', 'data-side': 'right' });
    countL.hidden = true;
    countR.hidden = true;
    countL.addEventListener('click', () => page(-1));
    countR.addEventListener('click', () => page(1));
    const strip = el('div', { class: 'orchbar-strip' },
      el('div', { class: 'orchbar-strip-slot orchbar-strip-slot-left' }, countL),
      track,
      el('div', { class: 'orchbar-strip-slot orchbar-strip-slot-right' }, countR));
    const empty = el('p', { class: 'muted orchbar-empty' }, 'No sessions running.');
    const panel = el('div', { class: 'orchbar-sessions', 'data-panel-id': 'sessions', 'data-height': 'auto' }, handle, strip, empty);

    // Gate & build jobs and Build log: kit panels WITH a header (the chevron
    // collapses, × hides), drawn above Sessions — from the top: Build log, Gate,
    // Sessions. Their content is mounted into the two hosts (mountPanels).
    const gateHost = el('div', { class: 'gate-lines-host' });
    const logHost = el('div', { class: 'build-log-host' });
    const host = panelHost(layout, [
      { id: 'log', title: 'Build log', keepMounted: true, mount: (body) => { body.append(logHost); } },
      { id: 'gate', title: 'Gate & build jobs', keepMounted: true, mount: (body) => { body.append(gateHost); } },
    ], { flow: true });
    const approvalsSlot = el('div', { class: 'orchbar-approvals', 'aria-label': 'Approvals waiting for you' }, approvals.node);
    approvalsSlot.hidden = true;
    const above = el('div', { class: 'orchbar-above' }, host.element, approvalsSlot, panel);

    const buttons = new Map();
    const badgeSlots = new Map();
    for (const def of PANEL_BUTTONS) {
      // G carries the gate's badge also while its panel is hidden.
      const slot = def.id === 'gate' ? el('span', { class: 'orchbar-tb-badge' }) : null;
      if (slot) { slot.hidden = true; badgeSlots.set(def.id, slot); }
      buttons.set(def.id, panelButton(def, slot));
    }
    const terminal = el('button', {
      class: 'orchbar-tb-btn', type: 'button', disabled: true, 'data-panel-id': 'terminal',
      'aria-label': 'Terminal (shelved)', title: TERMINAL_TITLE,
    }, el('span', { class: 'orchbar-tb-glyph', 'aria-hidden': 'true' }, 'T'));
    const toolbar = el('div', { class: 'orchbar-toolbar', role: 'toolbar', 'aria-label': 'Bottom bar panels' }, ...buttons.values(), terminal);

    const dots = el('span', { class: 'orchbar-dots' });
    const dotsMore = el('span', { class: 'orchbar-dots-more' });
    dotsMore.hidden = true;
    const counts = el('span', { class: 'orchbar-counts' });
    const gate = el('span', { class: 'orchbar-gate' });
    const summary = el('span', { class: 'orchbar-summary' }, dots, dotsMore, counts);
    const needsText = el('span', {});
    const needs = el('span', { class: 'panel-badge panel-badge-warning orchbar-needs' },
      el('span', { class: 'panel-badge-dot', 'aria-hidden': 'true' }), needsText);
    needs.hidden = true;
    const figures = el('span', { class: 'orchbar-figures muted' });
    const link = el('a', {
      class: 'orchbar-board-link', href: '#/orchestrator', title: 'Open the Orchestrator board', 'aria-label': 'Open the Orchestrator board',
    }, '↗');
    const line = el('div', { class: 'orchbar-line' },
      toolbar, el('span', { class: 'orchbar-line-title' }, 'Sessions'), summary, needs, figures, link);

    // The line's own width changes with the window (and the menu / rail): fit again.
    if (typeof ResizeObserver !== 'undefined') new ResizeObserver(() => queueFit()).observe(line);

    const bar = el('div', { class: 'orchbar' }, above, line);
    built = { bar, above, approvals: approvalsSlot, host, gateHost, logHost, badgeSlots, panel, handle, track, strip, countL, countR, empty, line, toolbar, buttons, terminal, dots, dotsMore, counts, gate, summary, needs, needsText, figures };
    applyShown();
    applyHeight();
    applyRows(cachedRows);
    paintGate();
  }

  // The instance figures: what app.js's old status strip showed (absent when
  // the status has neither the counts nor the version).
  function paintFigures(state) {
    const counts = state?.status?.rowCounts;
    const version = state?.status?.version;
    const parts = [];
    if (counts) parts.push(el('span', {}, `${counts.file?.toLocaleString() ?? '—'} files · ${counts.symbol_current?.toLocaleString() ?? '—'} symbols · ${counts.memory?.toLocaleString() ?? '—'} memories`));
    if (versionName(version)) parts.push(el('span', { class: 'mono', title: buildTitle(version) }, buildLabel(version)));
    replace(built.figures, ...parts);
    built.figures.hidden = parts.length === 0;
    queueFit();
  }

  // --- the public face -------------------------------------------------------------------------
  let rowsUnsub = null;
  let lineagesUnsub = null;

  // Called once by app.js at startup. The session rows come from the shared
  // store at the idle tier (the bar on screen does not itself justify the
  // faster cadence).
  function init(repaintFn) {
    repaint = repaintFn ?? (() => {});
    ensureLayout();
    applyHeight();
    if (!rowsUnsub) rowsUnsub = subscribeRows((rows) => { sync(rows); applyRows(rows); });
    if (!lineagesUnsub) lineagesUnsub = onLineages(() => applyRows(cachedRows));
  }

  // Every shell repaint: the same bar, its figures refreshed. The build-jobs
  // feed is subscribed ONCE, here, the first time the bar is drawn.
  function node(state, navigateFn) {
    if (navigateFn) navigate = navigateFn;
    ensureLayout();
    if (state && !deps.isAdmin) adminNow = Boolean(state.me?.isAdmin);
    if (!built) build();
    paintFigures(state);
    paintApprovals();
    if (scopeKey(scopeNow()) !== paintedScope) applyRows(cachedRows, { inPaint: true });
    if (!jobsUnsub) {
      jobsUnsub = jobsStore.subscribe(onJobs);
      mountPanels();
    }
    schedule(restoreScroll);
    return built.bar;
  }

  return {
    init, node, applyHeight,
    // Test seams.
    _layout: () => ensureLayout(),
    _built: () => built,
    _applyRows: applyRows,
    _restoreScroll: restoreScroll,
    _updateOverflow: updateOverflow,
    _fit: fitLine,
  };
}

// The app's one bar.
const bar = createOrchestratorBar();
export function init(repaintFn) { bar.init(repaintFn); }
export function node(state, navigate) { return bar.node(state, navigate); }
export function applyHeight() { bar.applyHeight(); }
